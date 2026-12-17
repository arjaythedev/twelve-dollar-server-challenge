# FicshScript, raw `io_uring`, SQLite B-tree cursors

Single-threaded HTTP/1.1 server written in pure [FicshScript](https://github.com/FicshScript/FicshScript) (`src/*.fsc`, no custom C code). One event-loop thread drives raw `io_uring` syscalls, HTTP parsing, JSON encoding, HS256 JWT verification, and in-process SQLite reads and writes; a second low-priority thread runs streaming WAL checkpoints.

| | |
|---|---|
| Language | FicshScript 26.3.3.0 (`ficshc`, standalone x86-64 tarball, SHA-256 verified by `install.sh`) |
| Server build | `ficshc -O3 --cpu=x86-64-v3 --memory=fast` (default runtime memory verification enabled; no external runtime or framework; `207 KB` binary) |
| Database | Unmodified SQLite 3.54.1 amalgamation, SHA-256 verified by `build.sh`, compiled with `-DSQLITE_PRIVATE=` + GCC LTO + `--version-script` + `-freorder-blocks-and-partition` + build-time PGO (`1.09 MB` `.so`, zero `libm`/`libcrypto`) |
| Nginx or direct | **Direct**: binds directly to `HOST:PORT` (`0.0.0.0:80` on the benchmark box) |
| Needs | Linux 6.1+ (`io_uring` with `DEFER_TASKRUN`, `COOP_TASKRUN`, `IOU_PBUF_RING_MMAP`, bounded direct accepts, multishot recv, direct descriptors). Retries buffer-ring registration with `resv0=1` for Ubuntu 6.8.0-136+ ([Launchpad #2162843](https://bugs.launchpad.net/ubuntu/+source/linux/+bug/2162843)) and falls back cleanly to anonymous `mmap` / `IORING_OP_PROVIDE_BUFFERS` if needed |

## SQLite reads and writes

`build.sh` compiles stock `sqlite3.c` into `bin/libsqlite3td.so` with `-DSQLITE_PRIVATE=`, `-fno-asynchronous-unwind-tables -fno-unwind-tables`, `-DSQLITE_DEFAULT_LOOKASIDE=512,32`, `-flto=auto`, `-Wl,-z,now -Wl,-s`, and a linker `--version-script` exporting only the 46 symbols imported by `src/sqlite.fsc` (dropping unused `-lm`). LTO-WPA internalizes the remaining ~1,170 SQLite functions for cross-function inlining and trims the library to `1.09 MB`. Before the final link, `src/train.fsc` builds a `VACUUM`-packed synthetic database (`5k` users, `30k` posts, `120k` likes), clears the seeding `.gcda` counts, drives 24 concurrent non-blocking sockets across 1,000 synthetic JWTs (`WWIN=12`, `CKPASS=2000`, `WALKICK_MB=2`, `OSSL_SHA=0`) while validating HTTP 200/201 responses, and feeds the resulting profile to `-fprofile-use -freorder-blocks-and-partition`.

- **B-tree reads (no cross-request caching):** `GET /feed` and `GET /posts/:id` call SQLite's own `sqlite3Btree*` cursor APIs inside the active SQLite transaction and decode the returned record bytes directly into the response arena. No `BtCursor` internals are read or written, and every request queries SQLite fresh. At startup the server checks column layouts and runs a 3× consecutive byte-for-byte parity test against reference SQL on `/feed` and dynamic `min`/`mid`/`max`/missing post IDs, falling back to prepared SQL on any mismatch or schema cookie change.
- **Feed (`GET /feed`) & Single post (`GET /posts/:id`):** Keeps `CUR_POSTS_TAIL` parked at `BTCF_AtLast` (O(1) `sqlite3BtreeLast`, verified against `posts_created_at_id_idx` at startup and guarded by a monotonic `created_at` check on inserts) to read `hi`, then reads posts and authors through shared 32-slot `CUR_POST_POOL[pid & 31]` and `CUR_POST_USER[pid & 31]` pools (101 total cursors; falls back seamlessly to reverse `sqlite3BtreePrevious` walk on any deleted-post ID gap or `< 20` rows). Per-slot cursor-position hints (`g_cur_post_parsed_pid[32]` / `g_cur_user_parsed_uid[32]`, cleared on cursor close/reposition/write) let the handlers skip a redundant seek and size lookup when a cursor still points to the requested nonzero row ID in the same read transaction. Each request calls SQLite to fetch fresh payload bytes and validates the record layout. The hints contain no row data or payload pointers. A zero key always uses a full lookup. Five- and six-byte record headers use a shared fast path for one- to three-byte user IDs and 24-byte timestamps. Other layouts use the general decoder. Likes use bidirectional ping-pong walks on `CUR_LIKES` and `CUR_POST_LIKES[pid & 31]`, decoding every matching index entry fresh on each call and serializing straight from SQLite's pinned leaf pages (`DbPage.nRef >= 1`, `-DSQLITE_OMIT_SHARED_CACHE`, single-threaded `g_db`, strictly read-only prior to serialization).
- **Read-then-write phased passes & LIFO cursor close:** Each pass executes reads first (Phase 1, carrying over `TX_READ` across read-only passes and submitting committed read responses directly via `UD_SEND` without staging), then closes open B-tree cursors in LIFO O(1) order before executing batched writes (Phase 2), eliminating `BTCF_Multiple` / `saveAllCursors()` allocations during inserts. `db_create_post` also closes `CUR_POSTS` prior to `INSERT INTO posts`.
- **Durable group-commit writes (zero re-parse):** When a write arrives during Phase 1, JWT authentication and JSON body validation run once up front (fresh per request, Rule 5; invalid auth/id/JSON responds immediately), and valid writes enqueue as compact `HeldWrite` records (zero raw-HTTP copies or slab allocations for `POST /like`; only validated body + username bytes copied into a resettable bump arena for `POST /posts`). Phase 2 triggers on `g_held_len >= WWIN_BATCH`, `(now - g_last_commit) >= WWIN`, or oldest-held age `>= WWIN` (preventing double-window stalls after partial drains), executes prepared SQL inside `BEGIN ... COMMIT` (`WAL`, `synchronous=NORMAL`), and stages all write responses until `COMMIT` returns `SQLITE_DONE` and the VFS write buffer flushes; a failed commit turns every write response in the pass into a 500 and closes the socket.
- **Exact `50 MiB` (`25 × 2 MiB`) THP `pcache1` & `"fsc-wal"` VFS:** `"fsc-wal"` (registered via `sqlite3_vfs_register` over `"unix-excl"`) coalesces sequential commit WAL frames into `<= 131,071`-byte `pwrite` calls without splitting a 24-byte frame header from its 4,096-byte page, flushing before the commit frame returns. A `SQLITE_CONFIG_PCACHE2` wrapper remaps SQLite's temporary lock-byte key (`262,145`) to `0` on `xRekey` and backs `SQLITE_CONFIG_PAGECACHE` with an exact `50.00 MiB` (`25 × 2 MiB`) 2 MiB-aligned `MADV_HUGEPAGE` + `MADV_COLLAPSE` slab (`11,872` slots × `4,416 B`, stride coprime to 64/64 L1d cache sets, verified against `SQLITE_CONFIG_PCACHE_HDRSZ`, paired with positive `PRAGMA cache_size = 11856` and MRU-preserving startup warmup).
- **Streaming `"fsc-ck"` checkpoint VFS & `O(delta)` WAL eviction (2 GB memory-wall immunity):** A `nice 19` (`CKNICE`) background thread runs `PASSIVE` checkpoints every `CKPASS` frames (default `8,000`, capping uncheckpointed WAL page cache at `~28 MiB`) through a dedicated pure-FicshScript `"fsc-ck"` VFS wrapper (`CKVFS=1`) that coalesces ascending 4 KiB DB writes into a `124 KiB` buffer and pipelines 3 × `1 MiB` gap-split slices through `sync_file_range(SYNC_FILE_RANGE_WRITE)` → `SYNC_FILE_RANGE_WAIT_BEFORE` → `posix_fadvise(POSIX_FADV_DONTNEED)`, keeping `feed.db` OS page cache at **~0.00 MiB** even during sustained multi-hundred-MiB checkpoints. On the WAL side, `WALKICK_MB=2` issues async `SYNC_FILE_RANGE_WRITE` every 2 MiB (including mid-checkpoint ticks inside `"fsc-ck"`), and once frames are safely copied to `feed.db`, `O(delta)` 4096-aligned `WAIT_BEFORE` + `POSIX_FADV_DONTNEED` immediately evicts copied WAL pages (`feed.db-wal` OS cache drops from ~1 GiB to ~9–28 MiB under saturation). `HOLDMAX` scales up to `min(8 GiB, free_disk/2)` for long holds. SQLite can reuse the existing WAL on rewind (`journal_size_limit=-1`). A blocking `eventfd(EFD_CLOEXEC)` wakes ring 0 on checkpoint completion.

## Connections and event loop

- **Compact multi-ring direct descriptors (`PRE_RINGS=6`, 389k+ slots):** Sockets are accepted directly into `io_uring` fixed-file tables (`IORING_REGISTER_FILES2`), scaling up to 12 rings × 65,535 slots past `LimitNOFILE=65535`. Ring sizing uses order-8/7 contiguous CQ allocations (`r0` CQ=32,768, `r1..rN` CQ=16,384, SQ=2,048), `IOU_PBUF_RING_MMAP` kernel-mapped `2048 × 512 B` provided-buffer rings (0 bytes against `RLIMIT_MEMLOCK`, demand-paged on idle rings), and exact `2.00 MiB` `MADV_COLLAPSE` `Conn` tables on `r0..r4` (lazy 4K on `r5+`). Rings register their ring fds (`IORING_REGISTER_RING_FDS`) and cap `io-wq` workers via `IORING_REGISTER_IOWQ_MAX_WORKERS(1,1)`.
- **Split-Phase TX-Burst / RX-Harvest `DEFER_TASKRUN` loop:** Every ring enables `SINGLE_ISSUER | DEFER_TASKRUN | COOP_TASKRUN | TASKRUN_FLAG | SUBMIT_ALL`. At the end of each pass, Step 6 submits all queued sends/accepts across `r1..rN` via pure `ring_submit_only()` (without `GETEVENTS`, packing TX bursts together before RX harvest), and Step 7 submits `r0` via combined `ring_submit_and_flush()` when busy or scaled batched wait (`WAIT_MIN=128`, `WAIT_US=2000` µs, `MR_WAIT=128`) when clear. Phase 0 drains all deferred secondary-ring `task_work` via `ring_flush_taskrun()` (`IORING_ENTER_EXT_ARG` zero timeout with `min_complete = cq_ready + 256`), bypassing Linux's `IO_LOCAL_TW_DEFAULT_MAX=20` per-enter cap so secondary rings never throttle under multi-ring load.
- **Zero-cancel bounded accepts, `TCP_DEFER_ACCEPT`, & `ENOBUFS` recovery:** Eight `SO_REUSEPORT` listening sockets (`backlog=65535`, `TCP_DEFER_ACCEPT=1`, `TCP_QUICKACK=0` post-`listen()`) arm bounded single-shot direct accepts (`512` inflight, `640`-slot rollover margin), switching accept rings cleanly with zero multishot cancel storms. On `ENOBUFS`, affected slots move to a generation-checked recovery queue drained via bounded single-shot `MSG_DONTWAIT` reads (`<= 1,024` per round, up to 8 rounds) before re-arming multishot receive.
- **Zero-copy overload queue & lean RSS:** `Conn` is 32 bytes (half a cache line) with full partial-send (`REQ_F_PARTIAL_IO`) resumption. Under overload (`g_answers_left == 0`), `srv_on_data()` still parses HTTP once from the L1-hot pbuf and pushes a 24-byte `ReadyReq` directly onto the demand-paged `g_ready_q` (524,288 slots, 12 MiB at full capacity) (zero `part_slab` copy, zero second parse) or validates up to 512 writes/pass straight into `g_held_q`. Multi-chunk/pipelined requests use a 512 KiB demand-paged slab (`512 × 1 KiB`), and responses use 1 MiB arenas (`MAX_FREE_ARENAS=4`; burst arenas unmapped; idle queue tail pages reclaimed via `MADV_DONTNEED`). A slimmed `mlock` pins 100% of `/server`, 100% of `libsqlite3td.so`, and PTE-present pages of `libc.so.6` (`2.6 MiB` total `VmLck`, plus two one-shot re-pins at `t=15s`/`45s`).
- **Rotating fair reap & adaptive FIFO-to-LIFO `slo_salvage`:** Ring reap rotates its start index every pass (`g_reap_cursor`) and slices fast-path budget across active rings under overload (`ANSWERS=192`). When `g_ready_q` is shallow (`oldest < 35 ms && len <= 1024`), Phase 1 drains 50% FIFO to clear brief spills in ~2–15 ms; under sustained overload (`oldest >= 35 ms || len > 1024`), LIFO shields fresh `< 35 ms` arrivals from 40 ms `TCP_DELACK_MIN` bare-ACK spirals while reserving 25% head salvage at `[400..950 ms]` (strictly below the `500 ms` p95 and `1,000 ms` p99 SLOs), a `<= 8`/pass uncork trickle at `(950 ms .. 8 s)`, 50% at `LIFO_AGE=8000 ms`, and 100% at `LIFO_FAILSAFE=24000 ms`.

## HTTP, JSON, and auth

- Single-pass `u8x16` SIMD scan finds `\r\n`, `\r\n\r\n`, and header line breaks, followed by RFC 9110 `tchar` header-name validation and masked-`u64` header dispatch (`Transfer-Encoding` rejected on all methods, conflicting duplicate `Content-Length` rejected, `Connection: close` takes precedence over `keep-alive`).
- JSON serialization checks capacity once per post. Two 16-byte vectors share a single escape mask. The unsigned minimum combines tests for control bytes, quotes and backslashes. Strings that need escaping switch to the scalar writer at the first affected block.
- Feed and single-post requests use two compile-time specializations of `serve_read`. A queued read passes the already validated post ID and keep-alive flag directly to its handler.
- `std.env` reads configuration into caller-owned buffers. `std.dynlib` handles the optional OpenSSL lookup at startup and the SQLite profiling hook at shutdown.
- Request bodies and JWT payloads use a strict RFC 8259 / RFC 3629 UTF-8 parser with last-duplicate-key wins, ECMAScript `trim()`, and UTF-8 code-point counting. Every authenticated request verifies HS256 freshly (only the static `JWT_SECRET` ipad/opad key schedule is precomputed at startup) using the built-in SHA-256 with compile-time rotation counts and paired expansion of its 16-word rolling schedule (`OSSL_SHA=0` default, eliminating `libcrypto.so.3` and 5 transitive compression libraries for `-6.0 MiB` clean RSS and `-2.2 MiB` `VmLck`), constant-time 32-byte compare, canonical base64url decoding, `alg == "HS256"`, and numeric `exp > now`.

## FicshScript 26.3.3.0 source port

The server and training program use `std.env` and `std.dynlib`. Read dispatch uses a constant generic parameter, JSON escaping checks paired vectors, and SQLite row decoding accepts read-only slices. Write batching remains at 12 ms.

These native laptop runs used 330,000 sessions, a 60-second ramp, five-minute holds and the same client seed. The client and server shared the laptop. All four holds completed with zero HTTP errors.

| Version | p95 (ms) | p99 (ms) | Server CPU (µs/request) |
|---|---:|---:|---:|
| Before source port | 9.12 | 16.26 | 8.64 |
| Initial port with the same SQLite library | 7.02 | 13.14 | 8.25 |
| Final decoder and freshly trained SQLite | 12.74 | 169.00 | 9.14 |
| Identical final build, repeated | 9.24 | 16.02 | 9.05 |

The first final-build run had four one-second windows above 1 s p99, with both server queueing and client scheduling delays. This did not recur on the repeat. The results do not establish a capacity gain on the competition server.

## Native laptop comparison before the source port

A local epoll client ran 330,000 persistent loopback sessions on a Core i5-1145G7 with Linux 7.3.6. Each build used a fresh copy of the challenge seed, a 60-second ramp and a five-minute hold. The client followed the challenge's feed, post, like and create sequence with think times. Only the hold is measured. These are single local runs with a shared client and server host. The official k6 score requires a separate load generator and the challenge VM.

| Compiler | Write window | SQLite build | Requests/s | p95 (ms) | p99 (ms) | Errors |
|---|---:|---|---:|---:|---:|---:|
| 26.2.1.3 | 20 ms | #592 baseline | 34,916 | 13.18 | 22.55 | 0 |
| 26.3.3.0 | 20 ms | Same library | 34,916 | 12.80 | 22.31 | 0 |
| 26.3.3.0 | 12 ms | Same library | 34,921 | 6.93 | 13.05 | 0 |
| 26.3.3.0 | 12 ms | Retrained with 12 ms window | 34,917 | 9.32 | 17.56 | 0 |

The default write window is now 12 ms. Shorter batches reduced write latency in these runs and increased peak WAL file size from 5,760 to 6,321 MiB in the rebuilt candidate. Set `WWIN=20` to compare with the previous window. The commit barrier and scheduler are unchanged.

## Historical local measurements (PR #583 vs PR #592, ficshc 26.2.1.3)

Tested back-to-back on Linux (`7.3.7`, `btrfs` real disk) with the server pinned to isolated CPU 0 (SMT sibling excluded) and a multi-threaded C `epoll` load generator on separate cores against fresh copies of `seed/feed.db` (`bench/load.js` request mix):

| Metric / Scenario | PR #583 Baseline | PR #592 | Delta |
| :--- | ---: | ---: | ---: |
| Startup `VmRSS` / `VmLck` / `Private_Clean` | `96.3 / 4.8 / 9.8 MB` | **`69.4 / 2.6 / 3.8 MB`** | **`-26.9 MB` RSS (`-28%`)** |
| Startup `AnonHugePages` / Loaded `.so`s | `75.8 MB` / `10 .so`s | **`61.4 MB` (exact 60 MiB) / `3 .so`s** | **Zero THP waste, `-7 .so`s** |
| `bin/libsqlite3td.so` / `ficshc` surviving checks | `1,285 KB` / `672` (`101` bounds) | **`1,093 KB` / `384` (`19` bounds)** | **`-15%` `.so`, `-81%` bounds** |
| `micro_post_192` (`GET /posts/:id`, 192 conns) | `211.5k rps`, `3.17 µs`, `max 3.54 ms` | **`218.9k rps`, `3.02 µs`, `max 2.56 ms`** | **`+3.5%` rps, `-4.7%` CPU** |
| `micro_feed_192` (`GET /feed`, 192 conns) | `1.36 µs` usr, `87.3 MB` RSS | **`1.30 µs` usr, `61.8 MB` RSS** | **`-4.4%` usr, `-25.5 MB` RSS** |
| `micro_like_64` (`POST /like`, 64 conns) | `p99 58.9 ms`, `max 93.8 ms`, `17.23 µs` | **`p99 31.9 ms`, `max 70.0 ms`, `17.05 µs`** | **`-46%` p99, `-25.6 MB` RSS** |
| `write_ck` (`CKPASS=4000`, `mincore`) | `feed.db` **`4.89 MiB`**, `max 26.9 ms` | `feed.db` **`0.00 MiB` (0 pages!)**, `max 21.6 ms` | **Zero DB OS cache, `-20%` max** |
| `steady_5ring` (4k conns, 100ms think, 5 rings) | `734 passes/s`, `feed.db` `20.89 MiB`, `107.1 MB` RSS | **`411 passes/s`, `feed.db` `0.00 MiB`, `70.0 MB` RSS** | **`-44%` passes/s, `-37.0 MB` RSS** |
| `sat_5ring_mc` (4k conns, 5ms think, 1.2 GiB WAL) | `RSS 109.9 MB`, `db 25.1 MiB`, `wal 994.2 MiB` | **`RSS 71.8 MB`, `db 0.05 MiB`, `wal 9.34 MiB`** | **`-1,047 MiB` total RAM+cache!** |
| `sat_5ring` (CPU-constrained ~2.5 GHz / droplet-speed) | `50.7k rps`, `p50 29.2 ms`, `p99 923 ms`, `max 1102 ms` | **`71.8k rps`, `p50 4.2 ms`, `p99 434 ms`, `max 447 ms`** | **`+41.7%` rps, `2.1×` p99, `-5.9%` CPU** |
| `ramp_burst` (CPU-constrained, 4.2k conns / 4s ramp) | `55.6k rps`, `p50 50.6 ms`, `tot 10.52 µs` | **`63.6k rps`, `p50 4.2 ms`, `tot 9.12 µs`** | **`+14.4%` rps, `-13.3%` CPU (`-13.9%` sys)** |
| **Live `bench/load.js` cgroup** (`160k` real conns, `320k`-VU RPS = `33.9k/s`, `MemoryMax=780M`, `SwapMax=0`, `CPUQuota=26%`) | **OOM-KILLED at 82s** (`326k` errs, `HOLD p95 71 ms / p99 180 ms`, `150 ms` PSI) | **PASS** (`0` errs, `HOLD p95 18.1 ms / p99 56.9 ms`, `0` PSI, `peak 748M`, `727M` w/ `CKPASS=8000`) | **Survives knife-edge RAM+CPU wall (`-71 MiB` peak cgroup RAM!)** |
| **Full 5-min `bench/load.js` hold** (`60s/300s/30s`, `160k` conns, `320k`-VU RPS, **`MemoryMax=750M`**, `CPUQuota=26%`) | *(OOM-killed @ `780M` in 82s)* | **PASS: `11.80M` reqs, `0` errs, `HOLD p95 38.4 ms / p99 69.8 ms / max 494.7 ms`, `peak 742M`, `db 0.00 MiB`, `wal 18.8 MiB` (of `5.39 GiB`)** | **Zero requests `>500 ms` across 10.16M hold reqs!** |

**Conformance & torture verification:** Official `test/run.sh` passes **42/42** (`28.4 s` incl. LTO+PGO). Also passes `BTREE=0` (42/42), 5-request HTTP/1.1 pipelining + `Connection: close`, `CF_PEER_EOF` (`SHUT_WR`) under `ANSWERS=4` overload, `>512 B` 500-char UTF-8 fragmented chunks, 1,024 simultaneous write burst, 6-ring zero-cancel rollover (`RING_SLOTS=1024`, 4,600/4,600 simultaneous connections, 0 drops), and hard `SIGKILL` crash durability (30/30 committed posts + 30/30 likes recovered intact + `PRAGMA integrity_check: ok`).

## Environment tunables

`CACHE_PAGES` (11872; `50.00 MiB` exact `25 × 2 MiB` THP), `PRE_RINGS` (6), `ANSWERS` (192), `WAIT_MIN` (128), `WAIT_US` (2000 µs), `MR_WAIT` (128), `WWIN` (12 ms), `WWIN_BATCH` (96), `LIFO_AGE` (8000 ms), `LIFO_FAILSAFE` (24000 ms), `READY_FIFO` (0), `BUFS` (2048), `BUFSZ` (512), `RCVBUF` (16384), `DEFACC` (1), `CKPASS` (8000), `CKNICE` (19), `CKVFS` (1), `WALKICK_MB` (2), `DBDROP_MS` (2000), `HOLDMAX` (auto: `min(8 GiB, free_disk/2)`), `HOLDRIDE` (1500 ms), `BTREE` (1), `POSTS_TAIL` (1), `PCACHE` (1), `WALBUF` (1), `OSSL_SHA` (0; `1` selects OpenSSL `SHA256_Transform`), `PGO` (1 in `build.sh`), `STATS` (0).

### Optional pressure controls

The default read budget stays at 192 answers per pass. The training program
uses a synthetic mix of 46% feed, 45.7% individual reads, 6.9% likes, 0.9%
creates and 0.5% missing IDs. It includes older posts to exercise lookups
that reposition the same SQLite cursors as feed requests.

| Variable | Default | Effect |
|---|---:|---|
| `WWIN_MAX` | 0 | Set above `WWIN` and at most 32 ms to widen the window under sustained queue pressure. The batch trigger remains active and the oldest write uses the same bounded window. |
| `RECOVERY_US` | 0 | A value below `WAIT_US` shortens the wait after a backlog when other completions or deferred work are pending. The wake threshold is capped at 32 during recovery. |
| `CKPASS_MAX` | 0 | Set above `CKPASS` and at most 32,768 frames to raise the checkpoint interval after a slow pass (at least 250 ms) and reduce it after a fast one (under 125 ms). Larger intervals can increase page-cache pressure. |
| `WAL_TRIM` | 0 | Set to 1 to shrink the WAL on the first commit after a rewind. Reuse avoids truncation on that commit and can retain the peak file allocation for the lifetime of the open database. `HOLDMAX` is a soft threshold in frames, with the existing hard threshold at 125% of it. |
| `STATS` | 0 | Level 1 emits one status line per second. Level 2 adds read and write queue peaks, oldest sampled read age, active pass and wait times, commit latency, checkpoint elapsed time, frames, committed changes, queue overflows and rewind counts. |

Commit p95 and p99 are upper bounds for each reporting interval, rounded up
to power-of-two microsecond buckets and capped at the observed maximum.
Checkpoint time includes scheduling and notification. All controls use
ordinary application state. Writes still wait for successful commit in WAL
mode with `synchronous=NORMAL`.

## Credits

All source in `src/*.fsc` is written from scratch in FicshScript, building on architectural techniques documented in earlier submissions:

- `fsharp-uring-delneg` (#437, #516, #569): multi-ring `DEFER_TASKRUN` `io_uring` layout, `-DSQLITE_PRIVATE=` SQLite shared library, `SQLITE_CONFIG_PCACHE2` `xRekey` temp-key remap, WAL write-coalescing VFS shim over `unix-excl`, read-transaction carry-over, bounded `ENOBUFS` recovery, `WWIN` batching, pre-validated held-write queue, 8 s LIFO aging, periodic async WAL writeback, persistent-fd `fadvise(DONTNEED)`, `IOU_PBUF_RING_MMAP`, `MADV_COLLAPSE` THP slabs, `TCP_DEFER_ACCEPT`, and code pinning.
- `rust-iouring-kensac` (#264) & `c-iouring-pavlyhalim` (#245): `sqlite3Btree*` cursor reads inside SQLite transactions with startup SQL parity checks, `WAIT_MIN`/`WAIT_US` ring-0 batching, and per-slot cursor pools.
- `c-iouring-jowinjestine` (#486): build-time GCC PGO on a synthetic scratch database, periodic clean DB `fadvise(DONTNEED)` + async WAL writeback on the checkpoint worker, and VFS commit-frame flush boundaries.
- `cpp-io_uring-0329-at` (#526): bounded-answer passes, 8 s LIFO aging, `MSG_WAITALL` sends, and targeted `mlock`.
- `swift-iouring-akbashev` (#376): `SQLITE_FCNTL_CHUNK_SIZE=64 MiB`, pre-hold `fdatasync`, and low-priority background checkpointing.
