"""Reproduce the measured single-caller direct-group comparison (Linux)."""
import argparse
import collections
import csv
import hashlib
import io
import json
import math
import os
from pathlib import Path
import shutil
import statistics
import subprocess
import time
import zipfile

REVISION = "6352f9462e60e9df30456aa18974f064a678e49f"
TREE = "857f37eb0485b2d419f7283d85a17fd495413d5a"
SQLITE = {
    "sqlite3.c": "0ec0baba5c3f7d2a1b50193495f90d4336bf218d7d10ee29af0c7dedf16d3156",
    "sqlite3.h": "f821ac60994e722952dafe717d3a6c46cb10092e4d2ae426f96b5012408dcbf2",
}
CONFIG = {"seed": 42, "accounts": 64, "funding": 1000, "warmup": 300, "timed": 3000, "hotspot": 80}
GROUPS = ((1, 8, 32, 64), (64, 32, 8, 1), (8, 64, 1, 32))
SOURCES = (
    "src/domain/ledger.cpp", "src/storage/platform/durable_file.cpp",
    "src/storage/platform/ledger_lock.cpp", "src/storage/codec/crc32c.cpp",
    "src/storage/codec/wal_codec.cpp", "src/storage/file_ops/file_ops.cpp",
    "src/storage/journal/journal.cpp", "src/storage/recovery/recovery.cpp",
    "src/engine/serial/serial_ledger.cpp", "src/bench/workload/workload.cpp",
    "src/bench/workload/latency.cpp", "benchmarks/sqlite/baseline.cpp",
    "benchmarks/ledgerforge/paired_runner.cpp", "apps/ledgerbench/main.cpp",
)
C_FLAGS = ("-std=c99", "-O2", "-DSQLITE_THREADSAFE=1", "-DSQLITE_OMIT_LOAD_EXTENSION")
CXX_FLAGS = ("-std=c++20", "-O2", "-DNDEBUG", "-Wall", "-Wextra", "-Wpedantic", "-Werror")
RUN_FILES = ("samples.csv", "observations.csv", "summary.json", "metadata.json")
TERMINAL = {"APPLIED", "ACCOUNT_EXISTS", "ACCOUNT_NOT_FOUND", "INSUFFICIENT_FUNDS", "BALANCE_OVERFLOW"}
CAP = 10 * 1024 * 1024


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8"))


def write_json(path, obj):
    with path.open("x", encoding="utf-8", newline="\n") as f:
        json.dump(obj, f, indent=2, sort_keys=True, allow_nan=False)
        f.write("\n")


def output(cmd, cwd=None):
    return subprocess.check_output(cmd, cwd=cwd, text=True, timeout=30).strip()


def build(source, dependency, build_dir):
    check(output(["git", "write-tree"], source) == TREE, "source index tree mismatch")
    subprocess.run(["git", "diff", "--quiet"], cwd=source, check=True, timeout=30)
    # A Git archive re-materialized by the coordinator may have an exact
    # staged tree but no HEAD. A normal checkout must match the pinned commit.
    head = subprocess.run(["git", "rev-parse", "--verify", "HEAD"], cwd=source,
                          capture_output=True, text=True, timeout=30)
    if head.returncode == 0:
        check(head.stdout.strip() == REVISION, "source HEAD is not pinned revision")
        source_verification = "git HEAD and exact clean index/worktree tree"
    else:
        source_verification = "exact clean staged tree; revision independently pinned by coordinator"
    for name, digest in SQLITE.items():
        check(hashlib.sha3_256((dependency / name).read_bytes()).hexdigest() == digest,
              "SQLite source/header SHA3 mismatch")
    build_dir.mkdir()
    obj = build_dir / "sqlite3.o"
    exe = build_dir / "ledgerbench"
    c = ["gcc", *C_FLAGS, "-c", str(dependency/"sqlite3.c"), "-o", str(obj)]
    cpp = ["g++", *CXX_FLAGS, "-Iinclude", "-Ibenchmarks/ledgerforge", "-Ibenchmarks/sqlite",
           "-isystem", str(dependency), "-isystem", "third_party/nlohmann",
           *SOURCES, str(obj), "-pthread", "-ldl", "-lm", "-o", str(exe)]
    subprocess.run(c, cwd=source, check=True, timeout=300)
    subprocess.run(cpp, cwd=source, check=True, timeout=300)
    check(output(["git", "write-tree"], source) == TREE, "source changed during build")
    subprocess.run(["git", "diff", "--quiet"], cwd=source, check=True, timeout=30)
    info = {
        "revision": REVISION, "tree": TREE, "source_verification": source_verification,
        "binary_sha256": sha(exe.read_bytes()),
        "sqlite_source_sha3_256": SQLITE, "sqlite_object_sha256": sha(obj.read_bytes()),
        "gcc": output(["gcc", "--version"]).splitlines()[0],
        "g++": output(["g++", "--version"]).splitlines()[0],
        "c_command_template": ["gcc", *C_FLAGS, "-c", "<sqlite>/sqlite3.c", "-o", "<build>/sqlite3.o"],
        "cxx_command_template": ["g++", *CXX_FLAGS, "-Iinclude", "-Ibenchmarks/ledgerforge",
                                 "-Ibenchmarks/sqlite", "-isystem", "<sqlite>", "-isystem",
                                 "third_party/nlohmann", *SOURCES, "<build>/sqlite3.o",
                                 "-pthread", "-ldl", "-lm", "-o", "<build>/ledgerbench"],
    }
    return exe, info


def optional_text(path):
    try:
        return Path(path).read_text().strip()
    except OSError:
        return None


def host_info(output_dir):
    uname = os.uname()
    model = None
    cpuinfo = optional_text("/proc/cpuinfo") or ""
    for line in cpuinfo.splitlines():
        if line.startswith("model name"):
            model = line.split(":", 1)[1].strip()
            break
    return {
        "os": uname.sysname, "kernel_release": uname.release, "architecture": uname.machine,
        "cpu_model": model, "logical_cpus_reported": os.cpu_count(),
        "affinity_cpu_count": len(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity") else None,
        "cgroup_cpu_max": optional_text("/sys/fs/cgroup/cpu.max"),
        "cgroup_memory_max": optional_text("/sys/fs/cgroup/memory.max"),
        "filesystem_type": output(["stat", "-f", "-c", "%T", str(output_dir)]),
        "available_bytes_before_runs": shutil.disk_usage(output_dir).free,
        "storage_hardware": "not independently identified; virtual/shared cloud environment",
        "isolation": "not a dedicated hardware benchmark; concurrent host activity may affect timings",
    }


def rows(path):
    with path.open(encoding="utf-8", newline="") as f:
        return list(csv.DictReader(f))


def normalized(rows_, group):
    fields = [k for k in rows_[0] if k != "duration_ns" and (group or k != "group")]
    stream = io.StringIO(newline="")
    writer = csv.DictWriter(stream, fieldnames=fields, lineterminator="\n")
    writer.writeheader()
    for row in rows_:
        writer.writerow({k: row[k] for k in fields})
    return stream.getvalue().encode()


def independent_oracle(trace, observations):
    """Integer-map reference independent of either C++ backend."""
    supply = int(trace[0]["supply"])
    balances = {0: supply}
    receipts = {}
    seq = 0
    check(len(trace) == len(observations), "trace/observation cardinality")
    for item, observed in zip(trace, observations, strict=True):
        check(item["index"] == observed["index"] and item["operation"] == observed["operation"]
              and item["phase"] == observed["phase"] and observed["disposition"] == "response",
              "trace/observation identity mismatch")
        op = item["operation"]
        request = item["request_id"]
        replayed = False
        if op in ("create_account", "transfer"):
            if op == "create_account":
                account = int(item["account"])
                payload = f"create:{account}"
            else:
                source, dest, amount = (int(item[field]) for field in ("from", "to", "amount"))
                payload = f"transfer:{source}:{dest}:{amount}"
            if request in receipts:
                original, outcome, sequence = receipts[request]
                status = outcome if original == payload else "ID_CONFLICT"
                replayed = original == payload
            else:
                status = "APPLIED"
                if op == "create_account":
                    if account in balances:
                        status = "ACCOUNT_EXISTS"
                    else:
                        balances[account] = 0
                elif source not in balances or dest not in balances:
                    status = "ACCOUNT_NOT_FOUND"
                elif balances[source] < amount:
                    status = "INSUFFICIENT_FUNDS"
                else:
                    balances[source] -= amount
                    balances[dest] += amount
                seq += 1
                sequence = seq
                receipts[request] = (payload, status, sequence)
        else:
            sequence = seq
            status = "OK"
            if op == "get_account":
                balance = balances.get(int(item["account"]))
                if balance is None:
                    status = "NOT_FOUND"
                check(observed["balance"] == ("" if balance is None else str(balance)), "account oracle mismatch")
            elif op == "get_outcome":
                receipt = receipts.get(request)
                if receipt is None:
                    status = "NOT_FOUND"
                    check(not observed["receipt_id"], "missing receipt expected")
                else:
                    original, outcome, committed = receipt
                    check((observed["receipt_id"], observed["receipt_payload"], observed["receipt_status"],
                           observed["receipt_seq"]) == (request, original, outcome, str(committed)), "receipt mismatch")
            elif op == "get_status":
                check((observed["supply"], observed["account_count"], observed["mutation_count"]) ==
                      (str(supply), str(len(balances)), str(len(receipts))), "status oracle mismatch")
            else:
                raise RuntimeError("unknown operation")
        check((observed["status"], observed["sequence"], observed["replayed"]) ==
              (status, str(sequence), str(replayed).lower()), "decision oracle mismatch")
        check(sum(balances.values()) == supply and min(balances.values()) >= 0, "supply invariant")
    return {"supply": supply, "sequence": seq, "account_count": len(balances), "mutation_count": len(receipts)}


def verify_run(directory, backend, group, trace):
    data = directory / backend
    summary = read_json(data / "summary.json")
    metadata = read_json(data / "metadata.json")
    comparison = read_json(directory / "comparison.json")
    check(summary["valid"] and comparison["valid"] and summary["failure"] is None, "invalid actual run")
    check(not comparison["comparative_performance_claim"], "unexpected comparative claim")
    check(metadata["backend"] == ("LedgerForge" if backend == "ledgerforge" else "SQLite"),
          "metadata backend mismatch")
    expected = {"seed": str(CONFIG["seed"]), "accounts": CONFIG["accounts"],
                "initial_balance": str(CONFIG["funding"]), "warmup_attempts": CONFIG["warmup"],
                "timed_attempts": CONFIG["timed"], "hotspot_percent": CONFIG["hotspot"],
                "batch_size": group, "producers": 1, "source_revision": REVISION}
    check(all(metadata[k] == v for k,v in expected.items()), "metadata config mismatch")
    check(summary["producers"] == 1 and summary["group_size_limit"] == group, "summary config mismatch")
    check(summary["physical_flush_count"] is None, "physical sync count is not measured")
    if backend == "sqlite":
        rt = summary["runtime"]
        check(rt["version"] == "3.55.0" and rt["journal_mode"] == "wal" and rt["synchronous"] == 2
              and rt["wal_autocheckpoint"] == 0 and "THREADSAFE=1" in rt["compile_options"]
              and "NO_SYNC" not in rt["compile_options"], "SQLite runtime durability mismatch")
    obs, samples = rows(data/"observations.csv"), rows(data/"samples.csv")
    final = independent_oracle(trace, obs)
    check(summary["final_info"] == summary["reopened_info"] == final, "reopen/final oracle mismatch")
    check(len(samples) == CONFIG["timed"] and summary["selected_timed_attempts"] == len(samples)
          and summary["not_run_after_failure"] == 0, "sample completeness")
    timed = [row for row in obs if row["phase"] == "timed"]
    for a,b in zip(timed,samples,strict=True):
        mutation = a["operation"] in ("create_account","transfer")
        seq = b["commit_seq"] if mutation else b["observed_seq"]
        check((a["index"],a["operation"],a["status"],a["sequence"],a["duration_ns"]) ==
              (b["index"],b["operation"],b["status"],seq,b["duration_ns"]), "raw sample mismatch")
        check(b["disposition"] == "response", "unexpected error sample")
        check(b["replayed"] == (a["replayed"] if a["status"] in TERMINAL else ""), "replay sample mismatch")
    metrics = summary["metrics"]
    fresh = [x for x in samples if x["status"] in TERMINAL and x["replayed"] == "false"]
    replay = [x for x in samples if x["status"] in TERMINAL and x["replayed"] == "true"]
    counts = {
        "attempts": len(samples), "responses": len(samples), "fresh_terminal": len(fresh),
        "fresh_applied_transfer": sum(x["operation"]=="transfer" and x["status"]=="APPLIED" for x in fresh),
        "fresh_applied_create": sum(x["operation"]=="create_account" and x["status"]=="APPLIED" for x in fresh),
        "fresh_rejected": sum(x["status"]!="APPLIED" for x in fresh),
        "replayed_terminal": len(replay), "replayed_rejected": sum(x["status"]!="APPLIED" for x in replay),
        "conflicts": sum(x["status"]=="ID_CONFLICT" for x in samples),
        "read_ok": sum(x["status"]=="OK" for x in samples),
        "read_missing": sum(x["status"]=="NOT_FOUND" for x in samples),
        "transient": 0, "ambiguous": 0, "cancelled_no_effect": 0, "blocked_dependency": 0,
    }
    check(all(metrics[k] == v for k,v in counts.items()), "raw count mismatch")
    latency = sorted(int(row["duration_ns"]) for row in samples)
    check(latency[0] >= 0, "negative latency")
    for p in (50,95,99):
        check(metrics[f"p{p}_ns"] == latency[(p*len(latency)+99)//100-1], "nearest rank mismatch")
    wall = summary["phase"]["timed"]["wall_ns"]
    check(isinstance(wall,int) and wall > 0, "invalid measured timed wall")
    for key,n in (("attempts_per_second",len(samples)),("fresh_applied_transfers_per_second",counts["fresh_applied_transfer"])):
        check(math.isclose(metrics["throughput"][key], n*1e9/wall, rel_tol=1e-12), "throughput mismatch")
    histograms = {}
    for phase in ("setup","warmup","timed"):
        grouped = collections.defaultdict(list)
        for row in obs:
            if row["phase"] == phase and row["group"]:
                grouped[row["group"]].append(row)
        hist = {str(k):v for k,v in collections.Counter(map(len,grouped.values())).items()}
        actual = summary["phase"][phase]
        check(hist == actual["actual_group_histogram"] and all(1<=int(k)<=group for k in hist), "group histogram mismatch")
        fresh_groups = sum(any(x["status"] in TERMINAL and x["replayed"]=="false" for x in values)
                           for values in grouped.values())
        check(actual["logical_fresh_commit_groups"] == fresh_groups and
              actual["no_fresh_groups"] == len(grouped)-fresh_groups and
              actual["unknown_groups"] == 0 and actual["physical_flush_count"] is None,
              "logical group accounting mismatch")
        histograms[phase] = hist
    return summary, metadata, normalized(obs,False), normalized(obs,True), histograms


def add_zip_file(archive, name, data):
    member = zipfile.ZipInfo(name, (1980,1,1,0,0,0))
    member.compress_type=zipfile.ZIP_DEFLATED
    archive.writestr(member,data,compresslevel=9)


def measure(exe, build_info, root):
    env = host_info(root)
    evidence = root / "evidence"
    runs = root / "runs"
    evidence.mkdir()
    runs.mkdir()
    trace_bytes=None
    no_group_hash=None
    group_hash={}
    group_histograms={}
    records=[]
    summaries=collections.defaultdict(list)
    for rep,groups in enumerate(GROUPS,1):
        for index,group in enumerate(groups):
            # Alternate the first backend per *fixed group*, independently
            # of the permuted group traversal. Three reps necessarily split
            # first position 2/1 for each group.
            offset=(1,8,32,64).index(group)
            order = ("ledgerforge","sqlite") if (rep+offset)%2==1 else ("sqlite","ledgerforge")
            for backend in order:
                destination=runs/f"group-{group}"/f"rep-{rep}"/backend
                destination.parent.mkdir(parents=True,exist_ok=True)
                check(sha(exe.read_bytes())==build_info["binary_sha256"],"binary changed")
                cmd=[str(exe),"--backend",backend,"--seed",str(CONFIG["seed"]),
                    "--accounts",str(CONFIG["accounts"]),"--funding",str(CONFIG["funding"]),
                    "--warmup",str(CONFIG["warmup"]),"--timed",str(CONFIG["timed"]),
                    "--hotspot",str(CONFIG["hotspot"]),"--group-size",str(group),
                    "--output",str(destination),"--revision",REVISION]
                load_before=list(os.getloadavg()) if hasattr(os,"getloadavg") else None
                start=time.perf_counter_ns()
                proc=subprocess.run(cmd,capture_output=True,timeout=120)
                process_wall=time.perf_counter_ns()-start
                # Preserve actual failed diagnostics locally; no resampling
                # or selective dropping. Comparative artifact only on full pass.
                if proc.returncode!=0:
                    with (root/"failure.txt").open("x",encoding="utf-8") as f:
                        f.write(f"group={group} rep={rep} backend={backend} rc={proc.returncode}\n")
                        f.write(proc.stderr.decode(errors="replace")[:2000])
                    raise RuntimeError("actual backend run failed; retained diagnostics")
                current_trace=(destination/"trace.csv").read_bytes()
                if trace_bytes is None: trace_bytes=current_trace
                check(current_trace==trace_bytes,"trace bytes differ")
                trace=rows(destination/"trace.csv")
                summary,metadata,normalized_all,normalized_group,hist=verify_run(destination,backend,group,trace)
                all_hash,within_hash=sha(normalized_all),sha(normalized_group)
                if no_group_hash is None:no_group_hash=all_hash
                check(all_hash==no_group_hash,"ordered outcomes differ across groups/backend/repeats")
                check(group_hash.setdefault(group,within_hash)==within_hash,"group boundaries/outcomes mismatch")
                check(group_histograms.setdefault(group,hist)==hist,"group histogram differs within group")
                data=destination/backend
                actual_hashes={name:sha((data/name).read_bytes()) for name in RUN_FILES}
                actual_hashes["comparison.json"]=sha((destination/"comparison.json").read_bytes())
                records.append({"ordinal":len(records)+1,"group":group,"rep":rep,"backend":backend,
                                "driver_process_wall_ns":process_wall,"load_average_before":load_before,
                                "load_average_after":list(os.getloadavg()) if hasattr(os,"getloadavg") else None,
                                "actual_file_sha256":actual_hashes,"normalized_outcome_sha256":all_hash,
                                "normalized_group_outcome_sha256":within_hash})
                summaries[(group,backend)].append(summary)
                # Reproducible order/evidence checkpoint; unpublished local.
                with (root/"progress.jsonl").open("a",encoding="utf-8") as progress:
                    progress.write(json.dumps(records[-1],sort_keys=True)+"\n")
                    progress.flush()
                print(f"PASS group={group:2} rep={rep} backend={backend}",flush=True)
    check(len(records)==24,"incomplete measured matrix")
    check(trace_bytes is not None,"missing trace")
    (evidence/"trace.csv").write_bytes(trace_bytes)
    for group in (1,8,32,64):
        with zipfile.ZipFile(evidence/f"group-{group}-raw.zip","x") as archive:
            for rep in range(1,4):
                for backend in ("ledgerforge","sqlite"):
                    source=runs/f"group-{group}"/f"rep-{rep}"/backend
                    for name in RUN_FILES:
                        add_zip_file(archive,f"rep-{rep}/{backend}/{name}",(source/backend/name).read_bytes())
                    add_zip_file(archive,f"rep-{rep}/{backend}/comparison.json",(source/"comparison.json").read_bytes())
    aggregate=[]
    fields={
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
    for (group,backend),values in sorted(summaries.items()):
        check(len(values)==3,"missing repeat")
        row={"group":group,"backend":backend,"repetitions":3}
        for name,extract in fields.items():
            raw=[extract(s) for s in values]
            row[name]={"median":statistics.median(raw),"min":min(raw),"max":max(raw)} if all(v is not None for v in raw) else None
        aggregate.append(row)
    write_json(evidence/"aggregate.json",aggregate)
    hashes={p.name:sha(p.read_bytes()) for p in sorted(evidence.iterdir())}
    manifest={"build":build_info,"environment":env,"config":CONFIG,"producer_count":1,
              "mode":"single_caller_direct_group; separate process per backend",
              "measurement_order":records,"trace_sha256":sha(trace_bytes),
              "normalized_outcome_sha256":no_group_hash,
              "normalized_group_outcome_sha256":group_hash,"group_histograms":group_histograms,
              "published_artifact_sha256":hashes,"repetitions":3,
              "interpretation":"descriptive medians/ranges in this cloud environment, no significance/general speed or concurrent claim",
              "physical_flush_count":None}
    write_json(evidence/"manifest.json",manifest)
    check(sum(p.stat().st_size for p in evidence.iterdir())<=CAP,"evidence size cap")
    print("All 24 actual runs validated; measured evidence ready for independent review",flush=True)


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source",type=Path,required=True)
    parser.add_argument("--sqlite",type=Path,required=True)
    parser.add_argument("--output",type=Path,required=True)
    args=parser.parse_args()
    source=args.source.resolve(strict=True)
    dependency=args.sqlite.resolve(strict=True)
    root=args.output.absolute()
    check(not root.exists() and not root.is_symlink(),"output must be new")
    root.mkdir()
    exe,build_info=build(source,dependency,root/"build")
    measure(exe,build_info,root)


if __name__=="__main__":
    main()
