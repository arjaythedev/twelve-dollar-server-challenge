# rust-iouring (WyattAu)

Rust, no framework: a single-thread io_uring event loop whose reads go
through **SQLite's own B-tree cursor API** (the unmodified amalgamation is
the database), writes through SQL. Direct — serves `HOST:PORT` itself.

| | |
|---|---|
| Language | Rust 1.94.0 (official standalone tarball, sha256-checked by `install.sh`) |
| Crates | pinned via `Cargo.lock`: io-uring 0.7, rusqlite 0.32 (system SQLite, writes only), sha2 (asm), hmac, base64; estate crates `uring-kit` 0.1.3, `uring-http` 0.1.0, `sqlite-ffi` 0.1.0, `sqlite-btree` 0.1.0 |
| SQLite | vendored UNMODIFIED amalgamation 3.46.0, compiled by build.rs (`-O2`, gnu11); reads bind its internal B-tree cursor API, writes go through SQL |
| SQLite reads | **shim**: SQLite's own B-tree cursors via `sqlite-ffi` (a ~130-line C wrapper over the SQLITE_PRIVATE internals: the `Btree*` handle, `KeyInfo` flags, and the begin/end-read + cursor ops). Record payloads are copied with `sqlite3BtreePayload` and decoded in Rust |
| SQLite writes | rusqlite (SQL INSERTs), one group-commit transaction per event-loop pass; `synchronous=NORMAL`, `busy_timeout` 5000 |
| Fallback | any shim fault degrades that pass to plain SQL through SQLite; the shim never serves a request outside an open read txn |
| Nginx or direct | **Direct** |
| Needs | Linux 6.1+ (io_uring DEFER_TASKRUN-era features). HMAC-SHA256 uses SHA-NI when present (runtime-detected), portable kernel otherwise |

## The read path (rule 2: SQLite is the database)

`GET /feed` and `GET /posts/:id` run inside a per-pass read transaction on
a read-only connection to `$SQLITE_PATH` (standard SQLite multi-connection
WAL — same file, no copies). The feeds walk the posts table backward by
rowid; authors resolve by rowid seek into `users`; like counts come from a
seek + forward walk of `likes_post_id_idx` (the seek goes to `post_id-1`
first so the cursor starts at the head of the post's equal-key run — the
raw moveto lands arbitrarily inside duplicate runs). Rust decodes the
record bytes `sqlite3BtreePayload` returns (varint/serial-type headers,
Lean-4-verified decoder) and writes the SPEC JSON directly: no bytecode
engine, no `sqlite3_column_*`, no value boxing on the hot path.

There is no SQL on the hot path, but SQL is the fallback: if the shim
cannot start or a pass's `BEGIN` fails, that pass's reads run as plain SQL
through the writer connection. Our own file-format engine (`sqlite-btree`,
the mmap B-tree walker from the first revision) is **off the path** — the
server never even opens it; the crate stays published as the
oracle-validated decoder + test instrument.

## Pass protocol (rules 5 and 6)

Each event-loop pass opens a fresh read snapshot (`BEGIN` read txn → open
cursors → serve → close cursors → `COMMIT`). Cursors never span a
transaction boundary — freeing a BtCursor without `sqlite3BtreeCloseCursor`
leaks its pinned pages and corrupts the pager cache (found the hard way:
a cached zeroed page-1 then fails the magic check with SQLITE_NOTADB
forever; the repro lives in `server/tests/shim_repro.rs`). Writes batch in
one transaction per pass and `COMMIT` lands before the pass's responses
flush — a 201 means committed (rule 6, group-commit form). Every request
reads its rows from SQLite while served; nothing is cached across requests
(rule 5).

## The hot path

Requests parse against the connection buffer in place (no per-request
copies); responses flush as two iovecs (header block + body) with
partial-write progress across write completions. JWT verification keeps an
HMAC midstate keyed once at startup (P3) and uses SHA-NI when the CPU has
it.

## Layout

- `crates/sqlite-ffi` — the Rust FFI + C glue to SQLite's internal B-tree
  cursor API on the unmodified amalgamation
- `crates/sqlite-btree` — Lean-verified varint/record decoders + the
  mmap walker (published, oracle-tested; NOT on the server read path)
- `crates/uring-http` — HTTP/1.1 parser (total over arbitrary bytes),
  SPEC-exact JSON writers
- `server` — the five endpoints, rusqlite writer, pass scheduler
- `proof/` — Lean 4 specs (varint model), machine-checked

## Verification

Golden suite 42/42 (`test/run.sh`); differential tests
(`server/tests/`) reproduce the cursor-contract and duplicate-run
findings; shim-vs-SQL byte parity in `server/src/handlers.rs` tests.
