"""Real executable/native WAL restart and byte framing tests, stdlib only."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

EXE = str(Path(sys.argv[1]).resolve())


def cmd(op, **fields):
    return json.dumps(dict(v=1, op=op, **fields), separators=(",", ":")).encode() + b"\n"


def rid(key):
    return f"{key:032x}"


def call(args, data=b"", rc=0):
    p = subprocess.run([EXE, *map(str, args)], input=data, capture_output=True, timeout=15)
    assert p.returncode == rc, (args, p.returncode, p.stdout, p.stderr)
    return p


def init(path, supply="100"):
    p = call(["init", "--data-dir", path, "--supply", supply])
    assert not p.stdout and b"initialized" in p.stderr


def serve(path, data=b"", rc=0):
    return call(["serve", "--data-dir", path], data, rc)


def result(p):
    assert b"\r" not in p.stdout, p.stdout
    assert not p.stdout or p.stdout.endswith(b"\n")
    rows = [json.loads(x) for x in p.stdout.splitlines()]
    assert all(x["v"] == 1 and "mode" not in x and "durable" not in x and "result" not in x for x in rows)
    return rows


def terminal(key, seq, outcome="APPLIED", replayed=False):
    return dict(v=1, status=outcome, request_id=rid(key), commit_seq=str(seq), replayed=replayed)


def main(root):
    path = root / "native ledger spaces Ω"
    status = cmd("get_status")
    create = cmd("create_account", request_id=rid(1), account_id="42")
    reject = cmd("transfer", request_id=rid(2), **{"from": "42", "to": "0", "amount": "5"})
    fund = cmd("transfer", request_id=rid(3), **{"from": "0", "to": "42", "amount": "25"})
    payment = cmd("transfer", request_id=rid(4), **{"from": "42", "to": "0", "amount": "7"})
    account = cmd("get_account", account_id="42")
    outcome = cmd("get_outcome", request_id=rid(2))
    conflict = cmd("create_account", request_id=rid(2), account_id="43")
    # Explicit initialization and canonical arguments, no file effects.
    for argv in [[], ["serve"], ["init", "--data-dir", path, "--supply", "00"],
                 ["init", "--data-dir", path, "--supply", "9223372036854775808"],
                 ["init", "--data-dir", path, "--supply", "1a"],
                 ["serve", "--data-dir", path, "--supply", "100"],
                 ["init", "--data-dir", path, "--supply", "0"],
                 ["init", "--data-dir", "", "--supply", "100"]]:
        assert not call(argv, rc=2).stdout
        assert not path.exists()
    assert not serve(path, create, rc=1).stdout and not path.exists()
    empty = root / "empty"
    empty.mkdir()
    assert not serve(empty, create, rc=1).stdout
    assert not (empty/"ledger.wal").exists()
    init(path)
    wal = path / "ledger.wal"
    genesis = wal.read_bytes()
    assert len(genesis) == 40
    assert not call(["init", "--data-dir", path, "--supply", "99"], rc=1).stdout
    assert wal.read_bytes() == genesis
    rows = result(serve(path, create + reject + fund + payment + account + outcome + status))
    assert rows == [
        terminal(1, 1), terminal(2, 2, "INSUFFICIENT_FUNDS"), terminal(3, 3), terminal(4, 4),
        dict(v=1, status="OK", account_id="42", balance="18", observed_seq="4"),
        dict(v=1, status="OK", request_id=rid(2), outcome="INSUFFICIENT_FUNDS", commit_seq="2", observed_seq="4"),
        dict(v=1, status="OK", supply="100", observed_seq="4", account_count="2")], rows
    committed = wal.read_bytes()
    rows = result(serve(path, create + reject + fund + payment + conflict + account + outcome))
    assert rows[:5] == [terminal(1, 1, replayed=True), terminal(2, 2, "INSUFFICIENT_FUNDS", True),
                        terminal(3, 3, replayed=True), terminal(4, 4, replayed=True),
                        dict(v=1, status="ID_CONFLICT", request_id=rid(2), commit_seq="2")]
    assert rows[5]["balance"] == "18" and rows[6]["commit_seq"] == "2"
    assert wal.read_bytes() == committed

    # Framing: real command at exact cap incl CR; NUL and Ctrl-Z are not EOF.
    exact = status[:-1] + b" " * (8192 - len(status[:-1]) - 1) + b"\r\n"
    too_long = exact[:-1] + b" \n"
    malformed = b"\n" + status[:-1] + b"\x00\n" + b"\x1a\n" + b'{"v":2,"op":"unknown"}\n'
    rows = result(serve(path, malformed + exact + too_long + b"z"*90000+b"\n"+status))
    assert [x["status"] for x in rows] == ["INVALID_REQUEST"]*3+["UNSUPPORTED_VERSION","OK","INVALID_REQUEST","INVALID_REQUEST","OK"]
    later = cmd("create_account", request_id=rid(5), account_id="43")
    assert result(serve(path, later[:-1], rc=1)) == []
    assert result(serve(path, b"x"*90000, rc=1)) == []
    assert not serve(path).stdout and wal.read_bytes() == committed

    # Lock contention while holder has already answered a ready-state read.
    holder = subprocess.Popen([EXE, "serve", "--data-dir", str(path)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        # Use a bounded callback-free handshake via communicate in separate
        # thread: readline below gets a flushed reply before contender starts.
        import concurrent.futures
        holder.stdin.write(status)
        holder.stdin.flush()
        with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
            future = pool.submit(holder.stdout.readline)
            try:
                assert json.loads(future.result(timeout=10))["observed_seq"] == "4"
            except BaseException:
                holder.kill()
                raise
            locked = serve(path, later, rc=1)
            assert not locked.stdout and b"ledger lock is held by another owner" in locked.stderr
        holder.stdin.close()
        assert holder.wait(timeout=10) == 0
    finally:
        if holder.poll() is None:
            holder.kill()
            holder.wait()
        for pipe in (holder.stdin, holder.stdout, holder.stderr):
            if pipe and not pipe.closed:
                pipe.close()
    assert wal.read_bytes() == committed

    # Corrupt complete record fails closed; torn canonical final record is
    # reconstructed from actual native WAL bytes and repaired before commands.
    corrupt = root / "corrupt"
    shutil.copytree(path, corrupt)
    bad = bytearray(committed)
    bad[-1] ^= 0x80
    (corrupt/"ledger.wal").write_bytes(bad)
    failed = serve(corrupt, later, rc=1)
    expected = f"WAL recovery at offset {len(committed)-76}: corrupt WAL frame".encode()
    assert not failed.stdout and expected in failed.stderr, failed.stderr
    assert rid(4).encode() not in failed.stderr and str(corrupt).encode() not in failed.stderr
    assert (corrupt/"ledger.wal").read_bytes() == bad
    torn = root / "torn"
    shutil.copytree(path, torn)
    (torn/"ledger.wal").write_bytes(committed[:-10])
    p = serve(torn, status)
    assert b"recovered torn tail" in p.stderr
    assert result(p)[0]["observed_seq"] == "3"
    assert (torn/"ledger.wal").read_bytes() == committed[:-76]
    assert result(serve(torn, payment)) == [terminal(4, 4)]
    assert (torn/"ledger.wal").read_bytes() == committed


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="ledgerforge-host-") as tmp:
        main(Path(tmp))
    print("durable CLI subprocess tests pass")
