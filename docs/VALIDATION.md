# Validation plan and delivery milestones

**Status:** planned tests, not claims of passing. Goal: demonstrate application-level recovery and invariant preservation with honest reproducible numbers.

## Build and static quality

C++20, target-based CMake, CTest, gcc/clang (Linux), MSVC (Windows), warnings enabled at project targets, Debug/Release. Pin third-party dependency versions if adopted; no mandatory paid services or GPUs. CI Linux+Windows each build/test. Linux sanitizers ASan+UBSan; separate TSan job for concurrency tests (never combine with ASan). Use clang-format and clang-tidy incrementally with checked-in configuration, not tool outputs shipped as source. Every feature separate logical commit, branch + PR; independent review and correction before merge. Tests cannot be weakened merely to pass. Avoid claiming full Windows sanitizer coverage if unsupported.

## Acceptance matrix

| Area | Required examples |
|---|---|
| Domain | Create empty; explicit treasury transfer; missing endpoint; zero, self, overflow and insufficient funds; exact INT64_MAX boundaries; sum stays S and no negative balances. |
| Identity | Same ID same payload yields same sequence/outcome; mismatch including operation type -> conflict; same rejection across changed balance/account existence; concurrent same ID -> one mutation; duplicate in same group; replay after restart. |
| WAL bytes | Golden encode/decode fixtures and CRC check vector; corrupted each field, bad magic/version/length/CRC/trailer and sequence, oversized frame; endianness-independent bytes. |
| Recovery | Generate valid WAL then truncate at every byte of final frame (including partial header/trailer); reopen recovers only complete prior frames; complete corrupted final and interior frame must fail startup; malformed genesis fails; no gap/duplicate/repeated ID; semantic corrupt outcome fails even with CRC recomputed. |
| Fault adapter | Every short-write boundary + zero write, injected append/sync failure, recovery truncation/sync failure, read I/O error vs EOF; prove staged reader state not visible and no terminal ack escapes failed flush. |
| Concurrency | Multiple producers random transfers incl. hotspots, reads and duplicate races; deterministic barriers hold writer before sync, assert reader waits; compare terminal history sorted by seq to a pure reference model; bounded queue overload; clean shutdown and cancellation/timeout semantics. |
| Platform | Second process cannot open same ledger; process-kill harness POSIX and Win32; recovery on native local filesystem, Unicode path; clean initialization/reopen; CLI end-to-end. |
| Transport | Malformed/missing/extra/duplicate keys, exact integer boundaries, invalid request ID, body/header limits; concurrent clients; loopback-only; lost reply then retry; malformed/partial request must not execute. |
| Resource limits | No unbounded queue, connections, WAL, account or request index; CAPACITY does not shadow duplicate replay; busy timeout doesn't create new ID; startup rejects limits below actual WAL. |

Property/reference test: deterministic seeded generator creates mixed valid, rejected, duplicate and conflict operations; keep naive map model in tests independent of engine. Check every unique terminal sequence and outcome, sum checked without overflow, every balance >=0; compare after replay. Include boundary bias and configurable seed count. Record seed on failure.

Crash harness uses subprocess ledger host and unique temp directory. Send a schedule of synthetic requests and append observed complete terminal responses to an independent parent receipt list. Failpoints (test-only) around before first append, mid-header/payload/trailer, after record, before sync, after sync, after publication, before/after response; process killed from parent (not graceful exit). Reopen actual WAL and reconcile: every response acknowledged before kill must be present, same sequence/outcome; unacknowledged valid prefix records may be present or absent; retries with same IDs converge exactly once; no duplicates and total balance preserved. Assert acknowledged rejection remains rejection after conditions change. Test both deterministic failpoints and randomized schedules. Never claim power-cut proof; see durability limitations.

## Reproducible benchmark

Compare custom engine against SQLite baseline with identical logical transaction semantics: separate account and outcomes tables, one atomic transaction per same-size group, same integer limits, persisted unique request ID and outcome for rejected business requests, same duplicate semantics. SQLite journal_mode=WAL, synchronous=FULL (verify effective settings), identical process/environment, main DB plus WAL byte sizes reported, no asymmetrical flush policies. No `OFF`-mode speed claims; any unsafe or in-memory benchmark must be labeled separately. Compare sync-per-record and group-size 8/32/64, one and several producer threads, mixed read/write and same seed. Warm-up, timed repeated runs with stable operation count, hardware/CPU, RAM, filesystem, OS, compiler flags, version, settings, queue/batch configuration recorded; collect throughput (all requests and applied transfer separately), p50/p95/p99 latency end-to-end, flush count, bytes/disk growth, max RSS, recovery time. Report rejected/overload counts and workload generated; success throughput can't ignore failures. No speed target until baseline measured. Keep raw CSV/JSON and scripts; no invented charts or performance numbers. CI smoke workload small and deterministic; separate local performance measurements.

## Milestones

1. M0 (planning): README, architecture, protocol, durability, tests and agent rules reviewed; scaffold/build smoke clearly marked no financial engine yet.
2. M1 (domain): single-thread domain/invariant/reference model and CLI syntax; in-memory mode explicitly non-durable, no durable claim.
3. M2 (WAL): byte codec, checksums, lock/adapters, explicit init, replay and sync-per-record acknowledgment; corruption/fault/restart gates pass.
4. M3 (engine): bounded queue, single writer group commit, reader linearization, lifecycle/fail-stop and concurrent property tests, deterministic process-kill recovery.
5. M4 (transport): loopback HTTP adapter, client and runnable integration demo, loss/timeout retry tests.
6. M5 (evidence): same-durability SQLite baseline, benchmark scripts/results with metadata, native Linux and Windows suite, independent review, reproducible README demonstration and limitations.
7. Post-MVP only if evidence calls for it: snapshots/compaction or alternative indexes. No need for replication, distributed transactions or user-facing banking features.

Definition of done for features: explicit contract, tests (normal/boundary/error/concurrency/recovery as relevant), no unverified factual claims, independent review of staged diff, CI green at exact commit, short technical rationale. Project not tested or safe for real payments. User should personally be able to explain single writer ordering, idempotency, fail-stop, durable flush boundary, replay and benchmark fairness.

## Baseline references

- https://www.sqlite.org/wal.html — SQLite WAL and sync semantics.
- https://www.sqlite.org/pragma.html — synchronous configuration. NORMAL is not equivalent to FULL for power-loss durability.