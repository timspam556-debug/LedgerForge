"""Deterministic process kill, not a power-loss simulation or guarantee."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "support" / "process"))
from kill_at_barrier import kill_at_barrier

STAGES = {
    "before_write": 0, "header": 12, "payload": 40, "trailer": 72,
    "full_write": 76, "native_sync": 76, "published": 76,
    "before_response": 76, "after_response": 76,
}
CHILD = str(Path(sys.argv[1]).resolve())
LEDGERD = str(Path(sys.argv[2]).resolve())


def rid(n):
    return f"{n:032x}"


def command(op, **fields):
    return json.dumps(dict(v=1, op=op, **fields), separators=(",", ":")).encode() + b"\n"


def transfer(key, source, destination, amount):
    return command("transfer", request_id=rid(key),
                   **{"from": str(source), "to": str(destination), "amount": str(amount)})


def terminal(key, seq, outcome="APPLIED", replayed=False):
    return dict(v=1, status=outcome, request_id=rid(key), commit_seq=str(seq), replayed=replayed)


def call(args, data=b""):
    result = subprocess.run([LEDGERD, *map(str, args)], input=data, capture_output=True, timeout=10)
    assert result.returncode == 0, (args, result.returncode, result.stdout, result.stderr)
    return result


def serve(path, *commands):
    result = call(["serve", "--data-dir", path], b"".join(commands))
    assert b"\r" not in result.stdout and (not result.stdout or result.stdout.endswith(b"\n"))
    rows = [json.loads(line) for line in result.stdout.splitlines()]
    assert len(rows) == len(commands), (len(rows), len(commands), result.stdout)
    return rows, result.stderr


def read_wal(path):
    wal = path / "ledger.wal"
    assert wal.stat().st_size <= 1024, "fixture WAL exceeds bound"
    return wal.read_bytes()


CREATE = command("create_account", request_id=rid(1), account_id="7")
OLD_REJECT = transfer(2, 7, 0, 10)
FUND = transfer(3, 0, 7, 100)
STATUS = command("get_status")
BAL_TREASURY = command("get_account", account_id="0")
BAL_USER = command("get_account", account_id="7")


def snapshot(path, expected_seq, expected_user, target_outcome):
    queries = [command("get_outcome", request_id=rid(i)) for i in range(1, 5)]
    rows, stderr = serve(path, STATUS, BAL_TREASURY, BAL_USER, *queries)
    seq = str(expected_seq)
    assert rows[0] == dict(v=1, status="OK", supply="1000", observed_seq=seq, account_count="2"), rows
    assert rows[1] == dict(v=1, status="OK", account_id="0", balance=str(1000-expected_user), observed_seq=seq)
    assert rows[2] == dict(v=1, status="OK", account_id="7", balance=str(expected_user), observed_seq=seq)
    assert int(rows[1]["balance"]) + int(rows[2]["balance"]) == int(rows[0]["supply"])
    for key, outcome in enumerate(("APPLIED", "INSUFFICIENT_FUNDS", "APPLIED"), 1):
        assert rows[2+key] == dict(v=1, status="OK", request_id=rid(key), outcome=outcome,
                                   commit_seq=str(key), observed_seq=seq)
    if target_outcome is None:
        assert rows[6] == dict(v=1, status="NOT_FOUND", observed_seq=seq)
    else:
        assert rows[6] == dict(v=1, status="OK", request_id=rid(4), outcome=target_outcome,
                               commit_seq="4", observed_seq=seq)
    return stderr


def one_case(root, stage, cut, rejected):
    case = root / f"{stage}-{'reject' if rejected else 'apply'}"
    case.mkdir()
    path = case / "crash"
    control = case / "control"
    result = call(["init", "--data-dir", path, "--supply", "1000"])
    assert not result.stdout
    # The parent observes real complete v1 responses from the production
    # ledgerd; they define the committed prefix the child must preserve.
    observed, _ = serve(path, CREATE, OLD_REJECT, FUND)
    assert observed == [terminal(1, 1), terminal(2, 2, "INSUFFICIENT_FUNDS"), terminal(3, 3)]
    prefix = read_wal(path)
    assert len(prefix) == 252
    target = transfer(4, 7, 0, 200 if rejected else 5)
    outcome = "INSUFFICIENT_FUNDS" if rejected else "APPLIED"
    expected_ack = terminal(4, 4, outcome)
    # Independent production execution on the identical, closed fixture
    # yields exact canonical target bytes, not a guessed or fabricated frame.
    shutil.copytree(path, control)
    replies, _ = serve(control, target)
    assert replies == [expected_ack]
    full = read_wal(control)
    assert full[:len(prefix)] == prefix and len(full) == 328

    ack = (json.dumps(expected_ack, separators=(",", ":")).encode() + b"\n"
           if stage == "after_response" else None)
    kill_at_barrier([CHILD, str(path), stage, "rejected" if rejected else "applied"],
                    f"BARRIER {stage}\n".encode(), ack)

    # Inspect before scanner recovery. Under this deterministic process-kill
    # test the native OS page cache is not lost: a witnessed actual write
    # must produce the exact prefix. This is NOT a generic power-loss claim.
    crash_bytes = read_wal(path)
    assert crash_bytes == full[:len(prefix)+cut], (stage, rejected, len(crash_bytes), cut)
    committed = cut == 76
    initial_user = 100 if rejected or not committed else 95
    stderr = snapshot(path, 4 if committed else 3, initial_user, outcome if committed else None)
    if 0 < cut < 76:
        assert b"recovered torn tail" in stderr
    else:
        assert b"recovered torn tail" not in stderr
    assert read_wal(path) == (full if committed else prefix)
    # Retry exact ID/payload. Torn/unwritten fresh retry writes once; complete
    # pending record is replayed. All prior acknowledged records survive.
    replay, _ = serve(path, target, target, transfer(4, 7, 0, 6), OLD_REJECT)
    assert replay == [
        terminal(4, 4, outcome, replayed=committed),
        terminal(4, 4, outcome, replayed=True),
        dict(v=1, status="ID_CONFLICT", request_id=rid(4), commit_seq="4"),
        terminal(2, 2, "INSUFFICIENT_FUNDS", replayed=True)]
    assert read_wal(path) == full
    snapshot(path, 4, 100 if rejected else 95, outcome)
    if rejected:
        # Fund enough after the rejection that the original transfer would
        # succeed if incorrectly recomputed rather than replayed.
        replies, _ = serve(path, transfer(5, 0, 7, 200), target)
        assert replies == [terminal(5, 5), terminal(4, 4, outcome, replayed=True)]
        snapshot(path, 5, 300, outcome)
        assert len(read_wal(path)) == len(full) + 76
    print(f"PASS {stage} {'reject' if rejected else 'apply'}", flush=True)


def main():
    with tempfile.TemporaryDirectory(prefix="ledgerforge-crash-") as tmp:
        root = Path(tmp)
        for stage, cut in STAGES.items():
            for rejected in (False, True):
                one_case(root, stage, cut, rejected)
    print("18 deterministic process-kill cases passed (not power loss)")


if __name__ == "__main__":
    main()
