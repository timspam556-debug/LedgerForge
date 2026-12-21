"""Actual loopback engine/host tests; synthetic isolated ledgers only."""
import json
import os
import pathlib
import queue
import select
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

FIXTURE, HOST, SERIAL, CASE = sys.argv[1:]


def rid(n):
    return f"{n:02x}" + "00"*15


def command(op, **fields):
    return json.dumps({"v":1,"op":op,**fields},separators=(",",":")).encode()


def create(n, account):
    return command("create_account",request_id=rid(n),account_id=str(account))


def transfer(n, source, dest, amount):
    return command("transfer",request_id=rid(n),**{"from":str(source),"to":str(dest),"amount":str(amount)})


def outcome(n):
    return command("get_outcome",request_id=rid(n))


def account(n):
    return command("get_account",account_id=str(n))


STATUS = command("get_status")
ACTIVE = transfer(3,7,0,5)
QUEUED = create(4,8)
BUSY = create(5,9)


class Process:
    def __init__(self, args, *, fixture=False):
        self.fixture=fixture
        flags=subprocess.CREATE_NEW_PROCESS_GROUP if os.name=="nt" and not fixture else 0
        self.p=subprocess.Popen([str(x) for x in args],stdin=subprocess.PIPE,stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE,text=True,bufsize=1,creationflags=flags)
        self.events=queue.Queue()
        self.stream=self.p.stdout if fixture else self.p.stderr
        self.thread=threading.Thread(target=self._read)
        self.thread.start()
        try:
            prefix="PORT " if fixture else "LISTENING 127.0.0.1:"
            self.port=int(self.wait(prefix,timeout=12)[len(prefix):])
        except BaseException:
            self.kill()
            raise

    def _read(self):
        for line in self.stream:
            self.events.put(line.strip())
        self.events.put(None)

    def wait(self,prefix,timeout=8):
        end=time.monotonic()+timeout
        seen=[]
        while True:
            try: line=self.events.get(timeout=max(0.01,end-time.monotonic()))
            except queue.Empty: raise AssertionError((prefix,seen)) from None
            if line is None: raise AssertionError(("process exited",prefix,seen))
            if line.startswith(prefix): return line
            seen.append(line)
            if time.monotonic()>=end: raise AssertionError((prefix,seen))

    def control(self, cmd, expected=None):
        self.p.stdin.write(cmd+"\n");self.p.stdin.flush()
        return self.wait(expected) if expected else None

    def finish_fixture(self, fatal, cancelled):
        self.control("stop")
        line=self.wait("DONE ",timeout=20)
        assert line==f"DONE {'fatal' if fatal else 'clean'} {cancelled}",line
        assert self.p.wait(timeout=8)==0
        self.close()

    def graceful(self):
        if os.name!="nt":
            self.p.send_signal(signal.SIGTERM)
            assert self.p.wait(timeout=15)==0
        else:
            # Console control requires the runner to supply a console.
            # Native owner stop/join is also proved independently by fixture.
            try:
                self.p.send_signal(signal.CTRL_BREAK_EVENT)
            except OSError:
                print("Windows console control unavailable; native fixture owner stop/join is tested")
                self.p.kill();self.p.wait(timeout=5)
            else:
                # A successful control-signal send must not hide a stuck host.
                assert self.p.wait(timeout=15)==0
        self.close()

    def close(self):
        self.thread.join(timeout=5)
        assert not self.thread.is_alive()
        if not self.fixture:
            assert self.p.stdout.read()=="", "host stdout must remain empty"
        for stream in (self.p.stdin,self.p.stdout,self.p.stderr): stream.close()

    def kill(self):
        if self.p.poll() is None: self.p.kill()
        self.p.wait(timeout=5)
        self.close()

    def __enter__(self): return self
    def __exit__(self,*_):
        if self.p.poll() is None: self.kill()


def raw(port,body,*,length=None,extra=b""):
    return (f"POST /v1/command HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n"
            f"Content-Type: application/json\r\nContent-Length: {len(body) if length is None else length}\r\n"
            "Connection: close\r\n").encode()+extra+b"\r\n"+body


def send(port,body,**kwargs):
    sock=socket.create_connection(("127.0.0.1",port),timeout=10)
    sock.settimeout(10)
    try:
        sock.sendall(raw(port,body,**kwargs))
        sock.shutdown(socket.SHUT_WR)
    except BaseException:
        sock.close();raise
    return sock


def receive(sock):
    result=bytearray()
    while True:
        try: part=sock.recv(16384)
        except (ConnectionResetError,ConnectionAbortedError): break
        if not part: break
        result.extend(part)
        assert len(result)<32768
    return bytes(result)


def exchange(port,body,**kwargs):
    with send(port,body,**kwargs) as sock: return receive(sock)


def parse(raw_response):
    head,sep,body=raw_response.partition(b"\r\n\r\n")
    assert sep,raw_response
    lines=head.split(b"\r\n")
    code=int(lines[0].split()[1])
    headers={}
    for line in lines[1:]:
        k,v=line.split(b":",1);headers.setdefault(k.lower(),[]).append(v.strip())
    assert headers.get(b"connection")==[b"close"],headers
    assert headers.get(b"content-length")==[str(len(body)).encode()],raw_response
    return code,body


def semantic(raw_response,code,status,seq=None,replayed=None):
    got,body=parse(raw_response)
    assert got==code,raw_response
    dto=json.loads(body)
    assert dto["v"]==1 and dto["status"]==status,dto
    if seq is not None: assert dto["commit_seq"]==str(seq),dto
    if replayed is not None: assert dto["replayed"] is replayed,dto
    return dto


def unknown(raw_response):
    # Transport never asserts a v1 semantic result after admitted ambiguity.
    got,body=parse(raw_response)
    assert got==500 and body==b"",raw_response


def absent_listener(port):
    try: with_socket=socket.create_connection(("127.0.0.1",port),timeout=2)
    except OSError: return
    with_socket.close()
    raise AssertionError("fatal listener still accepts")


def cli(directory,bodies):
    wire=b"\n".join(bodies)+b"\n"
    p=subprocess.run([SERIAL,"serve","--data-dir",str(directory)],input=wire,
                     capture_output=True,timeout=15)
    assert p.returncode==0,p.stderr
    return [json.loads(x) for x in p.stdout.splitlines()]


def inspect(directory,seq,queued=False):
    a,b,c,d,e=cli(directory,[STATUS,account(7),account(0),outcome(4),outcome(5)])
    assert a["observed_seq"]==str(seq),a
    assert b["balance"]=="95" and c["balance"]=="905", (b,c)
    assert d["status"]==("OK" if queued else "NOT_FOUND"),d
    assert e["status"]=="NOT_FOUND",e


def barrier_case(directory,cancel):
    with Process([FIXTURE,"cancel" if cancel else "barrier",directory],fixture=True) as f:
        with send(f.port,ACTIVE) as active:
            f.control("barrier","BARRIER")
            assert not select.select([active],[],[],0.1)[0],"pre-sync acknowledgement"
            with send(f.port,QUEUED) as queued:
                f.control("queued","QUEUED")
                if cancel:
                    f.control("cancel","CANCELLED")
                    dto=semantic(receive(queued),503,"UNAVAILABLE")
                    assert "commit_seq" not in dto
                    assert not select.select([active],[],[],0.1)[0]
                    semantic(exchange(f.port,STATUS),503,"UNAVAILABLE")
                    f.control("release","RELEASED")
                    semantic(receive(active),200,"APPLIED",3,False)
                else:
                    with send(f.port,STATUS) as read:
                        f.wait("READ_ENTER")
                        assert not select.select([read],[],[],0.15)[0],"read exposed staged state"
                        dto=semantic(exchange(f.port,BUSY),503,"BUSY")
                        assert "commit_seq" not in dto
                        f.control("release","RELEASED")
                        semantic(receive(active),200,"APPLIED",3,False)
                        semantic(receive(queued),200,"APPLIED",4,False)
                        snapshot=semantic(receive(read),200,"OK")
                        assert snapshot["observed_seq"] in ("3","4"),snapshot
                        assert snapshot["account_count"]==("2" if snapshot["observed_seq"]=="3" else "3"),snapshot
        f.finish_fixture(False,1 if cancel else 0)
    inspect(directory,3 if cancel else 4,queued=not cancel)


def failure_case(directory,timeout):
    with Process([FIXTURE,"timeout" if timeout else "failure",directory],fixture=True) as f:
        began=time.monotonic()
        with send(f.port,ACTIVE) as active:
            if timeout: f.control("barrier","BARRIER")
            unknown(receive(active))
        if timeout:
            assert 0.5 <= time.monotonic()-began < 5, "future response deadline not observed"
        absent_listener(f.port)
        if timeout:
            f.control("cancel","CANCELLED")
            f.control("release","RELEASED")
        f.finish_fixture(True,0)
    # Actual after-sync failure or a timed-out active lease can have committed.
    # Reopen real WAL and retry exactly the same ID/payload, never a new ID.
    replay,status=cli(directory,[ACTIVE,STATUS])
    assert replay["status"]=="APPLIED" and replay["commit_seq"]=="3" and replay["replayed"] is True,replay
    assert status["observed_seq"]=="3",status
    inspect(directory,3)


def init(directory):
    p=subprocess.run([SERIAL,"init","--data-dir",str(directory),"--supply","1000"],
                     capture_output=True,timeout=15)
    assert p.returncode==0,p.stderr


def start(directory): return Process([HOST,"serve","--data-dir",directory,"--port","0"])


def restart(directory):
    init(directory)
    with start(directory) as f:
        p=f.port
        assert semantic(exchange(p,STATUS),200,"OK")["observed_seq"]=="0"
        semantic(exchange(p,create(1,7)),200,"APPLIED",1,False)
        fund=transfer(2,0,7,100)
        semantic(exchange(p,fund),200,"APPLIED",2,False)
        semantic(exchange(p,fund),200,"APPLIED",2,True)
        semantic(exchange(p,transfer(2,0,7,101)),200,"ID_CONFLICT",2)
        reject=transfer(3,7,0,200)
        semantic(exchange(p,reject),200,"INSUFFICIENT_FUNDS",3,False)
        semantic(exchange(p,reject),200,"INSUFFICIENT_FUNDS",3,True)
        lost=transfer(4,7,0,5)
        # Discard response entirely; query separate read to establish actual
        # committed result before external process kill/reopen.
        with send(p,lost):
            pass
        until=time.monotonic()+5
        while True:
            code,body=parse(exchange(p,outcome(4)))
            assert code==200
            seen=json.loads(body)
            assert seen["v"]==1 and seen["status"] in ("OK","NOT_FOUND"),seen
            if seen["status"]=="OK": break
            assert time.monotonic()<until,"lost-response mutation not observed committed"
            time.sleep(0.02)
        assert seen["commit_seq"]=="4",seen
        semantic(exchange(p,b'{"v":1,"op":"get_status","op":"get_status"}'),400,"INVALID_REQUEST")
        semantic(exchange(p,b'{"v":2,"op":"get_status"}'),400,"UNSUPPORTED_VERSION")
        semantic(exchange(p,STATUS,length=8193),413,"INVALID_REQUEST")
        semantic(exchange(p,STATUS[:8],length=len(STATUS)),400,"INVALID_REQUEST")
        semantic(exchange(p,transfer(9,7,0,1),extra=b"Origin: http://example.invalid\r\n"),400,"INVALID_REQUEST")
        assert semantic(exchange(p,STATUS),200,"OK")["observed_seq"]=="4"
        f.kill()  # abrupt process termination, not a power-loss model
    with start(directory) as f:
        p=f.port
        semantic(exchange(p,lost),200,"APPLIED",4,True)
        semantic(exchange(p,reject),200,"INSUFFICIENT_FUNDS",3,True)
        assert semantic(exchange(p,account(7)),200,"OK")["balance"]=="95"
        assert semantic(exchange(p,account(0)),200,"OK")["balance"]=="905"
        assert semantic(exchange(p,STATUS),200,"OK")["observed_seq"]=="4"
        f.graceful()


def startup(directory):
    def fails(args,expected=None):
        p=subprocess.run([HOST,*map(str,args)],capture_output=True,timeout=10)
        assert p.returncode!=0 and b"LISTENING" not in p.stderr,p
        if expected is not None: assert p.returncode==expected,p
    for port in ("","00","65536","-1","+1"):
        fails(["serve","--data-dir",directory,"--port",port],2)
    fails(["serve","--data-dir",directory,"--port","0","--host","0.0.0.0"],2)
    fails(["serve","--data-dir",directory,"--port","0"])
    assert not directory.exists()
    init(directory)
    with start(directory) as f:
        fails(["serve","--data-dir",directory,"--port","0"])
        semantic(exchange(f.port,STATUS),200,"OK")
        f.graceful()
    wal=directory/"ledger.wal"
    original=bytearray(wal.read_bytes())
    original[0]^=1
    wal.write_bytes(original)
    fails(["serve","--data-dir",directory,"--port","0"])
    assert wal.read_bytes()==original,"corrupt ledger altered on refusal"


if __name__=="__main__":
    with tempfile.TemporaryDirectory(prefix="ledgerforge-http-engine-") as temp:
        directory=pathlib.Path(temp)/"ledger-\u03c0"
        if CASE=="barrier": barrier_case(directory,False)
        elif CASE=="cancel": barrier_case(directory,True)
        elif CASE=="failure": failure_case(directory,False)
        elif CASE=="timeout": failure_case(directory,True)
        elif CASE=="restart": restart(directory)
        elif CASE=="startup": startup(directory)
        else: raise AssertionError(CASE)
    print("HTTP engine",CASE,"PASS")
