"""Raw local TCP and process tests; fixture owns no real ledger."""
import json
import queue
import select
import socket
import subprocess
import sys
import threading
import time

EXE = sys.argv[1]
CASE = sys.argv[2]
STATUS = b'{"v":1,"op":"get_status"}'
RID = "01" * 16


def mutation(account):
    return json.dumps({"v": 1, "op": "create_account", "request_id": RID,
                       "account_id": str(account)}, separators=(",", ":")).encode()


class Fixture:
    def __init__(self, mode="normal", port=0):
        self.p = subprocess.Popen([EXE, mode, str(port)], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                  text=True, bufsize=1)
        self.lines = queue.Queue()
        self.reader = threading.Thread(target=self._read)
        self.reader.start()
        try:
            self.port = int(self.wait_line("PORT ").split()[1])
        except BaseException:
            self.kill()
            raise

    def _read(self):
        for line in self.p.stdout:
            self.lines.put(line.strip())
        self.lines.put(None)

    def wait_line(self, prefix, timeout=8):
        end = time.monotonic() + timeout
        while True:
            val = self.lines.get(timeout=max(0.01, end - time.monotonic()))
            if val is None:
                raise RuntimeError("fixture exited: " + self.p.stderr.read())
            if val.startswith(prefix):
                return val
            if time.monotonic() >= end:
                raise RuntimeError("missing fixture event " + prefix)

    def command(self, cmd):
        self.p.stdin.write(cmd + "\n")
        self.p.stdin.flush()

    def count(self):
        self.command("count")
        return int(self.wait_line("COUNT ").split()[1])

    def stop(self, fatal=False):
        self.command("stop")
        line = self.wait_line("DONE ", timeout=25)
        assert line.endswith("fatal" if fatal else "clean"), line
        assert self.p.wait(timeout=5) == 0
        self.reader.join(timeout=5)
        assert not self.reader.is_alive()
        self._close()
        return int(line.split()[1])

    def _close(self):
        for stream in (self.p.stdin, self.p.stdout, self.p.stderr):
            stream.close()

    def kill(self):
        if self.p.poll() is None:
            self.p.kill()
        self.p.wait(timeout=5)
        self.reader.join(timeout=5)
        self._close()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        if self.p.poll() is None:
            self.kill()


def request(port, body=STATUS, *, method="POST", target="/v1/command",
            version="HTTP/1.1", extra=(), replace=None):
    headers = [("Host", f"127.0.0.1:{port}"), ("Content-Type", "application/json"),
               ("Content-Length", str(len(body))), ("Connection", "close")]
    for key, value in (replace or {}).items():
        headers = [(k, v) for k, v in headers if k.lower() != key.lower()]
        if value is not None:
            headers.append((key, value))
    headers += list(extra)
    head = f"{method} {target} {version}\r\n" + "".join(f"{k}: {v}\r\n" for k, v in headers)
    return head.encode("ascii") + b"\r\n" + body


def connect(port, timeout=15):
    sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
    sock.settimeout(timeout)
    return sock


def receive(sock):
    out = bytearray()
    while True:
        try:
            part = sock.recv(16384)
        except (ConnectionResetError, ConnectionAbortedError):
            break
        if not part:
            break
        out.extend(part)
        assert len(out) < 32768
    return bytes(out)


def exchange(port, wire):
    with connect(port) as sock:
        try:
            sock.sendall(wire)
            sock.shutdown(socket.SHUT_WR)
        except (ConnectionResetError, ConnectionAbortedError, BrokenPipeError):
            pass
        return receive(sock)


def response(raw):
    head, sep, body = raw.partition(b"\r\n\r\n")
    assert sep, raw
    lines = head.split(b"\r\n")
    assert lines[0].startswith(b"HTTP/1.1 "), raw
    code = int(lines[0].split()[1])
    headers = {}
    for line in lines[1:]:
        key, val = line.split(b":", 1)
        headers.setdefault(key.lower(), []).append(val.strip())
    assert headers.get(b"connection") == [b"close"], headers
    assert headers.get(b"content-length") == [str(len(body)).encode()], raw
    return code, headers, body


def semantic(raw, code, status):
    parsed, headers, body = response(raw)
    assert parsed == code, raw
    assert headers.get(b"content-type") == [b"application/json"], raw
    dto = json.loads(body)
    assert dto["v"] == 1 and dto["status"] == status, dto
    return dto


def rejected(raw):
    # The reviewed parser may close on an overlong line, or emit a transport
    # error without a v1 semantic DTO (never 2xx/100).
    if raw:
        assert raw.startswith(b"HTTP/1.1 "), raw
        assert int(raw.split(b" ", 2)[1]) >= 400, raw
        assert b"HTTP/1.1 100" not in raw, raw


def contract():
    with Fixture() as f:
        p = f.port
        assert semantic(exchange(p, request(p)), 200, "OK")["observed_seq"] == "0"
        b = b'{"v":1,"op":"get_account","account_id":"7"}'
        assert semantic(exchange(p, request(p, b)), 200, "OK")["balance"] == "42"
        b = b'{"v":1,"op":"get_account","account_id":"8"}'
        semantic(exchange(p, request(p, b)), 200, "NOT_FOUND")
        b = json.dumps({"v": 1, "op": "get_outcome", "request_id": RID}).encode()
        semantic(exchange(p, request(p, b)), 200, "NOT_FOUND")
        for a, code, status in [(10,503,"UNAVAILABLE"),(11,503,"BUSY"),(12,507,"CAPACITY"),
                                (13,400,"INVALID_REQUEST"),(14,400,"UNSUPPORTED_VERSION"),
                                (15,200,"ACCOUNT_EXISTS"),(16,200,"ID_CONFLICT")]:
            dto = semantic(exchange(p, request(p, mutation(a))), code, status)
            assert ("commit_seq" in dto) == (a in (15,16))
        assert f.count() == 11
        for b in [b"{}", b'{"v":1,"op":"get_status","op":"get_status"}',
                  b'{"v":1,"op":"get_status"}\0', b'\xff', b'[]']:
            semantic(exchange(p, request(p, b)), 400, "INVALID_REQUEST")
        semantic(exchange(p, request(p, b'{"v":2,"op":"get_status"}')), 400, "UNSUPPORTED_VERSION")
        bad = [
            dict(method="GET"), dict(target="/v1/%63ommand"), dict(target="/v1/command?"),
            dict(target="http://127.0.0.1/v1/command"), dict(version="HTTP/1.0"),
            dict(replace={"Host":"localhost:"+str(p)}), dict(replace={"Host":None}),
            dict(extra=[("hOsT",f"127.0.0.1:{p}")]),
            dict(extra=[("Origin","http://127.0.0.1")]),
            dict(extra=[("Content-Encoding","identity")]),
            dict(extra=[("Transfer-Encoding","chunked")]),
            dict(extra=[("Expect","100-continue")]), dict(extra=[("Expect","other")]),
            dict(extra=[("Upgrade","websocket")]), dict(replace={"Connection":"upgrade"}),
            dict(extra=[("Range","bytes=0-1")]),
            dict(replace={"Content-Type":"text/plain"}),
            dict(replace={"Content-Type":"application/json; charset=utf-8"}),
            dict(extra=[("content-type","application/json")]),
            dict(replace={"Content-Length":None}), dict(replace={"Content-Length":"0"}),
            dict(replace={"Content-Length":"0"+str(len(STATUS))}),
            dict(replace={"Content-Length":"+"+str(len(STATUS))}),
            dict(replace={"Content-Length":"1, 1"}),
            dict(extra=[("content-length",str(len(STATUS)))]),
            dict(extra=[("Content-Length","1")]),
        ]
        for kwargs in bad:
            rejected(exchange(p, request(p, **kwargs)))
        # Pinned parser's line reader only recognizes CRLF: a bare LF
        # inside an Origin or any header must not become a silently skipped
        # header, even though read_headers has an incomplete-line skip path.
        valid = request(p)
        line, rest = valid.split(b"\r\n", 1)
        headers, body = rest.split(b"\r\n\r\n", 1)
        origin = b"Origin: http://example.invalid\n"
        malformed = [
            line+b"\r\n"+origin+rest,
            line+b"\r\n"+rest.replace(b"Content-Type:", origin+b"Content-Type:", 1),
            line+b"\r\n"+headers+b"\r\n"+origin+b"\r\n"+body,
            line+b"\r\n"+b"X-Test: value\n"+rest,
            line+b"\r\n"+b"Orig\nin: http://example.invalid\r\n"+rest,
            line+b"\n"+rest,
        ]
        for wire in malformed:
            rejected(exchange(p, wire))
        assert f.count() == 11
        # A pipelined second valid request is never dispatched.
        raw = exchange(p, request(p, replace={"Connection":"keep-alive"}) + request(p))
        semantic(raw, 200, "OK")
        assert f.stop() == 12


def limits():
    with Fixture() as f:
        p=f.port
        padded=STATUS+b" "*(8192-len(STATUS))
        semantic(exchange(p,request(p,padded)),200,"OK")
        semantic(exchange(p,request(p,replace={"Content-Length":"8193"})),413,"INVALID_REQUEST")
        semantic(exchange(p,request(p,padded+b" ")),413,"INVALID_REQUEST")
        # Header field line 512 bytes including CRLF; exact boundary accepted.
        semantic(exchange(p,request(p,extra=[("X", "a"*507)])),200,"OK")
        rejected(exchange(p,request(p,extra=[("X", "a"*508)])))
        semantic(exchange(p,request(p,extra=[(f"X-{i}","a") for i in range(12)])),200,"OK")
        rejected(exchange(p,request(p,extra=[(f"X-{i}","a") for i in range(13)])))
        rejected(exchange(p,request(p,target="/"+"a"*128)))
        rejected(exchange(p,b"POST /"+b"a"*600+b" HTTP/1.1\r\n"))
        # Long unterminated header must fail without waiting for a terminator.
        with connect(p, timeout=3) as sock:
            sock.sendall(b"POST /v1/command HTTP/1.1\r\nX: "+b"a"*520)
            rejected(receive(sock))
        # EOF before complete declared body cannot invoke the handler.
        rejected(exchange(p,request(p,replace={"Content-Length":"100"})))
        assert f.stop()==3


def deadline():
    with Fixture() as f:
        p=f.port
        def trickle(prefix, data):
            with connect(p, timeout=8) as sock:
                start=time.monotonic()
                sock.sendall(prefix)
                for byte in data:
                    if select.select([sock],[],[],0.30)[0]:
                        break
                    try:
                        sock.sendall(bytes([byte]))
                    except (ConnectionResetError, ConnectionAbortedError, BrokenPipeError):
                        break
                rejected(receive(sock))
                elapsed=time.monotonic()-start
                assert elapsed < 9, elapsed
        # Each byte arrives well before the idle deadline, but five seconds
        # total must expire before the otherwise valid entire request/body.
        trickle(b"POST ",request(p)[5:])
        head=request(p).split(b"\r\n\r\n",1)[0]+b"\r\n\r\n"
        trickle(head,STATUS)
        assert f.count()==0
        semantic(exchange(p,request(p)),200,"OK")
        assert f.stop()==1


def overload():
    with Fixture("overload") as f:
        socks=[]
        try:
            for _ in range(8):
                sock=connect(f.port);sock.sendall(request(f.port));socks.append(sock)
            for _ in range(8):
                f.wait_line("CALL ")
            for _ in range(56):
                sock=connect(f.port);sock.sendall(request(f.port));socks.append(sock)
            # All workers blocked, 55 queued, at least one excess socket closed.
            # No assumed FIFO identity of the rejected one.
            ready=select.select(socks[8:],[],[],5)[0]
            assert ready, "excess socket was not rejected"
            for sock in ready:
                assert receive(sock)==b"", "overload must not fabricate semantic outcomes"
            assert len(ready)==1, len(ready)
            assert f.count()==8
            f.command("release");f.wait_line("RELEASED")
            for sock in socks:
                if sock not in ready:
                    semantic(receive(sock),200,"OK")
            assert f.stop()==63
        finally:
            for sock in socks: sock.close()


def lifecycle():
    with Fixture("one_shot") as f:
        f.wait_line("ONE_SHOT")
        wrong=subprocess.run([EXE,"normal",str(f.port)],input="",text=True,
                             capture_output=True,timeout=8)
        assert wrong.returncode==2 and "PORT " not in wrong.stdout, wrong
        port=f.port
        assert f.stop()==0
    with Fixture(port=port) as f:
        assert f.port==port
        assert f.stop()==0


def fatal():
    transfer = json.dumps({"v":1,"op":"transfer","request_id":RID,
                           "from":"0","to":"7","amount":"1"}).encode()
    outcome = json.dumps({"v":1,"op":"get_outcome","request_id":RID}).encode()
    for mode, body in [("throw",mutation(10)),("mismatch",mutation(10)),
                       ("staged",mutation(10)),("invalid_status",mutation(10)),
                       ("wrong_create",mutation(10)),("wrong_transfer",transfer),
                       ("wrong_receipt",outcome)]:
        with Fixture(mode) as f:
            raw=exchange(f.port,request(f.port,body))
            code,_,body=response(raw)
            assert code==500 and not body, raw
            try:
                sock=connect(f.port,timeout=2)
            except OSError:
                pass
            else:
                sock.close()
                raise AssertionError("fatal transport still listening")
            assert f.stop(fatal=True)==1


if __name__ == "__main__":
    globals()[CASE]()
    print("HTTP raw socket",CASE,"PASS")
