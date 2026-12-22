# Local educational HTTP host

Initialize an explicit new synthetic ledger with the existing serial host,
then open it with the concurrent HTTP host. No implicit init or external
listener is available.

```sh
ledgerd init --data-dir demo-ledger --supply 1000
ledgerhttp serve --data-dir demo-ledger --port 0
```

The host reports its actual IPv4 loopback endpoint as
`LISTENING 127.0.0.1:<port>` on stderr only, after lock/recovery and worker
startup. Alternatively supply a canonical decimal 1..65535 port. Submit
the v1 JSON protocol to POST /v1/command with exact loopback Host,
Content-Type application/json and Content-Length (8 KiB maximum).

HTTP status 200 is a verified domain result (even business rejection).
400 invalid/unsupported, 503 known no-effect busy/unavailable, 507 capacity.
A mutation admitted to the bounded queue waits at most five seconds for its
completion, **not** five seconds for its durable I/O. Timeout, abandoned
ownership, unexpected failure, or inconsistent completion closes HTTP
admission with nonsemantic HTTP 500/connection closure. No rollback is implied.
A lost response can have committed; query outcome or retry the exact original
request ID and payload after recovery, never generate a new ID automatically.
Reads synchronize against the actual writer gate and may block behind native
sync. No staged pre-sync state is exposed.

Interrupt normally to request draining; fatal transport/runtime failure
requests cancellation of pending-only work. The owner joins the HTTP and
native writer workers before exit. Native active I/O may block shutdown; no
detach or hard bound is claimed. This is a local demonstrator, no auth/TLS or
real money, not protection against arbitrary power loss.
