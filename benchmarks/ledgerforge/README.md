# Direct grouped benchmark runner

This is a common single-caller scheduler for real LedgerForge native group
operations and the verified SQLite FULL/WAL baseline. It is not a benchmark
of HTTP, the concurrent worker queue or multiple producers. A configured
group size is a maximum; actual groups split at reads, phase boundaries and
unfulfilled dependencies, and are reported separately.

Provision the pinned SQLite source **outside the checkout** first (see
[`benchmarks/sqlite/README.md`](../sqlite/README.md)), then:

```sh
cmake -S apps/ledgerbench -B build-bench -DCMAKE_BUILD_TYPE=Release -DLEDGERFORGE_SQLITE_AMALGAMATION_DIR=/tmp/ledgerforge-sqlite-3550000
cmake --build build-bench --config Release
ctest --test-dir build-bench -C Release --output-on-failure
build-bench/ledgerbench --backend paired --seed 7 --accounts 64 --funding 1000 --warmup 100 --timed 1000 --hotspot 80 --group-size 8 --output /tmp/ledgerforge-paired-new --revision "$(git rev-parse HEAD)"
```

On Windows use the executable under the selected CMake configuration and an
explicit new output directory; `--revision` is a caller-supplied label, not a
claim that the executable's source revision was independently verified.

Outputs: common `trace.csv`, per-backend `observations.csv`
(all phases and actual responses), `samples.csv` (validated timed attempts
only), `metadata.json`, `summary.json`, and `comparison.json`. The output
directory must not exist, and database/WAL files are deliberately retained for
inspection. The paired mode is a same-process **parity sanity run**, not a
controlled performance comparison. For actual comparative measurements run
`--backend ledgerforge` and `--backend sqlite` as separate processes,
interleaved across repeated identical seeds/configuration and a verified
release build on the same host/filesystem.

Elapsed times are real steady-clock durations. Each selected mutation's
latency includes forming its group and waiting for the group API result;
timed wall time includes shared scheduling and sample collection. Setup,
warmup, validation, initialization, clean close/checkpoint and verified
reopen are separately accounted, not included in timed throughput.
The verified domain is used as a shared semantic oracle **outside timing**.
A failed actual response, blocked prerequisite or mismatch invalidates the run.
Selected failed groups have ambiguous results; never-selected later jobs
have no invented latency and no timed sample. Raw diagnostics remain.

Physical sync count is not measured; logical fresh groups are not a physical
flush count. Apparent file bytes before close and after close/checkpoint
are distinct and not equivalent physical capacity limits. Peak RSS is
whole-process only for separate backend mode (null if unavailable);
paired same-process mode reports no per-backend RSS. SQLite reopen includes
verification and its explicit recovery data barrier. No benchmark ratios
or comparative performance conclusions are asserted by the smoke tests.
