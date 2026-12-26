"""One real cross-interface recovery workflow, using only synthetic local money."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import http.client
import json
import os
from pathlib import Path
import re
import signal
import socket
import subprocess
import sys
import tempfile

CLIENT, SERIAL, HOST = (str(Path(x).resolve()) for x in sys.argv[1:])
SUPPLY = 1000


def rid(value):
    return f"{value:032x}"


def wire(op, **fields):
    return json.dumps(dict(v=1, op=op, **fields), separators=(",", ":")).encode() + b"\n"


def terminal(key, seq, outcome, replay=False):
    return dict(v=1, status=outcome, request_id=rid(key), commit_seq=str(seq), replayed=replay)


def receipt(key, seq, outcome, observed):
    return dict(v=1, status="OK", request_id=rid(key), outcome=outcome,
                commit_seq=str(seq), observed_seq=str(observed))


def run(args, *, expect=0, input_bytes=None):
    result = subprocess.run([str(x) for x in args], input=input_bytes,
                            capture_output=True, timeout=16)
    assert result.returncode == expect, (args, result)
    return result


def serial(directory, commands):
    result = run([SERIAL, "serve", "--data-dir", directory], input_bytes=b"".join(commands))
    assert b"\r" not in result.stdout and result.stdout.endswith(b"\n")
    rows = [json.loads(line) for line in result.stdout.splitlines()]
    assert len(rows) == len(commands), (rows, commands)
    return rows


def prepare(path, key, *, account=None, transfer=None):
    assert (account is None) != (transfer is None)
    if account is not None:
        args = ["prepare-create", "--account", str(account)]
        expected = wire("create_account", request_id=rid(key), account_id=str(account))
    else:
        source, dest, amount = transfer
        args = ["prepare-transfer", "--from", str(source), "--to", str(dest), "--amount", str(amount)]
        expected = wire("transfer", request_id=rid(key),
                        **{"from": str(source), "to": str(dest), "amount": str(amount)})
    result = run([CLIENT, *args, "--out", path, "--request-id", rid(key)])
    assert result.stdout == (rid(key) + "\n").encode()
    assert path.read_bytes() == expected
    return expected


def emit(path, retained):
    result = run([CLIENT, "emit", "--request-file", path])
    assert result.stdout == retained and path.read_bytes() == retained
    return result.stdout


def outcome_line(path, retained, key):
    result = run([CLIENT, "outcome", "--request-file", path])
    assert result.stdout == wire("get_outcome", request_id=rid(key))
    assert path.read_bytes() == retained
    return result.stdout


def http_client(path, retained, port, *, query=False, unknown=False):
    result = run([CLIENT, "outcome-http" if query else "send-http", "--request-file", path,
                  "--port", str(port)], expect=4 if unknown else 0)
    assert path.read_bytes() == retained
    if unknown:
        assert not result.stdout and b"UNKNOWN" in result.stderr and b"same file" in result.stderr
        return None
    assert result.stdout.endswith(b"\n") and result.stdout.count(b"\n") == 1
    return json.loads(result.stdout)


def wait_listening(process):
    # The Windows namespace-durability warning may precede the readiness
    # marker. Read a bounded number of bounded lines, never sleep for startup.
    for _ in range(8):
        line = process.stderr.readline(512)
        match = re.fullmatch(rb"LISTENING 127\.0\.0\.1:([1-9][0-9]{0,4})\r?\n", line)
        if match:
            port = int(match.group(1))
            assert 1 <= port <= 65535
            return port
        assert line and line.endswith(b"\n"), "host exited or readiness line overflowed"
    raise AssertionError("no loopback readiness marker")


def hard_kill(process):
    assert process.poll() is None, "host exited before the external kill"
    process.kill()  # SIGKILL on POSIX, TerminateProcess on Windows.
    result = process.wait(timeout=10)
    if os.name == "posix":
        assert result == -signal.SIGKILL, result
    else:
        assert result != 0, result


@contextmanager
def host(directory):
    pool = ThreadPoolExecutor(max_workers=1)
    process = None
    try:
        process = subprocess.Popen([HOST, "serve", "--data-dir", str(directory), "--port", "0"],
                                   stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        try:
            port = pool.submit(wait_listening, process).result(timeout=10)
            assert process.poll() is None
        except BaseException:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=10)
            raise
        # The bounded readiness read has completed. No second owner of this
        # ledger is launched until the actual host has been killed and reaped.
        yield process, port
    finally:
        if process is not None and process.poll() is None:
            process.kill()
            process.wait(timeout=10)
        pool.shutdown(wait=True, cancel_futures=True)
        if process is not None:
            process.stderr.close()


def exact_request(connection, relay_port, expected):
    connection.settimeout(5)
    data = b""
    while b"\r\n\r\n" not in data:
        chunk = connection.recv(1024)
        assert chunk and len(data) + len(chunk) <= 8192
        data += chunk
    head, body = data.split(b"\r\n\r\n", 1)
    lines = head.split(b"\r\n")
    assert lines[0] == b"POST /v1/command HTTP/1.1"
    headers = {}
    for line in lines[1:]:
        key, value = line.split(b":", 1)
        key = key.strip().lower()
        assert key not in headers
        headers[key] = value.strip()
    assert headers[b"host"] == f"127.0.0.1:{relay_port}".encode()
    assert headers[b"content-type"] == b"application/json"
    assert b"transfer-encoding" not in headers
    length = int(headers[b"content-length"])
    assert 0 < length == len(expected) <= 8192
    while len(body) < length:
        chunk = connection.recv(length - len(body))
        assert chunk
        body += chunk
    assert body == expected
    return body


def lose_actual_ack(path, retained, backend_port):
    # One local relay; not a fake HTTP server or synthetic acknowledgement.
    # It forwards the exact retained request bytes (including LF) to the
    # actual host, with the backend's own loopback Host, verifies its actual
    # complete terminal response, then closes the client connection without
    # forwarding any response bytes.
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(6)
        port = listener.getsockname()[1]

        def relay():
            incoming, address = listener.accept()
            with incoming:
                assert address[0] == "127.0.0.1"
                body = exact_request(incoming, port, retained)
                peer = http.client.HTTPConnection("127.0.0.1", backend_port, timeout=6)
                try:
                    peer.request("POST", "/v1/command", body=body, headers={
                        "Host": f"127.0.0.1:{backend_port}",
                        "Content-Type": "application/json",
                        "Content-Length": str(len(body)),
                        "Connection": "close",
                    })
                    response = peer.getresponse()
                    contents = response.read(8193)
                    assert response.status == 200 and 0 < len(contents) <= 8192
                    assert response.isclosed()
                    actual = json.loads(contents)
                    assert actual == terminal(3, 3, "APPLIED")
                    # Return only after a real terminal reply has been received.
                    # Exiting the socket context sends no bytes to the client.
                    return actual
                finally:
                    peer.close()

        with ThreadPoolExecutor(max_workers=1) as pool:
            result = pool.submit(relay)
            http_client(path, retained, port, unknown=True)
            observed = result.result(timeout=12)
        assert observed == terminal(3, 3, "APPLIED")


def wal_bytes(directory):
    path = directory / "ledger.wal"
    assert path.stat().st_size < 4096
    return path.read_bytes()


def wal_size(directory):
    # Metadata only while the real HTTP owner is holding the native lock.
    # Read full WAL contents only after that owner has exited.
    return (directory / "ledger.wal").stat().st_size


def check_state(directory, observed, treasury, user, outcomes):
    commands = [
        wire("get_status"), wire("get_account", account_id="0"),
        wire("get_account", account_id="7"), wire("get_account", account_id="9"),
    ]
    expected = [
        dict(v=1, status="OK", supply=str(SUPPLY), observed_seq=str(observed), account_count="2"),
        dict(v=1, status="OK", account_id="0", balance=str(treasury), observed_seq=str(observed)),
        dict(v=1, status="OK", account_id="7", balance=str(user), observed_seq=str(observed)),
        dict(v=1, status="NOT_FOUND", observed_seq=str(observed)),
    ]
    for key, seq, status in outcomes:
        commands.append(wire("get_outcome", request_id=rid(key)))
        expected.append(receipt(key, seq, status, observed))
    assert treasury + user == SUPPLY
    assert serial(directory, commands) == expected


def main():
    with tempfile.TemporaryDirectory(prefix="ledgerforge-cross-interface-") as temp:
        root = Path(temp)
        directory = root / "synthetic-ledger"
        assert not run([SERIAL, "init", "--data-dir", directory, "--supply", str(SUPPLY)]).stdout
        setup = [
            wire("create_account", request_id=rid(1), account_id="7"),
            wire("transfer", request_id=rid(2), **{"from": "0", "to": "7", "amount": "100"}),
        ]
        prior_receipts = [(1, 1, "APPLIED"), (2, 2, "APPLIED")]
        assert serial(directory, setup) == [terminal(1, 1, "APPLIED"), terminal(2, 2, "APPLIED")]
        check_state(directory, 2, 900, 100, prior_receipts)
        prior = wal_bytes(directory)
        assert len(prior) == 40 + 60 + 76

        original = root / "original.json"
        original_bytes = prepare(original, 3, transfer=(7, 0, 25))
        with host(directory) as (process, port):
            assert wal_size(directory) == len(prior)
            lose_actual_ack(original, original_bytes, port)
            assert wal_size(directory) == len(prior) + 76
            hard_kill(process)
        after_lost = wal_bytes(directory)
        assert len(after_lost) == len(prior) + 76 and after_lost[:len(prior)] == prior

        # Cross-interface continuity is the point of this test: the first
        # reopen is the production *serial* host, using actual ledgerctl file
        # emit/outcome rather than a newly generated request identity.
        assert serial(directory, [outcome_line(original, original_bytes, 3)]) == [
            receipt(3, 3, "APPLIED", 3)]
        assert wal_bytes(directory) == after_lost
        check_state(directory, 3, 925, 75, [*prior_receipts, (3, 3, "APPLIED")])
        assert serial(directory, [emit(original, original_bytes)]) == [
            terminal(3, 3, "APPLIED", True)]
        assert wal_bytes(directory) == after_lost

        rejected = root / "rejected.json"
        rejected_bytes = prepare(rejected, 4, transfer=(7, 0, 200))
        assert serial(directory, [emit(rejected, rejected_bytes)]) == [
            terminal(4, 4, "INSUFFICIENT_FUNDS")]
        after_rejection = wal_bytes(directory)
        assert len(after_rejection) == len(after_lost) + 76
        assert after_rejection[:len(after_lost)] == after_lost
        receipts4 = [*prior_receipts, (3, 3, "APPLIED"), (4, 4, "INSUFFICIENT_FUNDS")]
        check_state(directory, 4, 925, 75, receipts4)

        # The serial process exited at EOF. Reopen through the actual HTTP
        # host/client again; winning ID/payload and sticky rejection must be
        # shared across transports and across the native restart boundary.
        conflict = root / "conflict.json"
        conflict_bytes = prepare(conflict, 3, account=9)
        fund = root / "fund.json"
        fund_bytes = prepare(fund, 5, transfer=(0, 7, 200))
        with host(directory) as (process, port):
            n = len(after_rejection)
            assert http_client(original, original_bytes, port) == terminal(3, 3, "APPLIED", True)
            assert wal_size(directory) == n
            assert http_client(original, original_bytes, port, query=True) == receipt(3, 3, "APPLIED", 4)
            assert wal_size(directory) == n
            expected_conflict = dict(v=1, status="ID_CONFLICT", request_id=rid(3), commit_seq="3")
            assert http_client(conflict, conflict_bytes, port) == expected_conflict
            assert wal_size(directory) == n
            assert http_client(conflict, conflict_bytes, port, query=True) == receipt(3, 3, "APPLIED", 4)
            assert wal_size(directory) == n
            assert http_client(fund, fund_bytes, port) == terminal(5, 5, "APPLIED")
            n += 76
            assert wal_size(directory) == n
            # The transfer is now affordable, but the original rejection is
            # immutable. Reclassification would cause a second debit.
            assert http_client(rejected, rejected_bytes, port) == terminal(4, 4, "INSUFFICIENT_FUNDS", True)
            assert wal_size(directory) == n
            assert http_client(rejected, rejected_bytes, port, query=True) == receipt(4, 4, "INSUFFICIENT_FUNDS", 5)
            assert wal_size(directory) == n
            hard_kill(process)
        final_bytes = wal_bytes(directory)
        assert len(final_bytes) == len(after_rejection) + 76
        assert final_bytes[:len(after_rejection)] == after_rejection

        final_receipts = [*receipts4, (5, 5, "APPLIED")]
        check_state(directory, 5, 725, 275, final_receipts)
        all_files = [(original, original_bytes), (rejected, rejected_bytes),
                     (conflict, conflict_bytes), (fund, fund_bytes)]
        assert serial(directory, [emit(p, saved) for p, saved in all_files]) == [
            terminal(3, 3, "APPLIED", True), terminal(4, 4, "INSUFFICIENT_FUNDS", True),
            expected_conflict, terminal(5, 5, "APPLIED", True),
        ]
        assert wal_bytes(directory) == final_bytes
        check_state(directory, 5, 725, 275, final_receipts)
        assert wal_bytes(directory) == final_bytes
        assert all(p.read_bytes() == saved for p, saved in all_files)
        print("PASS actual retained HTTP UNKNOWN -> killed host -> serial replay -> HTTP reopen -> "
              "serial final recovery: one debit, sticky rejection, immutable receipts/files, supply=1000")


if __name__ == "__main__":
    main()
