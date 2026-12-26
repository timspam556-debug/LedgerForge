"""One real loopback retained-request workflow; only synthetic local money."""
import http.client
import json
import pathlib
import queue
import socket
import subprocess
import sys
import tempfile
import threading
import time

CLIENT, SERIAL, HOST = sys.argv[1:]


def run(args, expect=0, input_bytes=None):
    p = subprocess.run([str(x) for x in args], input=input_bytes, capture_output=True, timeout=16)
    assert p.returncode == expect, (args, p)
    return p


def start_host(directory):
    p = subprocess.Popen([HOST, "serve", "--data-dir", str(directory), "--port", "0"],
                         stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    ready = queue.Queue()
    def read():
        ready.put(p.stderr.readline())
    thread = threading.Thread(target=read, daemon=True)
    thread.start()
    try:
        # Windows directory flush warning can precede LISTENING.
        for _ in range(4):
            line = ready.get(timeout=8)
            if line.startswith(b"LISTENING 127.0.0.1:"):
                return p, int(line.rsplit(b":", 1)[1])
            thread.join(1)
            thread = threading.Thread(target=read, daemon=True)
            thread.start()
        raise AssertionError("no loopback readiness line")
    except BaseException:
        p.kill()
        p.communicate(timeout=5)
        raise


def stop_host(p):
    # Process death after a real acknowledged terminal response. Reopening
    # verifies the actual native journal and avoids signal delivery assumptions.
    p.kill()
    p.communicate(timeout=6)


def prepare(path, rid, amount=None):
    if amount is None:
        args = ["prepare-create", "--account", "7"]
    else:
        source, dest, value = amount
        args = ["prepare-transfer", "--from", str(source), "--to", str(dest), "--amount", str(value)]
    assert run([CLIENT, *args, "--out", path, "--request-id", rid]).stdout == (rid+"\n").encode()
    return path.read_bytes()


def invoke(path, port, expect=0, query=False):
    before = path.read_bytes()
    p = run([CLIENT, "outcome-http" if query else "send-http", "--request-file", path,
             "--port", str(port)], expect)
    assert path.read_bytes() == before
    if expect == 4:
        assert not p.stdout and b"UNKNOWN" in p.stderr and b"same file" in p.stderr, p
        return None
    assert p.stdout.endswith(b"\n") and p.stdout.count(b"\n") == 1, p
    return json.loads(p.stdout)


def tcp_request(connection):
    connection.settimeout(4)
    data = b""
    while b"\r\n\r\n" not in data:
        chunk = connection.recv(1024)
        assert chunk and len(data) + len(chunk) <= 8192
        data += chunk
    head, body = data.split(b"\r\n\r\n", 1)
    lines = head.split(b"\r\n")
    assert lines[0] == b"POST /v1/command HTTP/1.1", lines[0]
    lengths = [x.split(b":", 1)[1].strip() for x in lines[1:] if x.lower().startswith(b"content-length:")]
    assert len(lengths) == 1
    length = int(lengths[0])
    assert 0 < length <= 8192
    while len(body) < length:
        chunk = connection.recv(length-len(body))
        assert chunk
        body += chunk
    assert len(body) == length
    return body


def fixture(handler, path, expect=4, query=False):
    """Bounded single local peer; fail if client's one call opens another socket."""
    events = queue.Queue()
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(3)
        listener.settimeout(6)
        port = listener.getsockname()[1]
        def work():
            try:
                with listener.accept()[0] as incoming:
                    body = tcp_request(incoming)
                    handler(incoming, body, port)
                listener.settimeout(0.35)
                try:
                    other, _ = listener.accept()
                except socket.timeout:
                    pass
                else:
                    other.close()
                    raise AssertionError("automatic second request")
                events.put(None)
            except BaseException as e:
                events.put(e)
        thread = threading.Thread(target=work, daemon=True)
        thread.start()
        try:
            result = invoke(path, port, expect, query)
            error = events.get(timeout=15)
            if error is not None:
                raise error
            return result
        finally:
            thread.join(timeout=3)
            assert not thread.is_alive()


def response(body, code=200, extra=b"", length=None):
    return (f"HTTP/1.1 {code} Test\r\nContent-Type: application/json\r\nConnection: close\r\n"
            f"Content-Length: {len(body) if length is None else length}\r\n").encode() + extra + b"\r\n" + body


def main():
    with tempfile.TemporaryDirectory(prefix="ledgerforge-http-client-") as temp:
        root = pathlib.Path(temp)
        directory = root / "ledger"
        run([SERIAL, "init", "--data-dir", directory, "--supply", "1000"])
        create, fund, transfer, denied = [root / (x+".json") for x in ["create", "fund", "transfer", "denied"]]
        ids = [f"{i:032x}" for i in range(1,5)]
        prepare(create, ids[0])
        prepare(fund, ids[1], (0,7,100))
        saved = prepare(transfer, ids[2], (7,0,9))
        prepare(denied, ids[3], (7,0,1000))
        host, port = start_host(directory)
        try:
            assert invoke(create, port)["commit_seq"] == "1"
            assert invoke(fund, port)["commit_seq"] == "2"
            result = invoke(denied, port)
            assert result["status"] == "INSUFFICIENT_FUNDS" and result["commit_seq"] == "3"
            assert invoke(transfer, port, query=True)["status"] == "NOT_FOUND"
            # Relay sends exact retained bytes to actual host, observes the
            # committed reply and drops it before sending anything to client.
            def lost(incoming, body, fixture_port):
                assert body == saved
                peer = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
                try:
                    peer.request("POST", "/v1/command", body=body, headers={
                        "Content-Type":"application/json", "Connection":"close"})
                    reply = peer.getresponse()
                    assert reply.status == 200
                    terminal = json.loads(reply.read(8193))
                    assert terminal == {"v":1,"status":"APPLIED","request_id":ids[2],
                                        "commit_seq":"4","replayed":False}
                finally:
                    peer.close()
            fixture(lost, transfer)
            assert transfer.read_bytes() == saved
        finally:
            stop_host(host)
        host, port = start_host(directory)
        try:
            replay = invoke(transfer, port)
            assert replay["status"] == "APPLIED" and replay["commit_seq"] == "4" and replay["replayed"]
            receipt = invoke(transfer, port, query=True)
            assert receipt["status"] == "OK" and receipt["outcome"] == "APPLIED" and receipt["commit_seq"] == "4"
            sticky = invoke(denied, port)
            assert sticky["status"] == "INSUFFICIENT_FUNDS" and sticky["replayed"]
            conflict = root / "conflict.json"
            prepare(conflict, ids[2], (7,0,10))
            assert invoke(conflict, port)["status"] == "ID_CONFLICT"
            assert invoke(conflict, port, query=True)["outcome"] == "APPLIED"
        finally:
            stop_host(host)
        # One debit only after confirmed commit, lost response and retry.
        line = b'{"v":1,"op":"get_account","account_id":"7"}\n'
        account = run([SERIAL,"serve","--data-dir",directory], input_bytes=line)
        assert json.loads(account.stdout)["balance"] == "91"

        good = json.dumps({"v":1,"status":"APPLIED","request_id":ids[2],
                           "commit_seq":"4","replayed":True}, separators=(",",":")).encode()
        rejected = [
            response(good.replace(ids[2].encode(), ids[0].encode())),
            response(good.replace(b'"APPLIED"', b'"ACCOUNT_EXISTS"')),
            response(good.replace(b'"v":1', b'"v":1,"\\u0076":1')),
            response(good.replace(b'"4"',b'"04"')),
            response(good[:-1]),
            response(good, length=len(good)+4),
            response(good, length=8193),
            response(good, extra=f"Content-Length: {len(good)}\r\n".encode()),
            response(good, extra=b"Content-Encoding: gzip\r\n"),
            response(good, extra=b"Transfer-Encoding: chunked\r\n"),
            response(good, extra=b"X-Bad: "+b"a"*513+b"\r\n"),
            response(good, extra=b"X-Bad: x\nContent-Encoding: gzip\r\n"),
            response(good, 500),
            response(good, 307, b"Location: /v1/command\r\n"),
        ]
        for raw in rejected:
            def bad(conn, body, _port, raw=raw):
                assert body == saved
                conn.sendall(raw)
            fixture(bad, transfer)
        def refusal(conn, body, _port):
            assert body == saved
            conn.sendall(response(b'{"v":1,"status":"BUSY"}',503))
        assert fixture(refusal, transfer, 3) == {"v":1,"status":"BUSY"}
        # Slow response with per-read progress nevertheless exceeds total
        # deadline: no semantic result, no second request.
        def slow(conn, body, _port):
            assert body == saved
            head, payload = response(good).split(b"\r\n\r\n",1)
            conn.sendall(head+b"\r\n\r\n")
            for byte in payload[:14]:
                try:
                    conn.sendall(bytes([byte]))
                except OSError:
                    return
                time.sleep(1)
        started = time.monotonic()
        fixture(slow, transfer)
        assert time.monotonic()-started < 16
        assert transfer.read_bytes() == saved


if __name__ == "__main__":
    main()
