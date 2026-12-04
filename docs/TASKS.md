# LedgerForge task catalog and dependency graph

**Planning baseline:** `4f5551c08531c09c63eac600c36231b1865b700f` (foundation only). Owners D1–D3, reviewers R1–R2 and planner P are roles, not names. State below is initial planning state, not evidence that a feature was implemented. Root approved the first three READY tasks following both reviewers' preflight; D1/D2/D3 are assigned to isolated branches and have begun/are dispatching implementation. Root assigns work and integrates; see [WORKFLOW.md](WORKFLOW.md).

Normative requirements: [ARCHITECTURE.md](ARCHITECTURE.md), [PROTOCOL.md](PROTOCOL.md), [DURABILITY.md](DURABILITY.md), [VALIDATION.md](VALIDATION.md). Clarifications below resolve assignment boundaries, not authorize silent changes to normative docs. Where a clarification may change public semantics, P files a reviewed contract correction before release.

## Dependency and readiness index

Priority P0 = money, storage, lifecycle correctness/release blocker; P1 = concurrent engine, transport; P2 = benchmark and release evidence. Size S = small coherent change; M = several closely related functions; L = split before work if it cannot be reviewed as one focused feature. Sizes are relative, not promises of wall time. All dependencies mean **integrated** on the exact new base unless root explicitly freezes a reviewed interface and records an exception. All tasks must include tests in the same scope as behavior. QA-only tasks are independent gates after feature code, not a substitute for feature implementation.

| ID | Priority | Depends on | Default owner | Size | State | Deliverable |
|---|---|---|---|---|---|---|
| LF-M1-01 | P0 | M0 | D1 | M | REVIEW | Domain DTO, pure decision/reducer, identity and limits |
| LF-M2-01 | P0 | M0 | D2 | M | VERIFIED | CRC32C and typed WAL byte codec |
| LF-M2-02 | P0 | M0 | D3 | M | REVIEW | Native durable file and exclusive ownership |
| LF-INT-01 | P0 | M1-01, M2-01, M2-02 | Root | S | BLOCKED | Integrate standalone components + aggregate CI |
| LF-M1-02 | P0 | M1-01, INT-01 | D1 | M | BLOCKED | DTO/parser/JSON-lines schema and in-memory CLI |
| LF-M2-03 | P0 | M2-01, M2-02, INT-01 | D2 | M | BLOCKED | WAL file lifecycle and append primitive |
| LF-M2-04 | P0 | M1-01, M2-03, M2-06 | D3 | M | BLOCKED | Strict startup scanner and replay |
| LF-M2-05 | P0 | M1-01, M2-03, M2-04, M2-06 | D1 | M | BLOCKED | Synchronous durable command coordinator |
| LF-M2-06 | P0 | M2-02, M2-03 | D2 | S | BLOCKED | Test-only deterministic fault boundary |
| LF-M2-07 | P0 | M1-02, M2-05 | D3 | S | BLOCKED | Durable CLI host and explicit init/open |
| LF-M2-09 | P0 | M2-04, M2-05, M2-06 | D2 | S | BLOCKED | Integrated serial fail-stop fault gate |
| LF-INT-02 | P0 | M2-04, M2-05, M2-06, M2-07, M2-09 | Root | S | BLOCKED | Integrated recovery and serial durable gate |
| LF-M2-08 | P0 | INT-02 | D3 | M | BLOCKED | Native child-process crash harness |
| LF-M3-01 | P1 | M1-01, INT-01 | D1 | S | BLOCKED | Bounded admission queue and ownership |
| LF-M3-02 | P0 | M2-05, M2-06, M3-01, INT-02 | D2 | M | BLOCKED | Single writer batched durability and staged duplicate logic |
| LF-M3-03 | P0 | M3-02 | D1 | M | BLOCKED | Linearizable reads, shutdown and cancellation lifecycle |
| LF-M3-04 | P0 | M2-08, M3-03 | D3 | M | BLOCKED | Concurrent consistency + crash group gate |
| LF-INT-03 | P0 | M3-04 | Root | S | BLOCKED | Aggregate sanitizers/CI, engine gate |
| LF-M4-01 | P1 | M1-02 | D3 | S | BLOCKED | Loopback HTTP library choice & bounded transport skeleton |
| LF-M4-02 | P1 | M4-01, INT-03 | D1 | M | BLOCKED | Wire HTTP to same engine, bounded lifecycle |
| LF-M4-03 | P1 | M1-02, M2-07 | D2 | S | BLOCKED | CLI client and portable demo commands |
| LF-M4-05 | P1 | M4-02, M4-03 | D2 | S | BLOCKED | HTTP client with retained identity |
| LF-M4-04 | P0 | M4-02, M4-03, M4-05 | D3 | S | BLOCKED | E2E lost-response, malformed request and loopback tests |
| LF-INT-04 | P1 | M4-04 | Root | S | BLOCKED | Aggregate delivery and native CI gate |
| LF-M5-01 | P2 | M1-01, M1-02 | D2 | S | BLOCKED | Seeded workload generator and percentile collector |
| LF-M5-02 | P2 | M5-01, INT-03 | D1 | M | BLOCKED | SQLite reference runner with parity |
| LF-M5-03 | P2 | M5-01, M4-03, INT-04 | D3 | M | BLOCKED | Ledger benchmark executable |
| LF-M5-04 | P2 | M5-02, M5-03 | D2 | S | BLOCKED | Fair paired measurements and raw evidence |
| LF-M5-05 | P0 | INT-04, M5-04 | D1 | S | BLOCKED | Verified demo docs, report, release limitations |
| LF-INT-05 | P0 | M5-05 | Root + R1/R2 | S | BLOCKED | Final independent audit and release readiness |

`LF-` prefix omitted in dependency cells only for readability. M0 means exact planning baseline plus verified current foundation build; integration tasks do not allow bypassing constituent reviews. M1 and M2 are intentionally parallel after design freeze; M3 queue and M4 transport preparation, M5 workload generation may proceed before full previous milestone integration when their explicit deps are met.

## Dispatch snapshot

| Task | Branch | Base | Current evidence |
|---|---|---|---|
| LF-M1-01 | dot/ledgerforge-domain | 4f5551c | Candidate staged tree 920466c50b871b2f5370e3515c3f2c66ec3dfb3f; developer reports Windows Debug/Release 3/3 tests each, R2 regenerated 3/3 incl allocation failure; R1 pending |
| LF-M2-01 | dot/ledgerforge-wal-codec | 4f5551c | Candidate staged tree 416d5ad0823d7714bbd1f06b939761cb6ed2c1bc; developer reports Windows Debug/Release 7/7 standalone tests, R1/R2 independently passed exact tree. Final private PR #1 HEAD fde22a85e3e6bebdf79df40f42d0e53758507cd3 matches reviewed tree; not integrated. Native Linux/MSVC component matrix pending integration |
| LF-M2-02 | feat/lf-m2-02-durable-file | 4f5551c | Candidate staged tree fee7256cd382c7acc956f81c80c3d564db14e238; developer reports Windows Debug/Release 1/1 native tests; R2 independently passed Release 1/1 incl child contention/Unicode, R1 pending |

Evidence in this dispatch snapshot is provisional until independent reviewers and exact integrated CI verify it. Later progress updates replace this snapshot; do not infer acceptance from the initial board.

## Initial parallel work: independently buildable components

**No shared source edits in first wave.** Each developer creates own isolated worktree based on exact foundation commit, and creates a standalone component CMakeLists under its component source directory, conditional standalone project/test setup (see WORKFLOW). Do not edit root CMakeLists.txt, README, AGENTS, workflows, docs, or another component. No new dependency. Integrator reconciles targets and performs cross-branch checks in LF-INT-01. Initial feature-branch root CI may cover only foundation smoke; it is NOT component validation. Require component-native standalone tests locally and an integration branch/PR with real Linux+Windows tests registered on exact reviewed trees/commits before marking integrated.

### LF-M1-01 — Domain DTO and deterministic reducer (D1)

Scope: `include/ledgerforge/domain/**`, `src/domain/**`, `tests/unit/domain/**`, `tests/property/domain/**`; CMake target `ledgerforge_domain`. Pure domain, no fs, clock, networking or JSON. Require explicit synthetic genesis and treasury account 0, zero opening balances, checked transfer and fixed supply. Use uint64_t IDs/amounts restricted to INT64_MAX and globally immutable nonzero 128-bit request ID represented by 16 bytes. Canonical mutation DTO consists of create/transfer tagged payload, no timestamps or wire strings; canonical equality includes operation tag and all fields. Outcome codes for replay are exactly APPLIED=0, ACCOUNT_EXISTS=1, ACCOUNT_NOT_FOUND=2, INSUFFICIENT_FUNDS=3, BALANCE_OVERFLOW=4. Other statuses not journaled. Expose read-only classification/prepare separate from state application; a rejected/invalid command must never partially mutate balances; all fresh valid business outcomes advance sequence, record canonical payload and terminal result. Caller can stage an entire sequence or mutate hidden state under exclusive lock, not expose staged state. Pure reducer accepts no caller-supplied result that bypasses business validation. Keep exceptions from causing observable partial state; document allocation contract and handle them safely.

Tests: treasury initialization 0/S=INT64_MAX boundaries, invalid out-of-range/zero/self, invalid before dedup, missing accounts priority, insufficient funds, exactly funded transfer, same ID same payload repeat and cross-operation conflict, durable-class rejection unchanged after creating/funding missing accounts, no new seq for transient statuses. Independent naive reference model with fixed random seed checks balances, sequence and outcomes across mixed operations; defensive overflow helper tested without creating impossible valid-state overflow (fixed S prevents it). Novel account cap blocks successful creation only; existing-create rejection/transfer and repeat/conflict remain meaningful. Unique mutation cap excludes genesis; at log capacity no novel terminal outcome, existing valid IDs may still replay/conflict. Document explicit state limits and API signatures for integration.

### LF-M2-01 — CRC32C and checksummed WAL codec (D2)

Scope: `include/ledgerforge/storage/{wal_codec.hpp,crc32c.hpp}`, `src/storage/codec/**`, `tests/unit/wal_codec/**`; target `ledgerforge_wal_codec`. No dependency on domain/state or native file I/O. Typed codec-local disk DTOs and outcome codes mirror exact documented little-endian v1 schema, using byte arrays for IDs, fixed known type payload sizes, explicit shifts/masks, no reinterpret-cast struct serialization. Integrator later owns typed conversion. Encode and decode/inspect one frame; distinguish complete-valid, physically incomplete prefix/need-more and malformed/unsupported, expose consumed size or error reason (absolute offset supplied by scanner; error relative offset optional). Codec checks header CRC/known type/size before trusting payload allocation; trailer magic/CRC; reserved fields and value ranges; no scan for magic or automatic truncation. For incomplete headers verify available magic prefix and complete fields; higher-level scanner checks sequence continuity. Provide deterministic golden fixtures not derived solely from round-trip encoder. CRC vector 123456789, GENESIS/CREATE/TRANSFER bytes, max canonical IDs/amounts, all valid terminal code variants; every partial frame boundary, bad length/version/header checksum/trailer data, full final corruption must fail; malformed full valid-CRC record semantics checked at recovery task. No unbounded allocations.

### LF-M2-02 — Native DurableFile and LedgerLock (D3)

Scope: `include/ledgerforge/storage/{durable_file.hpp,ledger_lock.hpp}`, `src/storage/platform/**`, `tests/unit/durable_file/**`; target `ledgerforge_durable_file`. No higher-level WAL schema. Narrow RAII interface for exclusive new file (fail existing), open existing (never create), read exact or distinguish proven EOF from I/O error (return bytes actually read when partial), write all with explicit offset or documented writer-owned append, size, truncate, sync and close; checked offsets/count/overflow, explicit error identity. Move-only handles, deterministic cleanup; exclusive instance lock held in dedicated lock file for lifetime; do not remove/replace held lock. POSIX fd/flock/fsync and parent directory sync creation support; Win32 HANDLE/CreateFileW/LockFileEx/FlushFileBuffers/SetEndOfFile, Unicode paths. Do not equate std::ostream flush with durable sync. Test unique temp directory: exclusive creation, no accidental create on open, write/read/EOF/truncate/size, Unicode path, sync, second lock rejected incl second process where feasible, RAII release, move behavior and error handling. Document directory creation limits; no process-kill/power-loss claims until integration. Native Windows/Linux CI must execute correct backend; do not treat cross-compilation as runtime validation.

## Subsequent feature tasks (release-blocking acceptance)

### LF-INT-01 — first integration
Root or an explicitly designated integration developer only, scope root CMakeLists + CI/build wiring if needed. Create isolated dot/lf-integration branch and private integration PR against intended base, import three reviewed branches in dependency order, add_subdirectory each, verify target names/no collision, ensure source include visibility and native platform switch. Add CI standalone component matrix for Linux and Windows Debug/Release at exact integration SHA; execute each component CMake+CTest with nonempty registered cases, and aggregate root CTest. First-wave untouched foundation smoke alone is insufficient; report exact matrix build/test names and counts. Review shared mapping contract (same 16 byte ID and outcome numeric codes) with R1/R2 before subsequent implementation, run clean foundation + all component suites. Fix branches, not main, if any gate fails.

### LF-M1-02 — JSON codec + serial in-memory CLI
D1; scope `include/ledgerforge/transport/{command_codec.hpp,response_codec.hpp}`, `src/transport/json/**`, `apps/ledgerctl_memory/**`, `tests/unit/protocol/**`. Parse protocol v1 fixed DTOs, strict UTF-8/duplicate/unknown fields/integer decimal strings/ranges, request IDs exactly lowercase canonical nonzero hex. Encode deterministic status and sequences; freeze get_outcome minimal fields from PROTOCOL example (no optional payload in v1 initial interface), unsupported version policy: malformed v field -> INVALID_REQUEST, well-formed integer !=1 -> UNSUPPORTED_VERSION before op schema. Evaluate maintained JSON library, propose pinned version/license, never hand-roll general JSON; tests of duplicate keys and limits must work even when dependency defaults silently accept them. Pure codec and stream host with max 8KiB LF and stdout one result per input, logs stderr. In-memory CLI is explicitly non-durable; no false APPLIED durability claim in non-durable mode. Verify CLI end-to-end including malformed line recovery and oversize discard with bounded memory.

### LF-M2-03 — journal lifecycle/append
D2; `include/ledgerforge/storage/journal.hpp`, `src/storage/journal/**`, `tests/unit/journal/**`. Own file + lock lifecycle; explicit init refuses existing; ensure directory sync of newly created POSIX metadata, valid genesis and initial flush; open existing never reinitialize. Append encoded frame batch at recorded checked offset, track size, prepare all buffers and bounds before write, propagate uncertain failures. Separate append and sync callable; never claim commit at append. Freeze dependency-injection seam here: a narrow testable file-ops interface sufficient for read_exact(offset, span)->bytes_read/eof, write_all(offset, bytes), size, truncate and sync, with native implementation forwarding reviewed DurableFile, distinct from exclusive LedgerLock. Document exceptions/read EOF contract; no test-only behavior exposed through production APIs. Scanner and coordinator may inject this seam, not invent incompatible interfaces. R1/R2 preapprove exact seam before downstream adapter task. Test genesis/offset count, exact byte cap including generated frame/trailer, caps prevent writes, no second writer, reopen fail if absent, old ledger untouched by init attempt. Fresh initialization after abandoned directory requires explicit different directory; no auto-overwrite.

### LF-M2-04 — strict recovery scanner and typed bridge
D3; `include/ledgerforge/storage/recovery.hpp`, `src/storage/recovery/**`, `tests/unit/recovery/**`. Scan from valid genesis through exact sequence; map codec-local DTO to canonical domain DTO and recompute each outcome, require exact result and first unique ID. Enforce counts and file size before allocation; repeat/conflict in WAL impossible, fail. Distinguish proven physical EOF from short read error; only validated incomplete final frame after valid genesis may be truncated from last valid offset. Complete corrupt frame and invalid header fail closed, including last record with wrong CRC. After scan/truncate, sync before serving, including a clean reopen. Use the reviewed fault adapter from LF-M2-06 to force truncation and unconditional startup sync failures; all startup failures deny service. Validate final supply, account/record counts and expected sequence. Errors report offset and category; tests truncate every final byte, complete last/interior crc corruption, seq gap/repeat, invalid genesis, malformed semantic valid-CRC rejection, wrong recorded outcome, read error and configured limit mismatch refuse startup. Never repair outside precise rule.

### LF-M2-05 — synchronous durable command coordinator
D1; `include/ledgerforge/engine/serial_ledger.hpp`, `src/engine/serial/**`, `tests/integration/serial/**`. Integrate reducer + append/sync + recovery and domain response. Prepare fresh decision, reserve cap before append, persist and sync before publishing state / replying; duplicates no WAL and no redundant sync; conflict no frame. Business rejections persisted; capacity after dedup but before fresh acceptance. Retain all confirmed outcomes. Any unknown write/sync exception poisons instance (fail stop), reads/success disabled; close and recover explicitly. Verify one durable fresh request, insufficient then funding then retry unchanged, same ID different op conflict, stop before cap, restart sequence state, sync count one per fresh record, recovery failure no operations. Use already reviewed file-ops seam from LF-M2-03 and fault adapter LF-M2-06. Do not invent a separate injection API; demonstrate the actual serial coordinator can reach injected append and sync failures, and use LF-M2-09 to gate fail-stop acceptance.

### LF-M2-06 — deterministic fault boundary
D2; `tests/support/fault_file/**`, `tests/integration/faults/**`. Implement reusable test-only fault adapter for the frozen LF-M2-03 file-ops seam, scripted partial write/read, errors vs EOF, zero write, append/sync/truncate failures and event trace. No production fault flag/network endpoint. Verify adapter outcomes itself with deterministic scripts; it cannot yet prove coordinator publishing or response behavior. Scanner LF-M2-04 and coordinator LF-M2-05 consume this seam; actual fail-stop proof is LF-M2-09.

### LF-M2-07 — durable JSON-lines host
D3; `apps/ledgerd/**`, `tests/integration/cli/**`. Add executable commands `init --data-dir --supply` and `serve --data-dir` using real sync coordinator, canonical JSON-lines. Explicit init/open exit codes, startup failure surfaces, no secrets. Test via subprocess and real temp dir: init, create/fund/transfer, read, reject, restart then duplicate response same sequence, corrupt startup error and no output mutation. Don't call in-memory path through durable entry point.

### LF-M2-09 — integrated serial fail-stop fault gate
D2; `tests/integration/serial_fault_gate/**`. Drive real serial coordinator and startup scanner using LF-M2-06 adapter and frozen journal seam. Script before-write failure, partial frame and failed sync; assert no terminal success/rejection/duplicate/conflict referencing uncertain state escapes, no staged state visible to readers, instance refuses any subsequent read/write until reopen. Reopen safely recovers complete valid prefix or rejects corruption, truncation failure/startup sync failure denies service. Compare observed prior acknowledgments and retry result to reference model; verify actual coordinator trace (not only mocked adapter). Failures are P0 fixes. This gate must pass before LF-INT-02.

### LF-INT-02 — serial durable integration gate
Root, shared root CMake integration, independent R1/R2 verify exact aggregate commit. Native CTest unit/integration suites run serial durable CLI, domain/replay/fault behavior including actual LF-M2-09 fail-stop evidence. Mock adapter tests alone are insufficient. Any failure fixes on affected branch independent review. No durable claim beyond OS flush contract. Native Debug and Release both execute newly registered CTest suites (verify test names/counts; smoke only is insufficient).

### LF-M2-08 — process-kill harness
D3; `tests/crash/serial/**`, `tests/support/process/**`. Parent tracks observed complete acknowledgments; child process killed abruptly at scripted boundaries (test-only harness, no public API), reopen actual WAL. Compare all acknowledged terminal results and balances, complete unacknowledged prefix allowed, repeated logical IDs converge exactly once. Native Linux SIGKILL and Windows TerminateProcess. Mandatory deterministic parent-controlled barriers before append; after actual native partial header, payload or trailer writes; after complete record append and before sync; after sync; after publication; before response and after observed response. Test-only fixture/host hooks wrap actual native file writes and synchronization; parent kills paused child rather than calling graceful shutdown; no production flag. The parent records observed acknowledgments before kill and verifies all on reopen. Repeated seeded random schedules across the same boundaries; preserve exact seed and event trace. Split into focused subtasks if implementation exceeds a single reviewable change, but LF-M2-08 cannot pass until every listed boundary is proved. Distinguish process-kill from power cut; don't require no unacknowledged commits. Preserve seed/report, no production dirs.

### LF-M3-01 — bounded admission queue
D1; `include/ledgerforge/engine/admission_queue.hpp`, `src/engine/queue/**`, `tests/unit/admission_queue/**`. Move-owned immutable jobs and promises; fixed max outstanding queue and in-flight job/promise memory (separate capacity for batch collection), FIFO order; no unbounded condition-variable waits on overload, BUSY not executing; signal stop, drain policy, safe cancellation completion. Use condition variables; no busy wait/detached thread. Tests capacity, multiple producers, wakeups, no lost notifications, close while submit, FIFO and destructor RAII.

### LF-M3-02 — batched single writer commit
D2; `include/ledgerforge/engine/group_commit.hpp`, `src/engine/group_commit/**`, `tests/integration/group_commit/**`. Dequeue ordered group, max 64 fresh unique records/default <=1ms collect wait with independent bound on ALL dequeued jobs including duplicates/conflicts and in-flight promise count; stage domain decisions against earlier jobs, including duplicate/conflict depending on unstaged result. Hard caps known before writes; encode records/reserve before appending, no public state while staged. Sync once per nonempty group, never early response; all duplicates/conflicts referencing staged entries wait for barrier. No sync for duplicate-only committed group. Fail-stop latch if uncertain append/sync/exception; no readers admitted to dirty state. Test interleaved accepted/rejected/duplicate/conflicting jobs, scripted failure and event timeline, flush count by group, full caps and partial write recovery prefix.

### LF-M3-03 — consistent reads and shutdown
D1; `include/ledgerforge/engine/ledger_engine.hpp`, `src/engine/runtime/**`, `tests/integration/engine_runtime/**`. Wrap admission and group worker with read-only facade, shared lock and lifecycle. get_account/outcome/status expose committed snapshot sequence under lock, readers may observe before/after entire group, never partial transfer. Writer fatal latch checked under reader lock before accessing state. Stop accepting, drain queued jobs with bounded grace, join worker; a native sync may block indefinitely so never claim finite join deadline or detach/unsafe timed termination. Operator-forced OS process kill is separate abrupt case; client timeout/disconnect ambiguous, not rollback. Ensure POSIX/Windows shutdown behavior without detached threads or deadlocks. Deterministic barrier tests reader during pre-sync staging, post-ack read monotonic visibility, shutdown with pending jobs, failed flush cannot expose staged state, safe cancellation. Preserve serial coordinator as reference path or facade; no divergent ledger semantics.

### LF-M3-04 — concurrent consistency and group crash gate
D3; `tests/property/concurrency/**`, `tests/crash/group/**`. Independent reference model checks terminal history sorted by seq; multi-thread hotspot transfers, mixed repeats/conflicts, reader monotonicity and checked sum. Barrier-driven pre/post-sync child kill with groups, reconcile complete confirmed decisions and unknown unconfirmed prefix. Repeat seeds, log diagnostics; TSAN Linux (separate ASan/UBSan) where supported, Windows native tests. Defect reports become tasks, not silent weakening.

### LF-INT-03 — complete engine integration
Root only shared CMake/CI aggregate. Verify all P0 gates and native Linux/Windows tests, separate sanitizer jobs, real CLI and group crash evidence. Fail stop and exact outcomes required before HTTP use.

### LF-M4-01 — HTTP transport skeleton/library
D3; `include/ledgerforge/transport/http_listener.hpp`, `src/transport/http/**`, `tests/unit/http/**`. Evaluate reviewed HTTP library (pin/license/dependency and build compatibility; R1/R2 approval before adoption), implement local listener restricted 127.0.0.1 and reject external bind, bounded 64 connections, 8 KiB request body/header, deadlines, one request per connection. No general handwritten HTTP; reject unsupported streaming/pipeline/chunked and wrong content type. Tests real loopback sockets and limits, cancellation handles, no public listener. Placeholder handler does not report implemented finances; wiring next.

### LF-M4-02 — HTTP to real engine
D1; `src/transport/http_command/**`, `apps/ledgerd/http/**`, existing ledgerd entry-point/dispatch only as explicitly coordinated, `tests/integration/http_engine/**`. POST /v1/command uses identical DTO validation, engine admission/results and response mapping (200 terminal, 400 invalid/version, 503 busy/unavailable, 507 capacity, 413 oversized). Ensure disconnect/timeouts never convert unknown outcome to rollback; close sessions on fatal I/O. Native concurrent clients, valid and malformed requests, queue backpressure, shutdown and duplicate result after restart; verify no alternate funds mutation path.

### LF-M4-03 — client and demonstration
D2; `apps/ledgerctl/**`, `examples/local_demo/**`, `tests/integration/client/**`. Utility can generate/retain request IDs, send/read via JSON-lines, use exact canonical payload on retry, query outcomes. Deterministic create/fund/transfer/rejected CLI demo in temp ledger, no network external. Document invocation and results in local demo README. Do not claim HTTP support until LF-M4-05. Client never silently generates new logical ID after timeout.

### LF-M4-05 — HTTP client with retained identity
D2; `apps/ledgerctl/http/**` and existing ledgerctl dispatch as explicitly coordinated, `tests/integration/http_client/**`. Requires completed LF-M4-02 HTTP server and LF-M4-03 CLI identity utility. Use reviewed HTTP client library/dependency and loopback endpoint only; same request ID and payload on retry, no automatic new ID after timeout or disconnect. Test against real server: valid terminal result, status mapping, lost response/retry, durable rejection repeat and no second debit. Both CLI and HTTP client behavior is mandatory dependency of full E2E task.

### LF-M4-04 — transport E2E gate
D3; `tests/integration/e2e/**`. Drive real init→serve→client→kill/restart; intentionally lose response after durable flush then retry same ID, no second debit. Test oversized/partial malformed request cannot affect ledger, listener loopback only, unsupported version, timeout/backpressure, disconnect resource cleanup under concurrency. Compare HTTP and CLI outcomes/seq, retry lost response and rejection. Process-kill claims only.

### LF-INT-04 — delivery integration
Root shared CMake/CI only, exact branch aggregate native suites, both reviewers verify CLI and HTTP entrypoints with documented demo, no API exposed outside loopback. No merge on failed checks.

### LF-M5-01 — seeded workload and reporting utilities
D2; `include/ledgerforge/bench/workload.hpp`, `src/bench/workload/**`, `tests/unit/bench/**`. Deterministic synthetic command trace with accounts/treasury funding, controlled read/write/reject/duplicate/hotspot mix; stable seeds and expected classifications. Collect latency distribution robust percentile definition, attempted/applied/terminal/error counts, per-operation results and metadata, raw CSV/JSON; unit edge tests empty/single samples, percentile monotonicity, deterministic replay, sequence. No invented measurements or performance goal.

### LF-M5-02 — SQLite semantics-equivalent baseline
D1; `benchmarks/sqlite/**`, `tests/integration/sqlite_baseline/**`. Pin/verify dependency and license; one DB transaction per same-size group, integer amounts, durable idempotency/rejection with exact canonical payload and seq. PRAGMA journal_mode=WAL, synchronous=FULL verified after opening every connection, identical workload, one writer and comparable batch policies, no unsafe comparison. Tests reference same synthetic domain trace, duplicates/conflicts/limits and rejected identity, reopen; baseline errors/flush claims accurately documented. If inability to match semantics, report mismatch and do not claim relative speed.

### LF-M5-03 — LedgerForge benchmark runner
D3; `apps/ledgerbench/**`, `benchmarks/ledgerforge/**`, `tests/integration/bench_smoke/**`. Run same workload, batch size and producer counts, collect latency end-to-end, throughput attempts/applied, flush count, errors, disk growth, RSS (qualified platform metrics), recovery time, observed seq. Warm-up/reset separate synthetic temp dirs; tests short reproducible runs, injected failure expressed as error. Include I/O guard, no accidental writes outside test output.

### LF-M5-04 — paired benchmark measurements
D2; `benchmarks/results/**`, `benchmarks/README.md`. Same hardware/OS/filesystem/compiler/versions, repeated runs and same seeds/size/sync policy; compare group sizes 1/8/32/64 and producers with workload mix. Record raw results and exact commands/SHA including limitations, not charts alone. No benchmark fabricated; if some stats cannot be measured, label missing with reason; guard repository artifact size. Verify scripts reproducible, R1/R2 inspect baseline parity and statistics.

### LF-M5-05 — verified product demonstration and report
D1; root README, demo instructions in `docs/DEMO.md`, `docs/RESULTS.md`; coordinate planner to avoid overlap. Summarize actual artifacts and limitations, quickstart on Linux and Windows, durable lost-response demo and benchmark reproduction. Do not assert unresolved features or production certification. Recheck all links and commands on exact code commit. No dataset, funds, credentials, or public deployment.

### LF-INT-05 — independent final gate
Root + reviewers, inspect combined changes, all P0 tasks integrated and evidence complete; native Linux and Windows CI, domain/property/codec/recovery/fault/crash/concurrency/transport tests and reproducible benchmark proof. Record exact candidate commit and unresolved items. A broken or unverified requirement blocks release or must be explicitly classified as deferred non-MVP scope by root and owner; not silently declared done. No public visibility change/license/release without separate authorization.

## Planning correction records

- LF-FIX-M2-06-R1-01 and LF-FIX-M2-06-R2-01 (MAJOR): fault adapter/engine circular dependency; freeze file-ops seam M2-03, M2-06 adapter-only, M2-04/M2-05 depend on adapter, actual integrated no-ack/no-publish tests M2-09 before INT-02. Revised plan in REVIEW.
- LF-FIX-M4-03-R1-01 (MAJOR): missing HTTP client dependency; separate M4-05 HTTP client after actual server and CLI client, required at E2E M4-04. Revised plan in REVIEW.
- LF-FIX-M2-08-R2-01 (MAJOR): limited process-kill boundaries; explicit full set of deterministic native partial-write/sync/publication/response barriers and random schedules. Revised plan in REVIEW.
- R1 MINOR codec wording: scanner supplies absolute offset; relative offset optional. R2 MINOR and root integration gate: component matrix, reviewed diff/commit and exact branch coverage. Revised plan in REVIEW.

## Fix tasks

Reviewers create IDs `LF-FIX-<original ID>-<R1|R2>-NN` (example LF-FIX-M2-04-R1-01), state FIX; include exact file/line or failed test, violated contract, reproducible steps, expected behavior, scope and severity. The originating feature owner implements fix in same isolated branch, reruns relevant tests, sends revised diff to both reviewers. Planner adds dependency edges if changes cross components; root assigns new tasks rather than letting an agent edit others' branches. Do not close parent task until all blockers verified and exact final diff approved by both reviewers. See [WORKFLOW.md](WORKFLOW.md).
