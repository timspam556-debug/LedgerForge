# SQLite reference baseline (synthetic benchmark only)

This C++ baseline uses real SQLite integer account and receipt tables. It is
not the LedgerForge WAL engine, an external database service, or a banking
product. One caller owns a dedicated new directory, native exclusive lock and
SQLite connection. External SQLite editing, concurrent direct connections
and file replacement are unsupported. For a benchmark use only synthetic
trace IDs and fresh temporary directories.

## Pinned dependency (explicit provisioning)

SQLite 3.55.0 official public-domain [amalgamation](https://sqlite.org/amalgamation.html)
and [copyright terms](https://sqlite.org/copyright.html). No third-party
source archive is checked into this repository. Provision outside the checkout:

```sh
python3 benchmarks/sqlite/provision_sqlite.py --output /tmp/ledgerforge-sqlite-3550000
cmake -S benchmarks/sqlite -B build-sqlite -DLEDGERFORGE_SQLITE_AMALGAMATION_DIR=/tmp/ledgerforge-sqlite-3550000
cmake --build build-sqlite --config Release
ctest --test-dir build-sqlite -C Release --output-on-failure
```

On Windows use an explicit new external directory and `python` or `py -3` as
available, a C/C++ toolchain, and the same CMake option. The provisioning step
checks the precise official [archive](https://sqlite.org/2026/sqlite-amalgamation-3550000.zip)
SHA3-256 before extracting two known files, checks both source hashes, and
never overwrites an existing directory. CMake verifies both hashes again and
compiles the pinned C amalgamation with `SQLITE_THREADSAFE=1` and
`SQLITE_OMIT_LOAD_EXTENSION`: no build-time fetch or fallback to an unrelated
system SQLite. Actual runtime version, source ID, compile options and VFS
are exposed.

## Semantics and measurement boundary

- Explicit init refuses an existing directory; reopen refuses missing or
  nonregular database, lock or sidecar files and verifies exact owned schema,
  full SQLite integrity check, canonical receipt history and account supply.
  Reopen includes a temporary semantic replay validator, a checked complete
  FULL checkpoint and an unconditional main database VFS data sync before
  directory barriers and READY. A structurally complete unacknowledged WAL
  record left in OS cache by a killed process must cross this barrier before
  a recovered receipt can be acknowledged. Measured startup cost includes
  validation, checkpoint and data barrier, not raw SQLite recovery alone.
- Real SQLite WAL mode with synchronous FULL (2) verified per connection.
  WAL autocheckpoint disabled during timed groups. SQLite may checkpoint on
  last-connection close; report close cost and file sizes separately, never
  infer physical flush count from transaction count.
- One BEGIN IMMEDIATE/COMMIT per bounded ordered group. Fresh terminal
  applied/rejected operations create canonical immutable receipts and
  commit sequence. Exact replay/conflict sees staged preceding entries,
  but no response escapes before successful COMMIT. Native/SQL error
  poisons the instance; close and recover, do not infer rollback. Cleanup
  finalization may report the prior SQL error again; state is closed and
  resources released even when explicit close reports an error.
- Same logical account, mutation and group caps and signed integer rules
  as reviewed domain. SQLite physical files/WAL are not equivalent to
  LedgerForge's byte cap. For paired tests set common logical limits and
  ensure enough disk; disclose both physical policies, compare actual sizes.
- Native directory/parent durability barriers are attempted after init
  and reopen; Windows reports the same namespace caveat. This is not a
  guarantee against arbitrary hardware/power loss.
- No speed numbers are claimed here. Use the same reviewed workload,
  completed warm-up, phase/dependency ordering, group and producer policy,
  actual latency dispositions and measured environment for both backends.
