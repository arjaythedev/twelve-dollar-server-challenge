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
- **Read-then-write phased passes & LIFO cursor close:** Each pass executes all reads first (Phase 1, carrying over `TX_READ` across read-only passes and keeping `touched_db = false` on committed reads), then closes open B-tree cursors in LIFO O(1) order before executing batched writes (Phase 2), eliminating `BTCF_Multiple` / `saveAllCursors()` allocations during inserts. `db_create_post` also closes `CUR_POSTS` prior to `INSERT INTO posts`.
- **Durable group-commit writes:** `POST /posts` and `POST /posts/:id/like` bind from persistent static buffers and run prepared SQL inside `BEGIN ... COMMIT` (`WAL`, `synchronous=NORMAL`). Responses are staged until `COMMIT` returns `SQLITE_DONE` and the VFS write buffer flushes; a failed commit turns every write response in the pass into a 500 and closes the socket.
- **VFS and `PCACHE2` shims:** `"fsc-wal"` (registered via `sqlite3_vfs_register` over `"unix-excl"`) coalesces sequential commit WAL frames into `<= 131,071`-byte `pwrite` calls without splitting a 24-byte frame header from its 4,096-byte page, flushing before the commit frame returns. A `SQLITE_CONFIG_PCACHE2` wrapper over `xRekey` remaps SQLite's temporary lock-byte key (`262,145`) to `0` to avoid full hash scans on `COMMIT` after B-tree splits, backed by a 64 MiB THP-allocated `SQLITE_CONFIG_PAGECACHE` pool warmed in MRU-preserving order (`likes` PK → `posts_user_id_idx` → `users` → feed tail).
- **Checkpointing:** A `nice 19` (`CKNICE`) background thread on a second `unix-excl` connection runs `PASSIVE` checkpoints every `CKPASS` frames (default `16,000`), keeping persistent `O_RDONLY` fds for DB and WAL so `fadvise(DONTNEED)` never drops POSIX locks. Partial passes drop copied WAL frames and issue async `sync_file_range(SYNC_FILE_RANGE_WRITE)` on the DB; full catch-up passes drop clean DB page cache without a redundant `fdatasync`, end any carried-over read transaction, and arm `g_ck_rewind_pending` so the next main-connection commit rewinds the WAL cleanly while preserving `g_db`'s 64 MiB cache. Both `g_db` and `g_ck_db` set `SQLITE_FCNTL_CHUNK_SIZE` to 64 MiB (with `-DHAVE_POSIX_FALLOCATE=1`), `journal_size_limit=0`, and a blocking `eventfd(EFD_CLOEXEC)` wakes ring 0 on completion. Under 1-vCPU saturation, holds exceeding 15 ms briefly `nanosleep(200 µs)` on busy passes so tail passes finish swiftly. If background checkpoint setup fails at startup, the loop falls back to synchronous `PASSIVE` checkpoints on the main connection.

## Connections and event loop

- **Multi-ring direct descriptors:** Sockets are accepted directly into `io_uring` fixed-file tables (`IORING_REGISTER_FILES2`), scaling up to 12 rings × 65,535 slots past `LimitNOFILE=65535`. Six rings (`PRE_RINGS=6`, 393k slots) are created at startup to avoid mid-ramp contiguous CQ allocation stalls, while secondary `Conn` tables stay demand-paged until used. Rings register their ring fds (`IORING_REGISTER_RING_FDS`).
- **Ring 0 vs. secondary rings:** Ring 0 uses `DEFER_TASKRUN` for batched waiting (`WAIT_MIN=128` single-ring; multi-ring scales `MR_WAIT=64` by `1 / active_rings` with a `WAIT_US=2000` µs timeout and 2-pass `quiet_streak` hysteresis, adding synchronous `UD_SEND`+`UD_CLOSE` counts to `min_complete` and subtracting them from secondary-ring CQ readiness to prevent false zero-wait spins). Secondary rings omit `DEFER_TASKRUN` (keeping `COOP_TASKRUN`) and omit `IORING_ENTER_GETEVENTS` on non-blocking submits unless `IORING_SQ_CQ_OVERFLOW` is set.
- **Accepts, receives, and `ENOBUFS` recovery:** Eight `SO_REUSEPORT` listening sockets (with `TCP_QUICKACK=0` set post-`listen()`) arm `IORING_ACCEPT_MULTISHOT` on the active ring and cancel cleanly before switching rings. Connections use multishot `RECV` into per-ring provided buffer rings (`2,048 × 1 KB`). On `ENOBUFS`, affected slots move to a generation-checked recovery queue drained via bounded `MSG_DONTWAIT` reads before re-arming multishot receive. Every SQE reservation checks `ring_ensure_sqes()` and handles capacity exhaustion without overwriting unconsumed SQEs.
- **Memory layout:** `Conn` is 32 bytes (half a cache line, 2 MiB per ring) with no idle heap allocation and full partial-send (`REQ_F_PARTIAL_IO`) resumption. Fragmented/held requests draw from a demand-paged 4 MiB anonymous `mmap` slab (`4,096 × 1 KiB`), promoting cleanly to heap only past 1 KiB. Responses write body-first into 1 MiB per-batch arenas (16 MiB idle pool; burst arenas unmapped). Code mappings for `server`, `libsqlite3td.so`, `libc.so.6`, and a 64 KiB window around OpenSSL `SHA256_Transform` are `mlock`ed (~3 MB total), and a cgroup v2 PSI/memory governor (strictly own-cgroup, no host-wide `/proc` reads) steps `SO_RCVBUF` from 16 KiB to 8 KiB under memory pressure.
- **Scheduling:** Each pass processes up to `ANSWERS=256` Phase-1 read requests using a LIFO-with-aging (`LIFO_AGE=250 ms` 50% / `500 ms` 100% FIFO) ready deque to combine hot-cache LIFO throughput with bounded tail latency. Write passes open in Phase 2 every `WWIN=20 ms` or immediately once `>= WWIN_BATCH=96` writes are waiting.

## HTTP, JSON, and auth

- Single-pass `u8x16` SIMD scan finds `\r\n`, `\r\n\r\n`, and header line breaks, followed by RFC 9110 `tchar` header-name validation and masked-`u64` header dispatch (`Transfer-Encoding` rejected on all methods, conflicting duplicate `Content-Length` rejected, `Connection: close` takes precedence over `keep-alive`).
- JSON serialization uses a single upfront bounds check per post, register-driven `u8x16` + SWAR8 escaping with a cold tail-called escape slow path, 24-byte timestamp copy, and inline 1/2/6-digit formatting.
- Request bodies and JWT payloads use a strict RFC 8259 / RFC 3629 UTF-8 parser with last-duplicate-key wins, ECMAScript `trim()`, and UTF-8 code-point counting. Every authenticated request verifies HS256 freshly (only the static `JWT_SECRET` ipad/opad key schedule is precomputed at startup) using OpenSSL `SHA256_Transform` (`OSSL_SHA=1` default, with an 8×-unrolled rolling-16 pure-FicshScript fallback), constant-time 32-byte compare, canonical base64url decoding, `alg == "HS256"`, and numeric `exp > now`.

## Local measurements

Tested on an AMD Ryzen 7 7700X with the server pinned to isolated CPU 0 (SMT sibling CPU 8 excluded), load generator on CPUs 1–7, 9–15, against fresh copies of `seed/feed.db` (interleaved A/B, `bench/load.js` request mix):

| Scenario | Throughput | Errors / Timeouts | CPU/req (usr / sys) | p50 / p95 / p99 / max | Peak RSS / Final WAL |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `steady` (22k VUs, 6 rings, ~49 commits/s) | 28,925 req/s | 0 / 0 | 5.44 µs (0.87 / 4.57) | 0.8 / 8.3 / 15.3 / 25.8 ms | 109 MB / 31 MB |
| `multiring` (22k VUs, 6 rings, `HOLDMAX=45000`) | 28,943 req/s | 0 / 0 | 5.37 µs (0.83 / 4.54) | 0.8 / 8.3 / 15.2 / 25.6 ms | 109 MB / 30 MB |
| `sat1` (512 VUs, 1 ring, 0 think) | 203,546 req/s | 0 / 0 | 3.34 µs (0.60 / 2.74) | 2.2 / 4.5 / 8.2 / 28.6 ms | 95 MB / 231 MB |
| `sat5` (3.5k VUs, 6 rings, 0 think) | 194,082 req/s | 0 / 0 | 3.52 µs (0.63 / 2.90) | 2.9 / 251.2 / 253.0 / 265.4 ms | 116 MB / 886 MB |
| `forcehold` (3.5k VUs, 6 rings, `HOLDMAX=25000`) | 193,787 req/s | 0 / 0 | 3.51 µs (0.61 / 2.90) | 2.9 / 251.2 / 253.2 / 297.5 ms | 114 MB / 63 MB |

**Durability:** Hard `SIGKILL` mid-flight across 960 posts + 960 likes under repeated forced WAL rewinds (`HOLDMAX=600 CKPASS=300 WWIN=5`) recovered 960/960 posts and 960/960 likes with `PRAGMA integrity_check = ok`.

## Environment tunables

`CACHE_MB` (64), `PRE_RINGS` (6), `ANSWERS` (256), `WAIT_MIN` (128), `WAIT_US` (2000 µs), `MR_WAIT` (64), `WWIN` (20 ms), `WWIN_BATCH` (96), `LIFO_AGE` (250 ms), `READY_FIFO` (0), `BUFS` (2048), `RCVBUF` (16384), `CKPASS` (16000), `CKNICE` (19), `HOLDMAX` (auto: `min(4 GiB, free_disk/2)`), `HOLDRIDE` (1500 ms), `BTREE` (1), `POSTS_TAIL` (1), `PCACHE` (1), `WALBUF` (1), `OSSL_SHA` (1; `0` selects the pure-FicshScript SHA-256 fallback), `PGO` (1 in `build.sh`), `STATS` (0).

## Credits

All source in `src/*.fsc` is written from scratch in FicshScript, building on architectural techniques documented in earlier submissions:

- `fsharp-uring-delneg` (#437): multi-ring `io_uring` layout, `-DSQLITE_PRIVATE=` SQLite shared library, `SQLITE_CONFIG_PCACHE2` `xRekey` temp-key remap, WAL write-coalescing VFS shim over `unix-excl`, read-transaction carry-over, bounded `ENOBUFS` recovery, `WWIN` batching, persistent-fd `fadvise(DONTNEED)`, and targeted code `mlock`.
- `rust-iouring-kensac` (#264) & `c-iouring-pavlyhalim` (#245): `sqlite3Btree*` cursor reads inside SQLite transactions with startup SQL parity checks, per-slot author cursors, and LIFO-with-aging scheduling.
- `c-iouring-jowinjestine` (#486): build-time GCC PGO on a synthetic scratch database, cgroup/PSI `SO_RCVBUF` governor, `WAIT_MIN` CQE batching, and VFS commit-frame flush boundaries.
- `cpp-io_uring-0329-at` (#526): omitting `DEFER_TASKRUN` on secondary rings (`COOP_TASKRUN`) and skipping `IORING_ENTER_GETEVENTS` on non-blocking submits.
- `swift-iouring-akbashev` (#376): `SQLITE_FCNTL_CHUNK_SIZE=64 MiB`, pre-hold `fdatasync`, and low-priority background checkpointing.
