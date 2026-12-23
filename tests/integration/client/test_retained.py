"""One real retained-ID serial workflow, isolated synthetic ledger."""
import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile

CLIENT, SERIAL = sys.argv[1:]


def run(args, *, expect=0, input_bytes=None):
    p = subprocess.run([str(x) for x in args], input=input_bytes,
                       capture_output=True, timeout=15)
    if expect == "nonzero":
        assert p.returncode != 0, (args, p)
    else:
        assert p.returncode == expect, (args, p)
    return p


def client(*args, expect=0):
    return run([CLIENT, *args], expect=expect)


def send(directory, line):
    assert line.endswith(b"\n")
    p = run([SERIAL, "serve", "--data-dir", directory], input_bytes=line)
    lines = p.stdout.splitlines()
    assert len(lines) == 1, p.stdout
    return json.loads(lines[0])


def prepare_create(path, account, rid=None):
    args = ["prepare-create", "--account", str(account), "--out", path]
    if rid is not None: args += ["--request-id", rid]
    p = client(*args)
    assert re.fullmatch(b"[0-9a-f]{32}\n", p.stdout), p.stdout
    value = p.stdout.strip().decode("ascii")
    assert value != "0"*32 and (rid is None or value == rid)
    expected = f'{{"v":1,"op":"create_account","request_id":"{value}","account_id":"{account}"}}\n'.encode()
    assert path.read_bytes() == expected
    return value, expected


def prepare_transfer(path, source, dest, amount, rid=None):
    args = ["prepare-transfer", "--from", str(source), "--to", str(dest),
            "--amount", str(amount), "--out", path]
    if rid is not None: args += ["--request-id", rid]
    p = client(*args)
    assert re.fullmatch(b"[0-9a-f]{32}\n", p.stdout), p.stdout
    value = p.stdout.strip().decode("ascii")
    assert value != "0"*32 and (rid is None or value == rid)
    expected = (f'{{"v":1,"op":"transfer","request_id":"{value}","from":"{source}",'
                f'"to":"{dest}","amount":"{amount}"}}\n').encode()
    assert path.read_bytes() == expected
    return value, expected


def emit(path, expected):
    p = client("emit", "--request-file", path)
    assert p.stdout == expected and path.read_bytes() == expected
    return p.stdout


def invalid_file(path, data):
    path.write_bytes(data)
    for op in ("emit", "outcome"):
        p = client(op, "--request-file", path, expect="nonzero")
        assert p.stdout == b"" and path.read_bytes() == data


def main():
    with tempfile.TemporaryDirectory(prefix="ledgerforge-client-") as temp:
        root = pathlib.Path(temp)
        directory = root / "ledger-\u03c0"
        run([SERIAL, "init", "--data-dir", directory, "--supply", "1000"])
        create = root / "create-\u03c0.json"
        fund = root / "fund.json"
        transfer = root / "transfer.json"
        id1 = "01" + "00"*15
        id2 = "02" + "00"*15
        _, create_line = prepare_create(create, 7, id1)
        first = send(directory, emit(create, create_line))
        assert first["status"] == "APPLIED" and first["commit_seq"] == "1"
        _, fund_line = prepare_transfer(fund, 0, 7, 100, id2)
        second = send(directory, emit(fund, fund_line))
        assert second["status"] == "APPLIED" and second["commit_seq"] == "2"
        id3, transfer_line = prepare_transfer(transfer, 7, 0, 5)
        assert id3 not in (id1, id2)
        third = send(directory, emit(transfer, transfer_line))
        assert third["status"] == "APPLIED" and third["commit_seq"] == "3" and not third["replayed"]
        # Each serve invocation exits at EOF; retry reopens the actual WAL.
        replay = send(directory, emit(transfer, transfer_line))
        assert replay["status"] == "APPLIED" and replay["commit_seq"] == "3" and replay["replayed"]
        query = client("outcome", "--request-file", transfer).stdout
        assert query == f'{{"v":1,"op":"get_outcome","request_id":"{id3}"}}\n'.encode()
        receipt = send(directory, query)
        assert receipt["status"] == "OK" and receipt["request_id"] == id3
        assert receipt["outcome"] == "APPLIED" and receipt["commit_seq"] == "3"
        assert send(directory, b'{"v":1,"op":"get_account","account_id":"0"}\n')["balance"] == "905"
        assert send(directory, b'{"v":1,"op":"get_account","account_id":"7"}\n')["balance"] == "95"

        # Existing file is never silently replaced or rewritten.
        before = transfer.read_bytes()
        denied = client("prepare-transfer","--from","7","--to","0","--amount","6",
                        "--out",transfer,expect="nonzero")
        assert denied.stdout == b"" and transfer.read_bytes() == before
        # A generated ID is nonzero and a distinct explicit prepare uses a
        # distinct file; no logical mutation is dispatched just by preparing.
        new_file = root / "unsent.json"
        new_id,_ = prepare_create(new_file, 8)
        assert new_id not in (id1,id2,id3)

        bad = root / "bad.json"
        for data in [b"", transfer_line[:-1], transfer_line + transfer_line,
                     transfer_line.replace(b"\n", b"\r\n"),
                     transfer_line.replace(b',"op"', b', "op"'),
                     b'{"v":1,"op":"get_status"}\n',
                     transfer_line.replace(b'"v":1', b'"v":1,"v":1'),
                     b"x"*8194, transfer_line+b" "]:
            invalid_file(bad, data)
        # Native open rejects final symlink/reparse; symlink creation may be
        # unavailable on Windows, where the underlying platform gate covers it.
        if os.name != "nt":
            link = root / "alias.json"
            link.symlink_to(transfer)
            assert client("emit","--request-file",link,expect="nonzero").stdout == b""
            assert transfer.read_bytes() == before

        for i, args in enumerate([
            ["prepare-create","--account","0"], ["prepare-create","--account","07"],
            ["prepare-create","--account","9223372036854775808"],
            ["prepare-transfer","--from","7","--to","7","--amount","1"],
            ["prepare-transfer","--from","0","--to","7","--amount","0"],
        ]):
            path = root / f"bad-prepare-{i}.json"
            p = client(*args,"--out",path,expect="nonzero")
            assert p.stdout == b"" and not path.exists()
        for rid in ("0"*32,"A"*32,"01","g"*32):
            path = root / "invalid-id.json"
            p = client("prepare-create","--account","8","--out",path,"--request-id",rid,
                       expect="nonzero")
            assert p.stdout == b"" and not path.exists()

        # Deterministic broken stdout after successful save: report failure,
        # retain exact request, do not silently create another identity.
        broken = root / "broken-output.json"
        id4 = "04" + "00"*15
        read_fd,write_fd = os.pipe()
        os.close(read_fd)
        with os.fdopen(write_fd,"wb",buffering=0) as sink:
            p = subprocess.run([CLIENT,"prepare-create","--account","9","--out",str(broken),
                                "--request-id",id4], stdout=sink, stderr=subprocess.PIPE,timeout=15)
        assert p.returncode != 0 and broken.is_file(), p
        broken_line = f'{{"v":1,"op":"create_account","request_id":"{id4}","account_id":"9"}}\n'.encode()
        assert emit(broken,broken_line) == broken_line
        assert transfer.read_bytes() == before
        assert send(directory,b'{"v":1,"op":"get_status"}\n')["observed_seq"] == "3"
    print("retained-ID real serial demo PASS")


if __name__ == "__main__":
    main()
