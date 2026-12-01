# LedgerForge architecture (v0.1 design)

**Status:** design, not an implemented or certified financial product. LedgerForge is a single-node, educational C++20 ledger using synthetic funds only. Its value is correctness under concurrent clients and process failure, then measurable performance, not a banking UI.

## Goals and boundaries

- Implement accounting, sequencing, persistence, idempotency, recovery and the concurrency mechanism ourselves in C++20. Use standard library and small platform adapters; do not make SQLite the engine. A SQLite executable is a benchmark reference only.
- Cross-platform Linux and Windows; local disk and loopback clients only; no external payment integration, real funds, multi-currency, interest, exchange, network authentication, replication, WAL compaction or distributed transaction protocol in MVP.
- Claims are limited to what tests show: process termination recovery and durable acknowledgment under functioning filesystem/storage flush semantics. Never claim enterprise-grade or power-loss immunity.

## Domain model and invariants

A ledger is a single currency in integral minor units; use uint64_t balances restricted to [0, INT64_MAX], checked arithmetic, no floating-point. Initialization creates account 0 (treasury) with explicit synthetic supply S (0 < S <= INT64_MAX) and no other account. An opening genesis record is immutable. New user accounts have zero balance, IDs 1..INT64_MAX; no implicit credit or overdraft. To fund a new account transfer from treasury, which is an ordinary debit-capable account. Transfers back to treasury also allowed. There is no mint/burn command. All operations use canonical numeric IDs, not user names.

Mutations are create_account(request_id, account_id), transfer(request_id, from, to, amount). Reads are get_account, get_outcome, get_status. Transfer amount >0, distinct endpoints, both accounts exist, sufficient source funds, destination addition checked. Each applied transfer creates two equal and opposite entries (debit/credit) in the one immutable successful record. Rejection changes no balance. Every account nonnegative; all balances sum to S; one logical request produces at most one applied mutation. IDs immutable and globally unique across mutation types. Same request ID plus identical normalized payload returns the original terminal outcome and commit sequence, even after restart. Same ID plus different mutation/payload returns conflict with no new mutation. Durable business rejections are replayed unchanged even if circumstances later change; a caller wanting to retry a rejected business operation must use a new ID.

| Outcome | Meaning |
|---|---|
| APPLIED | New account or transfer committed |
| ACCOUNT_EXISTS | Create account already present |
| ACCOUNT_NOT_FOUND | Either transfer account missing |
| INSUFFICIENT_FUNDS | Source cannot cover amount |
| BALANCE_OVERFLOW | Checked arithmetic fails (defensive invariant) |
| ID_CONFLICT | ID already exists with different canonical payload; no new record |
| INVALID_REQUEST / BUSY / CAPACITY / UNAVAILABLE | Non-terminal request-level errors, no durable outcome |

Validation order on new valid canonical mutations: create existing account -> ACCOUNT_EXISTS; transfer missing endpoint -> ACCOUNT_NOT_FOUND; source insufficient -> INSUFFICIENT_FUNDS; destination overflow -> BALANCE_OVERFLOW; otherwise APPLIED. Syntax/type, ID range and zero amount/self-transfer errors are INVALID_REQUEST, before durable admission. ID_CONFLICT resolved against already admitted ID before checking business state; malformed requests are always INVALID_REQUEST before dedup. Finite capacity is an explicit operational limit, never a business rejection. Amounts and account IDs are validated before signed conversion.

## Layers and dependency direction

```text
CLI / load generator ---> loopback HTTP adapter (later milestone)
                                |
                         request validation
                                |
                   bounded mutation admission queue
                                |
                  single writer + batch commit coordinator
                   |                     |
                   v                     v
            deterministic domain state   WAL codec + DurableFile
       (accounts, requests, outcomes)   (POSIX / Win32 adapters)
                   ^
                   |
             reader facade
          (shared state lock)
```

- domain: pure deterministic state transition; no networking or clock; request/outcome types, account and balance maps, business validation. Replay uses same domain logic and confirms recorded result.
- storage: explicit byte encoding, CRC32C, append, fsync/FlushFileBuffers, file ownership lock, startup recovery. Never serialize native structs/padding or assume host endianness.
- engine: lifecycle, bounded writer queue and durable batch commit, admission and idempotency, no external server concerns.
- transport: bounded JSON lines CLI first, optional HTTP/1.1 loopback adapter; JSON parser and network I/O may use reviewed dependencies, not domain logic. The normative DTO and semantics are in [PROTOCOL.md](PROTOCOL.md).
- tools: deterministic workload generator, reconciler, crash harness, SQLite baseline; no production data.
- proposed tree: `include/ledgerforge/{domain,storage,engine,transport}/`, `src/{domain,storage,engine,transport}/`, `apps/{ledgerd,ledgerctl,ledgerbench}/`, `tests/{unit,property,integration,crash}/`, `benchmarks/`, `docs/`. Prefer stable interfaces, testable platform boundary and separate commits per subsystem.

## Concurrency and visibility

One writer owns business-state transitions and WAL append order. Frontends perform bounded parsing, then enqueue valid mutation jobs; enqueue is not acceptance. Default writer capacity 1,024 jobs, max batch 64 unique records (or 1 ms collection wait), configurable downward/upward to documented bounded maxima. A job owns its immutable payload and completion promise. Backpressure returns BUSY without blocking indefinitely, dropping acknowledged work, or allocating unbounded tasks. Reader requests can bypass the mutation queue and take shared state lock. No lock-free machinery initially.

Writer dequeues FIFO. Under exclusive state lock, classify each job against current plus preceding staged state. Stage mutation outcomes and mutations in-place under lock (or a small delta overlay; never copy entire ledger each time); readers cannot observe staged changes. Only fresh request IDs emit records. Identical repeated jobs in the same group wait for the corresponding fresh record's durability; conflicts involving staged IDs also cannot escape before durability. Ensure allocations and bounds checked and prepare encoded records before beginning append. Append frames in order, flush once if group has fresh records. Publish by allowing reads after successful flush; resolve promises only after publication. Duplicate-only groups need no disk sync if referring only to already committed state. Queue order supplies serialization order among mutating operations. Every get_account/get_outcome observes a complete committed group under shared mutex, linearizes during lookup, and sees all mutations whose successful response preceded that read. A concurrent read may see state before or after a whole batch; not an intermediate pair of entries. Mutation logical sequence is the order in WAL within the group; no reply issued before flush.

Any ambiguous failure after beginning a WAL write or sync (including allocation/exception after write or timeout with unknown result) is fatal: disable admission and reader access, abort process or close all sessions, never rollback then keep serving. The writer must not unlock staged state and let readers see it after failed flush; either immediate process exit or a fatal latch checked under lock before every subsequent read. Previously acknowledged work is reconciled from disk. Mutations with no terminal response are unknown and their clients retry identical ID/payload after restart. Successful flush with lost response is a normal case. Read/write response ordering isn't globally synchronized beyond these linearization points.

Shutdown: stop accepting, drain queued jobs with bounded shutdown grace period, complete durable group, join writer, close WAL/unlock. On abrupt forced stop, queued/in-flight unacknowledged jobs have unknown/no effects; client retries same ID. No background detached tasks. No timed thread termination and no silent commit failure.

## Operational envelope

Default demo max 100,000 accounts, 1,000,000 unique mutation records (includes durable rejections), 256 MiB WAL, 64 concurrent connections, 8 KiB request body/line. These limits are configurable but enforced at admission/write boundaries; all defaults include treasury account and genesis within applicable counts. Reserve before append; replay validates declared format and limits from configuration, refuses undersized configuration rather than discarding records. At capacity, existing IDs remain readable/replayable. No arbitrary user-controlled disk paths over transport. Data directory per instance, local fixed path supplied at process startup; reject path traversal through API by having no path fields. Bind loopback only; do not expose unauthenticated service to outside hosts.

## Performance philosophy

Start with serial domain tests, then durable synchronous one-record writes, then bounded writer/group commit, then network, then optimize based on profiling. Prefer simple single-node correctness over premature atomics/sharding; report honest throughput and p50/p95/p99 latency with hardware, OS, compiler, workload seed, sync policy and all attempted outcomes. See [VALIDATION.md](VALIDATION.md).
