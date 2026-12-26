# LedgerForge v1 protocol

**Design contract**, no implementation yet. Domain semantics: [ARCHITECTURE.md](ARCHITECTURE.md). On-disk format: [DURABILITY.md](DURABILITY.md).

## Request schema

JSON object, UTF-8 encoded; no duplicate keys, unknown fields, fractional/exponent numbers or loose coercion. To avoid IEEE-754 precision loss, account_id, from, to, amount, balance and commit_seq are canonical unsigned decimal strings without leading zeros (except "0"), range 0..9223372036854775807 for v1. Sequence range same. Protocol version is JSON integer 1. Mutation request_id is exactly 32 lowercase hex characters (128 bits), not all zero; lexical representation maps directly to 16 bytes, no UUID byte swaps. Compare structured fields, not source JSON text/whitespace/order. Client generates ID once per logical request and saves it until terminal outcome. Only IDs from synthetic data, no user/account identity info.

| op | extra fields beyond v and op |
|---|---|
| create_account | request_id, account_id (nonzero) |
| transfer | request_id, from, to, amount (positive; from != to) |
| get_account | account_id (treasury 0 allowed) |
| get_outcome | request_id |
| get_status | none |

```json
{"v":1,"op":"create_account","request_id":"b7bb76e7b937cf4d8c2f47fe018a6c45","account_id":"42"}
{"v":1,"op":"transfer","request_id":"c64bd74b70f4437f946c2aefe7fee8e1","from":"0","to":"42","amount":"12000"}
{"v":1,"op":"get_account","account_id":"42"}
{"v":1,"op":"get_outcome","request_id":"c64bd74b70f4437f946c2aefe7fee8e1"}
```

## Responses

Successful terminal new or repeated mutation:
```json
{"v":1,"status":"APPLIED","request_id":"c64bd74b70f4437f946c2aefe7fee8e1","commit_seq":"2","replayed":false}
```
A business rejection has the same fields and a status from ACCOUNT_EXISTS, ACCOUNT_NOT_FOUND, INSUFFICIENT_FUNDS, BALANCE_OVERFLOW; it is terminal and durable. For repeat, replayed=true, original status and sequence unchanged. ID_CONFLICT returns status, request_id and original commit_seq, without creating a record. No new durable receipt for ID_CONFLICT. INVALID_REQUEST, BUSY, CAPACITY, UNAVAILABLE, UNSUPPORTED_VERSION are non-terminal; no commit_seq and not part of idempotency log. Fatal I/O closes sessions or stops process, rather than misleading callers into assuming the operation did not commit.

Read:
```json
{"v":1,"status":"OK","account_id":"42","balance":"12000","observed_seq":"2"}
{"v":1,"status":"OK","request_id":"c64bd74b70f4437f946c2aefe7fee8e1","outcome":"APPLIED","commit_seq":"2","observed_seq":"2"}
{"v":1,"status":"OK","supply":"1000000000","observed_seq":"2","account_count":"2"}
```
Missing read result status NOT_FOUND + observed_seq, meaning absent at that instant only; a pending job may later commit. Read response observed_seq is latest committed mutation sequence (genesis=0) inspected under shared state lock. get_outcome may return original canonical payload alongside status to make reconciliation possible; if included, document and test exact field structure before exposing it. get_status may include non-authoritative queue/health metrics separately; these do not change observed_seq or ledger semantics.

## Transport

MVP mandatory entry point is line-based JSON CLI: read one UTF-8 request per LF-terminated line, emit exactly one compact JSON response line per parsed request. Logs go to stderr, not stdout. A single ledger process owns its directory; CLI as a standalone host accepts operations sequentially initially. For HTTP milestone, POST /v1/command carries the same JSON object; bind 127.0.0.1 only by default and disallow external bind in MVP. Content-Type application/json, max body/line 8 KiB, headers bounded (e.g. 8 KiB), idle/read deadlines (e.g. 5 seconds), bounded concurrent connections (64), one request per connection initially with Connection: close; no pipelining, chunked input or unbounded streaming. Use a reviewed HTTP/JSON library only after dependency/compatibility decisions; never hand-roll general-purpose HTTP parser. Status 200 for domain outcomes including durable rejection/ID_CONFLICT/NOT_FOUND; 400 INVALID_REQUEST, 400 UNSUPPORTED_VERSION, 503 BUSY or UNAVAILABLE, 507 CAPACITY, 413 oversized body. Both interfaces return the same semantic DTO. No TLS/auth because loopback demo only; never expose to public network.

## Application init and fault behavior

Explicit separate init command chooses a directory and supplies synthetic S; fail if ledger exists. Normal open cannot silently create missing ledger; verify genesis and exclusive ownership. A crashed init must fail closed if genesis is absent or not valid, rather than re-initialize silently. Any transfer timeout/disconnect or killed client can have committed; query outcome or resubmit identical request_id and exact canonical payload. Never infer rollback from HTTP/socket error. Do not retry with a new ID on ambiguous failure. No reliance on environment clock or server-assigned IDs for mutation identity.

Version all wire DTOs and disk codec independently; unknown version is a clear error, never guessed. Breaking change requires explicit new version, migration design and compatibility tests.
