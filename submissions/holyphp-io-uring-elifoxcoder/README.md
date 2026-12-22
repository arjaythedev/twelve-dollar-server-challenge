# HolyPHP v2 — Direct-Mode Native x86-64 + io_uring Feed API

- **Language & Compiler**: **HolyPHP v2** (`2.4.0`, self-hosted native x86-64 ELF compiler with `-O3` SSA optimizer, zero-GCC user builds). Bootstrapped cleanly from C source (Stage-0 → Stage-1 → Stage-2 == Stage-3 bit-for-bit) in `install.sh` from pinned commit `31acfdc0b7c39ea2c80ac9f7b3437323aeb09e68`.
- **SQLite**: Stock unmodified **SQLite 3.54.1** amalgamation (SHA-256 + `cmp -s` verified against `sqlite.org`), compiled with unified cross-archive GCC LTO (`HPHP_LTO_BUNDLE=1`) + symbol internalization + Rule-10 compliant on-box synthetic PGO in `build.sh`.
- **Serving Mode**: **Direct** (`HOST=0.0.0.0`, `PORT=80`, no Nginx in the request path; falls back cleanly to `127.0.0.1:3000` if `:80` is occupied).

## Architecture & Optimizations

1. **Self-Hosted Native x86-64 Compiler (`-O3`) & 2 MiB THP `.text.hot`**:
   - Replaces v1's C11 transpiler with HolyPHP v2's self-hosted native x86-64 compiler (`-O3` inlining, Mem2Reg/GVN/LICM, short-circuit conditional branch lowering, non-null raw pointer check elimination, nothrow `set.loc` elision, SIB+disp folding, constant/string-literal rematerialization, intra-block spill CSE, and `u16_at`/`u32_at` intrinsics).
   - Links with `scripts/hot.lds` aligning `.text.hot` to `0x200000` (2 MiB); at startup `hp_mlock_hot_text()` remaps the hot window into an anonymous `MADV_HUGEPAGE`/`MADV_COLLAPSE` 2 MiB THP page (`AnonHugePages: 2048 kB`, `0 B` `RLIMIT_MEMLOCK`, 1 single L1 iTLB entry covering 100% of hot code, graceful `mlock()` fallback).
2. **Custom `SQLITE_CONFIG_PCACHE2` Direct-Mapped L2 + L1 Bitset CLOCK Cache (`hphp_sqlite.c`)**:
   - Registers a full `sqlite3_pcache_methods2` backed by an exact `75 × 2 MiB` `MADV_COLLAPSE` THP slab (`35,616 × 4,416 B` = 150 MiB, `HPHP_SQLITE_CACHE_PAGES=35600`): 256 KiB direct-mapped L2 table (`uint16_t direct[131072]`), dedicated 1-slot register for temp lock-byte key `262145`, L1-resident `pin_bits`/`ref_bits`/`free_bits` (`tzcnt` CLOCK eviction, zero mutexes/hashing/LRU pointer chasing), plus a 64-slot thread-private slab for the background checkpointer.
   - Startup warmup (`HPHP_SQLITE_WARM=1`, ~114 ms) pre-loads all hot indexes (`sqlite_autoindex_likes_1`, `likes_post_id_idx`, `posts_user_id_idx`), `users`, and the recent 2,000-post tail into the 150 MiB THP slab with zero hot-index evictions.
3. **100% Rule-Compliant Pure B-Tree Reads & Intra-Pass Locality Scheduling (`hp_btree.c`, `src/main.hphp`)**:
   - Eliminates v1's private `BtCursor` field write (`cur.ix = ...`) and private page-walk internals (`getAndInitPage`/`findCell`). Uses strictly `sqlite3Btree{First,Last,Next,Previous,Eof,TableMoveto,IndexMoveto,PayloadSize,PayloadFetch,IntegerKey,CursorSize,CursorZero,Cursor,CloseCursor}`.
   - **Read-tx cursor carry-over** across read passes (LIFO-closed before writes and on one-shot checkpoint release pulses) with isolated `/feed` (`feedCur[32]`), `/posts/:id` (`poolCur[32]`), and sorted-sweep (`sweepCur`) cursor pools (fresh `PayloadFetch` every request, zero cached row data).
   - **Micro-Phase 1A (`/feed`)**: Back-to-back feeds via single-crossing `bt_tail_into` + `bt_multi_seek_slots`, startup-verified table-tail scan with runtime monotonic `created_at` guard, ping-pong `likes_post_id_idx` range scan, stride-8 raw decode, and `sb_bytes` for 24B ASCII `created_at`.
   - **Micro-Phase 1B (`/posts/:id`)**: Insertion-sorts single-request `/posts/:id` reads in the current pass by `post_id` ASC and sweeps via `bt_fetch_sorted` (`sqlite3BtreeNext()` on L1-hot leaves) + sorted `bt_count_key`.
   - **Phase 2 (Durable Group Commit)**: Deferred `BEGIN`, pre-checked post existence via pure `bt_seek` before LIFO cursor close, `POST /posts` with server-bound UTC `created_at` + `sqlite_last_insert_rowid()` (no `RETURNING`), then stable-sorted `POST /like` by `(user_id, post_id)` ASC via single-row `INSERT INTO likes (user_id, post_id, created_at) VALUES (?1, ?2, ?3) ON CONFLICT (user_id, post_id) DO NOTHING` (zero `SELECT WHERE EXISTS` statement subjournals). Responses sent only after `COMMIT` succeeds.
4. **2 GB Memory-Wall Immunity & Multi-Ring Direct `io_uring` (`hphp_sqlite.c`, `hphp_uring.c`, `hphp_std.c`)**:
   - `unix-excl` VFS + WAL commit write-coalescing + non-blocking streaming background `PASSIVE` checkpointer (`nice 19`, `cache_size=16`, `124 KiB` DB coalescing, 3-stage `1 MiB` `sync_file_range` + `posix_fadvise(DONTNEED)` strictly on written checkpoint slices and copied WAL bytes, `HPHP_DBDROP_MS=0` so clean read-side `feed.db` pages stay hot in OS cache without periodic whole-DB evictions, `HPHP_CKPT_HOLD_FRAMES=1048576`, `HPHP_CKPT_FORCE_FRAMES=0`, plus `200 µs` cooperative yield on tiny `<=2048`-frame tail rewinds so `nice 19` never starves under `RLIMIT_NICE=0`).
   - 6 rings × 65,535 sparse direct descriptors (`IORING_REGISTER_FILES2 | SPARSE`, `IORING_REGISTER_RING_FDS`, `IORING_REGISTER_IOWQ_MAX_WORKERS(1,1)`, `IORING_SETUP_NO_SQARRAY`, `IOSQE_IO_HARDLINK` linked cancel+close), `IOU_PBUF_RING_MMAP` (`4096 × 512 B`, 0 `RLIMIT_MEMLOCK`) w/ Ubuntu 6.8 `resv[0]=1` compat retry, zero-timeout `IORING_ENTER_EXT_ARG` flush in `hp_ur_run_readq()` for `DEFER_TASKRUN` `ENOBUFS` recovery, `sync_sub`-aware split-phase TX-coalesced multi-ring loop with `pre_busy` single-enter fast path (`HPHP_DEFER_ALL=1`, `HPHP_BATCH_N=128`, `HPHP_BATCH_US=2000`, `HPHP_WRITE_GROUP_MS=12`), pure FIFO scheduling (`HPHP_SLO_SALVAGE=0`, `HPHP_ANSWER_BUDGET=192`, `cq_budget=4096`), 8 `SO_REUSEPORT` listeners (`TCP_DEFER_ACCEPT=1`, `TCP_QUICKACK=0`, `SO_RCVBUF=16384`), live zero-copy recv (`HPHP_RECV_ZEROCOPY=1`), zero-copy static sends, and bounded self-healing `TCP_QUICKACK=0` (`qa_healed:1`).
   - Single-pass SSE2 HTTP/1.1 parser (`http_parse_req`), built-in rolling-16 BMI2 / `vzeroupper`-safe SHA-NI HMAC-SHA256 HS256 verifier (`jwt_auth_range`, zero heap allocs, zero `libcrypto.so`), strict RFC 8259 JSON parser with exact JS `trim()` + 1–500 UTF-8 codepoints (`json_parse_post_body`), cached UTC ISO-8601 formatter (`utc_now_iso`), and AVX2/SSE2 JSON escaping into `sb` with `HP_SB_HEADROOM`.

## Rules Compliance & Credits

- Stock unmodified SQLite 3.54.1 (verified by SHA-256 + `cmp -s` against `sqlite.org`); pure `sqlite3Btree*` read APIs only (zero private `BtCursor` writes, zero B-tree writes).
- Zero cross-request caching, zero read coalescing across requests, zero JWT caching, zero serving of uncommitted writes; `posix_fadvise(DONTNEED)` strictly on `$SQLITE_PATH`, `-wal`, and `/proc/self/exe`.
- On-box PGO in `build.sh` trains strictly on a synthetic scratch DB, deleting seeding `.gcda` files before workload training; zero committed profiles or prebuilt binaries.
- Credits `ficshscript-iouring-32bitx64bit` and `nish-std-amritk` for documenting the Ubuntu 6.8 `IOU_PBUF_RING_MMAP` `resv[0]=1` retry (Launchpad #2162843), `SQLITE_CONFIG_PCACHE2` `xRekey` lock-byte remap, 50 MiB THP page-cache sizing, streaming `sync_file_range` + `posix_fadvise(DONTNEED)` checkpoint eviction, startup-verified monotonic table-tail feed scan, server-bound `created_at` + `sqlite3_last_insert_rowid()`, adaptive FIFO→LIFO SLO salvage, and Rule-10 on-box synthetic PGO.

## Build & Run

```bash
sudo bash install.sh
bash build.sh
SQLITE_PATH=/path/to/feed.db JWT_SECRET=twelve-dollar-challenge HOST=0.0.0.0 PORT=80 ./start.sh
```
