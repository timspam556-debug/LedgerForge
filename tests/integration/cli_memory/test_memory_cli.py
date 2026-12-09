"""Subprocess acceptance for the real, explicitly non-durable memory CLI."""
import json
import os
import pathlib
import subprocess
import sys
import tempfile


def require(condition, detail):
    if not condition:
        raise AssertionError(detail)


def frame(op, **fields):
    return json.dumps({"v": 1, "op": op, **fields}, separators=(",", ":")).encode() + b"\n"


def rid(key):
    return f"{key:032x}"


def create(key, account):
    return frame("create_account", request_id=rid(key), account_id=str(account))


def transfer(key, source, target, amount):
    return frame("transfer", request_id=rid(key), **{"from": str(source), "to": str(target), "amount": str(amount)})


def account(number):
    return frame("get_account", account_id=str(number))


def outcome(key):
    return frame("get_outcome", request_id=rid(key))


def status(value, **fields):
    return {"v": 1, "status": value, **fields}


def terminal(value, key, seq, replayed=False):
    return status(value, request_id=rid(key), commit_seq=str(seq), replayed=replayed)


def run(exe, cwd, payload, args=("--supply", "100")):
    proc = subprocess.run([exe, *args], input=payload, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, cwd=cwd, timeout=10, check=False)
    # Binary LF framing matters on Windows: no implicit CRLF output.
    require(b"\r" not in proc.stdout, "stdout contains translated CR")
    require(not proc.stdout or proc.stdout.endswith(b"\n"), "stdout partial frame")
    lines = proc.stdout[:-1].split(b"\n") if proc.stdout else []
    results = []
    for line in lines:
        envelope = json.loads(line.decode("utf-8"))
        require(set(envelope) == {"mode", "durable", "result"}, "unexpected outer fields")
        require(envelope["mode"] == "memory" and envelope["durable"] is False,
                "every output must explicitly deny durability")
        require(isinstance(envelope["result"], dict), "result must be nested DTO, not text")
        results.append(envelope["result"])
    require(not any(pathlib.Path(cwd).iterdir()), "memory host created runtime files")
    return proc.returncode, results, proc.stderr


def success(exe, cwd, payload, expected, args=("--supply", "100")):
    code, results, errors = run(exe, cwd, payload, args)
    require(code == 0, f"expected zero exit, got {code}: {errors!r}")
    require(not errors, f"unexpected stderr: {errors!r}")
    require(results == expected, f"expected {expected!r}, got {results!r}")


def ledger_semantics(exe, cwd):
    original_rejected = transfer(4, 1, 2, 50)
    original_applied = transfer(6, 1, 2, 50)
    commands = [
        frame("get_status"), account(0), account(1),
        create(1, 1), create(1, 1), create(1, 2),
        create(2, 2), create(3, 1),
        original_rejected, outcome(4),
        transfer(5, 0, 1, 70), original_rejected,
        original_applied, original_applied, transfer(6, 1, 2, 51),
        account(0), account(1), account(2), frame("get_status"),
        outcome(6), outcome(999),
    ]
    expected = [
        status("OK", supply="100", observed_seq="0", account_count="1"),
        status("OK", account_id="0", balance="100", observed_seq="0"),
        status("NOT_FOUND", observed_seq="0"),
        terminal("APPLIED", 1, 1), terminal("APPLIED", 1, 1, True),
        status("ID_CONFLICT", request_id=rid(1), commit_seq="1"),
        terminal("APPLIED", 2, 2), terminal("ACCOUNT_EXISTS", 3, 3),
        terminal("INSUFFICIENT_FUNDS", 4, 4),
        status("OK", request_id=rid(4), outcome="INSUFFICIENT_FUNDS", commit_seq="4", observed_seq="4"),
        terminal("APPLIED", 5, 5), terminal("INSUFFICIENT_FUNDS", 4, 4, True),
        terminal("APPLIED", 6, 6), terminal("APPLIED", 6, 6, True),
        status("ID_CONFLICT", request_id=rid(6), commit_seq="6"),
        status("OK", account_id="0", balance="30", observed_seq="6"),
        status("OK", account_id="1", balance="20", observed_seq="6"),
        status("OK", account_id="2", balance="50", observed_seq="6"),
        status("OK", supply="100", observed_seq="6", account_count="3"),
        status("OK", request_id=rid(6), outcome="APPLIED", commit_seq="6", observed_seq="6"),
        status("NOT_FOUND", observed_seq="6"),
    ]
    success(exe, cwd, b"".join(commands), expected)
    # Same directory, fresh process: no retained balances or request receipts.
    success(exe, cwd, frame("get_status") + account(1) + outcome(6), [
        status("OK", supply="100", observed_seq="0", account_count="1"),
        status("NOT_FOUND", observed_seq="0"),
        status("NOT_FOUND", observed_seq="0"),
    ])


def line_boundaries(exe, cwd):
    get = frame("get_status")[:-1]
    ok = status("OK", supply="100", observed_seq="0", account_count="1")
    invalid = status("INVALID_REQUEST")
    pad = lambda length: get + b" " * (length - len(get))
    payload = b"".join([
        b"\n", b"malformed\n", b"X" * (1024 * 1024) + b"\n",
        get + b"\n", pad(8191) + b"\n", pad(8192) + b"\n", pad(8193) + b"\n",
        pad(8191) + b"\r\n", pad(8192) + b"\r\n",
        get + b"\x00\n", get + b"\x1a\n", b'{"v":2}\n',
        get + b"\n",
    ])
    success(exe, cwd, payload, [
        invalid, invalid, invalid, ok, ok, ok, invalid,
        ok, invalid, invalid, invalid, status("UNSUPPORTED_VERSION"), ok,
    ])


def eof_and_arguments(exe, cwd):
    success(exe, cwd, b"", [])
    ok = status("OK", supply="100", observed_seq="0", account_count="1")
    for fragment in [create(1, 1)[:-1], b"X" * 8192, b"X" * 8193, b"X" * (1024 * 1024)]:
        code, results, errors = run(exe, cwd, frame("get_status") + fragment)
        require(code != 0 and errors, "partial EOF must report failure")
        require(results == [ok], "partial EOF produced a response")
    code, results, errors = run(exe, cwd, create(1, 1)[:-1])
    require(code != 0 and errors and not results, "partial valid command must not execute/respond")

    for args in [(), ("--supply",), ("--bad", "100"), ("--supply", "100", "extra"),
                 ("--supply", "0"), ("--supply", "01"), ("--supply", "-1"),
                 ("--supply", "+1"), ("--supply", "9223372036854775808")]:
        code, results, errors = run(exe, cwd, frame("get_status"), args)
        require(code != 0 and errors and not results, f"invalid supply accepted: {args!r}")
    success(exe, cwd, account(0), [
        status("OK", account_id="0", balance="9223372036854775807", observed_seq="0"),
    ], ("--supply", "9223372036854775807"))


def broken_pipe(exe, cwd):
    if os.name != "posix":
        return  # Native stream-failure seam covers the platform-independent path.
    read_fd, write_fd = os.pipe()
    os.close(read_fd)
    try:
        proc = subprocess.run([exe, "--supply", "100"], input=create(1, 1) + frame("get_status"),
                              stdout=write_fd, stderr=subprocess.PIPE, cwd=cwd,
                              timeout=10, check=False)
        require(proc.returncode != 0 and b"stdout" in proc.stderr,
                "broken stdout pipe must fail stop with diagnostic")
    finally:
        os.close(write_fd)
    require(not any(pathlib.Path(cwd).iterdir()), "memory host created runtime files")


def main():
    require(len(sys.argv) == 2, "executable path required")
    exe = str(pathlib.Path(sys.argv[1]).resolve())
    with tempfile.TemporaryDirectory(prefix="ledgerforge-memory-test-") as cwd:
        ledger_semantics(exe, cwd)
        line_boundaries(exe, cwd)
        eof_and_arguments(exe, cwd)
        broken_pipe(exe, cwd)
    print("memory CLI subprocess scenarios passed")


if __name__ == "__main__":
    main()
