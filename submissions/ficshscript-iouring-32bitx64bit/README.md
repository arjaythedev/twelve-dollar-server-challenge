# FicshScript, raw `io_uring`, SQLite B-tree cursors

Single-threaded HTTP/1.1 server written in pure [FicshScript](https://github.com/FicshScript/FicshScript) (`src/*.fsc`, no custom C code). One event-loop thread drives raw `io_uring` syscalls, HTTP parsing, JSON encoding, HS256 JWT verification, and in-process SQLite reads and writes; a second low-priority thread runs WAL checkpoints.

| | |
|---|---|
| Language | FicshScript 26.2.1.0 (`ficshc`, standalone x86-64 tarball, SHA-256 verified by `install.sh`) |
| Server build | `ficshc -O3 --cpu=x86-64-v3 --memory=off`, no external runtime or framework |
| Database | Unmodified SQLite 3.54.1 amalgamation, SHA-256 verified by `build.sh`, compiled with `-DSQLITE_PRIVATE=` + GCC LTO + `--version-script` + build-time PGO on a synthetic scratch DB |
| Nginx or direct | **Direct**: binds directly to `HOST:PORT` (`0.0.0.0:80` on the benchmark box) |
| Needs | Linux 6.1+ (`io_uring` with `DEFER_TASKRUN`, `COOP_TASKRUN`, multishot accept/recv, provided-buffer rings, direct descriptors). Retries buffer-ring registration with `resv0=1` for Ubuntu 6.8.0-136+ ([Launchpad #2162843](https://bugs.launchpad.net/ubuntu/+source/linux/+bug/2162843)) and falls back to `IORING_OP_PROVIDE_BUFFERS` if needed |

## SQLite reads and writes

`build.sh` compiles stock `sqlite3.c` into `bin/libsqlite3td.so` with `-DSQLITE_PRIVATE=`, `-flto=auto`, and a linker `--version-script` exporting only the 46 symbols imported by `src/sqlite.fsc`. LTO-WPA internalizes the remaining ~1,170 SQLite functions for cross-function inlining and trims the library to ~1.30 MB. Before the final link, `src/train.fsc` builds a small synthetic database (`5k` users, `30k` posts, `120k` likes), clears the seeding `.gcda` counts, drives mixed traffic while validating HTTP 200/201 responses, and feeds the resulting profile to `-fprofile-use`.

- **B-tree reads (no cross-request caching):** `GET /feed` and `GET /posts/:id` call SQLite's own `sqlite3Btree*` cursor APIs inside the active SQLite transaction and decode the returned record bytes directly into the response arena. No `BtCursor` internals are read or written, and every request queries SQLite fresh. At startup the server checks column layouts and runs a byte-for-byte parity test against reference SQL on `/feed` and dynamic `min`/`mid`/`max`/missing post IDs, falling back to prepared SQL on any mismatch or schema cookie change.
- **Feed (`GET /feed`):** Walks `posts` backwards from `sqlite3BtreeLast` (verified against `posts_created_at_id_idx` at startup and guarded by a monotonic `created_at` check on inserts, falling back to the index otherwise). Counts likes for `[hi - 19 .. hi]` in one reverse tail walk of `likes_post_id_idx`, resolves authors through 20 per-slot cursors, and serializes straight from SQLite's pinned leaf pages (`DbPage.nRef >= 1`, `-DSQLITE_OMIT_SHARED_CACHE`, single-threaded `g_db`, strictly read-only operations prior to serialization).
- **Single post (`GET /posts/:id`):** Uses 32-slot `pid & 31` pools for post, author, and like-index cursors so consecutive feed posts do not evict one another. On `likes_post_id_idx`, each slot tracks only its edge side (left edge, right edge, or EOF) and ping-pongs forward/backward across every matching index entry via `sqlite3BtreeNext`/`Previous`. Every row is visited and counted fresh on each request without repeating root-to-leaf `sqlite3BtreeIndexMoveto` descents; direction hints reset on new likes and cursor closes.
- **Read-transaction carry-over:** Read-only passes leave SQLite's read transaction open across passes and close it immediately when a write arrives or a full checkpoint finishes.
- **Durable group-commit writes:** `POST /posts` and `POST /posts/:id/like` bind from persistent static buffers and run prepared SQL inside `BEGIN ... COMMIT` (`WAL`, `synchronous=NORMAL`). Responses are staged until `COMMIT` returns `SQLITE_DONE` and the VFS write buffer flushes; a failed commit turns every DB-touching response in the pass into a 500 and closes the socket.
- **VFS and `PCACHE2` shims:** `"fsc-wal"` (registered via `sqlite3_vfs_register` over `"unix-excl"`) coalesces sequential commit WAL frames into `<= 131,071`-byte `pwrite` calls without splitting a 24-byte frame header from its 4,096-byte page, flushing before the commit frame returns. A `SQLITE_CONFIG_PCACHE2` wrapper over `xRekey` remaps SQLite's temporary lock-byte key (`262,145`) to `0` to avoid full hash scans on `COMMIT` after B-tree splits, backed by a 56 MiB THP-allocated `SQLITE_CONFIG_PAGECACHE` pool.
- **Checkpointing:** A `nice 5` background thread on a second `unix-excl` connection runs `PASSIVE` checkpoints every `CKPASS` frames (default `16,000`), keeping persistent `O_RDONLY` fds for DB and WAL so `fadvise(DONTNEED)` never drops POSIX locks. Partial passes drop copied WAL frames; full/sync passes `fdatasync` and drop DB page cache. `SQLITE_FCNTL_CHUNK_SIZE` is set to 64 MiB and `journal_size_limit=0`. If background checkpoint setup fails at startup, the loop falls back to synchronous `PASSIVE` checkpoints on the main connection.

## Connections and event loop

- **Multi-ring direct descriptors:** Sockets are accepted directly into `io_uring` fixed-file tables (`IORING_REGISTER_FILES2`), scaling up to 12 rings × 65,535 slots past `LimitNOFILE=65535`. Six rings (`PRE_RINGS=6`, 393k slots) are created at startup to avoid mid-ramp contiguous CQ allocation stalls, while secondary `Conn` tables stay demand-paged until used. Rings register their ring fds (`IORING_REGISTER_RING_FDS`).
- **Ring 0 vs. secondary rings:** Ring 0 uses `DEFER_TASKRUN` for batched waiting (`WAIT_MIN=256` single-ring / `32` multi-ring when total pass CQEs `>= 16`). Secondary rings omit `DEFER_TASKRUN` (keeping `COOP_TASKRUN`) and omit `IORING_ENTER_GETEVENTS` on non-blocking submits unless `IORING_SQ_CQ_OVERFLOW` is set, so their completions flush without extra enters per pass.
- **Accepts, receives, and `ENOBUFS` recovery:** Eight `SO_REUSEPORT` listening sockets arm `IORING_ACCEPT_MULTISHOT` on the active ring and cancel cleanly before switching rings. Connections use multishot `RECV` into per-ring provided buffer rings (`1,024 × 1 KB`). On `ENOBUFS`, affected slots move to a generation-checked recovery queue drained via bounded `MSG_DONTWAIT` reads before re-arming multishot receive. Every SQE reservation checks `ring_ensure_sqes()` and handles capacity exhaustion without overwriting unconsumed SQEs.
- **Memory layout:** `Conn` is 32 bytes (half a cache line, 2 MiB per ring) with no idle heap allocation and full partial-send (`REQ_F_PARTIAL_IO`) resumption. Fragmented/backlogged requests draw from a 1 KiB free-list pool (falling back to 128-byte-aligned heap blocks). Responses write body-first into 1 MiB per-batch arenas (16 MiB idle pool; burst arenas unmapped). Code mappings for `server`, `libsqlite3td.so`, `libc.so.6`, and a 64 KiB window around OpenSSL `SHA256_Transform` are `mlock`ed (~3 MB total), and a cgroup v2 / PSI / `meminfo` governor steps `SO_RCVBUF` from 16 KiB to 8 KiB under memory pressure.
- **Scheduling:** Each pass processes up to `ANSWERS=512` requests using a LIFO-with-aging (`8s`/`16s`) ready deque. Write passes open every `WWIN=10ms` or immediately once `>= 32` writes are waiting.

## HTTP, JSON, and auth

- Single-pass `u8x16` SIMD scan finds both `\r\n` (request line) and `\r\n\r\n`, followed by RFC 9110 `tchar` header-name validation and masked-`u64` header dispatch (`Transfer-Encoding` rejected on all methods, conflicting duplicate `Content-Length` rejected, `Connection: close` takes precedence over `keep-alive`).
- JSON serialization uses a single upfront bounds check per post, register-driven `u8x16` + SWAR8 escaping with a cold tail-called escape slow path, 24-byte timestamp copy, and inline 1/2/6-digit formatting.
- Request bodies and JWT payloads use a strict RFC 8259 / RFC 3629 UTF-8 parser with last-duplicate-key wins, ECMAScript `trim()`, and UTF-8 code-point counting. Every authenticated request verifies HS256 freshly (only the static `JWT_SECRET` ipad/opad key schedule is precomputed at startup) with constant-time 32-byte compare, canonical base64url decoding, `alg == "HS256"`, and numeric `exp > now`.

## Local measurements

Tested on an AMD Ryzen 7 7700X with the server pinned to CPU 0, load generator on CPUs 2–15, against a fresh copy of `seed/feed.db` (0 errors across all runs):

**`bench/load.js` traffic mix (46.1% `/feed`, 46.1% `/posts/:feed_id`, 6.9% `/like`, 0.9% `/posts`, 512 conns, 10s):**

| Entry | Throughput | CPU/req | usr / sys | p50 / p95 / p99 | Peak RSS |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `ficshscript-iouring-32bitx64bit` | 198,429 req/s | 3.42 µs | 0.67 / 2.76 µs | 2.43 / 3.52 / 4.58 ms | 93.7 MB |
| `ficshscript` (`OPENSSL_ia32cap=:~0x20000000`) | 197,140 req/s | 3.43 µs | 0.70 / 2.73 µs | 2.45 / 3.53 / 4.53 ms | 94.1 MB |
| `c-iouring-jowinjestine` | 185,752 req/s | 3.78 µs | 0.97 / 2.81 µs | 2.69 / 3.08 / 3.48 ms | 150.0 MB |
| `rust-iouring-kensac` | 157,153 req/s | 4.63 µs | 1.64 / 2.98 µs | 3.08 / 4.18 / 5.54 ms | 76.0 MB |

**Per-endpoint saturation (512 conns, 8s):**

| Workload | `ficshscript-iouring-32bitx64bit` | `c-iouring-jowinjestine` | `rust-iouring-kensac` |
| :--- | ---: | ---: | ---: |
| `mixed` | 206,724 req/s (3.28 µs, usr 0.65) | 186,994 req/s (3.78 µs, usr 0.96) | 155,347 req/s (4.73 µs, usr 1.67) |
| `feed` | 155,542 req/s (4.64 µs, usr 1.50) | 138,877 req/s (5.36 µs, usr 1.93) | 128,049 req/s (6.01 µs, usr 2.80) |
| `post` | 244,087 req/s (2.54 µs, usr 0.14) | 247,741 req/s (2.53 µs, usr 0.17) | 242,363 req/s (2.60 µs, usr 0.25) |
| `like` | 190,202 req/s (3.74 µs, usr 1.22) | 151,117 req/s (4.99 µs, usr 1.96) | 166,572 req/s (4.34 µs, usr 1.61) |

**20,000 keep-alive connections (1,000 ms think time, ~19.8k req/s, 12s):**
- 1 active ring (6 pre-created): `5.68 µs/req` (usr 0.84, sys 4.84), p50 `1.24 ms`, p95 `1.57 ms`, `92.0 MB` RSS.
- 3 active rings (`RING_SLOTS=8192`): `6.56 µs/req` (usr 1.09, sys 5.47), p50 `0.06 ms`, p95 `1.04 ms`, `93.4 MB` RSS.

**Durability:** Hard `SIGKILL` immediately after 600 posts + 600 likes under forced WAL rewinds (`WWIN=50 CKPASS=50 HOLDMAX=200`) recovered 600/600 posts and 600/600 likes with `PRAGMA integrity_check = ok`.

## Environment tunables

`CACHE_MB` (56), `PRE_RINGS` (6), `ANSWERS` (512), `WAIT_MIN` (256), `WWIN` (10 ms), `BUFS` (1024), `RCVBUF` (16384), `CKPASS` (16000), `HOLDMAX` (auto: `min(4 GiB, free_disk/2)`), `HOLDRIDE` (1500 ms), `BTREE` (1), `POSTS_TAIL` (1), `PCACHE` (1), `WALBUF` (1), `OSSL_SHA` (1; `0` selects the pure-FicshScript SHA-256 fallback), `PGO` (1 in `build.sh`), `STATS` (0).

## Credits

All source in `src/*.fsc` is written from scratch in FicshScript, building on architectural techniques documented in earlier submissions:

- `fsharp-uring-delneg` (#437): multi-ring `io_uring` layout, `-DSQLITE_PRIVATE=` SQLite shared library, `SQLITE_CONFIG_PCACHE2` `xRekey` temp-key remap, WAL write-coalescing VFS shim over `unix-excl`, read-transaction carry-over, bounded `ENOBUFS` recovery, `WWIN` batching, persistent-fd `fadvise(DONTNEED)`, and targeted code `mlock`.
- `rust-iouring-kensac` (#264) & `c-iouring-pavlyhalim` (#245): `sqlite3Btree*` cursor reads inside SQLite transactions with startup SQL parity checks, per-slot author cursors, and LIFO-with-aging scheduling.
- `c-iouring-jowinjestine` (#486): build-time GCC PGO on a synthetic scratch database, cgroup/PSI `SO_RCVBUF` governor, `WAIT_MIN` CQE batching, and VFS commit-frame flush boundaries.
- `cpp-io_uring-0329-at` (#526): omitting `DEFER_TASKRUN` on secondary rings (`COOP_TASKRUN`) and skipping `IORING_ENTER_GETEVENTS` on non-blocking submits.
- `swift-iouring-akbashev` (#376): `SQLITE_FCNTL_CHUNK_SIZE=64 MiB`, pre-hold `fdatasync`, and `nice 5` checkpoint thread priority.
