# rust-iouring (WyattAu)

Rust, no framework: a single-thread io_uring event loop whose reads go
through **SQLite's own B-tree cursor API** (the unmodified amalgamation is
the database), writes through SQL. Direct — serves `HOST:PORT` itself.

| | |
|---|---|
| Language | Rust 1.94.0 (official standalone tarball, sha256-checked by `install.sh`) |
| Crates | pinned via `Cargo.lock`: io-uring 0.7, rusqlite 0.32 (system SQLite, writes only), sha2 (asm), hmac, base64; estate crates `uring-kit` 0.1.5, `uring-http` 0.1.0, `sqlite-ffi` 0.1.0, `sqlite-btree` 0.1.0 |
| SQLite | vendored UNMODIFIED amalgamation 3.46.0, compiled by build.rs (`-O2`, gnu11); reads bind its internal B-tree cursor API, writes go through SQL |
| SQLite reads | **shim**: SQLite's own B-tree cursors via `sqlite-ffi` (a ~130-line C wrapper over the SQLITE_PRIVATE internals: the `Btree*` handle, `KeyInfo` flags, and the begin/end-read + cursor ops). Record payloads are copied with `sqlite3BtreePayload` and decoded in Rust |
| SQLite writes | rusqlite (SQL INSERTs, prepared statements), one group-commit transaction per event-loop pass; `synchronous=NORMAL`, `busy_timeout` 5000 |
| Checkpointing | none by default; the event loop runs `PRAGMA wal_checkpoint(TRUNCATE)` in the reader-free window at the pass boundary when the WAL file exceeds 16MB (bounded WAL, no fold ever races a reader) |
| Fallback | any shim fault degrades that pass to plain SQL through SQLite; the shim never serves a request outside an open read txn; the SQL path is always available |
| Nginx or direct | **Direct** |
| Needs | Linux 6.1+ (io_uring DEFER_TASKRUN-era features). HMAC-SHA256 uses SHA-NI when present (runtime-detected), portable kernel otherwise |

## The read path (rule 2: SQLite is the database)

`GET /feed` and `GET /posts/:id` run inside a per-pass read transaction on
a read-only connection to `$SQLITE_PATH` (standard SQLite multi-connection
WAL — same file, no copies). The feeds walk the posts table backward by
rowid; authors resolve by rowid seek into `users`; like counts come from
ONE merged range walk of `likes_post_id_idx` per feed (the walk seeks to
`min(id)-1`, counts each id's equal-key run via binary search, and stops
past `max(id)` — the raw moveto lands arbitrarily inside duplicate runs).
Rust decodes the record bytes `sqlite3BtreePayload` returns
(varint/serial-type headers, Lean-4-verified decoder) and writes the SPEC
JSON directly: no bytecode engine, no `sqlite3_column_*`, no value boxing
on the hot path.

There is no SQL on the read hot path, but SQL is the fallback: if the shim
cannot open, or a pass boundary fails, that pass's reads run as plain SQL
through the writer connection. Our own file-format engine (`sqlite-btree`)
is off the read path — the crate remains published as the
oracle-validated decoder + test instrument.

## Pass protocol (rules 5 and 6)

Each event-loop cycle: drain completions → (a bounded batch window
accumulates arrivals for ~20ms so ONE pass amortizes its boundary cost
over the whole burst) → work_pass → flush responses.

The work_pass: the shim's read txn closes (`end_pass`), the writer's
transaction commits the pass's writes (rule 6: COMMIT precedes response
flushes), a TRUNCATE checkpoint runs on the writer if the WAL file
exceeds 16MB (the reader-free window — no reader txn is open, so the
fold cannot race anything and the WAL file resets to zero), then the
shim's read txn reopens with fresh cursors. Rule 5 honored: every
request's rows are read from SQLite while served (the shim's read txn
held per pass, refreshed at the boundary).

The cursor lifecycle: the shim's cursors open at `begin_pass` and close
at `end_pass` — no cursor spans a transaction boundary (a cursor left
open across the writer's folds pinned pages and corrupted reads; the
close-before-commit order is verified by the corruption reproducer,
`server/tests/fold_repro.rs`).

## The graceful connection churn

A connection idle past 2s gets `Connection: close` on its next response
and the server closes it after the write: the fd budget multiplexes past
NOFILE=65535 at high VU counts (the VU model idles 5-15s between
cycles, so ~18% of the VUs hold a connection at any instant → ~55k
connections at 300k users). The cost: a reconnect per cycle (~1 RTT),
negligible. The client expects the close (it announced it in the
response), so no request fails on the churn.

## The hot path

Requests parse against the connection buffer in place (no per-request
buffer copies); authed writes and JWT usernames land in a per-pass arena
that retires after each commit. `GET /posts/:id` emits the SPEC JSON
straight from the decoded records in one reader pass (post row, author
rowid seek, merged like-range count). Responses flush as two iovecs —
header block and body — with partial-write progress tracked across
write completions. Response bodies recycle through a buffer pool (the
6KB feed bodies were the largest allocation volume). HMAC-SHA256
verification uses the SHA-NI instructions when the CPU has them
(runtime-detected); the fallback is the portable kernel.

## Layout

- `crates/sqlite-ffi` — the Rust FFI + C glue to SQLite's internal
  B-tree cursor API on the unmodified amalgamation
- `crates/sqlite-btree` — Lean-verified varint/record decoders + the
  mmap walker (published, oracle-tested; NOT on the server read path)
- `crates/uring-http` — HTTP/1.1 parser (total over arbitrary bytes),
  SPEC-exact JSON writers
- `server` — the five endpoints, rusqlite writer, pass scheduler
- `proof/` — Lean 4 specs (varint model)
- `ckpt_sidecar.py` — NOT part of the server (an external-checkpoint
  experiment; the shipping policy is the reader-free TRUNCATE window
  above)

## Verification

Golden suite 42/42 (`test/run.sh`); uring-kit 43+8+1 tests; the
escape-parity test (all 256 byte values) pins the SWAR semantics; the
corruption reproducer (`server/tests/fold_repro.rs`) pins the
fold-with-reader safety; the shim-vs-SQL byte parity in the handlers
tests.
