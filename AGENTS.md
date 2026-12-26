# LedgerForge agent working agreement

## Read before changing anything

1. [README.md](README.md) and [docs/PROJECT_CONTEXT.md](docs/PROJECT_CONTEXT.md) establish the goal and limitations.
2. [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md), [docs/PROTOCOL.md](docs/PROTOCOL.md), and [docs/DURABILITY.md](docs/DURABILITY.md) define the normative technical design.
3. [docs/VALIDATION.md](docs/VALIDATION.md) specifies how to prove a claim; [docs/ROADMAP.md](docs/ROADMAP.md) tracks sequencing and ownership.

If documents disagree, stop implementation of the affected contract, describe the inconsistency and propose a precise resolution. Do not silently change a shared wire/disk format or infer completed functionality from a roadmap.

## Scope

- Operate only inside the authorized LedgerForge checkout or its explicitly approved isolated worktree.
- C++20 core; keep domain logic independent of disk, sockets, and platform-specific I/O.
- Write meaningful tests with each behavior. A smoke-test pass is not proof of durability.
- All numeric amounts are integers, never floating point. Check bounds before arithmetic.
- No real funds, third-party payment providers, bank credentials, customer information, production deployment, internet-facing listener, or compliance claims.
- Do not use secrets, local personal data, datasets, or files from unrelated repositories.
- Do not modify the user's task bridge, ULB, global tooling, Git configuration, installed skills, or other projects.
- Do not add a license, change visibility, publish, push, merge, delete branches, rewrite history or deploy without applicable owner authorization. Public repository visibility is not release approval. Only reviewed, public-safe commits may be published; preserve pre-review candidates privately.

## Development workflow

1. Read the current branch, clean/dirty status, scope and contract; identify the dependency milestone.
2. Propose a small coherent implementation and acceptance tests. If the task is restricted to a design or review, do not edit the implementation.
3. Use an isolated branch or worktree; coordinate files and shared interfaces before editing concurrently. Do not overwrite another agent's uncommitted changes.
4. Implement a focused behavior together with tests, and record assumptions or decisions in the relevant design doc.
5. Build and execute the relevant tests; use Debug for assertions and Release for benchmarks. Use the actual entry point, not just syntax checks.
6. Conduct independent review of the diff and especially failure modes, arithmetic, lifetimes, concurrency, observability and contract changes. Fix actionable findings; rerun tests and repeat review until the agreed gate is clear.
7. Make one logical commit per feature or fix after review (do not mix unrelated code or generated artifacts). Use descriptive commit messages, e.g. `feat(ledger): enforce transfer invariants`.
8. Return a handoff: branch, exact commit SHA or explicit uncommitted diff, changed files, behavior, commands and output, test gaps, review findings/fixes, remaining blockers.
9. Integration owner rechecks shared contracts and runs the aggregate suite before any approved merge. No self-certified release.

## Quality requirements

- RAII and explicit ownership; avoid raw owning pointers, unbounded allocations, detached threads, and undefined behavior.
- Keep shared state accesses synchronized and define ordering / linearization points. Do not add polling or busy waiting without evidence.
- Validate length fields before allocation, and check signed/unsigned conversions and overflow. Stable serialization cannot depend on native struct layout.
- Fail closed on ambiguous durability and corruption. Never claim a committed outcome before the specified durability barrier.
- No fake benchmark numbers, unverified test claims or unimplemented feature badges. Record machine and settings, workload seed, commit, iterations, and durability semantics.
- Tests must cover successful, rejected, retry, overflow, concurrent and restart paths, according to the milestone. Fault injection must be test-only and scoped to temporary data.
- Prefer small portable abstractions and the standard library. If a third-party dependency is needed, propose it with trade-offs and license/version details; do not broaden scope.

## Local foundation checks

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --config Debug
ctest --test-dir build -C Debug --output-on-failure
```

Follow platform-specific notes in README. Do not write to arbitrary paths during tests. Never remove a non-test data directory without explicit authorization.
