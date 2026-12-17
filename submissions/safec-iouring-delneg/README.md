# safec-iouring-delneg

| | |
|---|---|
| Language | [Safe C](https://github.com/safe-c-project/safe-c) 0.5.22 (`safecc`, a fork of Clang 24 with `-fsafe-c`): C checked at compile time for use after free, double free, leaks, out-of-bounds access, null dereference and unchecked casts, with run-time bounds checks where an index can't be proven |
| Toolchain | the Safe C project's official release tarball (`safe-c-linux-x86_64.tar.gz`, SHA-256 checked by `install.sh`): its clang, lld and compiler-rt build everything |
| Framework | none: its own io_uring layer (raw `io_uring_setup` / `io_uring_enter` / `io_uring_register`), HTTP/1.1, JSON, SHA-256 and JWT |
| SQLite | 3.54.1 amalgamation (SHA-256 checked), unmodified, `#include`d by `src/trusted/db.c` |
| Nginx or direct | **direct**: serves `HOST:PORT` itself (`0.0.0.0:80` on the box) |

The design is the author's [fsharp-uring-delneg](../fsharp-uring-delneg) (#437, 310,000) ported to Safe C: same loop, same
policies, same SQLite plan. What's new is the language. All of the request handling and the loop's policy are
checked by the Safe C compiler, and the unchecked code is a small layer behind one audited contract.

## What is checked and what is trusted

| | Lines | Compiled with | What |
|---|---:|---|---|
| `src/server.c` | 1,470 | `safecc` (checked) | connections, the batch, HTTP parsing, routes, answers, group commit, held writes, checkpoint holds, the loop |
| `src/json.c` | 399 | `safecc` (checked) | response JSON (escaping 8 bytes at a time), a strict RFC 8259 validator with UTF-8 checks, the `body` member |
| `src/jwt.c` | 302 | `safecc` (checked) | SHA-256, HMAC, base64url, the token's header and claims |
| `src/record.c` | 102 | `safecc` (checked) | SQLite record decoding of the rows the reads return |
| `src/main.c`, headers | 251 | `safecc` (checked) | startup |
| `src/types/td.h` | 168 | (a Safe C types file) | **the contract**: every call from checked into trusted code, with its annotations |
| `src/trusted/uring.c` | 321 | clang, unchecked | io_uring syscalls, ring memory, submission entries |
| `src/trusted/db.c` | 676 | clang, unchecked | SQLite: statements, B-tree cursors, the WAL-write VFS, the page cache's `xRekey`, the checkpoint thread |
| `src/trusted/os.c` | 140 | clang, unchecked | sockets, clocks, `mlock`, environment |

The checked files contain no `__unsafe` block or function (`grep __unsafe src/*.c` finds nothing). They are compiled
with `-fsafe-c`, under which every pointer is non-null and points to one element unless annotated otherwise
(`_Nullable`, `__counted_by(n)`), every owner (`_Owned`) is freed, moved or returned exactly once, borrows end before
what they borrow, and there are no mutable globals (the server's state is one struct that `main` owns).

The trust boundary, `src/types/td.h`, is a Safe C **types file** (`#pragma clang safe_c types`): the checker believes
its declarations, and they are written so that it has little to believe:

- **No raw pointers are kept across the boundary.** Rings, listeners, SQLite connections and cursors are named by
  integers.
- **Bytes cross as copies.** A received buffer is copied into the caller's buffer and given back to the kernel in
  the same call (`ur_take`). An SQLite record is copied out of the page (`db_post_record`) and decoded by
  checked code. The copies are a few hundred bytes per request.
- **A response buffer moves with its send.** `ur_send` takes ownership of an `_Owned` buffer and `ur_sent` gives it
  back with the send's completion. While the kernel reads it, checked code holds no pointer to it and can't free it.

The checker earned its keep during the port. It refused to compile four paths that would have leaked or aliased:
- a pooled buffer freed while its free-list link could still own another one;
- a connection's input buffer replaced while the old one could still be live, since `parse` takes the whole server
  state;
- the set-up arrays overwritten without proof they were empty;
- early `return`s in `main` that dropped the server state.

It also made every SPEC-facing string operation bounds-checked: the HTTP parser, the JSON validator, base64url, the
JWT claims and the record decoder. A malformed request or record that would read past a buffer in C stops at a check
here. 3,000,000 mutated inputs to those decoders and 30,000 mutated live requests (with validly signed, mutated JWT
payloads) hit no check.

### What the checks cost

Bounds checks the compiler can't remove are the run-time cost of Safe C. `__bounds_proven` functions have none: the
compiler must prove every index at compile time, and here it does for the SHA-256 compression and the JSON escaper's
8-byte scan. Measured on the same sources built twice, once with `safecc` and once with plain clang (`safec.h` turns
every annotation into nothing):

| Microbench (arm64, one core) | checked | plain C |
|---|---:|---:|
| `jwt_verify`, a seed token | 2.18–2.26 µs | 2.19–2.25 µs |
| `json_post_body`, a k6-sized body | 175–189 ns | 170–178 ns |
| a feed's 20 rows: decode the record + write the JSON | 3.2–3.8 µs | 2.4–2.9 µs |
| whole server, `bench/load.js`'s request mix with wrk (256 connections, server pinned to one core) | 7.5–8.2 µs CPU/request | 7.1–8.0 µs CPU/request |

So the cost is about 1 µs on a feed's JSON writer, and within run-to-run noise on the whole server, where the kernel's
share (sys time) is about half. These are local microbenches on an arm64 VM, not the challenge's box.

## Design (from fsharp-uring-delneg)

- **One thread drives everything**: an io_uring loop over 8 rings (`SINGLE_ISSUER | DEFER_TASKRUN | COOP_TASKRUN |
  TASKRUN_FLAG | SUBMIT_ALL`), the parser, the handlers and SQLite. A second thread runs WAL checkpoints at nice 19.
- **Connections** are io_uring fixed (direct) descriptors from multishot accepts on eight `SO_REUSEPORT` listeners.
  Up to 8 rings × 65,535 slots lift the ceiling past `LimitNOFILE`. Accept leaves a ring at a high-water mark (a quarter
  of its slots, at most 4,096, below full), because an accept that finds the table full drops the connection.
  `TCP_QUICKACK` is off on the listeners, so a request is acknowledged by its response.
- **Receives**: a multishot receive per connection into the ring's provided-buffer ring (1,024 × 1 KB). After a
  burst empties it, `ENOBUFS` receives are re-armed oldest first, at most 2,048 per ring per pass. Ubuntu 6.8 kernels
  refuse a buffer-ring registration with zeroed reserved words
  ([Launchpad #2162843](https://bugs.launchpad.net/ubuntu/+source/linux/+bug/2162843)), so a refused registration is
  retried with `resv[0]=1`.
- **Responses** are built in pooled buffers with 128 bytes of room in front. The head is written there once the
  body's length is known, so each response goes out in one send with no copy.
- **Group commit**: each pass is one SQLite transaction (WAL, `synchronous=NORMAL`), and no response of the pass goes
  to the kernel before its `COMMIT` returns. If a commit fails, the pass's connections close unanswered. Writes commit
  at most once per 20 ms. A read-only pass leaves its transaction open, cursors included, for the next pass.
- **Bounded passes**: at most 64 answers per pass. Past one pass of backlog the newest requests go first (each
  connection's own order kept), and the oldest get a growing share from 8 s on.
- **Held writes**: a write that must wait (the write window, a checkpoint hold) moves once to a queue of its own. The
  first pass after the hold answers up to 4,096 of them in its one commit.
- **Checkpoints**: SQLite's automatic checkpoints are off (a WAL hook counts frames). Every 16,000 frames the loop
  asks the checkpoint thread for a PASSIVE pass and learns that it finished from an eventfd its ring reads. Writes
  don't wait for the WAL to rewind until it nears its bound: 4 GB, or half the disk's free space if that is less.
  Near the bound, one short hold lets a pass copy everything. After a pass the thread drops the copied WAL frames
  from the kernel's cache, and the database's pages after a pass that synced it.
- **SQLite**: the `unix-excl` VFS (the WAL index in process memory, no lock per transaction), a 64 MB page cache, no
  mmap, prepared statements, writes without `RETURNING`. A VFS shim writes each commit's WAL frames with one `pwrite`.
  pcache1 runs with an `xRekey` of its own, so a B-tree split's temporary page number no longer makes the next commit
  scan the whole cache.
- **Reads walk SQLite's B-trees**. `GET /feed` and `GET /posts/:id` use `sqlite3Btree*` cursors inside the pass's
  transaction (allowed: LEADERBOARD.md, Arjay's rulings on SQLite), with per-position cursors for the feed. The
  checked side decodes the copied records. At startup the B-tree answers are compared with SQL's, byte for byte, on
  the feed and the posts it lists; on any difference every read uses SQL. A row the decoder doesn't cover also goes
  to SQL. Nothing is kept between requests but root pages, key descriptions (checked against the schema cookie on
  each read) and prepared statements.
- **JWT**: every token's signature (HS256 only, compared in constant time), `alg` and `exp` are checked on every
  request. Only the key's inner and outer padded blocks are hashed once, at startup.
- **The binary is small** (1.4 MB with SQLite), so its code and libc's are `mlock`ed (about 4 MB): at the memory wall,
  reclaim can't make the loop fault its own code back in. The F# entry needed a page-remapping module for that.

## Checks run before submitting

- `test/run.sh`: 42/42, from a clean `install.sh` and `build.sh`.
- Edge cases (`checks/edge.py PORT`, against a fresh database; `curl` can't produce these): pipelined requests, requests dribbled 7 bytes at a time, `Connection:
  close`, HTTP/1.0 with and without keep-alive, query strings, header case, bodies of 500 two-byte, emoji and escaped
  characters, JavaScript `trim()` of Unicode whitespace, duplicate and escaped JSON keys, invalid UTF-8, tokens with
  other header key orders or `HS512`, float `exp`, numeric `sub`, padded signatures, and oversized heads and bodies.
- 6,000 connections over 8 rings with 1,024-slot tables (`SLOTS=1024`): rollover with no drops. 3,000 connections on
  16 receive buffers (`BUFS=16`): 27,500 `ENOBUFS` completions re-armed, every request answered.
- A write-heavy run with tiny checkpoint and hold thresholds, then `kill -9`: every acknowledged create and like is in
  the database, `PRAGMA integrity_check` is ok, and the WAL rewound throughout.

## Run

```bash
sudo ./install.sh   # Safe C 0.5.22 -> /opt/safe-c-0.5.22, libc dev files, kernel headers
./build.sh          # SQLite + trusted layer (clang), checked files (safecc), one LTO link -> bin/server
SQLITE_PATH=seed/feed.db JWT_SECRET=twelve-dollar-challenge HOST=0.0.0.0 PORT=80 ./start.sh
```

io_uring must be allowed (Docker's default seccomp profile blocks it). Optional env vars, for testing, with the
defaults `start.sh` runs: `RINGS` (8), `LISTENERS` (8), `SLOTS` (the descriptor limit, at most 65,535), `ANSWERS` (64),
`WWIN` (ms, 20), `CKPASS` (frames, 16000), `HOLDMAX` (frames, 1048576), `HOLDRIDE` (ms, 1500), `BUFS` (1024),
`CACHE_KB` (64000), `BTREE` (1), `WALBUF` (1), `PCACHE` (1), `LOCK` (1), `STATS` (0; 1 prints counters on stderr once a
second).

## Credits

The design, the loop's policies, and the SQLite VFS, page cache and checkpoint logic come from the author's
[fsharp-uring-delneg](../fsharp-uring-delneg) and [objc-uring-delneg](../objc-uring-delneg). The ideas they credit
come along: the `unix-excl` VFS and eight `SO_REUSEPORT` listeners from
[rust-iouring-kensac](../rust-iouring-kensac); `sqlite3Btree*` reads on the unmodified amalgamation from
[swift-iouring-akbashev](../swift-iouring-akbashev); one `pwrite` per commit and the page cache's truncate walk from
[c-iouring-pavlyhalim](../c-iouring-pavlyhalim); locking the server's code against reclaim from
[mojo-iouring-oh-meh](../mojo-iouring-oh-meh). The code is the author's, ported from those two entries to Safe C.

MIT license (the repository's).
