# LedgerForge

**A C++20 transaction engine for learning how reliable financial systems work.**

LedgerForge is a single-node educational double-entry ledger for simulated money. It implements atomic transfers, stable request identity, a checksummed write-ahead log, strict recovery, a bounded single-writer group-commit runtime, and a loopback HTTP interface.

> **Educational MVP, not production-ready.** The reviewed implementation is available on `main`. [PR #5](https://github.com/timspam556-debug/LedgerForge/pull/5) merged commit [4d572852](https://github.com/timspam556-debug/LedgerForge/commit/4d5728529b09f07966ddd79deb0b22eaa62d72ca); its [native main CI](https://github.com/timspam556-debug/LedgerForge/actions/runs/51970667423) passed on Linux and Windows (Debug and Release). Do not use for real funds or financial records.

## Engineering highlights

- **Safe retries across client and server failures.** A lost reply does not tell the client whether a debit committed. [`ledgerctl` retains and syncs the request file before dispatch](apps/ledgerctl/request_file.cpp); the [ledger records the exact payload and terminal outcome](src/domain/ledger.cpp), including business refusals. Same ID and payload replay the original receipt; a changed payload yields `ID_CONFLICT`. In the [lost-reply recovery test](docs/DURABILITY.md#verified-recovery-walkthrough), a transfer of 25 is applied once even after the HTTP process is killed and the client retries. Retrying with a new ID is not safe.
- **Durable visibility and fail-closed recovery.** The [single writer stages decisions behind the state gate, appends frames and syncs before releasing results](src/engine/concurrent/concurrent_ledger.cpp). On uncertain I/O it stops serving; [recovery](src/storage/recovery/recovery.cpp) revalidates the sequence, checksums and domain decisions, truncating only a provably incomplete canonical tail. [Process-kill and injected-failure tests](docs/DURABILITY.md#verified-recovery-walkthrough) cover these boundaries; they are not physical power-cut tests.
- **Bounded group commit, measured rather than assumed.** [Admission counts queued and in-flight work](src/engine/queue/admission_queue.cpp); each nonempty group shares one persistence barrier, and abandoning a writer-owned job does not imply rollback. At group cap 32, the [paired SQLite WAL+FULL experiment](benchmarks/README.md) measured a median 6,553 mixed attempts/s (579 fresh applied transfers/s) versus 5,081 attempts/s (449 fresh applied transfers/s) for SQLite. These are three repetitions of a synthetic single-caller workload per backend on a shared host, not production throughput.

## Architecture and invariants

```mermaid
flowchart LR
    Client["Retained request file / ledgerctl"] --> HTTP["Loopback HTTP"]
    HTTP --> Queue["Bounded command queue"]
    Queue --> Writer["Single writer / group commit"]
    CLI["Serial JSON-lines / ledgerd"] --> Group["Shared staged transaction path"]
    Writer --> Group
    Group --> WAL["CRC32C WAL + native sync"]
    Group --> State["Committed balances and receipts"]
    WAL --> Recovery["Strict recovery / semantic replay"]
    Recovery --> State
    State --> Reader["Linearizable queries"]
    Reader --> HTTP
```

- Integer minor units, fixed supply, treasury account, atomic double-entry transfers.
- Stable request IDs, exact duplicate replay and payload conflicts; terminal rejections persist.
- One exclusive ledger owner, checksummed WAL frames, durable-before-ack, fail-stop on uncertain I/O; incomplete final frame is distinguished from corruption.
- Group commit serializes changes with bounded queue and explicit unknown outcomes. HTTP is IPv4 loopback-only and deliberately has no public-network service or authentication.
- Externally killed process, fault-injection, reopen, property and cross-interface tests exercise the failure boundary; arbitrary hardware power-loss is not proven. Windows directory namespace persistence has a documented limitation.

## Quick start (Linux, single-config build)

Requirements: CMake 3.20+, a C++20 compiler and build tool. Python 3 is required for subprocess tests. The core vendored JSON/HTTP dependencies require no download during build. Optional reference benchmarks require explicit verified SQLite provisioning (below).

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build build --parallel 2
ctest --test-dir build -C Release --output-on-failure --no-tests=error
```

For Windows, use a Visual Studio C++ toolchain, or configure with `-G "MinGW Makefiles"` for MSYS2 MinGW. For multi-config generators, pass `--config Release` to build and use the Release executable paths.

### A durable transfer and a safe retry

Run from the checkout using new demo paths (do not reuse a ledger directory from earlier demos).

```sh
D=./build/apps/ledgerd/ledgerd
C=./build/apps/ledgerctl/ledgerctl
H=./build/apps/ledgerhttp/ledgerhttp

"$D" init --data-dir ./ledger-demo --supply 100000
"$C" prepare-create --account 42 --out ./create.json --request-id 00000000000000000000000000000001
"$C" emit --request-file ./create.json | "$D" serve --data-dir ./ledger-demo
"$C" prepare-transfer --from 0 --to 42 --amount 12000 --out ./fund.json --request-id 00000000000000000000000000000002
"$H" serve --data-dir ./ledger-demo --port 8080
```

Use a free loopback port (or port 0 and the actual port printed by the server). In another terminal:

```sh
C=./build/apps/ledgerctl/ledgerctl
"$C" send-http --request-file ./fund.json --port 8080
"$C" send-http --request-file ./fund.json --port 8080
"$C" outcome-http --request-file ./fund.json --port 8080
```

The first transfer returns APPLIED with commit sequence 2 and replayed=false. The second returns the same sequence and replayed=true. The query retrieves the original committed receipt. Stop the HTTP host before opening the same ledger in the serial host; two owners are rejected.

```sh
printf '%s\n' '{"v":1,"op":"get_account","account_id":"42"}' | ./build/apps/ledgerd/ledgerd serve --data-dir ./ledger-demo
```

The balance of account 42 is 12000, not 24000. If a response is unknown, retain the original file and retry the same file. An outcome lookup returning NOT_FOUND is not proof of rollback. Never use a new request ID automatically after an ambiguous response.

## Benchmarking

The optional actual SQLite baseline uses WAL with synchronous FULL. Provision the exact official source outside the checkout:

```sh
python3 benchmarks/sqlite/provision_sqlite.py --output /tmp/ledgerforge-sqlite-3550000
cmake -S . -B build-bench -DCMAKE_BUILD_TYPE=Release -DLEDGERFORGE_BUILD_SQLITE_BASELINE=ON -DLEDGERFORGE_SQLITE_AMALGAMATION_DIR=/tmp/ledgerforge-sqlite-3550000
cmake --build build-bench --config Release
./build-bench/apps/ledgerbench/ledgerbench --backend paired --seed 42 --accounts 64 --funding 1000 --warmup 100 --timed 1000 --hotspot 80 --group-size 8 --output ./bench-demo-new --revision "$(git rev-parse HEAD)"
```

The provisioning script verifies the official archive and source hashes; CMake verifies the exact source again. This paired invocation is a correctness comparison, not a speed ranking: both run in the same process, and the runner's revision label is not proof of binary provenance.

### Measured comparison

Independent Release processes ran both actual engines on the same deterministic synthetic trace (seed 42, 64 accounts, 300 warm-up and 3,000 timed attempts per run; one direct caller). All 24 runs agreed on ordered outcomes, balances and receipts; actual group histories agreed within each group cap. Each run contained 265 fresh applied transfers. Independent reviewers checked all 72,000 timed samples and the raw evidence.

| Group cap | LedgerForge attempts/s | SQLite attempts/s | LedgerForge p95 (ms) | SQLite p95 (ms) |
|---:|---:|---:|---:|---:|
| 1 | 999.62 | 802.10 | 2.435 | 2.951 |
| 8 | 5,251.09 | 3,539.08 | 1.684 | 2.408 |
| 32 | 6,553.02 | 5,080.58 | 1.889 | 2.518 |
| 64 | 6,497.50 | 5,153.25 | 1.728 | 2.045 |

Each number is the median of three separate runs; p95 is the median of per-run p95 values, not a pooled percentile. The trace contains mixed operations (including reads, rejections and retries), not exclusively fresh applied transfers. Measurements used the exact runner source [6352f946](https://github.com/timspam556-debug/LedgerForge/commit/6352f9462e60e9df30456aa18974f064a678e49f), GCC 14.2.0, SQLite 3.55.0 in WAL+FULL mode, Linux x86-64 on a shared cloud instance with 9 reported logical CPUs (AMD EPYC 9V74). Hardware storage was not independently identified, and concurrent host activity (including possible compile overlap during the first three runs) may affect timing. Results are descriptive, not statistical significance or a general speed claim. No physical fsync count or concurrent client performance is inferred.

See [benchmark methodology and raw evidence](benchmarks/README.md) ([reviewed evidence PR #32](https://github.com/timspam556-debug/LedgerForge/pull/32)) for all latency percentiles, ranges, fresh-transfer rates, environment, verification and reproduction. The measured source revision is not the final integration revision.

## Validation

The final functional revision `4d572852` passed [all four native aggregate profiles](https://github.com/timspam556-debug/LedgerForge/actions/runs/51970667423): 87 Windows / 88 Linux distinct registered CTest entries under Debug and Release (350 profile-test executions, not 350 distinct suites). The extra Linux test instruments native SQLite recovery data barriers. Suites exercise multiple seeded and fault scenarios internally. See [the concrete lost-acknowledgment walkthrough and crash boundaries](docs/DURABILITY.md#verified-recovery-walkthrough).

Routine CI runs four native aggregate profiles. Focused standalone checks are available when they address a concrete build concern; a full standalone matrix is optional, not routinely repeated. No claim is made that every standalone was separately run on final Windows source.

## Documentation

- [Project context (RU)](docs/PROJECT_CONTEXT.md), [architecture](docs/ARCHITECTURE.md), [protocol](docs/PROTOCOL.md), [durability](docs/DURABILITY.md), [validation](docs/VALIDATION.md).
- [Retained-request examples](examples/local_demo/README.md), [benchmarks](benchmarks/README.md), [roadmap](docs/ROADMAP.md), [task board](docs/TASKS.md), [engineering workflow](docs/WORKFLOW.md), [agent instructions](AGENTS.md).
- Design influences: [TigerBeetle reliable transaction submission](https://docs.tigerbeetle.com/coding/reliable-transaction-submission/) and [SQLite atomic commit](https://sqlite.org/atomiccommit.html); no compatibility or feature-parity claim.

## Scope and distribution

No real money, banks, payment rails, distributed consensus, remote authentication or regulated production deployment. Original code redistribution license not chosen; third-party libraries retain their own licenses. Repository visibility does not grant additional rights to redistribute the original code.
