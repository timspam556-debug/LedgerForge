# LedgerForge six-agent development and review workflow

**Objective:** rapidly deliver real C++20 functionality with rigorous independent checks, not a documentation-only or test-only exercise. This complements [AGENTS.md](../AGENTS.md), [TASKS.md](TASKS.md) and [ROADMAP.md](ROADMAP.md); normative design remains unchanged unless a reviewed clarification is necessary.

## Roles and responsibilities

| role | duty | restrictions |
|---|---|---|
| Root | Assign READY work, maintain global picture, supervise progress/outcomes, resolve conflicts, integrate after approvals, verify CI, report project status to user | Never merge failing/unreviewed task, never broaden project authorization |
| P (planner) | Continually split and refine work, estimate relative size, maintain dependency graph and file/contract ownership, record review correction tasks and evidence | No implementation, no self-approval |
| R1 | Correctness reviewer: domain invariants, API semantics, sequence/dedup, persistence and recovery, linearization, fault behavior, benchmark parity | Review actual diff and relevant tests; findings go to planner/root/developer; don't edit feature branch |
| R2 | Engineering reviewer: C++ ownership/RAII, bounds/UB, memory/thread safety, platform APIs, dependency/build/CI, test quality and reproducibility | Independently review actual diff and run relevant verification; don't edit feature branch |
| D1 | Developer: primary domain/serial engine, queue/read lifecycle, assigned transport/SQLite | Implement only assigned scope, no shared file edits unless explicit |
| D2 | Developer: primary codec/journal/fault boundary, group commit, workload | Same |
| D3 | Developer: primary native IO/recovery/CLI, crash/concurrency/HTTP gates | Same |

Both reviewers review task specification before developers commit, and examine output independently. Neither reviewer can substitute for CI or correctness tests. For routine cases use reviewers in parallel, not serial: R1 and R2 send findings concurrently as soon as the candidate diff is stable. Root can audit independently. If one reviewer is blocked, root assigns another independent reviewer or pauses acceptance, never silently waives either gate.

## State machine and readiness

```text
BLOCKED -> READY -> IN_PROGRESS -> REVIEW -> VERIFIED -> INTEGRATED
                             ^         |
                             +--- FIX <-+
```

- BLOCKED: any unmet prerequisite, ambiguous contract or conflicting file ownership. Planner may prepare future tasks while blocked; no code on unresolved dependent interface.
- READY: task specified with concrete scope, prerequisites satisfied on pinned base (or reviewed, explicitly frozen interface exception), acceptance and expected commands. Root confirms file ownership, reviewer preflight and owner.
- IN_PROGRESS: one developer owns one task/branch; record base SHA, branch, planned candidate and gate. Work autonomously through reversible blockers within scope; report new contract concerns immediately.
- REVIEW: developer sends exact uncommitted diff or provisional candidate SHA, local test evidence and clarifications to both R1/R2. Freeze candidate; no edits while reviewers inspect. A developer may begin independent non-overlapping work only if root explicitly reassigns it.
- FIX: for actionable finding, create correction task in parent task branch. Planner records finding ID, severity, proof expected, owner; developer edits and returns revised candidate plus fresh tests. Both reviewers re-evaluate exact new candidate, including previous resolved findings and regression scope.
- VERIFIED: both R1/R2 have approved exact final diff; all required checks pass, any deferred nonblockers listed with explicit decision. Developer makes one logical commit per feature or fix after review. Send exact SHA and no unreviewed changes. Push only authorized reviewed branch, open PR against integration branch; CI must pass on latest head. Initial feature branches which do not yet edit root CMake may show a green foundation-smoke-only workflow; this is NOT validation of the component. Record independently run actual component standalone tests and pending native CI explicitly; do not infer acceptance from the root smoke. No merge by developer.
- INTEGRATED: root independently checks exact SHA/Diff/PR and dependency compatibility, integrates into intended branch, runs aggregate CI at exact candidate commit, records merge/commit SHA. Only then unblock dependents. Integration branch dot/lf-integration (or root-designated equivalent) + reviewed PR must run the reviewed Linux and Windows Debug/Release aggregate on exact integrated SHA, with manual standalone checks only under the policy below. Root or designated independent integration developer owns CMake/CI wiring only after all three initial component trees approved; if branch CI lacks actual component tests, stop and repair the integration configuration, then rerun. Do not advance main before both the exact reviewed integration CI and owner authorization. No status inferred from agent message alone.

Any state can become BLOCKED on new external constraint; preserve existing evidence and document reason. No marking feature "done" until integrated CI green; distinguish test unavailable vs passing.

## Worktree/branch and CMake discipline

1. Root pins explicit base commit from LedgerForge repository. Use dedicated worktree under authorized directory or isolated clone, e.g. `git worktree add -b dot/lf-m2-01 <new-path> <base-SHA>`; never switch/reset user's existing working tree. Verify target path absent, status and branch. No shared uncommitted files.
2. Feature branch names `dot/lf-m1-01-<short-topic>` etc. Reviewers operate read-only or disposable worktree and separate build directory, not developer's dirty checkout. No force pushes, history rewrites, production files, global settings, unrelated repo or bridge edits.
3. First wave components build independently. Each component-level CMakeLists supports direct configure (conditional `if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)` with own project/include(CTest)) and subdirectory consumption. Target names fixed: `ledgerforge_domain`, `ledgerforge_wal_codec`, `ledgerforge_durable_file`. Paths from component root via `CMAKE_CURRENT_LIST_DIR`, not assumed CWD. Include dependencies and compile features C++20/W4 or Wall/Wextra/Wpedantic scoped to own targets, unique test names. Root CMakeLists only designated integrator edits to add_subdirectory/target wiring after both reviewers. Ensure integration branch workflow config registers actual unit, property, recovery and component CTests; green foundation smoke is insufficient. Later components keep same isolation; root schedules explicit build-wiring commits.
4. Developer tests standalone first, e.g.
```sh
cmake -S src/domain -B build-domain -DCMAKE_BUILD_TYPE=Debug
cmake --build build-domain --config Debug
ctest --test-dir build-domain -C Debug --output-on-failure
```
For codec use `src/storage/codec`, for DurableFile `src/storage/platform`. Choose available native compiler and document it; Windows MSVC may use multi-config. Integration runs root documented build on fresh dir and native CI. Build directories never commit. For Linux native CI run ASan+UBSan and separate TSan when introduced and feasible; native Linux and Windows Debug/Release checks run actual registered component and integration CTests (list count/names, smoke alone is insufficient).
5. Each logical behavior/change one reviewed feature commit; test accompanies behavior. Correction commits kept individually if review warranted; no fake timestamps/history. Commit format `feat(domain): implement ...`, `fix(storage): ...`, `test(recovery): ...`, `docs(planning): ...`. Push only reviewed, public-safe changes under owner authorization, and only scoped feature/plan/integration branches. Existing `main` protection and user's no-merge restriction respected. Root prepares integration PR, does NOT merge into main until agreed verification and authorization. Initial documentation PR separate from features; do not block independently frozen components on documentation merge.
6. Cross-cutting docs, CMake files, CI, public header versions and dependency decisions are reserved for planner/integrator or explicitly assigned task. Agents may recommend changes with exact file diff and reason; no uncoordinated edits. If task changes wire/disk format or semantics, pause affected implementation, P requests review, R1/R2 evaluate compatibility, root chooses; update normative spec and tests before dependent implementation.

## Review and severity gates

R1 checks money conservation, arithmetic and check order, terminal decisions, duplicate identity including rejection, side effects on invalid/conflict/capacity, sequence and atomicity; WAL version/CRC/strict recovery and no complete corruption truncation; process ownership, durable barrier before acknowledgment, fail-stop on uncertainty, linearization and durable retries. Reviewers inspect code, not only output; examine branch diff against pinned base and run adversarial relevant cases.

R2 checks deterministic byte encoding, bounds and native type conversion, no use-after-free or deadlocks, RAII and error paths, correctness of POSIX/Win32 native calls; resource limits, status/diagnostic contracts, testing and reproducible seeds, CMake compiler/platform CI, dependency pin/license, no undocumented external network, no unrelated edits. Cross-verify R1's most safety-critical test and evidence, but produce independent review.

Severity:
- BLOCKER: violates core guarantees (financial conservation, duplicate execution, visible uncommitted state, loss of acknowledged results under supported failure model, unbounded/untrusted inputs, corruption accepted, data damage, unsupported production exposure) or missing required proof.
- MAJOR: concrete incorrect behavior, material contract mismatch, portability/build/test failure, resource/lifetime issue. Fix before VERIFIED.
- MINOR: isolated quality/documentation finding. Resolve or record explicit nonblocking rationale by R1/R2 + root; no silent deferral.
- NIT: optional style/comment only; does not block; do not create noisy work.

Every actionable finding gets a correction ID per TASKS and specific reproduction, expected/observed result, impacted contract and scope, and regression test. Reviewers return clear PASS (no blockers) or CHANGES_REQUIRED with evidence. After changes, old approvals invalid for changed tree; reviewer rereads new diff. If repeated fixes expose architectural mismatch, planner splits dependency, root assigns corrected contract task, developer stops only affected work; other READY tasks continue.

## Evidence template (developer -> reviewers -> root)

```text
Task / owner / state:
Base SHA and isolated branch:
Changed files (matches permitted scope):
Candidate tree hash or SHA, exact diff reference:
Implemented behavior and known non-goals:
Commands + compiler/OS/build config:
Test counts and failure logs/seeds (actual test results):
Fault/benchmark metadata (when applicable):
Unexpected gaps and unverified assumptions:
R1: decision, findings IDs, commands and exact candidate:
R2: decision, findings IDs, commands and exact candidate:
Fixes: IDs, changed behavior, rerun results:
Final commit / reviewed PR / latest CI check:
Integrator exact SHA, aggregate CI and readiness:
```

For evidence without a commit, hash candidate working tree via `git write-tree` on scoped staged files, verify final commit tree matches; compare exact reviewed staged tree hash with git rev-parse COMMIT^{tree}, record reviewed base, staged tree, final commit and PR head SHA together. Reviewers must have access to immutable candidate (staged diff artifact or read-only worktree) and avoid stale results. Candidate diff review before final feature commit. Never claim test passage merely from source count, fake benchmark, reviewer opinion or author report. Preserve failed as well as passing relevant outputs.

### Review checkpoints survive execution-environment resets

Before entering REVIEW, the developer freezes scoped staged files with `git write-tree` and records the exact pinned base commit(s) and tree, complete candidate tree SHA, sorted full candidate manifest (Git path, mode, blob SHA), scoped additions/modifications/deletions, manifest digest, and actual test commands/results. A new correction is a new candidate and requires a fresh checkpoint and review.

LedgerForge is now a **public repository**. Preserve unreviewed candidate bytes, exact scoped patches and manifest in the isolated local work area or an explicitly authorized **private** user Library/project artifact; do not upload unreviewed Git blobs, trees, commits, branches, refs, PRs or other candidate artifacts to this public repository. Never include credentials, private datasets, personal/local absolute paths, local configuration, secret-bearing logs, generated build outputs, or unrelated files. Reviewers receive the exact tree/manifest and verify the actual bytes and source scope. A checkpoint is not a review, merge or release approval.

If the scratch computer is reset, reconstruct only into a new isolated checkout using the pinned base and preserved patch/manifest; verify every blob and reconstructed `git write-tree` result before reviewing or rerunning the required tests. Report any missing proof rather than trusting a previous success message. Old private-era unattached Git objects can expire or be garbage-collected and are not permanent backups. Resume from the last verified remote commit if exact recovery is impossible; do not broaden permissions or bypass review.

### Public CI and publication safeguards

Keep workflow permissions at `contents: read`, check out the exact requested commit with a reviewed full-SHA action pin and `persist-credentials: false`, and do not use privileged `pull_request_target`, self-hosted runners, external secrets, paid/larger runners, or production deployment without separate authorization. Fork workflow execution follows the owner's configured approval policy. Every routine product integration runs all aggregate CTests on four native profiles (Linux and Windows Debug/Release), with exact registered names and actual pass. Ordinary source changes do not trigger repeated transitive standalone builds. When a concrete build/configuration concern remains for a newly added or directly edited standalone CMake entry point, use focused explicit manual standalone mode in the existing default-registered CI workflow (optional components input; empty runs aggregate, nonempty runs standalone only); retain prior native evidence as history, not as a routine fallback engine. The final gate is four aggregate native profiles plus independent direct feature/native CMake configure and registration evidence. A blanket standalone rerun is not required: components=all remains an optional explicit audit, not an automatic release step. Do not claim standalone profiles on platforms where they were not separately run. Report distinct named CTest entries separately from repeated profile executions; suites can contain many individual internal cases. No functional safety test is removed by reducing repeated builds. Never infer a green build from an unallocated runner or smoke-only workflow.

## Continuous planning and progress

After each task terminal outcome (VERIFIED/INTEGRATED or new blocker), root feeds P status and evidence; P updates task catalog statuses, prerequisites, assignment and estimates, turns each actionable finding into fix task, fills available capacity with new nonconflicting READY work. Three developers work different tasks while review runs in parallel, not one huge serial milestone. Avoid reserving reviewer as implementer and losing independence. If a developer finishes and review is busy, root starts another READY task in new isolated branch only if no dependent on unverified result, while preserving old worktree.

Planner owns TASKS/WORKFLOW updates on planning branch, with each update small and reviewed. Keep actual state separate from roadmap claims: status includes pinned base SHA, current branch and exact evidence reference. Root checks Git and CI when user requests status. Raise only critical blockers, meaningful milestone completions, decisions requiring owner. Explain what was tested and what remains, not inflated percentages.

Stop condition: all required M1–M5 tasks and all BLOCKER/MAJOR fixes integrated; both reviewers verified the release candidate with no unresolved correctness blockers; exact aggregate native CI and demo/recovery benchmark evidence complete; root reports product ready/unready with specific missing gates. No commercial/real money or public publishing authorization implied. If project blocked by inaccessible environment, invalid dependency or unavailable external permission, report blocker, continue independent work, stop only affected path. On cancellation stop dispatching new work, preserve branches and evidence, never erase data or publish unfinished changes.
