# Retained-request serial demo

Use a fresh directory, synthetic integer minor units, and the built
`ledgerd` and `ledgerctl` commands. Every prepare creates a **new file** and
prints one request ID only after native write, file sync, close and parent
directory barrier (Windows reports its unsupported namespace barrier).
Never edit the retained files; keep them until the logical outcome is known.

```sh
ledgerd init --data-dir demo-ledger --supply 1000
ledgerctl prepare-create --account 7 --out create.json
ledgerctl emit --request-file create.json | ledgerd serve --data-dir demo-ledger

ledgerctl prepare-transfer --from 0 --to 7 --amount 100 --out fund.json
ledgerctl emit --request-file fund.json | ledgerd serve --data-dir demo-ledger

ledgerctl prepare-transfer --from 7 --to 0 --amount 5 --out transfer.json
ledgerctl emit --request-file transfer.json | ledgerd serve --data-dir demo-ledger
```

The expected terminal sequence is 1, 2, 3. Each serve invocation exits at EOF,
so each subsequent serve reopens native WAL. If the last response was lost,
**do not prepare again**. Retry the exact saved request and query its ID:

```sh
ledgerctl emit --request-file transfer.json | ledgerd serve --data-dir demo-ledger
ledgerctl outcome --request-file transfer.json | ledgerd serve --data-dir demo-ledger
```

Replay is APPLIED with commit sequence 3 and `replayed:true`; no second
debit. The query returns the stored outcome of that ID. A missing read is
only the current snapshot, not proof of rollback. Query alone does not prove
that a particular changed payload matches a stored ID; retry exact saved
payload to detect conflict. The balances are treasury 905 and account 7
with 95 units.

A supplied canonical 32-lowercase-hex nonzero `--request-id` is optional;
otherwise the OS RNG supplies one 128-bit ID once (not a credential or a
guaranteed uniqueness claim). An existing output file is never overwritten.
A failed or interrupted preparation may leave an unusable partial file;
emit/outcome validate the bounded canonical bytes and reaffirm native file
and parent barriers before any output. Windows directory metadata is not
power-loss certified. If output fails, do not infer another process observed
nothing, and do not generate a replacement ID. Retain the file.

The client emits no fictional financial result and performs no HTTP in this
milestone. Demo only, not for real money or external deployment.
