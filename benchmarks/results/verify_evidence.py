"""Verify the compact, unmodified measured archives without extracting them."""
import argparse
import collections
import io
import json
from pathlib import Path
import statistics
import sys
import zipfile

sys.dont_write_bytecode = True
from run_paired import (REVISION, TREE, SQLITE, CONFIG, GROUPS, RUN_FILES, CAP,
                        check, read_json, rows, sha, verify_run)


class VirtualPath:
    def __init__(self, members, path=""):
        self.members = members
        self.path = path

    def __truediv__(self, name):
        return VirtualPath(self.members, (self.path + "/" + name).lstrip("/"))

    def read_bytes(self):
        return self.members[self.path]

    def read_text(self, encoding="utf-8"):
        return self.read_bytes().decode(encoding)

    def open(self, newline="", encoding="utf-8"):
        return io.StringIO(self.read_text(encoding), newline=newline)


def read_group(path):
    expected = {
        f"rep-{rep}/{backend}/{name}"
        for rep in range(1,4) for backend in ("ledgerforge","sqlite")
        for name in (*RUN_FILES,"comparison.json")
    }
    out = {}
    total = 0
    with zipfile.ZipFile(path) as archive:
        members = archive.infolist()
        check(len(members)==len(expected) and {m.filename for m in members}==expected,
              "archive names/duplicates mismatch")
        for member in members:
            check(0<=member.file_size<=2*1024*1024 and member.compress_type==zipfile.ZIP_DEFLATED,
                  "archive member bound/type")
            total += member.file_size
            check(total<=40*1024*1024,"archive total bound")
            with archive.open(member) as f:
                data=f.read(member.file_size+1)
            check(len(data)==member.file_size,"archive extracted length mismatch")
            out[member.filename]=data
    return out


def fnv1a64(data):
    digest=14695981039346656037
    for byte in data:
        digest=((digest^byte)*1099511628211)&((1<<64)-1)
    return str(digest)


def verify(evidence):
    manifest=read_json(evidence/"manifest.json")
    expected_names={"trace.csv","aggregate.json","manifest.json"}|{f"group-{g}-raw.zip" for g in (1,8,32,64)}
    check({p.name for p in evidence.iterdir()}==expected_names,"unexpected evidence files")
    check(sum(p.stat().st_size for p in evidence.iterdir())<=CAP,"evidence cap")
    hashes=manifest["published_artifact_sha256"]
    check(set(hashes)==expected_names-{"manifest.json"},"manifest file set")
    check(all(sha((evidence/name).read_bytes())==digest for name,digest in hashes.items()),"artifact hashes")
    build=manifest["build"]
    check(build["revision"]==REVISION and build["tree"]==TREE and build["sqlite_source_sha3_256"]==SQLITE,
          "source/dependency pins")
    check(len(build["binary_sha256"])==64 and all(ch in "0123456789abcdef" for ch in build["binary_sha256"]),
          "binary SHA shape")
    check(manifest["config"]==CONFIG and manifest["producer_count"]==1 and manifest["repetitions"]==3
          and manifest["physical_flush_count"] is None,"measurement config")
    trace_bytes=(evidence/"trace.csv").read_bytes()
    check(sha(trace_bytes)==manifest["trace_sha256"],"trace hash")
    trace=rows(evidence/"trace.csv")
    fingerprint=fnv1a64(trace_bytes)
    order=[]
    for rep,groups in enumerate(GROUPS,1):
        for group in groups:
            offset=(1,8,32,64).index(group)
            backends=("ledgerforge","sqlite") if (rep+offset)%2==1 else ("sqlite","ledgerforge")
            order.extend((group,rep,backend) for backend in backends)
    records=manifest["measurement_order"]
    check(len(records)==24,"measurement count")
    check([(r["group"],r["rep"],r["backend"]) for r in records]==order and
          [r["ordinal"] for r in records]==list(range(1,25)),"actual order mismatch")
    summaries=collections.defaultdict(list)
    for group in (1,8,32,64):
        members=read_group(evidence/f"group-{group}-raw.zip")
        for record in (r for r in records if r["group"]==group):
            rep=record["rep"];backend=record["backend"]
            directory=f"rep-{rep}/{backend}"
            # Build the virtual original directory layout; verify_run reads
            # directly from memory, never extracts archive paths to disk.
            data={f"{backend}/{name}":members[f"{directory}/{name}"] for name in RUN_FILES}
            data["comparison.json"]=members[f"{directory}/comparison.json"]
            actual_hashes={name:sha(data[f"{backend}/{name}"]) for name in RUN_FILES}
            actual_hashes["comparison.json"]=sha(data["comparison.json"])
            check(actual_hashes==record["actual_file_sha256"],"per-run raw hash mismatch")
            summary,metadata,normalized_all,normalized_group,hist=verify_run(VirtualPath(data),backend,group,trace)
            comparison=json.loads(data["comparison.json"])
            check(metadata["trace_fnv1a64"]==fingerprint and comparison["trace_fnv1a64"]==fingerprint,
                  "trace FNV mismatch")
            if backend=="sqlite":
                check(summary["runtime"]["source_id"]==
                      "2026-12-07 14:18:39 c63252be05c68d554991a6c822b67595ea358916c16f2c27d1c611000e56a985",
                      "SQLite runtime source ID mismatch")
            check(sha(normalized_all)==manifest["normalized_outcome_sha256"]==record["normalized_outcome_sha256"],
                  "ordered outcome mismatch")
            check(sha(normalized_group)==manifest["normalized_group_outcome_sha256"][str(group)]==
                  record["normalized_group_outcome_sha256"],"normalized group mismatch")
            check(hist==manifest["group_histograms"][str(group)],"histogram mismatch")
            summaries[(group,backend)].append(summary)
    # Recompute every published aggregate field independently from actual
    # run JSON, without using the driver's aggregation result.
    extractors = {
        "attempts_per_second":lambda s:s["metrics"]["throughput"]["attempts_per_second"],
        "fresh_applied_transfers_per_second":lambda s:s["metrics"]["throughput"]["fresh_applied_transfers_per_second"],
        "p50_ns":lambda s:s["metrics"]["p50_ns"],"p95_ns":lambda s:s["metrics"]["p95_ns"],
        "p99_ns":lambda s:s["metrics"]["p99_ns"],
        "timed_wall_ns":lambda s:s["phase"]["timed"]["wall_ns"],
        "init_ns":lambda s:s["init_ns"],"setup_ns":lambda s:s["phase"]["setup"]["wall_ns"],
        "warmup_ns":lambda s:s["phase"]["warmup"]["wall_ns"],
        "close_ns":lambda s:s["close_ns"],"recovery_ns":lambda s:s["recovery_ns"],
        "post_warmup_bytes":lambda s:s["post_warmup_files"]["total_apparent_bytes"],
        "pre_close_bytes":lambda s:s["pre_close_files"]["total_apparent_bytes"],
        "post_close_bytes":lambda s:s["post_close_files"]["total_apparent_bytes"],
        "peak_process_rss_bytes":lambda s:s["rss"]["peak_process_rss_bytes"],
        "fresh_applied_transfer_count":lambda s:s["metrics"]["fresh_applied_transfer"],
        "logical_fresh_commit_groups":lambda s:s["phase"]["timed"]["logical_fresh_commit_groups"],
    }
    aggregate=[]
    for (group,backend),values in sorted(summaries.items()):
        check(len(values)==3,"repeat count")
        row={"group":group,"backend":backend,"repetitions":3}
        for name,extract in extractors.items():
            raw=[extract(s) for s in values]
            row[name]={"median":statistics.median(raw),"min":min(raw),"max":max(raw)} if all(v is not None for v in raw) else None
        aggregate.append(row)
    check(read_json(evidence/"aggregate.json")==aggregate,"aggregate mismatch")
    print("Verified 24 archived actual runs, complete parity, raw samples/metrics, and aggregate")


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("evidence",type=Path)
    verify(parser.parse_args().evidence)
