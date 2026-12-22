"""Explicit offline-build provisioning for the pinned public-domain SQLite."""
import argparse
import hashlib
import io
from pathlib import Path
import urllib.request
import zipfile

URL = "https://sqlite.org/2026/sqlite-amalgamation-3550000.zip"
ARCHIVE_HASH = "d1ae05ff834bde94ce8d795034d3727ea12fae09711b96703539ba580b824214"
FILES = {
    "sqlite3.c": (9796105, "0ec0baba5c3f7d2a1b50193495f90d4336bf218d7d10ee29af0c7dedf16d3156"),
    "sqlite3.h": (699967, "f821ac60994e722952dafe717d3a6c46cb10092e4d2ae426f96b5012408dcbf2"),
}


def provision(output):
    if output.exists() or output.is_symlink():
        raise ValueError("output must be a new directory")
    with urllib.request.urlopen(URL, timeout=30) as response:
        if response.geturl() != URL:
            raise ValueError("unexpected archive redirect")
        archive = response.read(4 * 1024 * 1024 + 1)
    if len(archive) != 3076745 or hashlib.sha3_256(archive).hexdigest() != ARCHIVE_HASH:
        raise ValueError("archive size/hash mismatch")
    verified = {}
    with zipfile.ZipFile(io.BytesIO(archive)) as bundle:
        for name, (size, digest) in FILES.items():
            path = "sqlite-amalgamation-3550000/" + name
            matches = [member for member in bundle.infolist() if member.filename == path]
            if len(matches) != 1 or matches[0].file_size != size:
                raise ValueError("unexpected archive member")
            with bundle.open(matches[0]) as member:
                data = member.read(size + 1)
            if len(data) != size or hashlib.sha3_256(data).hexdigest() != digest:
                raise ValueError("member hash mismatch")
            verified[name] = data
    # Exclusive directory creation after verification; do not overwrite or
    # recursively extract arbitrary member names. Partial failure is retained.
    output.mkdir()
    for name, data in verified.items():
        with (output / name).open("xb") as file:
            file.write(data)
    print("Verified SQLite 3.55.0 amalgamation provisioned")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    provision(parser.parse_args().output)
