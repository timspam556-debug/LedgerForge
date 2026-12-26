# Measured direct-group benchmark

## Reproduce and inspect

One shared single-caller scheduler compares the actual LedgerForge native
group API and the pinned SQLite 3.55.0 FULL/WAL baseline. This is **not** a
comparison of concurrent producers, HTTP, queue overhead or physical fsync
counts. Both use the same deterministic workload and phase/dependency order.

Measured source revision: `6352f9462e60e9df30456aa18974f064a678e49f`, tree
`857f37eb0485b2d419f7283d85a17fd495413d5a`. The measured Release executable SHA256 is
`5460e949f2029011a00c77d5c48059e97a8faa30ae0ca6c1647cf7252119013b`. Actual compiler:
g++ (Debian 14.2.0-19) 14.2.0; SQLite C compiled with GCC C99 -O2 and the pinned compile
definitions, C++20 with -O2 -DNDEBUG and strict warnings. Exact commands,
source/header hashes and process order are in the [manifest](results/paired-v1/manifest.json).

To reproduce the measurement from the exact reviewed source commit, run from
a checkout containing these measurement scripts:

```sh
git worktree add ../ledgerforge-measure 6352f9462e60e9df30456aa18974f064a678e49f
python3 benchmarks/sqlite/provision_sqlite.py --output /tmp/ledgerforge-sqlite-3550000
python3 benchmarks/results/run_paired.py --source ../ledgerforge-measure --sqlite /tmp/ledgerforge-sqlite-3550000 --output /tmp/ledgerforge-measurement-new
python3 benchmarks/results/verify_evidence.py /tmp/ledgerforge-measurement-new/evidence
# Verify the checked-in measured raw archives without extracting them:
python3 benchmarks/results/verify_evidence.py benchmarks/results/paired-v1
```

The measurement driver uses Linux GCC/G++ and verifies the exact source tree
and external SQLite pin before building once. The normal runner also has a
portable CMake build; see [runner instructions](ledgerforge/README.md).
The generated output directory must be new. It retains synthetic DB files
and build artifacts locally, but the committed evidence includes **only CSV
and JSON measurement logs**, compressed by group, and no DB/WAL files,
binaries, dependency source or private paths.

## Actual measured matrix

Seed 42, 64 funded accounts, 1,000 initial minor units/account, 300 warmup
attempts, 3,000 timed attempts per run, 80% hotspot sampling, and one caller.
Four group limits (1/8/32/64) × two backends × three independent processes
each = **24 valid runs / 72,000 timed attempts**. Every run had 265 fresh
applied transfers, 1,834 fresh business rejections, 299 terminal replays
(including 250 replayed rejections), 164 conflicts and 438 successful reads.
These disjoint categories sum to 3,000 attempts; replayed rejections are a
subset of the 299 replays. These are valid workload outcomes, not
infrastructure errors. The same full ordered outcomes, final and reopened
state and (within each group limit) actual group histogram were validated
across all runs by an independent integer-map reference and raw log check.

Group order was permuted between repetitions, with the first backend
alternated per group (a 2/1 split is unavoidable with three repetitions).
One initial build was stopped before any measured subprocess to correct
the ordering logic; no timed results were dropped or resampled. The full
24-run matrix passed. Another project compile/link may have overlapped the
first three runs; those runs remain included, and load snapshots are in the
manifest. The results are descriptive observations, not statistical
significance or a claim that one engine is generally faster.

Environment: Linux 6.18.64, x86-64 cloud VM/container,
AMD EPYC 9V74 80-Core Processor reported, 9 logical CPUs
in the process affinity, filesystem type ext2/ext3 (stat).
Physical storage medium, cgroup CPU/memory quota and isolation from other
host activity were not independently established. Treat the observed
ranges as cloud variability, not dedicated hardware measurements.

### Timed throughput and latency

Medians of three runs. Throughput means all timed attempts per second;
p50, p95 and p99 are medians of the per-run nearest-rank percentiles. Each
mutation latency includes forming its actual group and waiting for the
real durable group API response. Wall time includes scheduler and collection.
Setup/warmup, validation, startup/recovery and close are separate.

| Group cap | LedgerForge attempts/s median [min–max] | SQLite attempts/s median [min–max] | Median ratio LF/SQLite | LF p95 ms | SQLite p95 ms |
|---:|---:|---:|---:|---:|---:|
| 1 | 1,000 [783–1,302] | 802 [593–905] | 1.25× | 2.43 | 2.95 |
| 8 | 5,251 [3,249–6,150] | 3,539 [2,528–4,194] | 1.48× | 1.68 | 2.41 |
| 32 | 6,553 [4,486–7,789] | 5,081 [4,017–5,396] | 1.29× | 1.89 | 2.52 |
| 64 | 6,498 [6,464–8,595] | 5,153 [4,561–5,200] | 1.26× | 1.73 | 2.05 |

| Group cap | LF p50 ms median [min–max] | SQLite p50 ms median [min–max] |
|---:|---:|---:|
| 1 | 1.043 [0.909–1.532] | 1.393 [1.328–1.902] |
| 8 | 0.957 [0.832–1.640] | 1.466 [1.296–2.042] |
| 32 | 1.092 [0.948–1.644] | 1.506 [1.299–1.892] |
| 64 | 1.100 [0.838–1.104] | 1.492 [1.481–1.508] |

| Group cap | LF fresh applied transfers/s | SQLite fresh applied transfers/s | LF p99 ms | SQLite p99 ms |
|---:|---:|---:|---:|---:|
| 1 | 88.3 | 70.9 | 4.32 | 4.37 |
| 8 | 463.8 | 312.6 | 2.98 | 3.40 |
| 32 | 578.9 | 448.8 | 3.33 | 4.87 |
| 64 | 573.9 | 455.2 | 2.69 | 3.70 |

In this workload LedgerForge had higher median throughput at each group
limit, but several observed throughput ranges overlap and larger group caps
do not guarantee larger actual groups: reads and dependencies split them.
The largest actual timed group for cap64 was 42. Do not extrapolate these
ratios to production, different storage or parallel queue/HTTP workloads.

### Memory, files and recovery

Whole-process peak RSS includes initialization, benchmark scheduler,
validation and recovery; it is not incremental engine memory. File sizes
are apparent lengths, not allocated disk blocks. SQLite autocheckpoint is
disabled during timed groups, so pre-close WAL growth is not permanent
database size. Its last-connection close can checkpoint. Physical sync
counts are unmeasured; logical fresh commit groups are in the raw reports.

| Group cap | LF pre-close KiB | SQLite pre-close KiB | LF post-close KiB | SQLite post-close KiB | LF recovery ms | SQLite recovery ms |
|---:|---:|---:|---:|---:|---:|---:|
| 1 | 179.2 | 42949.6 | 179.2 | 208.0 | 6.55 | 7.26 |
| 8 | 179.2 | 13092.1 | 179.2 | 208.0 | 5.91 | 7.47 |
| 32 | 179.2 | 10191.2 | 179.2 | 208.0 | 5.37 | 9.27 |
| 64 | 179.2 | 10159.0 | 179.2 | 208.0 | 5.66 | 8.08 |

Median whole-process peak RSS was about 30 MiB for both implementations.
Recovery includes verified history and native startup barriers, including
SQLite full checkpoint/data sync; not raw SQLite engine reopen alone.
Per-run init/setup/warmup, close, recovery, RSS, file sizes, complete latency
percentiles and observed ranges are in the
[aggregate JSON](results/paired-v1/aggregate.json).

### Raw evidence

- [Common synthetic trace CSV](results/paired-v1/trace.csv).
- [Group 1 raw six runs](results/paired-v1/group-1-raw.zip).
- [Group 8 raw six runs](results/paired-v1/group-8-raw.zip).
- [Group 32 raw six runs](results/paired-v1/group-32-raw.zip).
- [Group 64 raw six runs](results/paired-v1/group-64-raw.zip).
- [Manifest with run order, SHA256, environment and group histograms](results/paired-v1/manifest.json).

Each archive retains the actual timed samples, full original observations
(including setup/warmup), metadata, summary and single-run comparison JSON.
The verifier independently recomputes counts, percentiles and throughput,
checks exact ordered outcomes, receipt payloads, sequence, balances,
group histogram and raw SHA256 without extracting archive paths. The
aggregates are descriptive medians/ranges of the 24 actual runs, not
mock data or a throughput target.
