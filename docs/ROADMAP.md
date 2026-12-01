# Development roadmap

**Status: design/foundation.** No ledger behavior is implemented or accepted at this stage. All tasks below are proposed milestones; status changes require evidence.

Read [ARCHITECTURE.md](ARCHITECTURE.md), [PROTOCOL.md](PROTOCOL.md), [DURABILITY.md](DURABILITY.md) and [VALIDATION.md](VALIDATION.md) before assigning implementation tasks. The design documents are normative. If a milestone requires a contract change, review and update the contract first.

## M0 — Engineering foundation

- [x] Repository scope, context, architecture and agent rules reviewed.
- [x] Local Windows MinGW C++20 configure/build/smoke test verified (1/1).
- [ ] Windows/Linux CI green for the exact initial remote commit.

Acceptance: new contributor can discover the scope and run the actual documented commands. Foundation-only smoke test must not be presented as a domain correctness test.

## M1 — Domain and canonical contracts

**P0 Domain:** implement validated account identifiers/amounts, funding rules, transfer state transition, double-entry invariants, overflow checks and request identity/outcome semantics. Keep the reducer deterministic and independent of persistence or transport.

**P0 Contract:** shared request/result schema, canonical bytes, error classes and version constants. Supply golden test vectors. A co-owned contract is reviewed before other workstreams depend on it.

Acceptance: randomized operation sequence compared to independently written reference model; no negative balances, money conservation after genesis (including transfers to/from treasury), rejected commands don't mutate funds, identical retry cannot apply twice, conflicting ID is rejected. Test numerical boundaries and self-transfer policy according to the specification.

## M2 — Storage and recovery

**P0 Storage:** implement platform I/O boundary, append and sync, checksummed framing, strict serialization, replay validation, file locking, torn-tail/corrupt log handling, fail-stop state and bounded parsing.

**P0 Fault injection:** independent virtual filesystem/failure harness plus child-process restart tests; run in temporary directories only.

May proceed concurrently with parts of M1 after a frozen canonical contract; isolate paths. Integration needs deterministic domain reducer, validated WAL encoder/decoder and tested I/O semantics.

Acceptance: durable decisions replay consistently; corruption rejected, admissible incomplete final append handled per contract; exact request ID/result preserved; partial write and sync failure cannot emit success. Process crash claims explicitly distinguished from storage/power-loss assumptions.

## M3 — Writer, queue, visibility

**P1 Engine:** single-writer command sequencing, bounded queue and group commit. Validation observes prior commands in the same staged batch, including duplicates. Apply/publish only after the persistence boundary, with linearizable query contract. Recover before serving.

**P1 Concurrency QA:** verify visibility, ordering, busy rejection, shutdown, exception safety, memory and thread lifetimes, races and concurrent retry behavior.

Depends on M1/M2. Acceptance: no dirty reads, no partial transfers, no response acknowledged before durability; deterministic recovery agrees with observed outcomes; queue bounds and overload semantics testable; shutdown either completes accepted commands or reports explicit ambiguity/unavailability according to protocol. Run sanitizers where supported.

## M4 — Local server and client

**P2 Network:** local JSON-lines CLI and a loopback-only HTTP adapter; bounded parser, loopback-only listener, deadlines, cancellation and connection/backpressure limits. Network transport must not create alternate ledger mutation paths.

**P2 Demo:** deterministic CLI workload and crash/retry scenario. Machine-readable debug status and portable reproduction instructions.

Parser can be developed concurrently with M2 using frozen protocol vectors. Final integration depends on M3. Acceptance: malformed frames/lengths rejected, requests retried correctly through real process/client boundary, no non-loopback listener, no leaked resources after disconnects.

## M5 — Benchmark and release-quality proof

**P3 Benchmark:** reproducible generator, workload definitions, slow/fast paths, raw results, percentile calculation and reporting. SQLite baseline uses equivalent transaction/idempotency/durability semantics and comparable batching, otherwise explicitly label differences.

**QA:** independent review of every guarantee, crash acceptance and benchmark methodology; cross-platform aggregate tests and reruns. Test harness seeded and logs reproducible.

Acceptance: no unresolved correctness blockers; benchmark data includes commit, OS/compiler/hardware, workload, durability barrier, batch size and warmup. No result or throughput promise before measurements exist. Ready demo reproduces lost-response retry.

## Suggested repository boundaries

```text
include/ledgerforge/{domain,storage,engine,transport}/  C++ contracts
src/domain/                 pure reducer
src/storage/                WAL, codec, platform file adapters
src/engine/                 writer and query orchestration
src/transport/              local transport
apps/{ledgerd,ledgerctl,ledgerbench}/  server/client/benchmark entry points
tests/{unit,property,integration,crash}/  include concurrency and E2E
benchmarks/                 workload definitions, results, reproducibility
docs/                       normative specs and decisions
.github/workflows/          CI
```

Only directories with actual source files need to exist initially; do not create an empty facade. Put platform-specific calls behind narrow adapters. Before parallel work, agree on file ownership (including build files) and coordinate integration changes.

## Per-task handoff template

- Milestone / branch / task:
- Contract(s) used:
- Changed files:
- Implementation and explicit non-goals:
- Test commands / results / seed:
- Review findings / corrections:
- Exact commit and remaining issues:

See [AGENTS.md](../AGENTS.md) for branch hygiene, independent review and authorization requirements.
