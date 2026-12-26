"""Actual concurrent group process death at deterministic native write boundaries."""
import copy
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "support" / "process"))
from kill_at_barrier import kill_at_barrier

SUPPLY = 1000
CHILD = str(Path(sys.argv[1]).resolve())
LEDGERD = str(Path(sys.argv[2]).resolve())
STAGES = (
    ("before_write", 0), ("partial_header", 1),
    ("partial_first_payload", 35), ("partial_first_trailer", 75),
    ("first_complete", 76), ("partial_second_header", 77),
    ("partial_second_payload", 120), ("second_complete", 152),
    ("partial_third_header", 153), ("partial_third_trailer", 211),
    ("full_write", 212), ("native_sync", 212), ("all_futures", 212),
    ("before_response", 212), ("after_response", 212),
)
PRIOR = ((1, "create_account", (7,)), (2, "transfer", (0, 7, 100)))
WARMUP = (3, "create_account", (8,))
APPLIED = (4, "transfer", (7, 0, 5))
REJECTED = (5, "transfer", (7, 0, 200))
CONFLICT = (5, "transfer", (7, 0, 1))
CREATED = (6, "create_account", (9,))
JOBS = (APPLIED, REJECTED, APPLIED, CONFLICT, CREATED)
FRESH = (APPLIED, REJECTED, CREATED)
LENGTHS = (76, 76, 60)


def rid(n):
    return f"{n:032x}"


def wire(op, **fields):
    return json.dumps(dict(v=1, op=op, **fields), separators=(",", ":")).encode() + b"\n"


def command(mutation):
    key, op, args = mutation
    if op == "create_account":
        return wire(op, request_id=rid(key), account_id=str(args[0]))
    source, dest, amount = args
    return wire(op, request_id=rid(key),
                **{"from": str(source), "to": str(dest), "amount": str(amount)})


def terminal(key, seq, outcome, replay=False):
    return dict(v=1, status=outcome, request_id=rid(key), commit_seq=str(seq), replayed=replay)


class Reference:
    """Independent ordinary integer arithmetic and immutable receipt map."""
    def __init__(self):
        self.balances = {0: SUPPLY}
        self.receipts = {}
        self.seq = 0
        self.offset = 40

    def submit(self, mutation):
        key, op, args = mutation
        if key in self.receipts:
            original, outcome, seq = self.receipts[key]
            if original == mutation:
                return terminal(key, seq, outcome, True)
            return dict(v=1, status="ID_CONFLICT", request_id=rid(key), commit_seq=str(seq))
        outcome = "APPLIED"
        if op == "create_account":
            account, = args
            if account in self.balances:
                outcome = "ACCOUNT_EXISTS"
            else:
                self.balances[account] = 0
            self.offset += 60
        else:
            source, dest, amount = args
            if source not in self.balances or dest not in self.balances:
                outcome = "ACCOUNT_NOT_FOUND"
            elif self.balances[source] < amount:
                outcome = "INSUFFICIENT_FUNDS"
            else:
                self.balances[source] -= amount
                self.balances[dest] += amount
            self.offset += 76
        self.seq += 1
        self.receipts[key] = (mutation, outcome, self.seq)
        assert sum(self.balances.values()) == SUPPLY and min(self.balances.values()) >= 0
        return terminal(key, self.seq, outcome)


def call(args, data=b""):
    result = subprocess.run([LEDGERD, *map(str, args)], input=data, capture_output=True, timeout=10)
    assert result.returncode == 0, (args, result.returncode, result.stdout, result.stderr)
    return result


def serve(path, commands):
    result = call(["serve", "--data-dir", path], b"".join(commands))
    assert b"\r" not in result.stdout and (not result.stdout or result.stdout.endswith(b"\n"))
    rows = [json.loads(line) for line in result.stdout.splitlines()]
    assert len(rows) == len(commands)
    return rows, result.stderr


def read_wal(path):
    wal = path / "ledger.wal"
    assert wal.stat().st_size <= 4096, "group fixture exceeded bound"
    return wal.read_bytes()


def snapshot(path, model, missing_ids=(), repaired=False):
    seq = str(model.seq)
    queries = [wire("get_status")]
    expect = [dict(v=1, status="OK", supply=str(SUPPLY), observed_seq=seq,
                   account_count=str(len(model.balances)))]
    for account, balance in sorted(model.balances.items()):
        queries.append(wire("get_account", account_id=str(account)))
        expect.append(dict(v=1, status="OK", account_id=str(account),
                           balance=str(balance), observed_seq=seq))
    if 9 not in model.balances:
        queries.append(wire("get_account", account_id="9"))
        expect.append(dict(v=1, status="NOT_FOUND", observed_seq=seq))
    for key, (_, outcome, committed) in sorted(model.receipts.items()):
        queries.append(wire("get_outcome", request_id=rid(key)))
        expect.append(dict(v=1, status="OK", request_id=rid(key), outcome=outcome,
                           commit_seq=str(committed), observed_seq=seq))
    for key in missing_ids:
        assert key not in model.receipts
        queries.append(wire("get_outcome", request_id=rid(key)))
        expect.append(dict(v=1, status="NOT_FOUND", observed_seq=seq))
    actual, stderr = serve(path, queries)
    assert actual == expect, (actual, expect)
    assert (b"recovered torn tail" in stderr) == repaired, stderr
    assert len(read_wal(path)) == model.offset


def run_case(root, stage, cut):
    path = root / "ledger"
    control = root / "control"
    result = call(["init", "--data-dir", path, "--supply", SUPPLY])
    assert not result.stdout
    model = Reference()
    prior_responses = [model.submit(m) for m in PRIOR]
    got, _ = serve(path, [command(m) for m in PRIOR])
    assert got == prior_responses
    assert model.seq == 2 and model.offset == 176
    prior_bytes = read_wal(path)
    assert len(prior_bytes) == 176
    snapshot(path, model, missing_ids=(3, 4, 5, 6))

    # Real production CLI control on an independent copy of the exact prior
    # bytes; independent reference arithmetic verifies every expected receipt.
    shutil.copytree(path, control)
    warm_response = model.submit(WARMUP)
    warm_model = copy.deepcopy(model)
    full_model = copy.deepcopy(warm_model)
    target_responses = [full_model.submit(m) for m in JOBS]
    assert target_responses == [
        terminal(4, 4, "APPLIED"), terminal(5, 5, "INSUFFICIENT_FUNDS"),
        terminal(4, 4, "APPLIED", True),
        dict(v=1, status="ID_CONFLICT", request_id=rid(5), commit_seq="5"),
        terminal(6, 6, "APPLIED"),
    ]
    got, _ = serve(control, [command(WARMUP), *[command(m) for m in JOBS]])
    assert got == [warm_response, *target_responses]
    full = read_wal(control)
    assert len(full) == 448 == full_model.offset
    assert full[:176] == prior_bytes and warm_model.offset == 236
    assert sum(LENGTHS) == len(full) - warm_model.offset == 212
    snapshot(control, full_model)

    # The helper accepts exactly one prior acknowledgement line. For every
    # stage except after_response it is the real warmup terminal response;
    # after_response emits one actual selected target terminal response. The
    # child always verifies warmup future before allowing the target write.
    expected_ack = target_responses[0] if stage == "after_response" else warm_response
    ack = json.dumps(expected_ack, separators=(",", ":")).encode() + b"\n"
    kill_at_barrier([CHILD, str(path), stage], f"BARRIER {stage}\n".encode(), ack)

    # True process death, not loss of the OS page cache or arbitrary power
    # interruption. Exact native bytes at the marker are required, not a
    # simulated all-or-nothing group persistence assumption.
    assert read_wal(path) == full[:warm_model.offset + cut]
    model = warm_model
    complete = 0
    valid = 0
    for mutation, length in zip(FRESH, LENGTHS):
        if cut - valid < length:
            break
        model.submit(mutation)
        complete += 1
        valid += length
    torn = valid != cut
    assert model.seq == 3 + complete and model.offset == 236 + valid
    snapshot(path, model, missing_ids=tuple(m[0] for m in FRESH[complete:]), repaired=torn)
    assert read_wal(path) == full[:model.offset]

    first_retries = [model.submit(m) for m in JOBS]
    assert first_retries[0] == terminal(4, 4, "APPLIED", complete >= 1)
    assert first_retries[1] == terminal(5, 5, "INSUFFICIENT_FUNDS", complete >= 2)
    assert first_retries[2] == terminal(4, 4, "APPLIED", True)
    assert first_retries[3] == target_responses[3]
    assert first_retries[4] == terminal(6, 6, "APPLIED", complete >= 3)
    got, _ = serve(path, [command(m) for m in JOBS])
    assert got == first_retries and model.receipts == full_model.receipts
    assert model.balances == full_model.balances and model.seq == full_model.seq
    assert read_wal(path) == full
    again = [model.submit(m) for m in JOBS]
    got, _ = serve(path, [command(m) for m in JOBS])
    assert got == again and all(row.get("replayed") is True
                               for index, row in enumerate(got) if index != 3)
    assert got[3] == target_responses[3] and read_wal(path) == full

    # Sticky rejected request survives recovery and subsequent funding, not
    # reclassified against the now-affordable balance.
    extra = (7, "transfer", (0, 7, 200))
    funding = model.submit(extra)
    sticky = model.submit(REJECTED)
    assert model.balances[7] >= 200
    assert sticky == terminal(5, 5, "INSUFFICIENT_FUNDS", True)
    got, _ = serve(path, [command(extra), command(REJECTED)])
    assert got == [funding, sticky]
    assert read_wal(path)[:len(full)] == full
    snapshot(path, model)
    print(f"PASS {stage} cut={cut} complete={complete} torn={torn}", flush=True)


def main():
    for stage, cut in STAGES:
        with tempfile.TemporaryDirectory(prefix="ledgerforge-group-crash-") as root:
            run_case(Path(root), stage, cut)
    print(f"{len(STAGES)} actual grouped process-kill schedules passed (not power loss)")


if __name__ == "__main__":
    main()
