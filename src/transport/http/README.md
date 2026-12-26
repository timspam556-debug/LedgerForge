# Loopback transport component (LF-M4-01)

Educational offline-buildable HTTP/1.1 adapter, not an engine or production
host. A caller supplies a concurrency-safe bounded typed handler; the adapter
does not certify commit or create receipts. It rejects staged decisions
(`needs_record=true`) and mismatched reply variants or operation-incompatible terminal outcomes/receipts. A handler exception or
invalid response trips a fatal admission latch and closes the listener;
already-admitted callbacks may finish. The generic HTTP 500 has no semantic
response implying a rollback. A future engine must enforce its own fail-stop.

Only IPv4 127.0.0.1, actual bound port and exact Host, POST /v1/command.
No browser Origin, chunked, content encoding, Expect, Upgrade, ranges or
pipelining. Exactly one Content-Type application/json (case-insensitive,
no parameters), exactly one positive canonical Content-Length <=8192.
Vendor framing errors can close or emit an ordinary HTTP error without a
protocol DTO; well-framed invalid/unsupported JSON returns v1 JSON 400.
Known oversize body is 413 and is not read. No TLS/auth/CORS, public listener
or file serving. One request per accepted connection, Connection: close.

Fixed 8 workers plus 55 pending accepted sockets and at most one listener
socket during enqueue, distinct from the kernel's unaccepted backlog (64).
512-byte line limit inclusive of CRLF, 16 header fields, 128-byte URI.
Read and write idle timeout 5 seconds; pinned library bounds request line
plus headers by a total 5 seconds after worker starts, not queue wait.
Body reads use a monotonic 5-second deadline checked on each received chunk
and again before dispatch; a stalled last read can overrun by at most one
5-second idle timeout. No handler executes after body expiry. Response write
idle timeout is not a full-request wall clock bound. A bounded callback and
queued requests are drained/joined on owner stop, so stop is not instantaneous.
Never call lifecycle functions from a callback. No detached thread.

Native Linux raw-socket tests are provided; MSVC/CTest and deployment
certification require distinct native validation.
