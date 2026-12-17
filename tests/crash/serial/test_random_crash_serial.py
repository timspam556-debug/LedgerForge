"""Seeded native process-kill schedules against an independent integer ledger."""
import copy
import json
from pathlib import Path
import random
import shutil
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "support" / "process"))
from kill_at_barrier import kill_at_barrier

SEEDS = (0x4C463038, 0xC0FFEE)
STAGES = ("before_write", "header", "payload", "trailer", "full_write",
          "native_sync", "published", "before_response", "after_response")
SUPPLY = 10000
CHILD = str(Path(sys.argv[1]).resolve())
LEDGERD = str(Path(sys.argv[2]).resolve())


def rid(n):
    return f"{n:032x}"


def wire(op, **fields):
    return json.dumps(dict(v=1, op=op, **fields), separators=(",", ":")).encode() + b"\n"


# Mutation tuple: immutable (numeric key, op, canonical integer payload).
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
    assert wal.stat().st_size <= 65536, "seeded fixture exceeded bound"
    return wal.read_bytes()


def snapshot(path, model, missing_key=None, repaired=False):
    seq = str(model.seq)
    queries = [wire("get_status")]
    expect = [dict(v=1, status="OK", supply=str(SUPPLY), observed_seq=seq,
                   account_count=str(len(model.balances)))]
    for account, balance in sorted(model.balances.items()):
        queries.append(wire("get_account", account_id=str(account)))
        expect.append(dict(v=1, status="OK", account_id=str(account),
                           balance=str(balance), observed_seq=seq))
    for key, (_, outcome, committed) in sorted(model.receipts.items()):
        queries.append(wire("get_outcome", request_id=rid(key)))
        expect.append(dict(v=1, status="OK", request_id=rid(key), outcome=outcome,
                           commit_seq=str(committed), observed_seq=seq))
    if missing_key is not None:
        queries.append(wire("get_outcome", request_id=rid(missing_key)))
        expect.append(dict(v=1, status="NOT_FOUND", observed_seq=seq))
    actual, stderr = serve(path, queries)
    assert actual == expect, (actual, expect)
    assert (b"recovered torn tail" in stderr) == repaired
    assert len(read_wal(path)) == model.offset


def cut_for(rng, stage):
    if stage == "before_write":
        return 0
    if stage == "header":
        return rng.randrange(1, 24)
    if stage == "payload":
        return rng.randrange(25, 68)
    if stage == "trailer":
        return rng.randrange(69, 76)
    return 76


def run_seed(root, seed, trace):
    rng = random.Random(seed)
    path = root / "ledger"
    control = root / "control"
    result = call(["init", "--data-dir", path, "--supply", SUPPLY])
    assert not result.stdout
    model = Reference()
    next_id = 1

    def fresh(op, args):
        nonlocal next_id
        mutation = (next_id, op, tuple(args))
        next_id += 1
        return mutation

    def submit(mutation, reason):
        expect = model.submit(mutation)
        trace.append(dict(event=reason, mutation=mutation, response=expect, offset=model.offset))
        actual, _ = serve(path, [command(mutation)])
        assert actual == [expect], (actual, expect)
        assert len(read_wal(path)) == model.offset
        return expect

    for a in range(1, 4):
        submit(fresh("create_account", (a,)), "setup_create")
        submit(fresh("transfer", (0, a, rng.randint(50, 300))), "setup_fund")
    # Independent random ordinary history; never confuse already-seen IDs
    # with a fresh target. Explicit valid conflicts differ from the original.
    def ordinary():
        existing = list(model.receipts.values())
        accounts = sorted(model.balances)
        choice = rng.randrange(5)
        if choice == 0:
            submit(fresh("create_account", (rng.randint(1, 12),)), "ordinary_create")
        elif choice in (1, 2):
            source, dest = rng.sample(accounts + [999], 2)
            submit(fresh("transfer", (source, dest, rng.randint(1, 350))), "ordinary_transfer")
        elif choice == 3:
            mutation, _, _ = rng.choice(existing)
            submit(mutation, "ordinary_replay")
        else:
            mutation, _, _ = rng.choice(existing)
            # Valid differing operation for transfers; valid distinct ID
            # payload for creates. No fresh sequence may be consumed.
            conflict = ((mutation[0], "create_account", (13,))
                        if mutation[1] == "transfer" else
                        (mutation[0], "create_account", (mutation[2][0] + 1,)))
            submit(conflict, "ordinary_conflict")

    # Exercise invalid canonical args before open and stale/fresh checks
    # after actual scanner startup. No barrier, no mutation and no raw drift.
    baseline = read_wal(path)
    valid = [CHILD, str(path), "before_write", "0", str(model.seq),
             str(model.offset), rid(next_id), "0", "1", "1", "APPLIED"]
    for index, value in ((3, "01"), (4, "0"), (5, "-1"), (6, "0"*32),
                         (7, "00"), (8, "0"), (9, "0"), (10, "UNKNOWN")):
        bad = valid.copy()
        bad[index] = value
        rc = subprocess.run(bad, input=b"", capture_output=True, timeout=10)
        assert rc.returncode == 2 and not rc.stdout and read_wal(path) == baseline
    for index, value in ((4, str(model.seq+1)), (5, str(model.offset+4)),
                         (6, rid(1)), (10, "INSUFFICIENT_FUNDS")):
        bad = valid.copy()
        bad[index] = value
        rc = subprocess.run(bad, input=b"", capture_output=True, timeout=10)
        assert rc.returncode == 1 and not rc.stdout and read_wal(path) == baseline

    schedule = [(stage, rejected) for stage in STAGES for rejected in (False, True)]
    rng.shuffle(schedule)
    for step, (stage, rejected) in enumerate(schedule):
        for _ in range(rng.randint(1, 3)):
            ordinary()
        accounts = sorted(model.balances)
        if rejected:
            # At least one positive donor remains, so later funding makes
            # this exact initially rejected transfer affordable.
            source = min(accounts, key=lambda a: (model.balances[a], a))
            dest = rng.choice([a for a in accounts if a != source])
            amount = model.balances[source] + 1
        else:
            source = rng.choice([a for a in accounts if model.balances[a] > 0])
            dest = rng.choice([a for a in accounts if a != source])
            amount = rng.randint(1, min(model.balances[source], 350))
        target = fresh("transfer", (source, dest, amount))
        key = target[0]
        prior_seq, prior_offset = model.seq, model.offset
        cut = cut_for(rng, stage)
        preview = copy.deepcopy(model)
        expected = preview.submit(target)
        assert expected["status"] == ("INSUFFICIENT_FUNDS" if rejected else "APPLIED")
        trace.append(dict(event="crash", seed=seed, step=step, stage=stage, cut=cut,
                          mutation=target, expected=expected, prior_seq=prior_seq, prior_offset=prior_offset,
                          balances=dict(model.balances)))
        prefix = read_wal(path)
        assert len(prefix) == prior_offset
        shutil.copytree(path, control)
        answers, _ = serve(control, [command(target)])
        assert answers == [expected]
        full = read_wal(control)
        assert len(full) == prior_offset + 76 and full[:prior_offset] == prefix
        shutil.rmtree(control)

        ack = (json.dumps(expected, separators=(",", ":")).encode() + b"\n"
               if stage == "after_response" else None)
        kill_at_barrier([CHILD, str(path), stage, str(cut), str(prior_seq),
                         str(prior_offset), rid(key), str(source), str(dest), str(amount),
                         expected["status"]], f"BARRIER {stage}\n".encode(), ack)
        # A true process kill does not discard the OS page cache in this test.
        # Require exact actual bytes; no simulated power cut or generalized
        # guarantee for arbitrary unacknowledged writes.
        assert read_wal(path) == full[:prior_offset+cut]
        committed = cut == 76
        if committed:
            model = preview
        snapshot(path, model, missing_key=None if committed else key,
                 repaired=0 < cut < 76)
        assert read_wal(path) == (full if committed else prefix)
        first = submit(target, "retry_exact")
        assert first["replayed"] == committed and first["commit_seq"] == str(prior_seq+1)
        replay = submit(target, "retry_again")
        assert replay["replayed"] and replay["commit_seq"] == str(prior_seq+1)
        conflict = submit((key, "transfer", (source, dest, amount+1)), "target_conflict")
        assert conflict["status"] == "ID_CONFLICT" and conflict["commit_seq"] == str(prior_seq+1)
        assert read_wal(path) == full
        if rejected:
            donor = rng.choice([a for a in accounts if a != source and model.balances[a] > 0])
            submit(fresh("transfer", (donor, source, 1)), "fund_after_rejection")
            assert model.balances[source] >= amount
            sticky = submit(target, "sticky_rejected_retry")
            assert sticky == terminal(key, prior_seq+1, "INSUFFICIENT_FUNDS", True)
        snapshot(path, model)
        print(f"PASS seed={seed} step={step} stage={stage} cut={cut} key={key} {expected['status']}", flush=True)


def main():
    for seed in SEEDS:
        trace = []
        print(f"seed={seed}", flush=True)
        try:
            with tempfile.TemporaryDirectory(prefix="ledgerforge-seeded-crash-") as path:
                run_seed(Path(path), seed, trace)
        except BaseException:
            print(f"FAILED seed={seed}; replay trace:", file=sys.stderr)
            for entry in trace:
                print(json.dumps(entry, sort_keys=True), file=sys.stderr)
            raise
    print("36 seeded native process-kill schedules passed (not power loss)")


if __name__ == "__main__":
    main()
