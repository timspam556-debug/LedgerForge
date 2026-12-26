# LedgerForge

**A C++20 transaction engine for learning how reliable financial systems work.**

LedgerForge is a planned single-node, double-entry ledger for simulated money. It focuses on atomic transfers, idempotent retries, crash recovery and measurable performance instead of payment interfaces or a graphical banking application.

> **Status: engineering foundation / design only.** The current repository contains the architecture, development roadmap and a C++20 build smoke test. The ledger, persistence, network service and benchmarks are not implemented yet. Do not use this project for real funds or financial records.

## The problem

A transfer cannot be partially applied. After a successful debit and credit, a process may crash before responding; a client retry must not execute the same transfer again. LedgerForge will make this failure scenario explicit, reproducible and testable.

The first release targets a local, single-node process on commodity hardware. It will maintain a durable append-only journal, reconstruct all balances from recorded decisions, expose a loopback-only API, and validate both correctness and latency under controlled workloads.

## Planned architecture

```mermaid
flowchart LR
    Client["Demo client"] --> API["Loopback API"]
    API --> Queue["Bounded command queue"]
    Queue --> Writer["Single writer / group commit"]
    Writer --> Domain["Ledger rules + staged state"]
    Writer --> WAL["Checksummed WAL + flush"]
    WAL --> Recovery["Recovery / replay"]
    Recovery --> State["Committed state"]
    Writer --> State
    State --> Reader["Linearizable balance query"]
    Reader --> API
    Writer --> API
```

The normative design and protocol details live in the documents below. The diagram describes a target, not the current implementation.

## Documentation

- [Project context (RU)](docs/PROJECT_CONTEXT.md) — intent, scope, user-facing demonstration and constraints.
- [Architecture](docs/ARCHITECTURE.md) — components, domain model, concurrency and invariants.
- [Protocol](docs/PROTOCOL.md) — request semantics and interface contracts.
- [Durability](docs/DURABILITY.md) — journal format, recovery and failure boundaries.
- [Validation](docs/VALIDATION.md) — correctness, fault injection and reproducible benchmark strategy.
- [Roadmap](docs/ROADMAP.md) — milestones, workstreams and acceptance gates.
- [Agent instructions](AGENTS.md) — coding, review, Git and evidence requirements.

## Build the foundation

Requirements: CMake 3.20+, a C++20 compiler and a compatible build tool. No third-party library is needed for this foundation.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --config Debug
ctest --test-dir build -C Debug --output-on-failure
```

For Windows with an MSYS2 MinGW installation (instead of the default Visual Studio generator):

```powershell
cmake -S . -B build-mingw -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Debug
cmake --build build-mingw
ctest --test-dir build-mingw --output-on-failure
```

The single smoke test confirms that the C++20 toolchain can compile and execute a minimal program. It is not a ledger test.

## Intended demonstration

1. Initialize a synthetic treasury supply, create empty accounts and fund them by ledger transfers.
2. Submit a transfer with a stable request ID.
3. Interrupt the process before the caller receives its response.
4. Restart, recover the ledger and retry the exact request.
5. Verify the resulting balances, durable decision and request identity; no loss or double debit.
6. Measure throughput and tail latency only after the correctness gates pass.

## Design influences

- [TigerBeetle: reliable transaction submission](https://docs.tigerbeetle.com/coding/reliable-transaction-submission/)
- [SQLite: atomic commit](https://sqlite.org/atomiccommit.html)

These are engineering references, not claims of feature parity, compatibility or performance superiority.

## Scope and distribution

No real money, bank integrations, external payment rails, authentication service, distributed consensus or regulated production deployment. This is a private educational prototype. No redistribution license has been selected; the owner will decide before publication.
