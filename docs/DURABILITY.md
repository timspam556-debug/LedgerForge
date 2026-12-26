# WAL, durable acknowledgment and crash recovery

**Design contract for v1.** A write-ahead append-only file is the only persistent ledger state. Rebuilt in-memory account/request state is a cache, not authoritative disk state. Database-style compaction and snapshots are explicitly deferred until the initial log/recovery path is proven.

## File ownership and initialization

A ledger directory contains a dedicated lock file and `ledger.wal`. Acquire one exclusive process lock (POSIX flock on dedicated file; Win32 exclusive lock via LockFileEx or equivalent) for whole lifecycle before checking/opening WAL, never permit a second writer, never replace/unlink the lock while held. Use local regular-file paths only, no network FS guarantees. Explicit init uses exclusive creation, creates genesis record seq=0, syncs file; on POSIX also sync parent directory after new WAL/lock and newly created ledger directory in its parent. On Windows flush file handle via FlushFileBuffers, document platform caveat for directory-entry creation and power-loss durability; normal open requires pre-created initialized directory and valid genesis. Process-kill test initialization separately; no claim of Windows directory metadata durability after sudden power loss. Failed init never auto-overwrites partially created files; operator can create separate fresh directory explicitly. Expose active lock and recovery failures clearly.

## Explicit record encoding

All integers little-endian unsigned binary, irrespective of CPU; identifiers bytes in written hex order. Never cast native structs to disk. Fixed header 24 bytes:

| offset | bytes | field |
|---:|---:|---|
| 0 | 4 | ASCII LFW1 |
| 4 | 2 | format version, 1 |
| 6 | 2 | record type, 1 GENESIS / 2 CREATE / 3 TRANSFER |
| 8 | 4 | payload_len |
| 12 | 8 | seq, 0..INT64_MAX |
| 20 | 4 | CRC32C over bytes 0..19 |

Then exactly payload_len bytes and 8-byte trailer: uint32 CRC32C of complete 24-byte header plus payload, then ASCII END1. CRC32C Castagnoli reflected polynomial 0x82F63B78, init all-ones/final XOR all-ones; check vector ASCII "123456789" equals 0xE3069283. No compression/encryption/padding. Enforce payload length per known type before allocation; cap any frame at 256 bytes. Payload schemas:

- GENESIS, exactly 8 bytes: supply uint64 (0 < supply <= INT64_MAX). Must be only seq=0, treasury ID=0 implicit.
- CREATE, exactly 28 bytes: request_id 16 raw bytes, outcome uint16, reserved uint16 zero, account_id uint64.
- TRANSFER, exactly 44 bytes: request_id 16 raw bytes, outcome uint16, reserved uint16 zero, from uint64, to uint64, amount uint64.
- Outcome codes 0 APPLIED, 1 ACCOUNT_EXISTS, 2 ACCOUNT_NOT_FOUND, 3 INSUFFICIENT_FUNDS, 4 BALANCE_OVERFLOW. Validate outcome applicable to operation, business logic and previous state. No record for malformed request, conflict, overload, lookup, identical replay.

Mutations seq starts 1 and increases exactly 1 per unique durable terminal decision; both successful and rejected business outcomes recorded. Transfer successes contain the complete two-entry effect in a single frame, so torn debit/credit pair cannot replay partially. Rejected frames store the original canonical payload and exact terminal status; retries do not rerun it against changed balances.

## Acknowledgment sequence

1. Under exclusive lock, validate and stage fresh decisions in queue order, buffer complete frames and prepare all required state changes. Duplicate/conflict response references prior outcome/sequence; no frame. Do not publish staged state.
2. Append complete frames using robust write-all loop handling partial writes, EINTR where defined, zero-length write error and offsets checked. Append is exclusively owned by writer.
3. Flush once per nonempty group using fsync on Linux/POSIX (or equivalent documented durable flush), FlushFileBuffers on Windows. Do not use stream.flush alone as durable sync. No ack before success. If any I/O or internal exception after append starts, stop serving/terminate; never publish uncertain staged state or claim rollback.
4. Publish under state lock, then release and fulfill all corresponding promises. Crash after successful flush but before response leaves committed records recovered; retry returns original result. Sync success relies on storage device/filesystem honoring flush, not a proof of hardware behavior.

A group is not one atomic multi-request transaction. Each record is a separate transaction. Before ack, crash can leave complete valid prefix of a group; those records recover and remain committed, even if caller saw no response. Acknowledged unique decisions always survive supported recovery assumptions. Group commit reduces flush calls, not durability contract.

## Startup scan

- Open existing WAL read/write only after locking. Scan from offset 0 with checked lengths. Require valid complete genesis; otherwise fail closed (including torn genesis and empty file). Maintain last_valid_offset, expected seq, previous state; validate all lengths, magic/version, both CRCs and trailer, reserved fields, ID/payload canonicality, sequence, no repeated IDs, applicable outcome. Recompute domain decision in prior state and compare persisted outcome; then apply only APPLIED and record dedup for all outcomes.
- If EOF exactly at frame boundary, clean end. If final header is incomplete (1..23 bytes) after valid genesis, or complete *valid* header with exact known length but EOF before payload/trailer ends, classify as torn physical tail. Require available magic-prefix match and validate any complete version, type, length, or sequence field against its v1 constraints; otherwise fail closed. Truncate only from last_valid_offset and sync resulting length before serving. Treat a short read due to I/O error differently from proven physical EOF. No truncation of full invalid frames. CRC mismatch on complete final record, invalid complete header, malformed data, unsupported version, unexpected sequence, arithmetic or replay invariant failure, and interior corruption all fail closed; never search for next magic, silently skip, or reset. Trailing short fragments can be benign torn writes or corruption; document limit and preserve an offline copy before operator forensic work. CRC detects accidental corruption, not malicious tampering.
- After valid scan/repair, sync file before serving so any complete but previously unsynced records found by process-kill recovery are made durable before clients get replay acknowledgments. If truncation or sync fails, fail to start. Acquire state only after recovery succeeds and check sum balances equals supply.
- Recovery bound: reject WAL > configured max; reject excess valid account/request counts or inconsistent configured max; never trim valid history to fit. Sequence wrap prohibited. Stop appends before caps. Startup must report offset and reason on corruption without logging secrets; no implicit destructive repair other than specifically permitted torn tail.

## Platform boundary and limitations

Define DurableFile interface for open-existing/create-new, read_exact-or-EOF, write_all, size, truncate, sync, close; process lock separate. POSIX adapter uses RAII fd, explicit error codes, seek/write or pwrite exact offset and fsync. Win32 uses RAII HANDLE, CreateFileW, ReadFile/WriteFile checked byte counts, SetFilePointerEx+SetEndOfFile to truncate, FlushFileBuffers; no buffered std::fstream acknowledgment assumption. Unit fault adapter allows scripted short writes, EOF, failures before/after append and sync; production adapters cannot suppress flush failures.

Process-kill testing (SIGKILL on Linux/TerminateProcess on Windows) validates recovery of bytes in kernel page cache; it is not a power-cut test. Report OS/filesystem/drive/cache assumptions and test type. No protection from storage lying about flush, media destruction, malicious filesystem modification, rollback to old copies or multi-node loss. Keep real funds out of scope.

## Verified recovery walkthrough

At [tested revision 4d572852](https://github.com/timspam556-debug/LedgerForge/commit/4d5728529b09f07966ddd79deb0b22eaa62d72ca), the actual [cross-interface test](../tests/integration/e2e/test_e2e.py) creates a synthetic supply of 1,000 (treasury 900, account 7 balance 100 at seq=2), sends a transfer of 25 from account 7 to treasury with ID 3, receives the actual terminal reply inside a relay but drops it before the client sees it, then hard-kills the HTTP process. Reopening through the serial executable finds seq=3, treasury 925/account 7 balance 75. Retrying ID 3 returns the original APPLIED receipt with `replayed=true` without appending another WAL frame. A different payload at that ID returns ID_CONFLICT; a subsequent new ID 5 transfer succeeds. The test verifies both balances, unchanged supply and exact WAL bytes after subsequent reopens.

Follow the real code: [ConcurrentLedger::run](../src/engine/concurrent/concurrent_ledger.cpp) collects bounded FIFO jobs and holds the state gate while [SerialLedger::submit_group](../src/engine/serial/serial_ledger.cpp) stages decisions privately. [Journal::append and Journal::sync](../src/storage/journal/journal.cpp) append complete frames and invoke the durability barrier; only afterwards are waiting promises completed. [RecoveryScanner::recover](../src/storage/recovery/recovery.cpp) validates, replays, repairs permitted tails and invokes the startup barrier before serving.

| Interruption boundary | Admissible recovery / safe client action | Existing executable evidence |
|---|---|---|
| Before first WAL write | No new durable receipt; retry original ID. | `serial_crash_process_deterministic`: before_write |
| Partial header, payload or trailer | Valid prior prefix remains; provably incomplete canonical tail truncated and synced; same ID retry. | `recovery.truncations`, deterministic header/payload/trailer |
| Complete write, before successful sync | Outcome unknown; under process kill the tested complete frame survives, but a power interruption could lose unsynced bytes. Reopen validates and replays into private state, then syncs before serving; same ID retry. | deterministic full_write |
| Successful native sync, before client sees reply | Committed decision survives supported persistence assumptions; retry returns original result, does not debit twice. | deterministic native_sync / published / before_response; `e2e.cross_interface` |
| After client receives terminal reply | Receipt must survive process restart and return the same sequence and outcome. | deterministic after_response |
| Complete invalid frame / corrupted interior | Fail startup without truncation, skip or reset; operator investigates an offline copy. | `recovery.corruption` |

The [deterministic harness](../tests/crash/serial/test_crash_serial.py) covers 18 process-kill cases (nine stages, applied and rejected), and [native recovery tests](../tests/unit/recovery/recovery_tests.cpp) exercise all final-frame truncation boundaries and complete corruption. The [Linux Release CI log](https://github.com/timspam556-debug/LedgerForge/actions/runs/51970667423/job/160684606494) passed these named entries and `e2e.cross_interface` at the exact tested SHA (88/88). Windows aggregate profiles also passed. These tests are not physical power-cut experiments; loss or partial persistence of unsynced bytes on a power interruption is not excluded.

Reproduce from a fresh checkout with the README CMake configuration/build, then:

```sh
ctest --test-dir build -C Release --output-on-failure --no-tests=error -R '^(e2e\.cross_interface|serial_crash_process_deterministic|recovery\.(truncations|corruption))$'
```

## References (design precedents, not copied implementations)

- https://docs.tigerbeetle.com/coding/reliable-transaction-submission/ — reliable submission and retry identity.
- https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-flushfilebuffers — durable file flush API and platform limitations.