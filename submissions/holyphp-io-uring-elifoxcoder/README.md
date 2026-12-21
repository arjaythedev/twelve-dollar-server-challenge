# HolyPHP v2 — Direct-Mode Native x86-64 + io_uring Feed API

- **Language & Compiler**: **HolyPHP v2** (`2.4.0`, self-hosted native x86-64 ELF compiler with `-O3` SSA optimizer, zero-GCC user builds). Bootstrapped cleanly from C source (Stage-0 → Stage-1 → Stage-2 == Stage-3 bit-for-bit) in `install.sh` from pinned commit `a93a27b6bc0e39ba91a5c65c116cdc0a1ddbd41b`.
- **SQLite**: Stock unmodified **SQLite 3.54.1** amalgamation (SHA-256 verified against `sqlite.org`), compiled with GCC LTO + symbol internalization + Rule-10 compliant on-box synthetic PGO in `build.sh`.
- **Serving Mode**: **Direct** (`HOST=0.0.0.0`, `PORT=80`, no Nginx in the request path; falls back cleanly to `127.0.0.1:3000` if `:80` is occupied).

## What Changed in HolyPHP v2 (vs v1 270k Peak)

1. **100% Self-Hosted Native x86-64 Compiler (`-O3`)**:
   - Replaces v1's C11 transpiler with HolyPHP v2's self-hosted native x86-64 compiler (`-O3` inlining, Mem2Reg/GVN/LICM, non-null raw base-pointer check elimination, constant-offset addressing, copy-affinity register allocation, constant rematerialization, and native `u16_at`/`u32_at` raw load intrinsics).
   - No vendored compiler tree inside the submission folder: `install.sh` fetches and SHA-256-verifies the pinned HolyPHP source tarball and bootstraps `/opt/holyphp/bin/hphp` from C source.
2. **100% Rule-Compliant Pure B-Tree Reads (`src/hp_btree.c`)**:
   - Eliminates v1's private `BtCursor` field write (`cur.ix = ...`) and private page-walk internals (`getAndInitPage`/`findCell`/`releasePage`). Uses strictly `sqlite3Btree{First,Last,Next,Previous,Eof,TableMoveto,IndexMoveto,PayloadSize,PayloadFetch,IntegerKey,CursorSize,CursorZero,Cursor,CloseCursor}`.
   - Adds 32-slot cursor pools with strict LIFO close before writes / pass end, per-slot rowid cursor hints guarded by `sqlite3_total_changes()` (fresh `PayloadFetch` on every request, zero cached row data), startup-verified table-tail feed scan with runtime monotonic `created_at` guard, and bidirectional ping-pong `likes_post_id_idx` walks.
3. **2 GB Memory-Wall Immunity (`hphp_sqlite.c`, `hphp_std.c`)**:
   - Pre-allocates an exact 2 MiB-aligned THP (`MADV_HUGEPAGE`/`MADV_COLLAPSE`) 50 MiB `SQLITE_CONFIG_PAGECACHE` slab (`11,872 × 4,416 B`) + `SQLITE_CONFIG_PCACHE2` `xRekey` wrapper remapping temp lock-byte page `262145 ↔ 0` + MRU warmup followed by `posix_fadvise(DONTNEED)` strictly on `$SQLITE_PATH`.
   - `unix-excl` VFS + WAL commit write-coalescing (`<= 128 KiB` single `pwrite64`) + streaming background `PASSIVE` checkpointer (`nice 10`, `cache_size=16`, `124 KiB` ascending DB coalescing, 3-stage `1 MiB` `sync_file_range(WRITE/WAIT_BEFORE)` + `posix_fadvise(DONTNEED)` strictly on `$SQLITE_PATH` and `-wal`, plus periodic `HPHP_DBDROP_MS=2000` cold-page eviction).
   - Best-effort `mlock` of own binary + `libsqlite3` + hot `libc.so.6` text pages (`< 7.5 MiB`) to prevent major page faults under memory pressure.
4. **Multi-Ring Direct-Descriptor `io_uring` & Zero-Alloc Request Pipeline (`hphp_uring.c`, `hphp_std.c`, `src/main.hphp`)**:
   - 6 rings × 65,535 sparse direct descriptors (`IORING_REGISTER_FILES2 | SPARSE`, `IORING_REGISTER_RING_FDS`, `IORING_REGISTER_IOWQ_MAX_WORKERS(1,1)`, `IORING_SETUP_NO_SQARRAY`), `IOU_PBUF_RING_MMAP` (`2048 × 512 B`, 0 `RLIMIT_MEMLOCK` cost) with Ubuntu 6.8 `resv[0]=1` compatibility retry, 8 `SO_REUSEPORT` listeners (`backlog=65535`, `TCP_DEFER_ACCEPT=1`, `TCP_QUICKACK=0`, `SO_RCVBUF=16384`), 48-byte per-connection structs, live zero-copy recv (`HPHP_RECV_ZEROCOPY=1`), bounded `ENOBUFS` recovery, and adaptive FIFO→LIFO SLO salvage (`HPHP_SLO_SALVAGE=1`).
   - Single-pass SSE2 HTTP/1.1 parser (`http_parse_req`), built-in rolling-16 BMI2 / SHA-NI HMAC-SHA256 HS256 JWT verifier with precomputed ipad/opad (`jwt_auth_range`, zero heap allocs, zero `libcrypto.so`), strict RFC 8259 JSON parser with exact JS `trim()` + 1–500 UTF-8 codepoints (`json_parse_post_body`), cached UTC ISO-8601 ms formatter (`utc_now_iso`), and AVX2/SSE2 JSON escaping straight into `sb` with `HP_SB_HEADROOM` (`sb_http_header` → `stream_send_sb`).
   - Zero boxed PHP arrays/maps in the hot loop: flat unboxed `iarr` slabs for connections, poll lists, feed scratch buffers, and `HeldWrite` queues (`16,384` slots).
   - Durable group commit (`HPHP_WRITE_GROUP_MS=8`, batch cap `192`, `WAL` + `synchronous=NORMAL`): server-bound UTC `created_at` + `sqlite_last_insert_rowid()` (no `RETURNING`), single `INSERT INTO likes ... SELECT ... WHERE EXISTS ... ON CONFLICT (user_id, post_id) DO NOTHING`; responses sent only after `COMMIT` succeeds.

## Rules Compliance

- **Stock unmodified SQLite 3.54.1** verified by SHA-256 against `sqlite.org`; read cursors use pure `sqlite3Btree*` APIs only (zero writes to private `BtCursor` fields, zero B-tree writes).
- **Zero cross-request caching**, zero read coalescing across requests, zero JWT caching, and zero serving of uncommitted writes.
- **`posix_fadvise(DONTNEED)`** is restricted strictly to `$SQLITE_PATH` and its `-wal` file.
- **On-box PGO** in `build.sh` trains strictly on a freshly generated synthetic scratch database, deleting seeding `.gcda` files before workload training; zero committed profiles or prebuilt binaries.

## Credits & Acknowledgments

This submission builds on HolyPHP v1 (`holyphp-io-uring-elifoxcoder`) and credits systems-engineering patterns documented by leading `twelve-dollar-server-challenge` submissions:
- `ficshscript-iouring-32bitx64bit` and `nish-std-amritk` for documenting the Ubuntu 6.8 `IOU_PBUF_RING_MMAP` `resv[0]=1` compatibility retry (Launchpad #2162843), `SQLITE_CONFIG_PCACHE2` `xRekey` lock-byte page remap, 50 MiB THP page-cache sizing, streaming `sync_file_range` + `posix_fadvise(DONTNEED)` checkpoint eviction, startup-verified table-tail feed scan with monotonic `created_at` guard, server-bound `created_at` + `sqlite3_last_insert_rowid()`, adaptive FIFO→LIFO SLO salvage, and Rule-10 compliant on-box synthetic PGO training.

## Build & Run

```bash
sudo bash install.sh
bash build.sh
SQLITE_PATH=/path/to/feed.db JWT_SECRET=twelve-dollar-challenge HOST=0.0.0.0 PORT=80 ./start.sh
```
