# blood-iouring-davidhsv

100% pure [Blood](https://github.com/anomalyco/blood) (`v0.0.25`) direct HTTP/1.1 server for the Twelve-Dollar Server Challenge — **zero custom C shims**, statically linked against **stock unmodified SQLite 3.54.1** with **cross-language LLVM Full LTO + unified PGO**.

## Architecture

- **Pure Blood + Whole-Program Cross-Language LTO & Unified PGO**:
  - Every subsystem (raw `io_uring`, HTTP/1.1 parser/serializer, HMAC-SHA256 JWT verifier, SQLite VFS shims, `PCACHE2` wrapper, B-tree cursor engine, and anonymous code-page migrator) is written in pure Blood (`src/*.blood`).
  - `build.sh` downloads and SHA-256 verifies stock unmodified SQLite 3.54.1 (`sqlite-amalgamation-3540100.zip`), compiles `sqlite3.c` to LLVM bitcode (`clang -flto=full`) with 7 amalgamation-safe OMIT/disable flags, links it statically into Blood's LLVM Full LTO link (`ld.lld`), and runs an on-box 2-pass unified LLVM PGO build (`--train` on a synthetic scratch database using realistic `sub="42"` / `72 B` post records so LLVM trains the real 6-byte-header fast path).
  - Final stripped binary is **1.6 MiB** (`1,630,520 B`) and dynamically links only `libc.so.6`.

- **Multi-Ring `io_uring` Networking (`src/uring.blood`, `src/server.blood`)**:
  - Raises soft `RLIMIT_NOFILE` up to the hard limit at startup and pre-allocates 6 `io_uring` rings (`MAX_RINGS=12`) with sparse direct files (`IORING_REGISTER_FILES2` + `IORING_RSRC_REGISTER_SPARSE`), `IORING_SETUP_SINGLE_ISSUER | DEFER_TASKRUN | COOP_TASKRUN | TASKRUN_FLAG | NO_SQARRAY | SUBMIT_ALL | CQSIZE`, `IORING_REGISTER_RING_FDS`, and `IORING_REGISTER_IOWQ_MAX_WORKERS(1, 1)` per ring.
  - Asymmetric CQ sizing: `CQ=32768` on ring 0 and `CQ=16384` on secondary rings (`r1..rN`), saving ~8.5 MiB kernel memory across 6 rings at scale.
  - `2048 × 512 B` provided buffer rings per ring via `IOU_PBUF_RING_MMAP` (with Ubuntu 6.8 Launchpad #2162843 `resv0=1` retry and legacy fallbacks) + bounded `ENOBUFS` single-shot `MSG_DONTWAIT` recovery rounds.
  - 8 `SO_REUSEPORT` listener sockets (`TCP_DEFER_ACCEPT=1`, `TCP_QUICKACK=0` post-`listen()` to piggyback ACKs on responses, `SO_RCVBUF=16384`, `TCP_NODELAY=1`, backlog `4096`) with per-listener in-flight direct accepts (512 total) and automatic zero-cancel ring rollover.
  - Compact cache-friendly structures (`32 B` `Conn`, `24 B` `ReadyReq`, `40 B` `HeldWrite` + 16 MiB write bump arena) and strict burst-retained RSS caps: **2 MiB `MADV_COLLAPSE` THP** refcounted output arenas capped at **4 retained** (`8 MiB`, excess arenas `munmap`'d on `refs == 0`), partial-read chunk freelist capped at **512 × 4 KiB** (`2 MiB`), and `MADV_DONTNEED` on the write bump arena tail after bursts `> 64 KiB`.
  - Bounded zero-syscall RX harvest (`IORING_SQ_TASKRUN | CQ_OVERFLOW`, 1 enter normally, 2 only on overflow), split-phase pure TX burst (`ring_submit_only` on secondary rings, adaptive `WAIT_MIN`/`WAIT_US` with synchronous-completion accounting on ring 0), `slo_head_quota` DelACK shield with mild-burst FIFO guard (`head_age < 35 ms && qlen <= 1024`), and **intra-pass micro-phase read batching** (batching `/feed` together and insertion-sorting `/posts/:id` by `post_id ASC`).

- **HTTP/1.1, JWT & Anonymous Code Migration (`src/http.blood`, `src/jwt.blood`, `src/pages.blood`)**:
  - Zero-copy AVX2 (`std.simd.u8x32`) `\r\n\r\n` framing scan, word-level GET request-line fast paths, 3-word `Connection: keep-alive\r\n` fast skip, 8-byte SWAR CRLF header scanning, direct 1–8 digit `write_u64_dec` with little-endian `DIGITS2_U16` table, multi-tier AVX2/SSE/SWAR JSON string escaping, and `wr_u64` response templates with zero-copy in-place HTTP headers.
  - Pre-hashed HMAC-SHA256 ipad/opad states, single compact non-inlined rolling-16 SHA-256 compression (`verify_bearer` shrunk to `13.5 KiB` so the full auth path stays L1i-resident), 64-bit unrolled base64url decoding, register-only 43-char canonical signature decoding with constant-time 32-byte compare, zero-copy fast path for standard JWT payloads, and strict RFC 8259 JSON fallback.
  - Startup anonymous code-page migration (`/proc/self/maps` + `/proc/self/pagemap` + `/proc/self/mem` COW) with `posix_fadvise(DONTNEED)` strictly scoped to this submission's own directory (Rule 11 compliant).

- **Rule-Compliant SQLite 3.54.1 Storage Engine (`src/vfs.blood`, `src/storage.blood`)**:
  - **100% stock unmodified SQLite 3.54.1**: zero private `BtCursor` struct field writes, zero `sqlite3BtreeInsert`, zero cross-request read coalescing or response/JWT caching.
  - **50.00 MiB 2 MiB-aligned `MADV_COLLAPSE` THP pagecache slab** (`11,872 × 4,416 B`, coprime L1d stride) via `SQLITE_CONFIG_PAGECACHE`, plus a pure-Blood `@c_fn` `PCACHE2` `xRekey` wrapper remapping `PENDING_BYTE` pgno `262145 <-> 0`.
  - **`blood-wal` VFS** (over `unix-excl`): coalesces sequential WAL writes up to `131,071 B` (`0x1FFFF`), flushing immediately when a commit frame's page lands.
  - **`blood-ck` VFS** (over `unix-excl`): coalesces ascending checkpoint DB writes up to `31 × 4 KiB` (strictly gated on `SQLITE_FCNTL_CKPT_START..DONE`) with a 3-stage 1 MiB byte-counted 4 KiB-aligned `sync_file_range` + `posix_fadvise(DONTNEED)` eviction pipeline, mid-checkpoint WAL writeback, and O(delta) eviction of already-copied WAL frames.
  - **Delta-tracked background checkpointer** (`nice 19`, blocking `EFD_CLOEXEC` completion eventfd): tracks `copied_mark` (`uncopied = wal_frames - copied_mark >= CKPASS`) and leaves `TX_READ` untouched on normal `PASSIVE` passes — releasing the read mark and rewinding the WAL only when approaching the disk soft limit `min(8 GiB, free_disk / 2)` (via `statvfs`), avoiding unaligned WAL overwrite read-modify-write stalls.
  - **Shared 32-slot `pid & 31` B-tree cursor pools** across `GET /feed` and `GET /posts/:id`, snapshot-scoped parsed-cell cursor hints, dedicated `CUR_SLOT_POSTS_WALK` scratch cursor on `POST /posts/:id/like` existence misses (never evicting hot `/feed` cursors) + `post_verified` bit skipping redundant `posts` seeks in `TX_WRITE`, stable batch write sorting (creates first in arrival order, then likes by `(user_id, post_id)` ASC), bidirectional ping-pong `likes_post_id_idx` scans with O(1) feed range tally, LIFO cursor-close stack, startup `SQLITE_CHECKPOINT_TRUNCATE`, monotonic tail & B-tree-vs-SQL parity verification, and MRU-preserving startup cache warm-up (`likes` PK → `posts_user_id_idx` → `users` → hot 200 posts & likes tail → `posix_fadvise(DONTNEED)`).

## Crash-Durability Verification (`kill -9`)

All writes execute inside a `BEGIN IMMEDIATE ... COMMIT` SQLite WAL transaction (`PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL`), and staged HTTP `201`/`200` responses are submitted to `io_uring` strictly **after** `COMMIT` succeeds.

Verified end-to-end on a fresh copy of `seed/feed.db`:
1. Started `./server`, sent `POST /posts` (received `201 Created`, `id=500001`) and `POST /posts/500001/like` (received `201 Created`).
2. Immediately sent `kill -9` (`SIGKILL`) to the server PID (`feed.db-wal` = `152,472 B`).
3. Restarted `./server` against the same database file and requested `GET /posts/500001` → returned `200 OK` with exact post body and `"like_count": 1`.

## Local Measurements (Not an Official Score)

Measured locally on Ubuntu 24.04 x86-64 (Intel Xeon Platinum 8581C, Linux 6.18.65, server pinned to 1 vCPU core 0, Go `loadbench` on cores 1–3, fresh `seed/feed.db` copy per run, `0` errors across all runs). Compared head-to-head on the same box against `#1 ficshscript-iouring-32bitx64bit`.

### Host 4-Suite (`taskset -c 0` vs `1–3`)

| Suite | Submission | RPS | CPU% | µs/req | p50 / p95 / p99 / p99.9 / Max (ms) | PkRSS | WAL |
|---|---|---:|---:|---:|---:|---:|---:|
| **`sat512`** (512 VUs, 20s) | **`blood-iouring-davidhsv`** | **126,682** | 81.8% | **6.49** | `3.55 / 8.13 / 12.80 / 16.64 / 27.68` | 73.8M | 1155M |
| `sat512` (512 VUs, 20s) | `ficshscript-iouring-32bitx64bit` | 120,584 | 86.4% | 7.22 | `3.74 / 8.83 / 13.18 / 17.92 / 37.64` | 61.5M | — |
| **`hc20`** (2k VUs, `think=0.02`, 20s) | **`blood-iouring-davidhsv`** | **10,437** | **14.5%** | **13.89** | `1.58 / 5.25 / 11.78 / 13.18 / 14.90` | 64.8M | 119M |
| `hc20` (2k VUs, `think=0.02`, 20s) | `ficshscript-iouring-32bitx64bit` | 10,443 | 15.8% | 15.18 | `1.34 / 5.18 / 11.26 / 12.80 / 18.31` | 59.4M | — |
| **`tp64`** (64 VUs, 20s) | **`blood-iouring-davidhsv`** | **24,745** | **18.4%** | **7.46** | `2.30 / 8.58 / 12.80 / 13.44 / 62.66` | 72.0M | 250M |
| `tp64` (64 VUs, 20s) | `ficshscript-iouring-32bitx64bit` | 24,476 | 20.5% | 8.38 | `2.26 / 8.77 / 12.67 / 13.31 / 106.8` | 59.8M | — |
| **`soak60`** (2k VUs, 60s, 5% churn) | **`blood-iouring-davidhsv`** | **20,527** | **25.5%** | **12.45** | `2.24 / 6.08 / 12.29 / 13.95 / 37.17` | 72.7M | 584M |
| `soak60` (2k VUs, 60s, 5% churn) | `ficshscript-iouring-32bitx64bit` | 20,527 | 25.8% | 12.57 | `2.24 / 5.89 / 12.29 / 13.57 / 23.26` | 60.3M | 584M |

### Official-Spec Docker Scale Suite (`--cpus=1 --cpuset-cpus=0 --memory=2g --memory-swap=2g`, 0 errs / 0 reconn / 0 throttled / 0 OOM)

| Scale Test | Submission | RPS | CPU% | µs/req (user / sys) | p50 / p95 / p99 / p99.9 / Max (ms) | PkMem (Anon / File / Kern) | WAL |
|---|---|---:|---:|---:|---:|---:|---:|
| **20k VUs** (`nofile=65535`, single ring) | **`blood-iouring-davidhsv`** | **21,082** | **27.6%** | **13.16** (`1.48s`/`6.84s`) | `2.30 / 8.00 / 17.92 / 95.23 / 129.34` | `192.0M` (`68.8`/`38.3`/`84.2M`) | 370M |
| 20k VUs (`nofile=65535`, single ring) | `ficshscript-iouring-32bitx64bit` | 21,050 | 29.6% | 14.14 (`1.73s`/`7.20s`) | `2.30 / 9.60 / 44.54 / 95.23 / 184.94` | `186.7M` (`64.3`/`36.3`/`84.1M`) | 370M |
| **45k VUs 3-Ring** (`nofile=20000`, `r0→r1→r2`) | **`blood-iouring-davidhsv`** | 18,968 | **28.9%** | **15.29** (`1.45s`/`7.25s`) | `2.53 / 103.42 / 299.01 / 917.5 / 1059.5` | `286.9M` (`71.8`/`37.7`/`176.3M`) | 433M |
| 45k VUs 3-Ring (`nofile=20000`, `r0→r1→r2`) | `ficshscript-iouring-32bitx64bit` | 19,190 | 31.2% | 16.34 (`1.78s`/`7.62s`) | `2.56 / 112.64 / 319.49 / 606.2 / 1069.9` | `272.1M` (`58.0`/`36.9`/`176.1M`) | 440M |
| **70k VUs Rollover** (`nofile=65535`, `r0→r1`) | **`blood-iouring-davidhsv`** | 21,010 | **32.4%** | **15.48** (`1.50s`/`8.25s`) | `2.78 / 327.68 / 532.48 / 1228.8 / 1606.4` | `394.7M` (`71.7`/`48.1`/`271.4M`) | 481M |
| 70k VUs Rollover (`nofile=65535`, `r0→r1`) | `ficshscript-iouring-32bitx64bit` | 21,477 | 33.6% | 15.71 (`1.93s`/`8.19s`) | `2.82 / 434.18 / 548.86 / 1261.6 / 1667.3` | `375.1M` (`65.7`/`36.9`/`271.1M`) | 496M |

## What Was Tried and Left Out

- **Custom pure-Blood `PCACHE2` (direct-mapped L2 + 2-bit CLOCK)**: Prototyped and microbenchmarked against stock `pcache1` on SQLite 3.54.1; was **13–32% slower** (`220 vs 194 ns/seek` warm, `4,743 vs 3,580 ns` cursor cycle, `547 vs 475 ns/seek` under eviction) because stock `pcache1FetchNoMutex` has zero group mutex without `SQLITE_ENABLE_MEMORY_MANAGEMENT` and Full-LTO inlines cleanly inside `sqlite3.c`, whereas `@c_fn` `PCACHE2` pays indirect-call + effect-boundary overhead. Kept stock `pcache1` + our minimal `xRekey` wrapper.
- **`INSERT INTO likes ... SELECT ... WHERE EXISTS(...)`**: Microbenchmarked **9.5–33% slower** (`14.9–23.5 µs/like`, 44 VDBE opcodes + coroutine) than `INSERT ... VALUES (?1, ?2, ?3) ON CONFLICT DO NOTHING` (`13.6 µs/like`, 28 opcodes) paired with our Phase-1 `post_exists_in_read` + `post_verified` bit.
- **`std.crypto.HmacSha256` & 8-way AVX2 batched SHA-256**: Blood's `std.crypto.HmacSha256` suffered a 32× regression (`6,668 ns/JWT`) under `BLOOD_CPU=native` due to a missing `vzeroupper` before SSE `sha256rnds2`, and Synteq's Cascade Lake Xeon 8260 lacks SHA-NI anyway. A pure-Blood 8-way AVX2 prototype hit `123–130 ns/JWT` (2.45× faster than our `303 ns` scalar HMAC), but since authenticated writes are only 7.8% of workload traffic (`~14 ns/req` total), cross-request deferred JWT batching wasn't worth the added complexity.
- **Linked `ACCEPT → RECV` (`IOSQE_IO_LINK`, PR #652)**: Doubles SQE pressure per accept and requires an 8-state userspace slot reservation FSM with zero steady-state hold CPU savings since `TCP_DEFER_ACCEPT=1` already delivers request bytes on `ACCEPT` completion.
- **`-DSQLITE_OMIT_AUTOVACUUM`**: Tested and removed because `seed/feed.db` has `PRAGMA auto_vacuum = 1` (`FULL`), causing SQLite compiled with `SQLITE_OMIT_AUTOVACUUM` to open the database read-only (`SQLITE_READONLY`).

## Credits & Inspirations

This submission builds on techniques pioneered by top entries in the challenge:
- **`ficshscript-iouring-32bitx64bit`** (#1, 320k): multi-ring `io_uring` direct-file architecture, `IOU_PBUF_RING_MMAP` + Ubuntu 6.8 `resv0=1` fix, split-phase TX burst + `r0_sync` accounting, `slo_head_quota` DelACK shield, 50 MiB coprime THP pagecache + `PCACHE2 xRekey` remap, `fsc-wal`/`fsc-ck` coalescing & 3-stage slice eviction VFSes, delta-tracked background checkpointer, shared 32-slot `pid & 31` cursor pools + ping-pong likes scans, and on-box PGO training.
- **`fsharp-uring-delneg`** (#2t, 310k): `Pages.fs` anonymous memory code-page migration via `/proc/self/pagemap` + `/proc/self/mem`.
- **`holyphp-io-uring-elifoxcoder`** (#4t, 304k): intra-pass micro-phase read batching (sorted `post_id` reads) and 2 MiB THP refcounted output arenas.
- **`rust-iouring-kensac`** (#2t, 310k), **`nish-std-amritk`** (#6t, 300k), and **PR #652**: clean `TX_READ` coordination, mild-burst FIFO scheduling (`< 35 ms && qlen <= 1024`), and direct 5–8 digit decimal formatting.
- **`blood-iouring-oh-meh`** (#25t, 270k): Blood toolchain packaging and `@overflow(wrap)` hot-loop idioms.

## Build & Run

```bash
# Install dependencies (Ubuntu 24.04 x86-64, as root)
sudo bash install.sh

# Build with 2-pass cross-language LLVM Full LTO + Unified PGO
bash build.sh

# Fast single-pass Full LTO build without PGO (for development)
NO_PGO=1 bash build.sh

# Run (respects HOST, PORT, SQLITE_PATH, JWT_SECRET)
HOST=127.0.0.1 PORT=3000 SQLITE_PATH=./feed.db JWT_SECRET=twelve-dollar-challenge bash start.sh
```

## Runtime Tuning Environment Variables

| Variable | Default | Description |
|---|---:|---|
| `HOST` | `0.0.0.0` | IPv4 bind address |
| `PORT` | `80` | TCP listen port |
| `SQLITE_PATH` | `./feed.db` | Path to SQLite database |
| `JWT_SECRET` | `twelve-dollar-challenge` | HS256 JWT signing secret |
| `BLOOD_ANSWERS` | `256` | Max read responses drained per event-loop pass |
| `BLOOD_WWIN` | `12` | Write-batch coalesce window (ms) |
| `BLOOD_WWIN_BATCH` | `96` | Max writes coalesced before immediate flush |
| `BLOOD_WAIT_US` | `2000` | Ring-0 `io_uring_enter` wait timeout (µs) |
| `BLOOD_WAIT_MIN` | `128` | Ring-0 target `min_complete` batch size |
| `BLOOD_CKPASS` | `8000` | Uncopied WAL frame threshold for async `PASSIVE` checkpoint |
| `BLOOD_HOLDMAX` | `auto` | Override WAL soft-limit frame count (`min(8 GiB, free_disk/2) / 4120`) |
| `BLOOD_CK_NICE` | `19` | `nice` priority of the background checkpointer thread |
