"""Actual paired smoke/parity only; no speed assertion."""
import csv
import json
from pathlib import Path
import subprocess
import sys
import tempfile

EXE = Path(sys.argv[1]).resolve()


def read(path):
    return json.loads(path.read_text(encoding="utf-8"))


def run(root, group, backend="paired", expected=0, extra=None):
    cmd = [str(EXE), "--backend", backend, "--seed", "7", "--accounts", "4",
           "--funding", "100", "--warmup", "10", "--timed", "100",
           "--hotspot", "80", "--group-size", str(group), "--output", str(root),
           "--revision", "0"*40]
    if extra:
        cmd.extend(extra)
    result = subprocess.run(cmd, capture_output=True, timeout=30)
    assert result.returncode == expected, (result.returncode, result.stdout, result.stderr)


def rows(path):
    with path.open(newline="", encoding="utf-8") as file:
        return list(csv.DictReader(file))


def main():
    with tempfile.TemporaryDirectory(prefix="ledgerforge-bench-smoke-") as tmp:
        parent = Path(tmp)
        for group in (1, 8):
            root = parent / f"paired-{group}"
            run(root, group)
            comparison = read(root / "comparison.json")
            assert comparison["valid"] and comparison["same_ordered_outcomes_and_group_histogram"]
            assert not comparison["comparative_performance_claim"]
            trace = rows(root / "trace.csv")
            assert len(trace) == 119
            a, b = [read(root / backend / "summary.json") for backend in ("ledgerforge", "sqlite")]
            assert a["valid"] and b["valid"]
            assert a["final_info"] == b["final_info"] == a["reopened_info"] == b["reopened_info"]
            assert a["metrics"]["attempts"] == b["metrics"]["attempts"] == 100
            assert a["metrics"]["fresh_applied_transfer"] == b["metrics"]["fresh_applied_transfer"]
            for phase in ("setup", "warmup", "timed"):
                assert a["phase"][phase]["actual_group_histogram"] == b["phase"][phase]["actual_group_histogram"]
                assert all(1 <= int(k) <= group for k in a["phase"][phase]["actual_group_histogram"])
                assert a["phase"][phase]["physical_flush_count"] is None
            for backend in ("ledgerforge", "sqlite"):
                directory = root / backend
                samples = rows(directory / "samples.csv")
                observations = rows(directory / "observations.csv")
                assert len(samples) == 100 and len(observations) == 119
                assert all(row["phase"] == "timed" and int(row["duration_ns"]) >= 0 for row in samples)
                assert all(row["disposition"] == "response" for row in observations)
                assert all(row["duration_ns"] != "" for row in observations)
                meta = read(directory / "metadata.json")
                assert meta["producers"] == 1 and meta["batch_size"] == group
                assert meta["revision_verification"].startswith("caller-supplied")
                assert read(directory / "summary.json")["rss"]["peak_process_rss_bytes"] is None
            assert read(root / "sqlite" / "summary.json")["runtime"]["synchronous"] == 2
            previous = (root / "trace.csv").read_bytes()
            run(root, group, expected=2)
            assert (root / "trace.csv").read_bytes() == previous
        invalid = parent / "invalid"
        run(invalid, 2, expected=2)
        assert not invalid.exists()
        run(invalid, 1, expected=2, extra=["--seed", "1"])
        assert not invalid.exists()
        single = parent / "single"
        run(single, 8, backend="ledgerforge")
        assert read(single / "comparison.json")["mode"] == "single_backend"
        assert not (single / "sqlite").exists()
        if len(sys.argv) > 2:
            fault = parent / "fault"
            command = [str(Path(sys.argv[2]).resolve()), "--backend", "ledgerforge", "--seed", "7",
                       "--accounts", "2", "--funding", "100", "--warmup", "0", "--timed", "10",
                       "--hotspot", "80", "--group-size", "1", "--output", str(fault), "--revision", "0"*40]
            failed = subprocess.run(command, capture_output=True, timeout=30)
            assert failed.returncode == 1, (failed.returncode, failed.stdout, failed.stderr)
            info = read(fault / "ledgerforge" / "summary.json")
            assert not info["valid"] and info["metrics"] is None
            assert info["selected_timed_attempts"] == 1 and info["not_run_after_failure"] == 9
            assert not read(fault / "comparison.json")["valid"]
            assert not (fault / "ledgerforge" / "samples.csv").exists()
            obs = rows(fault / "ledgerforge" / "observations.csv")
            assert obs[5]["disposition"] == "ambiguous" and obs[5]["duration_ns"] != ""
            assert all(row["disposition"] == "not_run_after_failure" and row["duration_ns"] == ""
                       for row in obs[6:])
    print("actual paired smoke groups 1 and 8 passed (no speed claim)")


if __name__ == "__main__":
    main()
