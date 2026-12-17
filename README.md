# LedgerForge

**A C++20 transaction engine for learning how reliable financial systems work.**

LedgerForge is a single-node, educational double-entry ledger for simulated money. It focuses on atomic transfers, persistent request identity, recovery and measurable performance instead of payment interfaces or a graphical banking application.

> **Work in progress, not production-ready.** The development branches contain the domain model, checksummed WAL, native file locking and durable file operations, replay and corruption checks, strict JSON commands, a serial durable CLI, a bounded queue and group commit. Concurrent readers, loopback HTTP integration, the SQLite comparison and final release verification are still being developed or independently checked. The default `main` branch is the original foundation; see the integration branch and its exact CI checks for implemented work. Do not use this project for real funds or financial records.

## The problem

A transfer cannot be partially applied. After a successful debit and credit, a process may crash before responding; a client retry must not execute that transfer twice. LedgerForge makes this failure scenario explicit and testable using a stable request ID and durable terminal outcome. Native process-kill tests do not prove survival of every power-loss or hardware failure.

## Target architecture

```mermaid
flowchart LR
    Client["Demo client"] --> API["JSON-lines / loopback API"]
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

The diagram is the target architecture. The normative design and protocol details live in the documents below; exact commits and CI determine which parts are verified.

## Documentation

- [Project context (RU)](docs/PROJECT_CONTEXT.md) — intent and scope.
- [Architecture](docs/ARCHITECTURE.md) — components, domain model, concurrency and invariants.
- [Protocol](docs/PROTOCOL.md) — request semantics and interface contracts.
- [Durability](docs/DURABILITY.md) — journal format, recovery and failure boundaries.
- [Validation](docs/VALIDATION.md) — fault injection and reproducible benchmark strategy.
- [Roadmap](docs/ROADMAP.md) and [task board](docs/TASKS.md) — milestones and acceptance gates.
- [Agent instructions](AGENTS.md) and [workflow](docs/WORKFLOW.md) — engineering and review rules.

## Build and test

Requirements: CMake 3.20+, a C++20 compiler and a compatible build tool. Python 3 is required for subprocess tests. Third-party dependencies used by the current source are vendored; builds do not need to download them.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build build --config Debug
ctest --test-dir build -C Debug --output-on-failure --no-tests=error
```

For Windows with an MSYS2 MinGW installation (instead of the default Visual Studio generator):

```powershell
cmake -S . -B build-mingw -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build build-mingw
ctest --test-dir build-mingw --output-on-failure --no-tests=error
```

Run these commands on the reviewed integration commit to build the actual ledger; the initial foundation alone only runs its build smoke test. Never infer full project verification from a successful smoke test.

## Durable serial demo (integration branch)

After building the integration source, use the built `ledgerd` executable (e.g. `build/apps/ledgerd/ledgerd` for a single-config Linux build, or the corresponding Windows executable and configuration directory). Initialize a new synthetic ledger directory, then open it for an LF-terminated JSON stream:

```sh
build/apps/ledgerd/ledgerd init --data-dir ./ledger-demo --supply 100000
build/apps/ledgerd/ledgerd serve --data-dir ./ledger-demo
```

Submit these commands as separate complete lines:

```json
{"v":1,"op":"create_account","request_id":"00000000000000000000000000000001","account_id":"42"}
{"v":1,"op":"transfer","request_id":"00000000000000000000000000000002","from":"0","to":"42","amount":"12000"}
{"v":1,"op":"get_account","account_id":"42"}
{"v":1,"op":"get_outcome","request_id":"00000000000000000000000000000002"}
```

Close the input, reopen the same directory with `serve` (do not initialize again), and repeat the **identical** transfer command. The durable decision and sequence are reused without a second debit. After an interrupted or lost response, retry the same ID and exact payload; do not infer rollback from a timeout. No performance number or production-grade durability claim is made here.

## Design influences

- [TigerBeetle: reliable transaction submission](https://docs.tigerbeetle.com/coding/reliable-transaction-submission/)
- [SQLite: atomic commit](https://sqlite.org/atomiccommit.html)

These are engineering references, not claims of feature parity, compatibility or performance superiority.

## Scope and distribution

No real money, bank integrations, external payment rails, authentication service, distributed consensus or regulated production deployment. This is a public **educational work in progress**, not a released product. The owner has not chosen a redistribution license for the original project code; third-party libraries retain their own licenses. Repository visibility does not grant additional permission to redistribute the original code.
