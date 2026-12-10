# OPTIMIZATIONS.md — every optimization across the leaderboard

> Work in progress: 12 parallel source-scan agents are filling in the per-entry catalog.
> This file synthesizes (a) source-signature scans of all 228 submissions, (b) the
> leaderboard's run-note footnotes (author-claimed techniques), and (c) the benchmark's
> scoring context. Last regenerated: 2026-12-10.

## The scoring context (what every optimization competes against)

- Machine: Synteq 1 vCPU / 2GB (Xeon Platinum 8260 @ 2.4GHz, AVX-512, no swap), NOFILE=65535, stock kernel, fresh 253MB DB per probe.
- Score = max VU count holding 5 minutes (p95 < 500ms, p99 < 1s, errors < 1%).
- Score ∝ 1/µs-per-request: the top tier runs 22–30µs/req; the midboard 30–80µs; the tail 100µs–4ms.
- Load model (bench/load.js): GET /feed → think 3–7s → GET /posts/:id (from the feed) → think 3–8s → like it (15%) → write (2%) → idle 5–15s. **Every read targets the newest tail.**
- The NOFILE=65535 wall: at >65k concurrent sockets the server must close-per-request (churn), making every request a connect+accept+close cycle.

## The tier structure (scores vs µs/req vs RAM)

| tier | users | µs/req | RAM | signature techniques |
|---|---|---|---|---|
| 310k (#1) | 310,000 | 22–26 | 654–1,114MB | full io_uring playbook + whole-DB-resident reads + lean per-request path |
| 280–300k | 280–300k | 26–38 | 576–1,503MB | same playbook minus one or two pieces; PGO; PCACHE2-style caches |
| 200–260k | 200–260k | 26–45 | 576–1,221MB | partial uring playbook; some still SQL-heavy |
| 100–180k | 100–180k | 30–130 | 150–1,300MB | partial; churn/accept-path limits bind |
| <100k | <100k | 130–4,000+ | 29–800MB | framework transports (nginx/nethttp/netty), no io_uring, per-request overhead |

## The optimization taxonomy (each entry's usage marked in the catalog)

### Transport (io_uring)
- T1. io_uring event loop (vs epoll/frameworks)
- T2. Multishot accept + concurrent accept SQEs + drain re-arm
- T3. Multishot recv (RecvMulti) — needs provided buffers
- T4. Provided buffer rings (REGISTER_PBUF) — kernel-managed recv buffers
- T5. Registered files (REGISTER_FILES) — skip fdtable per op
- T6. SO_REUSEPORT multi-listener — N× accept backlog + parallel SYNs
- T7. SQPOLL / attach-wq (kernel-side submission polling)
- T8. vectored send (writev), zero-copy send paths (splice/sendfile)

### TCP
- T9. TCP_NODELAY on accepted sockets (the Nagle tail)
- T10. TCP_QUICKACK / cork discipline
- T11. keep-alive retention vs close-per-request churn (fd-wall trade)

### SQLite read path
- S1. Page-cache enlargement (pcache ≥ working set; the 310k tier: 1.1–1.5GB)
- S2. mmap reads (zero-copy, but torn-page risk under concurrent folds)
- S3. B-tree cursor API directly (sqlite3Btree*: moveto/next/payload) vs SQL layer
- S4. Prepared statements / statement cache
- S5. WAL: synchronous=NORMAL, wal_autocheckpoint=0 (manual cadence), busy_timeout
- S6. temp_store=MEMORY, page_size tuning
- S7. Custom cache layers on top (PCACHE2-style newest-first caches)
- S8. In-memory VFS / memdb patterns

### Write path
- W1. Group commit (batch writes per pass/window; 1–20ms windows)
- W2. BEGIN IMMEDIATE vs DEFERRED (the BUSY_SNAPSHOT trap)
- W3. Checkpoint cadence: TRUNCATE windows, background checkpoints, fdatasync batching
- W4. nice/priority on checkpoint work

### CPU/allocation
- C1. Response arenas / bump allocators / buffer pools
- C2. Zero-copy response assembly (build JSON from the sqlite payload in one pass)
- C3. PGO builds; -O3/-march tuning
- C4. Custom allocators (mimalloc/jemalloc), malloc_trim
- C5. Custom JSON escape/itoa (SWAR, lookup tables)

### Architecture
- A1. HTTP/2 multiplexing (fewer connections under the fd wall)
- A2. Pipelining
- A3. Single-pass request decode (header+fields fused)
- A4. fd-indexed connection storage
- A5. eventfd wakers, handoff designs

## What separates the tiers (the scan's actual findings)

**The 300k+ signature set** (consistent across all 12 batches — 25+ entries at 270k+):

1. **The full io_uring advanced stack**: multishot recv + provided buffer ring (REGISTER_PBUF, often with the legacy PROVIDE_BUFFERS as fallback for old kernels) + registered files; multishot accept with 8–32 concurrent SQEs; 8–16 rings; DEFER_TASKRUN / SINGLE_ISSUER / COOP_TASKRUN ring flags; SEND_ZC zero-copy sends (295k entry).
2. **Direct `sqlite3Btree*` cursor reads** — bypassing SQLite's bytecode/SQL engine entirely for the known query shapes (moveto/next/payload_copy through the pager). The top-tier "cursor-read template family" (jowinjestine, PROGABBOMALA, pavlyhalim, shivanshthapliyal, ninhnv, kensac, rkkautsar...) shares the same btree.h/db.h/jwt.h/sha256.h layout. One 300k entry skips even the pager's find-page path for known reads; another renders the whole response JSON inside SQLite via `json_object`/`group_concat` (seen in ~30 entries total).
3. **Memory-resident everything**: pcache ≥ working set (the 253MB DB fully resident), THP-backed pcache (310k ficshscript), buffer rings sized to connection counts — RAM 654MB–1.5GB is the tier's signature. The workload's read set is the newest-tail (feed→post→like all target the same pages), so residency converts the read path to pointer-chasing + memcpy.
4. **The fd-wall escapes**: direct descriptors (register files + drop the process fd — connections reachable without consuming NOFILE; luajit-asxpi 250k, goose-plod), keep-alive with accept handover, or close-per-request with massive accept parallelism (reuseport × N listeners).
5. **Write-path discipline**: group commit per pass (1–20ms windows), dedicated/fork+exec/nice-19 checkpoint workers, WAL-batching VFS (≤64KiB coalesced writes), no-rewind 4GB WAL (fsharp-delneg 310k), `SQLITE_THREADSAFE=2`/NOMUTEX single-owner builds, `locking_mode=EXCLUSIVE`.
6. **Build-level**: PGO (often dual: program + SQLite, some with training harnesses), LTO, -O3/-march, compiler-as-submission (Goose→C, HolyPHP→C11, Ficshscript, Lean-spec→C codegen).

**The mid band (150–260k)** has the same architecture minus one or two pieces — usually missing buf_ring, registered files, PGO, or the B-tree API (epoll hand-rollers with C-layer sqlite reach 125–185k; the Ruby cicloid ladder: 71k → 130k → 155k → 160k as each piece was added).

**The framework floor (15–90k)**: framework transports (nginx, net/http, gin, Spring, Rails, FastAPI) put 60–200µs of per-request overhead in front of everything; no SQLite trick recovers it. gin's stock pool measured the worst RAM in the corpus (1.6GB).

**Our entry (143k) sits in the partial-playbook band**: we have the B-tree shim, reuseport multi-listener, nodelay, adaptive pcache, arenas, group-commit passes — we lack multishot recv, provided buf_ring, registered files/direct descriptors, DEFER_TASKRUN, SEND_ZC, PGO, and the fd-wall bypass. Every one of those is present in the 270k+ entries' source.

## Per-entry catalog (228 entries, sorted by score)

### ficshscript-iouring-32bitx64bit — 310000 users | µs=22 | RAM=654MB
transport=hand-rolled io_uring in Ficshscript (compiles to C): multishot accept+recv, registered PBUF_RING (+ legacy PROVIDE_BUFFERS fallback + Ubuntu resv retry), REGISTER_FILES2, 8×SO_REUSEPORT, TCP_NODELAY + SO_SNDBUF/SO_RCVBUF, RLIMIT raise via prlimit64 | sqlite=amalgamation w/ LTO+PGO; internal B-tree cursor plans (32 pooled cursors ×3 tables, ping-pong likes walk), custom fsc-wal/fsc-ck VFSes, THP pcache1 25×2MB, WAL/NORMAL/cache=16/mmap 0/checkpoint 0, checkpoint thread | conn=single event loop, keep-alive w/ close path, LIFO+aging scheduler, group-commit barrier | alloc=arena/pool/scratch, single malloc arena pinning, malloc_trim, zero-copy 200-OK header-in-place | design=Maximalist Ficshscript stack: custom io_uring layer, custom VFSes, B-tree read plans, PGO'd SQLite — everything hand-built for the benchmark | tricks=THP-backed pcache1, custom WAL+checkpoint VFS, 32-cursor ping-pong pools (0 collisions), on-box GCC LTO+PGO training, ENOBUFS bounded re-arm recovery, write-window uncork trickle, SNDBUF/RCVBUF tuning, glibc arena=1

### fsharp-uring-delneg — 310000 users | µs=25 | RAM=823MB
transport=own io_uring layer in F# (8 rings, SINGLE_ISSUER|DEFER_TASKRUN|COOP_TASKRUN), fixed fds from multishot accept, multishot recv into 1024×1KB PBUF_RINGs (Ubuntu resv[0]=1 retry, ENOBUFS oldest-first re-arm ≤2048/ring), 8×SO_REUSEPORT, TCP_DEFER_ACCEPT, QUICKACK off (inherited by accepted sockets), RLIMIT raise to 8×65535 | sqlite=amalgamation; WAL, NORMAL, cache, mmap 0, temp_store MEMORY; custom VFS (one pwrite per commit's WAL frames) + custom pcache1 xRekey; checkpoint thread at nice 19 w/ eventfd | conn=one loop thread, keep-alive, bounded passes (64 req) with aging, held-write queue | alloc=pinned response pool, parse-in-place in kernel buffers, Span.IndexOf header search | design=Everything-in-F# io_uring server: in-place parse/respond, group commit ≤20ms, WAL grown to a 4GB bound instead of checkpoint-rewind stalls | tricks=TCP_DEFER_ACCEPT handshake gating, QUICKACK-off response-ACK trick, ring high-water accept migration, group commit with held-write aging, no-rewind WAL bound, custom xRekey pcache (truncate O(1)), one-pwrite WAL VFS, nice-19 checkpoint thread + eventfd, OpenSSL precomputed HMAC key pads, Ubuntu 6.8 pbuf registration workaround

### rust-iouring-kensac — 310000 users | µs=25 | RAM=1114MB
transport=io_uring multishot recv + provided buf_ring + register_files + register_pbuf | sqlite=sqlite3btree direct API + pragmas + prepare_v2 | conn=keep-alive, SO_REUSEPORT/reuseaddr, setrlimit NOFILE | alloc=pool+scratch | design=raw Rust io_uring server with C shim and direct sqlite3btree access — best score in batch (310k, 25µs). | tricks=sqlite3btree direct API, reuseport, C shim

### mojo-iouring-oh-meh — 304000 users | µs=26 | RAM=726MB
transport=io_uring via direct C FFI (shim.c + external_call), multishot recv_multi + provided buffers + registered files, 16 rings | sqlite=WAL, busy_timeout, mmap, btree cursor API touched | conn=one thread, keep-alive, up to 1M target conns across rings, 250ms checkpoint interval | alloc=arena/bump response allocators, 1MB scratch chunks, custom Bytes/calloc pool | design=highest scorer: one Mojo thread reaps 16 io_uring rings per wake-up, answers reads inside one batch transaction, queues and commits writes, then submits all sends. | tricks=user_data packed as op|ring|gen|slot bitfield with generation counters (stale-completion safety), adaptive batch formation (wait for N completions or µs), memory-pressure accept gating on MemAvailable thresholds, linked shutdown-before-close

### c-iouring-jowinjestine — 300000 users | µs=26 | RAM=1503MB
transport=io_uring full advanced (buf_ring, multishot recv, recv_multi, register_files/register_pbuf) | sqlite=raw BtCursor reads of /feed and /posts/:id inside a batched read txn w/ SQL fallback, mmap_size=0 deliberate, tuned cache, prepare_v3 PERSISTENT | conn=keep-alive + pipelining, pthread per-core | alloc=arena/pool + malloc_trim | design=batch-top scorer: bytecode-skip cursor reads only when the schema/plan matches, otherwise fall back to reference SQL, plus pipelined responses and a deliberate mmap_size=0 so reads stay in pcache. | tricks=bytecode-skip cursor reads w/ SQL fallback, deliberate mmap_size=0, LIKES_SPAN one-walk like counts, pipelining, malloc_trim

### rust-iouring-rkkautsar — 300000 users | µs=30 | RAM=1159MB
transport=io_uring buf_ring + recv_multi/recvmulti + register_files (epoll fallback present) | sqlite=custom btree.c helper over sqlite3btree + pragmas + prepare_v2 | conn=thread::spawn workers, nproc, setrlimit NOFILE | alloc=scratch buffers, iovec writes | design=hand-rolled uring server with a custom C B-tree access layer — 96% CPU saturated for 300k. | tricks=custom btree.c, iovec batched writes

### swift-iouring-akbashev — 300000 users | µs=29 | RAM=1240MB
transport=io_uring multi-ring (up to 16, each scaled by NOFILE up to ~1M direct descriptors), multishot recv, provided buffer rings, registered files; HTTP pipelining | sqlite=direct B-tree cursor API via sqlite3 internals (BtCursor, KeyInfo, UnpackedRecord), records decoded in place as borrowed Span; WAL/mmap/cache pragmas; dedicated checkpointer actor | conn=keep-alive, one main thread owns everything, checkpointer on separate actor w/ eventfd | alloc=buffer pool, typed allocator | design=highest scorer: Swift reactor that reads SQLite B-trees directly inside the open transaction, skipping the SQL bytecode engine entirely | tricks=B-tree cursor reads off the page cache, one-column index seeks (probe narrows to integer key), batched completion passing (256 events or 1ms window), multi-ring connection scaling, eventfd checkpoint handoff, pipelined responses

### c-iouring-pavlyhalim — 295000 users | µs=26 | RAM=1536MB
transport=io_uring full advanced (buf_ring, multishot recv, recv_multi, register_files/register_pbuf) | sqlite=raw BtCursor feed reads (shared btree.h/db.h template) + WAL pragmas + prepare_v2 | conn=keep-alive + pipelining, pthread workers | alloc=arena/bump/pool/scratch | design=full advanced-ops server on the same cursor-read template family as jowinjestine/PROGABBOMALA, third fastest µs in batch. | tricks=bytecode-skip B-tree reads, pipelining, provided buffers

### cpp-io_uring-0329-at — 295000 users | µs=24 | RAM=1135MB
transport=io_uring (liburing): multishot recv/accept, provided buffer ring (register_pbuf), registered files, DEFER_TASKRUN+COOP_TASKRUN, SEND_ZC | sqlite=B-tree cursor API (sqlite3btree/btreeNext), pragmas + mmap, prepare_v2 | conn=keep-alive, pipelined requests, SO_REUSEPORT multi-listener | alloc=arena + pool + scratch, malloc_trim | design=Full io_uring stack with B-tree cursor reads, response arena, and HTTP pipelining; top-tier µs/req. | tricks=SEND_ZC zero-copy send, request pipelining, DEFER_TASKRUN only on the blocking ring, malloc_trim

### objc-uring-delneg — 290000 users | µs=26 | RAM=658MB
transport=io_uring (pinned liburing): multishot recv into provided buf_ring, recv_multi, registered files, multishot direct accept | sqlite=amalgamation, prepare_v2 + bind, btree cursor API (custom td_btree.c), mmap, full pragma set | conn=pthread worker per SO_REUSEPORT listener, keep-alive, fork()ed checkpointer child before DB open, setrlimit NOFILE | alloc=lazily-touched fixed slab per worker indexed by slot, arena/scratch buffers | design=Objective-C io_uring server with slab-indexed connection objects, direct B-tree cursor reads, and an out-of-process WAL checkpointer. | tricks=multishot direct accept, forked checkpointer process (fsyncs never stall workers), slab-by-slot connection table, pinned libobjc2 runtime

### rust-native-scooter1337 — 290000 users | µs=26 | RAM=1035MB
transport=io_uring buf_ring + recvmulti + register_files | sqlite=native/sqlite.c C shim exposing sqlite3btree + full pragma set | conn=keep-alive, setrlimit NOFILE | alloc=pool | design=Rust io_uring server with the SQLite path pushed into a C shim using the B-tree API directly. | tricks=sqlite3btree via C shim, native/sqlite.c

### asm-btree-ninhnv — 280000 users | µs=28 | RAM=794MB
transport=io_uring (asm): multishot recv, recv_multi, provided buffer rings, registered files | sqlite=read path via shim on internal sqlite3Btree* cursor API (bypasses SQL/VD layer), pragmas cache_size/mmap_size/journal | conn=keep-alive, pthread workers, SO_REUSEPORT | alloc=scratch/pool | design=x86-64 asm io_uring server whose reads run through a read-only shim over SQLite's internal B-tree cursors, skipping the SQL machinery entirely. | tricks=B-tree read shim, multishot recv, pbuf rings, registered files, SO_REUSEPORT

### c-iouring-PROGABBOMALA — 280000 users | µs=26 | RAM=1550MB
transport=io_uring full advanced (buf_ring, multishot recv, recv_multi, register_files, register_pbuf) | sqlite=raw BtCursor feed reads (per-plan cursor pools FEED_SLOTS, LIKES_SPAN one-walk like counts, spill buffer cell decoding) + WAL pragmas | conn=keep-alive, pthread workers, pipelining | alloc=arena/scratch | design=skips SQLite bytecode for known reads by walking pre-planned B-tree cursor pairs through the pager, with spill buffers for cell decoding. | tricks=bytecode-skip B-tree reads, spill-buffer cell decode, pipelining

### c-iouring-unorig-username — 280000 users | µs=26 | RAM=1357MB
transport=io_uring (multishot recv, recv_multi, buf_ring, registered files) | sqlite=direct sqlite3Btree cursor API (BtCursor/IndexMoveto/btreeNext) + pragmas (cache_size, mmap_size, journal_mode) | conn=pthreads (incl. dedicated WAL-checkpoint worker), setrlimit NOFILE, SO_REUSEPORT listeners, keep-alive | alloc=arena + pool | design=Single-file C server on the full io_uring advanced stack reading rows straight through sqlite's B-tree cursors, binary built with GCC PGO+LTO. | tricks=pgo,flto,fno-plt,march-native,wal-checkpoint-thread,reuseport

### c-uring-willwang — 280000 users | µs=28 | RAM=1485MB
transport=io_uring multi-ring reactor (buf_ring, multishot, recv_multi, register_pbuf, registered files); idle arrivals parked on shared epoll EPOLLONESHOT watch | sqlite=pragmas incl. page_size, cache_size, mmap_size; prepared binds | conn=per-ring thread model, listener backlog, keep-alive, SO_REUSEPORT, setrlimit NOFILE | alloc=pool + scratch | design=Each io_uring ring owns a sparse descriptor table; idle connections park on a shared epoll ONESHOT watch so rings avoid CQE churn. | tricks=multi-ring,epoll-parking-lot,page-size,iovec,pipelining

### go-iouring-DblD — 280000 users | µs=27 | RAM=738MB
transport=hand-rolled io_uring from Go syscalls: IORING_SETUP_SINGLE_ISSUER, recv_multishot + registered PBUF_RING (8192×1KB), multiple rings, LockOSThread, no goroutine per conn | sqlite=db.c C layer: WAL, sync NORMAL, cache 16MB; direct sqlite3Btree payload reads; 3 connections (loop/copier/finisher) | conn=keep-alive, nofile setrlimit, pthread checkpointer | alloc=bufPool for recv buffers | design=Top scorer: single-issuer multi-ring io_uring loop with a nice-reniced background WAL checkpointer running long-cycle round-robin checkpoints. | tricks=SINGLE_ISSUER ring setup, nice(5) checkpointer thread, WAL long-cycle checkpoint scheme with idle thresholds, registered pbuf ring

### lean-derive-hargup — 280000 users | µs=31 | RAM=836MB
transport=io_uring full advanced set (buf_ring, multishot recv, provided buffers, register_pbuf, registered files) | sqlite=B-tree cursor API, pragmas (cache/mmap/journal/sync) | conn=SO_REUSEPORT multi-listener, keep-alive, nodelay, reuseaddr, pthread workers, setrlimit NOFILE | alloc=arena | design=reference variant of the Lean-spec→C-codegen family; best score of the four | tricks=Lean→C codegen with checked-in generated output, full uring advanced set, B-tree cursor

### zig-iouring-harshitkhandelwal208 — 280000 users | µs=30 | RAM=910MB
transport=io_uring, provided buffer rings, multishot recv_multi, registered files/pbuf | sqlite=prepare_v2 + B-tree touch, pragmas WAL/mmap/cache/busy_timeout | conn=keep-alive, reuseport, threads, setrlimit NOFILE | alloc=bump/pool/scratch allocators | design=comprehensive 9.8k-LOC Zig io_uring stack (own HTTP, JSON, JWT, buffer management) hitting 280k | tricks=PGO training binary (pgo_train.c) for profile-guided optimization, own JSON parser, layered buffer pool

### c-iouring-shivanshthapliyal — 276000 users | µs=26 | RAM=638MB
transport=io_uring (buf_ring, multishot recv, recv_multi, register_files) | sqlite=raw BtCursor read helpers + custom "tds" VFS (unix-excl + WAL write coalescing) + pcache1 wrapper | conn=keep-alive, pthread | alloc=allocator/scratch | design=cursor-read server wrapped in a custom VFS that coalesces WAL writes and a pcache wrapper installed before sqlite3_initialize. | tricks=custom VFS w/ WAL write coalescing, pcache1 wrapper, B-tree read helpers

### go-iouring-huykn — 276000 users | µs=32 | RAM=933MB
transport=direct io_uring from Go (no liburing): provided buf ring + recv multishot, slots-per-ring, LockOSThread | sqlite=C store layer (bridge.h/store.h): WAL, sync NORMAL, page_size=512, encoding='UTF-16le', mmap=0, cache 256MB, wal_autocheckpoint=0; btree_reader.h direct cursor reads with sqlite3BtreeEnter/Leave | conn=keep-alive, nofile setrlimit, pthread checkpoint thread | alloc=arena/pool/scratch, table-driven JSON escape | design=High-scorer pairing direct io_uring with a C btree-cursor reader and a coalescing dedicated checkpoint thread. | tricks=page_size=512 + UTF-16le encoding for cheap single-row reads, integer-handle CGo bridge (no pointer re-inspection), coalescing one-slot checkpoint thread

### c-iouring-public — 275000 users | µs=28 | RAM=625MB
transport=io_uring full advanced (buf_ring, multishot, recv_multi, provided buffers, registered) with SO_REUSEPORT listener per ring | sqlite=BtCursor read AND write cursors + sqlite3btree API, WAL/mmap pragmas, prepare_v2 | conn=keep-alive, pthread ring workers + checkpoint thread, fork | alloc=arena/bump/pool/scratch | design=componentized (engine/loop/body) io_uring server that pushes both reads and writes through B-tree cursors and scales listeners one-per-ring so kernel accept queues absorb uneven REUSEPORT hashing. | tricks=one SO_REUSEPORT listener per ring, accept re-arm fairness across listeners, write-path B-tree cursors, CloseCursor overflow-buffer hygiene

### crystal-epoll-faustinoaq — 270000 users | µs=32 | RAM=1160MB
transport=io_uring via raw syscalls (Crystal lib bindings, no liburing): multishot recv, provided buffer ring + pbuf status, registered files, fixed direct-descriptor sockets | sqlite=sqlite3 C API + bind/column, pragmas (cache_size, journal_mode, mmap_size, synchronous, temp_store) | conn=keep-alive, nodelay/quickack, reuseport; pthread checkpoint thread | alloc=arena + scratch, writev/iovec batching | design=Crystal calling a hand-written io_uring layer through lib bindings with PGO training; near-top µs/req. | tricks=PGO training harness (train.c), writev batching, raw-syscall ring setup

### fortran-iouring-oh-meh — 270000 users | µs=30 | RAM=1041MB
transport=C shim + Fortran loop over several io_uring rings: multishot recv, legacy provided buffers (PBUF_RING rejected-path fallback), registered files, SO_REUSEPORT ×8, RLIMIT_NOFILE raise | sqlite=amalgamation compiled into shim for B-tree access; prepared stmts + cursor reads (rootpages from sqlite_master); WAL, sync=NORMAL, cache -512/-32768, mmap 0, temp_store MEMORY, checkpoint 0 | conn=one thread + checkpoint thread (own connection), keep-alive, batch formation per pass, adaptive wait (BATCH_WANT completions/BATCH_US) | alloc=calloc-backed lazy byte arenas, partial-buffer growth/compaction, ring_compact dedup | design=Fortran server on a C io_uring shim, multi-ring with provided buffers, B-tree cursor reads and per-pass transaction batches | tricks=multi-ring park/wake, adaptive completion batching wait, ring compaction with slot dedup, checkpoint thread parking, rootpage-direct cursor plans, parked-request cap tiers

### go-iouring-davidefrageri — 270000 users | µs=27 | RAM=1214MB
transport=hand-rolled io_uring via CGo/liburing: buf ring + recv_multi + multishot accept, one OS thread drives every ring, batched per-pass processing | sqlite=custom VFS shim over sqlite3: WAL, sync NORMAL, temp MEMORY, mmap=0, dynamic cache_size, wal_autocheckpoint=0; direct sqlite3BtreeBeginTrans/Commit; NOMUTEX | conn=keep-alive, nofile setrlimit, pthread | alloc=4MB per-pass arena that outlives recv buffers, pool/scratch | design=One-thread io_uring server whose custom WAL VFS writes each commit's frames with a single pwrite, with per-pass batching arenas. | tricks=custom WAL-frame-coalescing VFS (one pwrite per commit), per-pass 4MB arena, requests wait for next pass when arena full

### go-iouring-trungdlp — 270000 users | µs=28 | RAM=736MB
transport=hand-rolled io_uring via CGo: provided buf ring + recv_multi + multishot accept, recvOnce re-arm, single loop thread | sqlite=shim.c with unix-excl VFS + NOMUTEX: WAL, sync NORMAL, temp MEMORY, mmap=0, cache 96MB, wal_autocheckpoint=0; pre-allocated reusable sqlite3Btree cursor array | conn=keep-alive, nofile setrlimit | alloc=pool + scratch | design=Sibling of davidefrageri's design: io_uring buffer-ring loop over a unix-excl sqlite with pooled B-tree cursors. | tricks=pre-allocated NCUR btree cursor pool, unix-excl VFS (heap-shared WAL index), pragma_index_xinfo schema introspection at startup

### goose-iouring-ahmadsh2007 — 270000 users | µs=28 | RAM=1106MB
transport=io_uring (liburing: multishot recv + recv_multi, buf_ring, sparse register_files; ring flags DEFER_TASKRUN/SINGLE_ISSUER/SUBMIT_ALL/CQSIZE) | sqlite=B-tree cursor API + prepare_v2/bind, cache_size+mmap_size, journal_mode | conn=keep-alive, pthread workers, reuseport/reuseaddr multi-listener, setrlimit NOFILE | alloc=reused buffer allocator | design=Goose (own language compiled to C) app with C-native io_uring + SQLite layers, whole-program and SQLite PGO-trained at build | tricks=dual PGO, DEFER_TASKRUN ring flags, sparse registered-file table, checksummed pinned deps

### goose-iouring-anthknee — 270000 users | µs=28 | RAM=1354MB
transport=io_uring (multishot recv/recv_multi, buf_ring + register_pbuf, register_files) | sqlite=B-tree cursor API + prepare_v2, cache_size/mmap_size/page_size | conn=keep-alive, pthread workers, reuseport/reuseaddr, NOFILE | alloc=scratch pools + malloc_trim | design=Goose app modularized (http/db/json/jwt/input_buffers.goose) over a C native io_uring + sqlite layer | tricks=malloc_trim heap release, preallocated input-buffer module

### holyphp-io-uring-elifoxcoder — 270000 users | µs=29 | RAM=1325MB
transport=io_uring full stack (multishot, recv_multi, buf_ring + register_pbuf, register_files) in vendored runtime, direct listen on :80 without nginx | sqlite=B-tree cursor API reads (feed, post, like-count histogram), cache_size/journal_mode/busy_timeout | conn=keep-alive HTTP/1.1 loop, fork + pthread | alloc=arena/bump/pool/scratch in compiler and runtime | design=vendored HolyPHP→C11 compiler generates the entire server; response bytes escaped straight out of B-tree payloads, no proxy in the path | tricks=own-language compiler, proxy-free direct :80, dense like-count histogram from one index walk, group-commit write policy, PGO

### lean-verified-soonhokong — 270000 users | µs=26 | RAM=954MB
transport=io_uring full advanced set (buf_ring, multishot recv, provided buffers, register_pbuf, registered files) in runtime C, epoll listed as fallback | sqlite=custom walvfs.c VFS shim batching WAL frames into ≤64 KiB writes; B-tree cursor (btreenext) reads; pragmas + prepare_v2 | conn=SO_REUSEPORT multi-listener, keep-alive, nodelay, nproc pthread workers, setrlimit NOFILE | alloc=arena + pool + allocator | design=Lean-verified C runtime whose standout trick is a SQLite VFS that coalesces WAL frame writes, plus PGO via train.c workload | tricks=custom WAL-batching VFS, PGO training run, Lean verification, B-tree cursor reads

### lexlean-iouring-humuhumu33 — 270000 users | µs=27 | RAM=1067MB
transport=io_uring (liburing) buf_ring + multishot + recv_multi + registered files in src/server.c (Lean spec, C impl) | sqlite=B-tree cursor API (sqlite3Btree), pragmas + prepare_v2, synchronous off | conn=SO_REUSEPORT multi-listener, keep-alive(?), nodelay, backlog, pthread checkpoint thread; fork() only to spawn a training client | alloc=arena + scratch | design=Lean-spec/C-impl io_uring server with B-tree reads and a self-training child process for warmup | tricks=fork()ed training client, B-tree cursor reads, checkpoint thread, reuseport

### rust-iouring-tbsvttr — 270000 users | µs=28 | RAM=1307MB
transport=io_uring buf_ring + recv_multi + register_files + register_pbuf | sqlite=sqlite3btree + pragmas + prepare_v2 behind C engine.c | conn=keep-alive, SO_REUSEPORT, setrlimit NOFILE | alloc=pool+scratch | design=Rust io_uring front end delegating SQLite work to a C engine shim. | tricks=sqlite3btree, reuseport, C engine shim

### julia-iouring_btree-amanica — 266000 users | µs=28 | RAM=980MB
transport=io_uring (liburing) C shim + AOT Julia, same advanced set (multishot, provided buffers, registered files) | sqlite=adds csrc/btree.c using sqlite3Btree cursor API for feed reads; pragmas + prepare_v2; checkpoint thread in shim | conn=keep-alive, nodelay, backlog, pthread workers, setrlimit | alloc=arena/pool/scratch | design=amanica plus a dedicated C B-tree cursor read path, best of the Julia pair | tricks=B-tree cursor API in C, off-GC checkpoint thread, PGO training, juliac AOT

### rust-epoll-scooter1337 — 264000 users | µs=30 | RAM=630MB
transport=hand-rolled dual-mode: io_uring (default; buf_ring, recvmulti, register_files) or --epoll epoll loop; start.sh runs io_uring | sqlite=pragma set (journal_mode/cache_size/mmap_size/synchronous/temp_store) + prepared bind/column, no B-tree API | conn=keep-alive on ring, setrlimit NOFILE | alloc=arena+pool+scratch buffers | design=one Rust binary with two selectable hand-rolled event-loop backends and a spin-wait option. | tricks=selectable epoll/uring backend, spin-wait flag, dual-mode testing

### csharp-kestrel-mbobka — 260000 users | µs=30 | RAM=692MB
transport=raw io_uring via P/Invoke syscalls (no Kestrel despite name): multishot accept+recv, PBUF_RING, fixed files (FILES2), CQSIZE/SUBMIT_ALL/COOP_TASKRUN/SINGLE_ISSUER/DEFER_TASKRUN, SO_REUSEPORT, TCP_NODELAY | sqlite=P/Invoke prepared stmts; WAL, sync=NORMAL, temp_store MEMORY, busy_timeout, cache_size=16 (ckpt-conn), mmap_size=0, wal_autocheckpoint=0, journal_size_limit=0 | conn=keep-alive, close-on-pressure, single event loop + 2 sqlite conns | alloc=arena/pool, stackalloc, Span/MemoryMarshal, pinned buffers | design=Fully custom C# io_uring HTTP server replacing every framework layer, with PGO-compiled SQLite trained on synthetic workload | tricks=profile-guided-optimized sqlite3.c, IORING_ACCEPT_MULTISHOT, SHUTDOWN-hardlinked-to-CLOSE 6.8 fixed-file workaround, mmap deliberately disabled, compile-time SQLITE_OMIT/option pruning, x86-64-v3+cascadelake tuning

### cider-iouring-pomilon-v6 — 257000 users | µs=34 | RAM=789MB
transport=io_uring (multishot recv, recv_multi, buf_ring, provided buffers, registered files) + epoll aux | sqlite=prepare_v2, sqlite3Btree, busy_timeout + page_size | conn=pthreads, keep-alive + SO_REUSEPORT, setrlimit NOFILE | alloc=arena + pool + scratch | design=Identical line count to v5 with tuning-only diffs in server.cid/build.sh; best cider-iouring score. | tricks=tuning-only-diff

### julia-iouring-amanica — 257000 users | µs=30 | RAM=1064MB
transport=io_uring (liburing) via C shim called with ccall from AOT-compiled Julia (juliac --trim); multishot recv + provided buffers + registered files | sqlite=pragmas (busy/cache/mmap/journal), prepare_v2+bind; C shim runs WAL checkpoints on background pthread invisible to Julia GC; PGO via sqlite-train.c | conn=keep-alive, nodelay, tuned backlog, pthread_create workers, setrlimit NOFILE | alloc=arena/pool/scratch buffers (buf.jl reserve!-style) | design=Julia AOT (juliac --trim) event loop over a C io_uring shim with checkpointing pushed off the GC-visible runtime | tricks=juliac AOT --trim, off-GC checkpoint thread, PGO training, provided buffers, multishot

### v-epoll-i098 — 257000 users | µs=27 | RAM=732MB
transport=io_uring via C uring_bridge.c (8 rings × 65535 slots, 1024 provided bufs @2048B, multishot recv per client with cancel-when-busy backpressure) driving a V core | sqlite=prepare_v2/bind/column, pragmas WAL/cache/busy_timeout, batch transaction coalescing bounded by 200ms | conn=keep-alive, one thread owns rings + SQLite connection, setrlimit NOFILE | alloc=pooled 8KB output blocks (1024 pool), exact-size allocation for larger outputs | design=V server over a C io_uring bridge with multishot recv, backpressure via recv cancel, and commit-coalesced writes | tricks=multishot recv cancellation as backpressure, 200ms-bounded transaction coalescing, pooled fixed-size output blocks keyed by length, openssl HMAC

### ada-native-visseranalytics — 250000 users | µs=29 | RAM=1169MB
transport=raw-syscall io_uring via hand-written Ada kernel-ABI binding (no liburing): sparse fixed files, provided buf ring, IORING_SETUP_DEFER_TASKRUN; epoll fallback | sqlite=WAL, busy_timeout, cache_size, mmap_size, page_size pragmas; prepared statements; single shared read transaction | conn=keep-alive, multi-ring sharding (conn ID = ring×stride+slot) | alloc=bump/pool allocators | design=GNAT-native Ada server on a self-written io_uring ABI binding that probes kernel support for registrations and gracefully falls back to epoll. | tricks=io_uring feature-probe fallback, DEFER_TASKRUN, multi-ring accept sharding, batched shared read tx

### asm-iouring-unorig-username — 250000 users | µs=34 | RAM=1486MB
transport=io_uring via liburing (asm): multishot recv, recv_multi, provided buf_ring, registered | sqlite=pragmas + bind/column | conn=keep-alive | alloc=arena/bump + allocator reuse | design=liburing-driven asm server, same shape as its epoll sibling but on a multishot receive pipeline. | tricks=buf_ring, recv_multi, arena

### c-rawuring-thehimalayanleo — 250000 users | µs=30 | RAM=970MB
transport=io_uring (multishot recv, recv_multi, buf_ring, registered files) | sqlite=bt.h direct B-tree cursor layer compiled into the amalgamation TU (pager/WAL/locks honored, bytecode interpreter skipped) + pragmas | conn=pthreads, keep-alive, setrlimit NOFILE, SO_REUSEPORT, TCP_NODELAY | alloc=arena + scratch | design=Minimal two-file C server (server.c + bt.h) with a B-tree cursor fast path that automatically falls back to plain SQL on any anomaly. | tricks=btree-fastpath-sql-fallback,reuseport

### luajit-iouring-asxpi — 250000 users | µs=30 | RAM=1187MB
transport=io_uring via raw LuaJIT FFI (no liburing, no C glue), multishot recv + provided buffer rings | sqlite=amalgamation through FFI: WAL, cache 64M, WAL autocheckpoint tuning, btree touched | conn=one thread, keep-alive, many io_uring rings (6 pre-made, up to 16) each holding ~65k direct descriptors; checkpoint thread | alloc=buffer pool, scratch buffers, provided-buffer ring reuse | design=single-threaded LuaJIT loop where each pass reaps all rings and runs one SQLite transaction, committing before any response of the pass is sent. | tricks=io_uring direct descriptors (bypass fd limit, no NOFILE pressure), per-pass group-commit with answer cap, dedicated checkpoint thread with priority boost, tunable env knobs, batching wait (4096 completions or 2ms)

### nish-std-amritk — 250000 users | µs=27 | RAM=1642MB
transport=Nish custom TS-syntax LLVM language; stdlib pollWait loop over vendored nish/sqlite, optional io_uring ring-slot mode with descriptor fallback | sqlite=vendored amalgamation Cursor API: WAL, synchronous=NORMAL, cache 64M, mmap, temp_store, busy_timeout | conn=one thread, keep-alive, 60000 slots, accept batching, pollWait chunk 64 | alloc=BufPool, slot-indexed connection table | design=hand-rolled event loop in a custom compiled language with group-commit writes (BEGIN IMMEDIATE..COMMIT per pass) and micro-batched waits that gather events before answering. | tricks=profile-guided optimization (instrumented training run against load-test mix, then PGO build), adaptive BATCH_US event-gathering window, optional io_uring ring-slot transport with graceful poll fallback, feed served as id-range reads within 256-id window

### rust-iouring-not-my-segfault — 250000 users | µs=30 | RAM=1297MB
transport=io_uring multishot + provided buf_ring + provided buffers + register_files | sqlite=sqlite3btree + pragmas + prepare_v2; custom C checkpointer (checkpointer.c) | conn=keep-alive, nproc workers, setrlimit NOFILE | alloc=arena/pool/scratch | design=large hand-rolled uring server with C support shims and a PGO training harness. | tricks=PGO via pgo_train.c, custom SQLite checkpointer, sqlite3btree

### fsharp-kestrel-delneg — 247000 users | µs=27 | RAM=750MB
transport=Kestrel with transport swapped for custom io_uring (IConnectionListenerFactory) + epoll fallback transport: multishot accept w/ IORING_FILE_INDEX_ALLOC into fixed-file table sized to fd limit, multishot recv into provided buffer ring (PROVIDE_BUFFERS fallback), DEFER_TASKRUN/COOP_TASKRUN/CQSIZE/SUBMIT_ALL, MSG_DONTWAIT sends | sqlite=WAL, NORMAL, EXCLUSIVE, cache -32768, mmap 0, temp_store MEMORY, journal_size_limit 64MB, autocheckpoint 0 + background PASSIVE checkpoint thread on second conn | conn=keep-alive with KeepAliveBudget close-shedding, spans/IBufferWriter dispatch bypassing Kestrel HTTP | alloc=IBufferWriter zero-copy, arena/pool/scratch, UnsafePreferInlineScheduling | design=Kestrel hosting shell reduced to a connection shell while a hand-written io_uring transport and byte-span HTTP layer do all the I/O | tricks=IORING_FILE_INDEX_ALLOC, Kestrel transport replacement with epoll twin, background checkpoint thread off the loop thread, MSG_DONTWAIT inline-completion sends, fd-limit-sized fixed table

### lisp-sbcl-heyitstony97-max — 247000 users | µs=30 | RAM=1187MB
transport=io_uring via minimal C shim (bufring, multishot recv, provided buffers, registered) driven from SBCL FFI event loop | sqlite=pinned amalgamation #included into one TU, B-tree cursor API, pragmas + prepare_v2 | conn=keep-alive(?), nodelay, reuseport, backlog, SCHED_IDLE/nice-19 helper pthread invisible to SBCL GC, setrlimit NOFILE | alloc=arena + bump allocators | design=SBCL Lisp event loop over a tiny C shim; all non-urgent work (WAL checkpoints, meminfo monitor, stats) pushed to a GC-invisible idle-priority thread | tricks=GC-invisible SCHED_IDLE helper thread, /proc/meminfo monitor, bump arena, fuzz tooling

### asm-epoll-umitaltintas — 240000 users | µs=33 | RAM=545MB
transport=io_uring (asm): multishot recv, recv_multi, provided buf_ring, registered | sqlite=pragmas (synchronous, busy_timeout, cache, mmap, journal), bind/column | conn=keep-alive | alloc=arena/bump | design=asm io_uring server with the full multishot + provided-buffer pipeline over a bump arena. | tricks=buf_ring, recv_multi, arena

### c-rawsqlite-larvance — 240000 users | µs=33 | RAM=1153MB
transport=io_uring (multishot recv, recv_multi, buf_ring, register_pbuf, registered files) | sqlite=pragmas (cache_size, mmap_size, journal_mode, synchronous) + sqlite3Btree-level access | conn=pthreads, keep-alive, setrlimit NOFILE, SO_REUSEPORT | alloc=arena | design=C server pairing the full io_uring provided-buffer recv stack with B-tree-level sqlite access behind a single arena. | tricks=register-pbuf,btree-api,reuseport

### cider-iouring-pomilon-v5 — 240000 users | µs=36 | RAM=706MB
transport=io_uring (multishot recv, recv_multi, buf_ring, provided buffers, registered files) + epoll aux | sqlite=prepare_v2, sqlite3Btree, busy_timeout + page_size | conn=pthreads, keep-alive + SO_REUSEPORT, setrlimit NOFILE | alloc=arena + pool + scratch | design=v4 plus keep-alive, SO_REUSEPORT listeners, and HTTP pipelining. | tricks=keepalive,reuseport,pipelining

### java-iouring-davidhsv — 240000 users | µs=29 | RAM=1458MB
transport=io_uring (multishot/recv_multi, buf_ring + register_pbuf, register_files) inside C libfeed.so (net.c) driven from Java via FFM | sqlite=B-tree cursor API + prepare_v2, cache_size/mmap_size | conn=keep-alive, pthread workers in C, reuseport, NOFILE | alloc=arena/bump/pool/scratch; native-memory Buf reused request-to-request | design=Java logic over a C io_uring + SQLite engine called through FFM critical downcalls with all request state in native memory | tricks=Linker critical downcalls (skip JVM state transition), native-only state design

### c-epoll-patrickryankenneth — 238000 users | µs=32 | RAM=711MB
transport=raw-syscall io_uring primary (multishot accept, IORING_REGISTER_FILES2) + epoll fallback under NO_URING env | sqlite=WAL/synchronous=NORMAL + temp_store=MEMORY + raw BtCursor reads (PayloadFetch) + group-commit writes | conn=keep-alive, single-loop uring front end | alloc=pool | design=hand-rolled io_uring HTTP server (no liburing) pairing multishot accept + registered fds with group commit for transactions and B-tree cursor reads. | tricks=group commit via IORING_ENTER_EXT_ARG, multishot accept, registered files v2, dual-transport fallback, B-tree cursor reads

### c-iouring-meros — 238000 users | µs=31 | RAM=1567MB
transport=io_uring (liburing, buf_ring, io_uring_register_files_sparse direct fds) + epoll variant in tree | sqlite=WAL, synchronous=NORMAL, locking_mode=EXCLUSIVE, mmap reads, 16MB cache, manually decomposed feed query (3 prepared stmts: ids→posts→like-counts) | conn=keep-alive, one send in flight, responses outlive closing conns | alloc=scratch/xcalloc | design=paced batching server: under high event rate the loop briefly defers so a round's GET /feed requests share one wake-up, one feed query and one transaction. | tricks=pacer micro-batching, cross-request /feed coalescing, manual query decomposition, sparse registered files, locking_mode=EXCLUSIVE

### cider-iouring-pomilon-v4 — 235000 users | µs=35 | RAM=908MB
transport=io_uring (multishot recv, recv_multi, buf_ring, provided buffers, registered files) + epoll aux | sqlite=prepare_v2, sqlite3Btree, busy_timeout + page_size tuning | conn=pthreads, keep-alive, setrlimit NOFILE | alloc=arena + pool + scratch | design=v3 plus response arena, sqlite page_size/busy_timeout pragma tuning, and an epoll auxiliary path. | tricks=arena,page-size,pragma-tuning

### zig-iouring-unorig-username — 235000 users | µs=32 | RAM=1019MB
transport=io_uring up to 32 rings, SUBMIT_ALL|SINGLE_ISSUER|CQSIZE|DEFER_TASKRUN, multishot recv, provided buffer rings, direct accept with fixed-file index allocation | sqlite=pragmas incl. mmap + page_size, bind/column | conn=keep-alive; fork+execv checkpointer child process | alloc=arena allocator | design=multi-ring io_uring Zig server using DEFER_TASKRUN and an out-of-process checkpointer | tricks=DEFER_TASKRUN, direct accept (IORING_FILE_INDEX_ALLOC), fork checkpoint child, per-ring CQ sizing

### c-iouring-moneebullah25 — 230000 users | µs=28 | RAM=828MB
transport=io_uring advanced (multishot recv, recv_multi, provided buffers, register_files/register_pbuf) | sqlite=WAL, mmap, busy_timeout, prepare_v2, B-tree reads | conn=keep-alive, pthread per-core workers | alloc=pool/scratch | design=PGO-built (make pgo with plain-LTO fallback) io_uring server on a modular app/config/crypto layout. | tricks=PGO with atomic profile update + correction, LTO fallback path

### c-uring-curvynes — 230000 users | µs=34 | RAM=773MB
transport=io_uring (multishot recv, recv_multi, buf_ring, provided buffers, registered files) | sqlite=prepare_v2 statements + sqlite3Btree access, pragmas (cache_size, mmap_size, busy_timeout) | conn=io_uring-first with fork()ed checkpoint process, keep-alive, SO_REUSEPORT, setrlimit NOFILE | alloc=arena + pool + scratch | design=C io_uring server with the full multishot/buf_ring recv stack and a dedicated fork()ed WAL-checkpoint child. | tricks=fork-checkpoint-process,pipelining,prepare-v2

### cider-iouring-pomilon-v7 — 230000 users | µs=36 | RAM=547MB
transport=io_uring (multishot recv, recv_multi, buf_ring, provided buffers, registered files) + epoll aux | sqlite=prepare_v2, sqlite3Btree, busy_timeout + page_size | conn=pthreads, keep-alive + SO_REUSEPORT, setrlimit NOFILE | alloc=arena + pool + scratch | design=v5-class code grown to 5,080 lines; score regressed below v6. | tricks=none-found

### nelua-iouring-tbsvttr — 230000 users | µs=28 | RAM=938MB
transport=io_uring (liburing via C headers from Nelua), multishot + registered files, poll() fallback path | sqlite=WAL, cache, mmap, synchronous, btree touched, prepared statements | conn=one thread, keep-alive, SO_REUSEPORT, backlog, TCP_NODELAY, setrlimit NOFILE | alloc=arena/bump allocators | design=C-in-Nelua single-loop io_uring server with modular src files (db/http/json/jwt) and full classic tuning stack. | tricks=compile-time-typed C interop from Nelua, chunked+pipelining awareness, registered files, full TCP knob set

### rust-native-M3M0KA — 230000 users | µs=37 | RAM=1350MB
transport=io_uring (net_uring) default after a live end-to-end self-test, hand-rolled epoll fallback; multishot, provided buffers, register_pbuf | sqlite=sqlite3btree + pragmas + prepare_v2 | conn=FEED_WORKERS threads with accept hand-off (full worker leaves the epoll set); keep-alive; fork(); one SQLite connection per worker | alloc=pool+scratch | design=no-framework Rust server with a runtime self-test gating uring vs epoll and worker accept hand-off for load balance. | tricks=live uring self-test before enabling, epoll accept hand-off, worker-local SQLite connections

### cider-iouring-pomilon-v3 — 228000 users | µs=36 | RAM=668MB
transport=io_uring (multishot recv, recv_multi, buf_ring, register_pbuf, registered files) | sqlite=prepare_v2 + pragmas + src/btree.c direct sqlite3Btree access | conn=pthreads, keep-alive, setrlimit NOFILE | alloc=pool + scratch | design=v2 plus a dedicated btree.c replacing SQL round-trips with direct B-tree access. | tricks=btree-api,c-hot-path-helper

### lean-derive-drain-hargup — 228000 users | µs=32 | RAM=698MB
transport=io_uring full advanced set (buf_ring, multishot, provided buffers, register_pbuf, registered files) | sqlite=B-tree cursor API + pragmas | conn=SO_REUSEPORT multi-listener, keep-alive, nodelay, nproc pthread workers, setrlimit | alloc=arena | design=derive family with completion-drain loop (drain to empty before reaping) and per-core workers | tricks=drain-style completion loop, nproc thread count, Lean→C codegen

### dexlang-iouring-tuned-ensamuel7 — 226000 users | µs=35 | RAM=873MB
transport=DexLang http.uring(): raw io_uring, SINGLE_ISSUER|DEFER_TASKRUN, registered fd table, epoll fallback | sqlite=stock amalgamation + internal B-tree cursor read engine compiled same TU; WAL, NORMAL, busy_timeout, cache_size=-32768, mmap_size=0, temp_store MEMORY, journal_size_limit 64MB, wal_autocheckpoint 65536→1000, PASSIVE/RESTART on checkpoint conn | conn=one thread, group commit per batch, keep-alive | alloc=compiled C, one reused JSON buffer from B-tree records | design=Tuned twin: GET reads answered straight from B-tree cursors (feed walks newest index, likes cursor continues from prior post), SQL fallback on any mismatch | tricks=ping-pong cursor continuation (no root re-seek), in-place payload fetch, schema-cookie guard with SQL fallback, SECURE_DELETE/OMIT_* compiled out, mmap off for pcache/page-economy, dedicated checkpoint connection

### kotlin-native-3x3xX3N0N — 226000 users | µs=27 | RAM=562MB
transport=io_uring (liburing) in C core (csrc/uring.c) driven from Kotlin/Native; buf_ring + multishot + recv_multi + registered files | sqlite=B-tree cursor reads (csrc/btree_reads.c, sqlite3Btree), pragmas + prepare_v2/bind | conn=SO_REUSEPORT multi-listener, keep-alive, nodelay, pipelining/chunked, pthread workers, setrlimit NOFILE | alloc=arena + scratch | design=Kotlin/Native fronting a hand-written C io_uring+B-tree core for near-C performance from a managed language | tricks=Kotlin/Native↔C split, B-tree cursor reads, provided buf_ring, reuseport listeners

### c-iouring-le0nvfx — 220000 users | µs=35 | RAM=702MB
transport=io_uring raw syscalls (multishot accept + recv, IORING_REGISTER_PBUF_RING) | sqlite=vendored sqlite 3.54.1 + custom WAL VFS + purpose-keyed feed btree (custom KeyInfo) walked via raw BtCursor + separate checkpoint db | conn=keep-alive, pthread checkpoint thread, fork | alloc=arena/bump/pool/scratch | design=vendored SQLite used as a library: custom VFS plus a feed btree keyed in query order make one cursor walk emit final feed rows, assembled with writev. | tricks=custom WAL VFS, purpose-keyed feed btree (custom KeyInfo), multishot accept, writev batching, checkpoint thread

### goose-iouring-davidhsv — 220000 users | µs=25 | RAM=820MB
transport=io_uring (multishot/recv_multi, buf_ring + register_pbuf, register_files) | sqlite=B-tree cursor API + prepare_v2/bind, cache_size/mmap_size | conn=keep-alive, pthread workers, reuseport, NOFILE | alloc=pool | design=Goose-to-C build linking C net.c/db.c (liburing + sqlite) via ffi.h, PGO-trained like the other goose-iouring entries | tricks=dual PGO training

### wat-wasmedge-delneg — 220000 users | µs=31 | RAM=913MB
transport=WasmEdge embedder (host.c) exposing io_uring imports: ring_new (rings w/ sparse fixed-file tables), ring_pbuf (provided buffer ring in wasm memory), ring_go (submit/reap copy); the WAT builds every SQE and reads every CQE; WASI for SQLite file I/O | sqlite=stock SQLite as WASI reactor (single TU so B-tree internals reachable); glue wraps the B-tree cursor layer (sqlite3BtreeCursor etc. pinned to 3.54.1), skips the bytecode engine, falls back to SQL where needed | conn=keep-alive; helper thread fdatasyncs WAL every 100ms; second VM instance runs the checkpointer sharing the wal-index via shm+futex imports | alloc=scratch | design=WAT+SQLite-in-WASM with host-mediated io_uring, in-wasm B-tree cursor reads, and dual-VM checkpointing sharing WAL-index memory | tricks=dual VM instances with shared-memory wal-index + futex, out-of-loop WAL fdatasync thread, B-tree layer in WASM w/ SQL fallback, wasm-merge + wasm-opt -O3 + AOT pipeline, custom VFS with shared memory

### lean-derive-batched-hargup — 219000 users | µs=32 | RAM=1059MB
transport=io_uring full advanced set (buf_ring, multishot recv, provided buffers, register_pbuf, registered files) in generated C | sqlite=B-tree cursor API, pragmas, statement batching (batch_begin/batch_end grouping per request) | conn=SO_REUSEPORT multi-listener, keep-alive, nodelay, backlog, pthread workers, setrlimit | alloc=arena | design=Lean-specified codegen: spec/*.lean emits gen/app_gen.c + transport_gen.h, runtime C is generic; batching variant groups DB work per tick | tricks=Lean→C codegen, DB statement batching, register_pbuf

### swift-iouring-Tabonx — 219000 users | µs=35 | RAM=1128MB
transport=io_uring via C shim (liburing), 8 worker threads each owning a ring (SINGLE_ISSUER), registered files to 65535 slots, multishot recv, provided buf rings; epoll fallback server | sqlite=C-shim SQLite, WAL/mmap/cache/synchronous/temp_store pragmas, plain prepared calls | conn=keep-alive, pthread per ring, setrlimit NOFILE | alloc=arena/scratch byte buffers (OutBuffer) | design=hand-rolled Swift HTTP server over per-thread multi-ring io_uring with thin C shims and a runtime probe that falls back to an epoll server | tricks=io_uring availability probe with epoll fallback, per-thread ring fan-out, sigignore SIGPIPE, preallocated byte views

### c-epoll-unorig-username — 210000 users | µs=43 | RAM=808MB
transport=epoll, fork-per-worker with SO_REUSEPORT | sqlite=WAL, mmap, busy_timeout, persistent prepared statements | conn=keep-alive, workers + re-exec'd checkpoint child | alloc=arena | design=plain multi-process epoll server with persistent prepared statements and a WAL checkpoint child spawned by re-exec'ing /proc/self/exe. | tricks=re-exec checkpoint child, SO_REUSEPORT workers, chunked+upgrade request parsing

### cider-iouring-pomilon-v2 — 210000 users | µs=39 | RAM=611MB
transport=io_uring (multishot recv, recv_multi, buf_ring, register_pbuf, registered files) | sqlite=prepare_v2 + pragmas | conn=pthreads, keep-alive, setrlimit NOFILE | alloc=pool + scratch | design=v1 plus a hand-written C fast.c hot-path helper compiled -O3 -march=native and linked beside the Cider object. | tricks=c-hot-path-helper,register-pbuf

### cpp-eastl-io_uring-pgo-hendy643 — 210000 users | µs=33 | RAM=633MB
transport=io_uring (multishot recv, recv_multi, buf_ring, provided buffers, registered files) | sqlite=amalgamation built with -fprofile-generate/-fprofile-use PGO, prepared statements + pragmas | conn=keep-alive, TCP_NODELAY, setrlimit NOFILE | alloc=EASTL via global operator new[] override hooks | design=CMake-preset C++ server on the full io_uring advanced stack with EASTL allocator hooks and PGO applied selectively to the sqlite amalgamation. | tricks=sqlite-only-pgo,eastl-new-hooks,buf-ring

### csharp-epoll-gichamba — 210000 users | µs=35 | RAM=632MB
transport=io_uring via raw syscalls (P/Invoke Uring.cs) — name misleading, no epoll: multishot accept+recv, provided buffer ring with classic PROVIDE_BUFFERS fallback, sparse registered file table, direct descriptors, DEFER_TASKRUN | sqlite=sqlite3 C API + bind/column, pragmas (cache_size, journal_mode, mmap_size, synchronous, temp_store) | conn=keep-alive single loop | alloc=preallocated buffers | design=C# server driving the kernel ABI structs directly from .NET, compiled Native AOT with runtime ISA detection; despite "epoll" name it is an io_uring entry. | tricks=Native AOT with x86-64-v3/v2 ISA autodetect, buffer-ring fallback to PROVIDE_BUFFERS, PGO train.c

### kotlin-trikeshed-jnorthrup — 210000 users | µs=31 | RAM=579MB
transport=io_uring via Kotlin JVM FFM LiburingFacade over liburing, native|emulated|auto ring modes; epoll/kqueue ports for other platforms | sqlite=sqlite3Btree cursor API + prepare/bind, pragmas | conn=keep-alive, nodelay, backlog, pthread_create | alloc=arena/pool/scratch, writev for zero-copy response scatter | design=trikeshed multiplatform framework (jvm/native/js/wasm targets) with FFM liburing facade as the fast path | tricks=FFM liburing facade, emulated ring fallback, B-tree cursor, writev, multiplatform target sharing

### c-epoll-festoinc — 209000 users | µs=38 | RAM=425MB
transport=epoll (accept4, fork-per-worker, optional Nginx front) | sqlite=WAL + mmap_size=0 + 8MB pcache/worker + prepared SQL + raw BtCursor reads (CursorZero/PayloadFetch) | conn=keep-alive, fork workers w/ SO_REUSEPORT | alloc=arena/bump per-request | design=multi-process epoll server that reads feed/posts directly through SQLite's B-tree cursors and offloads WAL checkpointing to a forked helper with adaptive backoff. | tricks=forked checkpoint helper w/ adaptive backoff, B-tree cursor reads, SO_REUSEPORT workers, mmap_size=0

### csharp-iouring-jit-gichamba — 209000 users | µs=38 | RAM=633MB
transport=io_uring via raw syscalls (P/Invoke), multishot accept+recv, provided buffer ring w/ legacy fallback, sparse file table, DEFER_TASKRUN — identical source to csharp-epoll-gichamba | sqlite=sqlite3 C API + bind/column, pragmas; JIT build links sqlite as shared lib | conn=keep-alive | alloc=preallocated buffers | design=Same io_uring C# server as the gichamba AOT entry but built JIT with a shared libsqlite3.so next to the binary. | tricks=JIT + shared-library sqlite, buffer-ring fallback, PGO train.c

### go-iouring-quananh2503 — 208000 users | µs=41 | RAM=1118MB
transport=io_uring via CGo: NumRings with SO_REUSEPORT listener per ring, multishot accept + provided buf ring (8192×2048) + registered ring fds/files, epoll bridge over ring eventfds | sqlite=trimmed sqlite amalg + slim.c FeedEngine: WAL, sync NORMAL, mmap_size=0, cache 64MB, temp MEMORY, wal_autocheckpoint=0; direct sqlite3BtreeCursor lookups, batch C APIs | conn=keep-alive, one ring per reuseport group | alloc=circular flat-arena BufferPool (power-of-2 slots), PacketWriter in-place header build | design=Multi-ring reuseport io_uring server with a CGo C feed engine exposing batched endpoints and a vendored trimmed sqlite. | tricks=epoll-over-eventfd bridge for idle rings, circular ring arena pool, batch endpoints (get_posts_batch/insert_likes_batch), mmap_size=0 deliberate, btree cursor fast-exists

### crystal-rayo-faustinoaq — 200000 users | µs=39 | RAM=1198MB
transport=Rayo framework epoll loop (Crystal) | sqlite=rayo/sqlite built-in with group_commit module, prepared Statement objects, sqlite3btree linkage, pragmas | conn=keep-alive + pipelining, pthread (checkpoint) thread | alloc=pool + scratch | design=Rayo web framework leveraging its built-in SQLite layer with group commit and a native.c bridge; strong µs/req for a framework. | tricks=group-commit SQLite module, native.c bridge, PGO train.c

### goose-plod-kaitk — 200000 users | µs=35 | RAM=755MB
transport=io_uring via Plod/goose-http packages (connections held as direct descriptors) | sqlite=goose-sqlite package, PGO profile-use build | conn=one process, one worker, direct descriptors past LimitNOFILE | alloc=framework-managed | design=source-not-readable | tricks=two-stage pgo-gcc (generate/use) on SQLite, checksummed Goose release

### java-nio-giandinhthai — 200000 users | µs=35 | RAM=841MB
transport=raw io_uring syscalls issued from Java FFM (no liburing), multishot + recv_multi + buf_ring + registered files, multiple rings on one thread with GETEVENTS across all | sqlite=B-tree cursor reads in C (btread.c) for /feed and /posts/:id with SQL fallback, prepare_v2, cache_size/busy_timeout | conn=keep-alive single thread, nodelay/reuseaddr, pipelining support | alloc=arena/scratch | design=one thread owns every io_uring ring, B-tree cursor reads via C helper, plain-NIO path as fallback | tricks=liburing-free FFM syscall stubs, multi-ring GETEVENTS handling, btree-cursor-with-SQL-fallback

### lean-derive-lowmem-hargup — 200000 users | µs=34 | RAM=1222MB
transport=io_uring full advanced set (buf_ring, multishot, provided buffers, register_pbuf, registered files) with bounded MAX_RINGS/MAX_JOBS sizing (gen/sqe_gen.h, frame_gen.h, job_gen.h) | sqlite=B-tree cursor API, page_size pragma alongside cache/mmap | conn=keep-alive, nodelay, pthread workers, RLIMIT enforced | alloc=arena + pool + scratch | design=derive family tuned for memory caps (bounded rings/jobs) — trades some score for footprint | tricks=bounded ring/job sizing, extra codegen headers (frame/sqe/job)

### zig-epoll-unorig-username — 200000 users | µs=44 | RAM=1155MB
transport=epoll (hand-rolled Zig) | sqlite=pragmas incl. mmap, prepared bind/column | conn=keep-alive; horizontal scaling: when connection cap reached, fork+execv another worker sharing the SO_REUSEPORT listener (pipe readiness, PDEATHSIG); checkpointer as forked self-exec child | alloc=arena allocator, preallocated per-fd conn/segment arrays, BATCH_OUT arena | design=epoll server that grows by forking worker copies under load rather than threads | tricks=fork+execv worker scaling with reuseport listener sharing, self-exec checkpointer child, preallocated fixed-size fd tables

### dexlang-iouring-ensamuel7 — 199000 users | µs=43 | RAM=713MB
transport=DexLang stdlib `http.uring()`: raw io_uring (SINGLE_ISSUER|DEFER_TASKRUN), registered file table, batched submits, epoll fallback | sqlite=stdlib db module w/ pinned amalgamation; WAL, sync=NORMAL, busy_timeout; statements prepared once at startup (dexqu-built SQL) | conn=one thread, ring-driven, keep-alive; requests batched | alloc=compiled-to-C, no GC; stdlib-managed buffers | design=Custom language compiling to C, handlers on the ring thread, one transaction per request batch | tricks=group commit (BEGIN IMMEDIATE per batch, commit before any response), WAL-restart pass waits for writer between batches

### cider-mither-pomilon — 195000 users | µs=39 | RAM=1186MB
transport=io_uring (multishot recv, recv_multi, buf_ring, provided buffers, registered files) + epoll aux | sqlite=prepare_v2, sqlite3Btree, busy_timeout + page_size | conn=pthreads, keep-alive + SO_REUSEPORT, setrlimit NOFILE | alloc=arena + pool + scratch | design=Cider io_uring runtime shim (owns _start, uring, sqlite, arenas) calling a Mither-generated freestanding noalloc decision step in the request path. | tricks=mither-codegen,noalloc-step

### csharp-iouring-AlexandruLT — 189000 users | µs=42 | RAM=693MB
transport=io_uring in C (uring_server.c) called from C#: multiple rings, registered sockets, multishot recv + recv_multi, buf_ring, SINGLE_ISSUER|DEFER_TASKRUN|TASKRUN_FLAG | sqlite=synchronous pragma only | conn=keep-alive, backlog tuning | alloc=pool | design=C# frontend over a hand-written C io_uring transport library with deliberately small buffer pools that end multishot recv with ENOBUFS as flow control. | tricks=ENOBUFS as backpressure, multi-ring layout, setrlimit NOFILE

### csharp-iouring-oswaldosierra — 189000 users | µs=44 | RAM=1176MB
transport=io_uring via raw syscalls in C# (Uring.cs P/Invoke): multishot recv, provided buffer ring + register_pbuf, registered files, DEFER_TASKRUN | sqlite=sqlite3 C API + bind/column, pragmas (busy_timeout, cache_size, journal_mode, mmap_size, synchronous) | conn=keep-alive, backlog tuning, setrlimit NOFILE | alloc=pool + scratch | design=Large C# io_uring server implementing the ring ABI natively with a memory-guard module and prebuilt output buffers. | tricks=raw-syscall ring setup with struct-layout asserts, MemGuard memory tracking, PGO train.c

### cider-mither-pomilon-v2 — 186000 users | µs=42 | RAM=1182MB
transport=io_uring (multishot recv, recv_multi, buf_ring, provided buffers, registered files) + epoll aux | sqlite=prepare_v2, sqlite3Btree, busy_timeout + page_size | conn=pthreads, keep-alive + SO_REUSEPORT, setrlimit NOFILE | alloc=arena + pool + scratch | design=mither variant adding generated http_line/json_shape/jwt_shape codegen modules; slower than v1. | tricks=codegen-shapes

### c-modular-ascendnoosphere — 185000 users | µs=41 | RAM=397MB
transport=io_uring (buf_ring, registered files; no multishot) | sqlite=pragmas (cache_size, mmap_size, journal_mode, busy_timeout), prepared binds | conn=pthreads, setrlimit NOFILE, TCP_NODELAY | alloc=custom allocator + pool + scratch | design=Deliberately modular multi-file C server (auth/codec/math/record separation) on io_uring with buf_ring and registered files but no multishot recv. | tricks=modular-split,iovec,custom-allocator

### go-epoll-MegaPanchamZ — 185000 users | µs=51 | RAM=1286MB
transport=hand-rolled syscall.Epoll loop (server_linux.go), LockOSThread, no framework | sqlite=static libsqlite3.a built from custom engine.c; WAL, sync NORMAL, locking_mode=EXCLUSIVE, mmap=0, cache 256MB, temp MEMORY, wal_autocheckpoint=0; Vdbe pResultRow direct access | conn=keep-alive single loop, setrlimit NOFILE | alloc=scratch buffers, no pools needed on one thread | design=Epoll loop over a PGO-compiled custom C sqlite engine that reads columns straight out of Vdbe structs. | tricks=build-time PGO (-fprofile-generate → train.c harness → -fprofile-use), direct Vdbe struct column access, locking_mode EXCLUSIVE + 256MB cache + mmap disabled

### go-epoll-kaikegm — 175000 users | µs=55 | RAM=749MB
transport=hand-rolled syscall.Epoll loop (EpollWait -1), LockOSThread | sqlite=linked libsqlite3 via CGo; WAL, sync NORMAL, mmap 1GB, cache 16MB, temp MEMORY; prepared stmts (prepare_v2) | conn=keep-alive, TCP_QUICKACK set on accept, pthread in C deps, setrlimit NOFILE, nproc | alloc=arena + scratch + pool | design=Epoll loop with a rich tuned-pragma sqlite setup and a PGO-compiled C engine (same pgo/ scheme as MegaPanchamZ). | tricks=TCP_QUICKACK, build-time PGO (profile-generate→train→use), 1GB mmap + WAL

### c-iouring-raoz — 172000 users | µs=38 | RAM=419MB
transport=io_uring (buf_ring, multishot recv, recv_multi, registered files) | sqlite=WAL, mmap, synchronous, binds | conn=keep-alive, pthread nproc workers | alloc=arena/scratch | design=liburing server with advanced recv ops but no pbuf-ring registration, mid-pack latency. | tricks=registered buffers/files, fault-injection test suite

### asm-nasm-melroy89 — 171000 users | µs=43 | RAM=358MB
transport=io_uring + SQPOLL via liburing (nasm): provided buffers, registered, recv_multi | sqlite=pragmas (cache, mmap, synchronous, journal), prepare_v2 | conn=keep-alive | alloc=arena/pool | design=nasm io_uring server that offloads submission polling to the kernel thread with SQPOLL. | tricks=SQPOLL, provided buffers, registered ops, arena

### go-epoll-unorig-username — 165000 users | µs=56 | RAM=665MB
transport=hand-rolled syscall.Epoll loop inside single-file main.go (1551 loc), no framework | sqlite=CGo amalgamation; WAL, sync NORMAL, mmap 1GB, cache 16MB, wal_autocheckpoint tuned | conn=keep-alive, chunked handling, setrlimit NOFILE | alloc=single global output arena reused per iteration | design=One-file epoll server that builds each response in a global arena and back-patches Content-Length after the body is written. | tricks=arena Content-Length back-patch, hand-written JSON escape fast path, upgrade/chunked parsing

### asm-epoll-HauLTCE — 160000 users | µs=56 | RAM=1307MB
transport=epoll (x86-64 asm server.s) | sqlite=SQLite amalgamation compiled in with THREADSAFE=0 + SQLITE_OMIT_*/DQS=0; pragmas synchronous/cache/journal | conn=keep-alive, single loop | alloc=static buffers | design=asm epoll server amortizing reads by opening one shared read transaction per multi-event epoll batch. | tricks=shared read tx per epoll batch, compile-time SQLite build config

### ruby-cring-cicloid — 160000 users | µs=50 | RAM=1017MB
transport=ext/ring/ring.c C extension: io_uring multishot recv (one armed per connection lifetime), buffer ring, registered-file direct descriptors, eventfd wakeup; framing mirrors http.rb byte-for-byte | sqlite=ext/lite.c B-tree cursor reads (same as btreereads), pragmas via sqlite3 gem | conn=keep-alive, one send in flight per connection into shared send segments, Ruby fibers only for suspendable requests | alloc=jemalloc, GC heap tuning | design=top Ruby entry: whole connection layer moved into a C extension over io_uring while Ruby keeps routing/JWT/store. | tricks=connection-layer-as-c-ext, multishot-recv-per-connection, provided-buffer-ring, direct-descriptors, shared-send-segments, eventfd-wakeup, btree-cursor-reads, gc-heap-tuning

### rust-iouring-viniciusvidaldev — 160000 users | µs=43 | RAM=519MB
transport=hand-rolled io_uring via raw syscalls (own sys/io_uring.rs bindings); multishot, buf_ring, register_files, register_pbuf | sqlite=plain sqlite3 + WAL, minimal pragmas, prepared bind/column | conn=keep-alive, nproc, setrlimit NOFILE | alloc=pool | design=zero-dependency raw-syscall io_uring server with clean modular app layer. | tricks=hand-written io_uring syscall bindings (no crate) ### rust-mqbridge-marcomq — score=71000 µs=109 RAM=1409MB (err=0.93 — failed under load) transport=mq_bridge framework HTTP endpoint (tokio-based message-queue route) | sqlite=sqlx SQLite pool, WAL+mmap, JSON rendered entirely in SQL (json_object/json_group_array), group-commit batch transactions | conn=async framework + sqlx pool | alloc=mimalloc global allocator | design=API modeled as a message-queue route with SQL-side JSON rendering; 93% error rate so score reflects failure, not throughput. | tricks=json_object SQL rendering, group-commit batches, pre-decided error replies

### java-uring-crux — 158000 users | µs=43 | RAM=1139MB
transport=io_uring via Java FFM (MemorySegment) + native crux.c helper, java.nio epoll fallback when ring setup fails | sqlite=direct FFM sqlite3, pragmas (cache/mmap/journal/sync/temp_store), prepared statements incl. feed-column fallbacks | conn=io_uring per-ring listener each on own SO_REUSEPORT socket, keep-alive, nodelay; single-threaded NIO fallback | alloc=response built into caller-owned off-heap segment (no heap copy), arena/pool | design=Java FFM io_uring server with zero-heap-copy responses and graceful java.nio degradation path | tricks=FFM io_uring, off-heap response segment, epoll fallback, JNI crux.c helper

### asm-epoll-unorig-username — 155000 users | µs=53 | RAM=858MB
transport=epoll (asm) | sqlite=pragmas (mmap, synchronous, busy_timeout, journal), bind/column | conn=keep-alive, SO_REUSEPORT | alloc=arena/bump | design=asm epoll server with arena allocation and prepared statements. | tricks=SO_REUSEPORT, arena

### brainfuck-iouring-harshitkhandelwal208 — 155000 users | µs=47 | RAM=487MB
transport=io_uring via raw syscalls (no liburing): provided buf ring (BGID), registered files, 6 ring instances × 65472 slots, 8 listeners | sqlite=pragmas, prepared stmt set incl BEGIN/COMMIT, manual in_tx tracking | conn=keep-alive, connection sharding across rings, deferred recv/send/close state machine | alloc=response pool 16384×16KiB (sized to avoid OOM ramp) | design=C runtime executes compiled Brainfuck tapes per request on a sharded raw-ABI io_uring reactor. | tricks=6-ring sharding to cut reactor contention, 8 listeners, raw io_uring ABI, deferred-op state machine, BF tape execution

### python-pypy-iouring-kiwamizamurai — 155000 users | µs=49 | RAM=525MB
transport=raw io_uring via cffi (io_uring_setup/params structs), one thread | sqlite=cffi API-mode binding to the pinned amalgamation exposing SQLite's internal B-tree layer: sqlite3BtreeCursor/BtCursor/Mem/UnpackedRecord/KeyInfo used directly instead of SQL; pragmas + prepare_v2/bind/column | conn=keep-alive, multishot recv + recv_multi, provided buffer ring, register_files, setrlimit NOFILE | alloc=arena | design=PyPy server owning connections with raw io_uring and doing GETs through SQLite's private B-tree cursor API bound from Python via cffi. | tricks=btree-cursor-api-from-python, raw-uring-via-cffi-structs, multishot-recv, provided-buffer-ring, registered-files

### ruby-btreereads-cicloid — 155000 users | µs=53 | RAM=791MB
transport=cicloid server: io_uring direct-descriptor connections (FFI liburing-ffi) with epoll fallback | sqlite=ext/lite.c Ruby C extension reads GET feed/post through B-tree cursors (sqlite3BtreeCursor et al.) with document rendering in C; reads.rb manages per-transaction cursors (read txn held open across requests) | conn=keep-alive, accept_direct/close_direct direct fds bypassing RLIMIT_NOFILE, multishot recv, provide_buffers | alloc=jemalloc, RUBY_GC_HEAP_* slot/free-ratio tuning | design=cicloid family with GET paths read through SQLite B-tree cursors and rendered in a C extension instead of SQL. | tricks=btree-cursor-reads-in-c-ext, c-side-document-rendering, direct-descriptor-connections, gc-heap-tuning, sqlite-pgo-training

### wat-sqlite-ext-delneg — 155000 users | µs=47 | RAM=521MB
transport=SQLite loadable extension (hand-written x86-64 asm serve.s) whose serve() launches embedded WasmEdge and runs app.wat as the server; WAT issues raw Linux syscalls via a sys import — io_uring multishot recv, provided-buffer ring, registered files | sqlite=accessed through sqlite3_api_routines function pointers (extension API), column reads | conn=keep-alive, iovec responses | alloc=scratch + allocator inside wasm linear memory | design=the entire HTTP server is hand-written WAT running inside a SQLite extension's WasmEdge VM, AOT-compiled to native | tricks=SQLite extension as process launcher, WAT raw-syscall io_uring, wasmedge compile AOT, function-pointer SQLite dispatch

### c-iouring-ssmurfgg04-gif — 150000 users | µs=50 | RAM=413MB
transport=io_uring (buf_ring, multishot recv, recv_multi, provided buffers, register_files) with an epoll fallback path in server.c | sqlite=WAL, mmap, synchronous, binds | conn=keep-alive, pthread nproc workers | alloc=arena/scratch | design=PGO-trained io_uring server (gen.c emits profile traffic, train.c drives -fprofile-generate/use); µs=50 leaves headroom vs its feature set. | tricks=PGO (-fprofile-update=atomic, -fprofile-correction), generated profile traffic

### rust-iouring-WyattAu — 143000 users | µs=57 | RAM=151MB
transport=hand-rolled io_uring with SQPOLL, multishot, provided buffers, registered files; SO_REUSEPORT multi-listener | sqlite=custom pure-Rust B-tree engine crate (page/varint/record/scan/mmap modules) over mmap'd DB pages; prepare_cached fallback | conn=keep-alive, pthread workers, setrlimit NOFILE | alloc=mimalloc + arena/pool/scratch, splice/writev iovec writes | design=SQLite replaced by a self-written mmap'd B-tree crate driven by a raw io_uring server — lowest RAM in batch (151MB). | tricks=custom Rust B-tree engine, mmap page cache, SQPOLL, mimalloc, reuseport

### c-ammarserver-AmmarkoV — 135000 users | µs=53 | RAM=320MB
transport=AmmarServer library "API mode": one non-blocking epoll loop owns all conns; library also ships an io_uring transport selectable at runtime | sqlite=pragmas (synchronous, busy_timeout, cache, mmap, journal), bind/column | conn=keep-alive, library thread model | alloc=scratch | design=feed API built on vendored AmmarServer framework with epoll default and env-selectable io_uring transport. | tricks=runtime-selectable transport, framework vendoring

### cider-iouring-pomilon — 135000 users | µs=62 | RAM=425MB
transport=io_uring (multishot recv, recv_multi, buf_ring, register_pbuf, registered files) | sqlite=prepare_v2 + pragmas (cache_size, mmap_size, synchronous) | conn=pthreads (nproc), keep-alive, setrlimit NOFILE | alloc=pool + scratch | design=100% Cider-language server.cid compiled directly to freestanding object code, linked gcc -nostartfiles against a bundled sqlite3.o. | tricks=no-crt-startfiles,register-pbuf,custom-language

### go-epoll-brady1408 — 135000 users | µs=70 | RAM=296MB
transport=hand-rolled unix.EpollCreate1 loop (loop.go), LockOSThread, eventfd wake | sqlite=CGo sqlite; WAL, busy_timeout 5s, cache 8MB; checkpointer-owned second connection; foreign_keys ON | conn=keep-alive with EPOLLOUT write-pause state machine, setrlimit NOFILE | alloc=scratch/pool buffers, per-conn rbuf | design=Single epoll loop with parked-write queue and a checkpointer goroutine that bulk-checkpoints when the WAL grows large, restarting the WAL cycle. | tricks=parked-write queue + cap-1 request/done channels, eventfd wakeups, WAL-size-aware checkpoint-restart cycle, stopfd/wakefd design

### ruby-uring-cicloid — 130000 users | µs=66 | RAM=679MB
transport=FFI binding to liburing-ffi: accept_direct/close_direct direct descriptors, multishot recv, provide_buffers, register_eventfd, cancel64, peek_batch_cqe batched completions; epoll fallback via CONNECTIONS=epoll | sqlite=WAL/synchronous pragmas, sqlite_train.c PGO workload | conn=keep-alive, client sockets held as direct fds outside RLIMIT_NOFILE | alloc=jemalloc, GC heap tuning, GC.compact + Process.warmup | design=cicloid family where Ruby FFI drives io_uring directly with direct-descriptor connection slots. | tricks=direct-descriptor-connections, multishot-recv, provide-buffers, peek-batch-cqe, eventfd-wakeup, gc-heap-tuning, pre-listen-warmup, sqlite-pgo-training

### c-iouring-fajarreza-gif — 128000 users | µs=41 | RAM=316MB
transport=io_uring full advanced (buf_ring, multishot recv, recv_multi, provided buffers, register_files/register_pbuf) | sqlite=WAL, mmap, busy_timeout | conn=keep-alive, SO_REUSEPORT, single loop | alloc=pool | design=compact single-file liburing server with the full advanced-ops set; small 4% error rate in the ranked run. | tricks=pbuf ring, provided buffers

### go-epoll-champ3oy — 128000 users | µs=57 | RAM=385MB
transport=io_uring primary (hand-rolled: multishot accept + recv_multishot + provided buf ring + registered files) with epoll fallback | sqlite=CGo fastdb.c; WAL, sync NORMAL, mmap 1GB, cache 32MB, temp MEMORY, wal_autocheckpoint=0; prepared stmts for all endpoints | conn=keep-alive; main db conn on event-loop thread only (SQLITE_THREADSAFE=2), checkpoint conn on its own thread | alloc=recv buffer ring, pool alloc | design=Hybrid io_uring/epoll server where the C db layer gives the event loop a mutex-free connection and offloads checkpoints to a second thread. | tricks=SQLITE_THREADSAFE=2 mutex-free main conn, io_uring→epoll runtime fallback, multishot accept re-arm logic, per-conn generation counter for fd reuse

### cobol-gnucobol-unorig-username — 126000 users | µs=70 | RAM=607MB
transport=epoll sockets via C calls | sqlite=sqlite3 via CALL STATIC (sqlite3_initialize etc.) | conn=single-process epoll loop, GnuCOBOL runtime | alloc=COBOL working-storage (fixed buffers) | design=GnuCOBOL server.cob (2,210 lines) driving epoll sockets and sqlite3 through statically linked C calls, with an out-of-band --ckpt checkpoint mode. | tricks=call-static-c,ckpt-mode

### asm-raw-StefanoC90 — 125000 users | µs=69 | RAM=1336MB
transport=epoll (asm raw syscalls) | sqlite=pragmas + prepare_v2 | conn=keep-alive, SO_REUSEPORT | alloc=scratch | design=raw asm epoll server batching outgoing response data with writev. | tricks=writev batching, SO_REUSEPORT

### cpp-uwebsockets-v2-tbsvttr — 125000 users | µs=68 | RAM=182MB
transport=uWebSockets framework (epoll) | sqlite=prepare_v2 + bind/column, pragmas (cache_size, journal_mode, mmap_size, synchronous) | conn=keep-alive, TCP_CORK | alloc=pool | design=V2 of the uWebSockets entry with same shape and slightly better µs/req. | tricks=TCP_CORK, setrlimit NOFILE

### go-epoll-Antheurus — 125000 users | µs=74 | RAM=292MB
transport=hand-rolled single-threaded syscall.EpollCreate1 loop, LockOSThread, no framework (gin/net-http matches are false positives) | sqlite=CGo-bundled amalgamation; WAL, synchronous=NORMAL, mmap 1GB, cache 16MB, temp MEMORY, busy_timeout 2s; prepared statements via tq_run shim | conn=keep-alive with drain-then-close, pipelined buffered requests, Expect: 100-continue shortcut | alloc=shared 256KB wbuf per loop, zero per-conn pools | design=One locked-OS-thread epoll loop owns every socket and query, with a CGo shim (tq_run) that packs rows into a Go byte buffer as native int64s. | tricks=listener pause/resume + idle-conn reaper as load shedding, tq_run binary row-packing CGo shim, 100-continue shortcut

### java-nio-unorig-username — 125000 users | µs=66 | RAM=1038MB
transport=Java NIO epoll/select in one 907-LOC Server.java | sqlite=full pragma set (busy_timeout/cache/mmap/synchronous) with bind/column | conn=keep-alive with upgrade path, nodelay/reuseport/reuseaddr, NOFILE raised | alloc=arena | design=compact hand-rolled NIO event loop with hand-built JSON/JWT | tricks=reuseport listener

### kotlin-nio-3x3xX3N0N — 120000 users | µs=79 | RAM=1380MB
transport=JVM java.nio.Selector (epoll), single event loop | sqlite=pragmas incl. wal_autocheckpoint tuning + mmap/cache/synchronous | conn=keep-alive, nodelay, reuseport/reuseaddr, JVM-internal concurrency | alloc=none notable | design=clean pure-JVM NIO rewrite of the same author's Kotlin/Native entry; no native code | tricks=wal_autocheckpoint tuning, reuseport

### rust-iouring-unorig-username — 120000 users | µs=36 | RAM=543MB
transport=io_uring multishot + buf_ring + recvmulti + register_files | sqlite=plain sqlite3 bind/column + pragma set, no B-tree API | conn=keep-alive; fork+exec of self as a dedicated WAL checkpoint child | alloc=batched rolling response arena; each send owns a copy so a slow reader cannot pin the arena | design=batched request-processing ring server with copy-on-send arena reuse and an out-of-band checkpoint process. | tricks=copy-on-send response arena, fork+exec checkpoint child, batched output with deferred queue

### cpp-uwebsockets-tbsvttr — 115000 users | µs=74 | RAM=215MB
transport=uWebSockets framework (epoll loop underneath) | sqlite=prepare_v2 + bind/column, pragmas incl. mmap_size + synchronous | conn=keep-alive, TCP_CORK + keepalive | alloc=pool | design=uWebSockets HTTP server relying on the framework's epoll loop and corking writes. | tricks=TCP_CORK, setrlimit NOFILE, request pipelining support

### d-iouring-cyrusmsk — 114000 users | µs=73 | RAM=475MB
transport=`during` D io_uring library: multishot accept (plain accept fallback), prepRecv/prepSend, registerRingFd | sqlite=identical pragmas to eventcore twin (WAL, NORMAL, 64MB cache, mmap 256MB, temp_store MEMORY, checkpoint 1000); prepared stmts | conn=single-threaded ring loop, keep-alive, close-per-pressure | alloc=per-conn fixed buffers, partial-buffer reuse | design=Same D server core as the eventcore entry but driven by io_uring through the `during` library | tricks=multishot-accept with fallback, registered ring fd

### lua-neovim-unorig-username — 110000 users | µs=77 | RAM=425MB
transport=libuv via vim.loop inside headless Neovim (nvim --headless -l server.lua) | sqlite=LuaJIT FFI direct to libsqlite3.so (prepare_v2/step/bind) + libcrypto for HMAC; pragmas (busy/cache/mmap/journal) | conn=libuv accepted sockets, keep-alive loop until client close, nodelay | alloc=none notable (LuaJIT) | design=entire HTTP server hosted inside a headless Neovim instance using its event loop and FFI | tricks=Neovim-as-runtime, vim.loop, FFI to sqlite3+crypto

### zig-usockets-tbsvttr — 110000 users | µs=80 | RAM=188MB
transport=uSockets event loop (epoll) via C interop | sqlite=standard pragma set + mmap, bind/column | conn=keep-alive with 75s idle timeout and 60000-connection cap; responses deferred in a pending list until drain | alloc=arena/pool allocators, per-connection ArrayLists | design=Zig wrapper around uSockets with deferred pending responses and drain accounting | tricks=keep-alive cap + idle timeout tuning, pending-response list with sent/waiting accounting, memory-lean (188MB)

### c-epoll-TheFirstIstari — 107000 users | µs=69 | RAM=169MB
transport=epoll | sqlite=pragmas (busy_timeout, cache, mmap, synchronous, journal), bind/column | conn=pthread workers, keep-alive | alloc=pool | design=multi-threaded epoll C server with pool allocation plus an unusually thorough dev saturation/capacity-testing harness. | tricks=(nothing beyond standard; dev tooling)

### java-nio-stohirov — 102000 users | µs=61 | RAM=555MB
transport=Java NIO Selector (epoll) | sqlite=pragma-tuned (cache/mmap/synchronous/temp_store) with bind/column | conn=keep-alive, backlog/keepalive/nodelay/reuseaddr | alloc=arena/scratch | design=conventional single-loop NIO server; high error rate (0.85) limited the score | tricks=none detected

### c-iouring-Pranjay-kumar — 100000 users | µs=88 | RAM=591MB
transport=io_uring via liburing, no advanced ops | sqlite=WAL/synchronous + binds, no persistent prepare caching visible | conn=keep-alive, fork helper, SO_REUSEPORT | alloc=pool | design=minimal liburing HTTP server without buffer rings or multishot; the plain ring explains µs=88. | tricks=SO_REUSEPORT

### python-alphaapi-amogus-gggy — 100000 users | µs=92 | RAM=300MB
transport=asyncio (custom alphaapi framework), "registered"/io_uring match likely from the C extension; no io_uring event loop in Python itself | sqlite=custom CPython extension (_btree) embedding sqlite3.c directly: B-tree cursors (BtCursor/KeyInfo) for reads + prepared stmt cache (16) for writes | conn=asyncio single loop, inline SQLite on the loop, ThreadPoolExecutor available | alloc=responses built by SQL json_group_array, CAST AS BLOB so CPython gets bytes (no str decode); RawResult malloc'd buffers | design=Python asyncio front-end whose reads bypass SQL entirely through a hand-built C B-tree cursor extension. | tricks=embedding the amalgamation in a C extension and driving B-tree cursors directly, BLOB cast to skip decode, RETURNING-built JSON in INSERT, duplicate-like short-circuit query

### saad-web-jakobsaadbye — 100000 users | µs=88 | RAM=703MB
transport=Saad std-lib `web` server (custom systems language compiled LLVM -O3; event loop lives in the language repo, not the submission) | sqlite=Saad std-lib dbms.sqlite + std jwt | conn=WORKERS env threads; keep-alive model not visible in submission | alloc=std mem | design=entire API written in the author's own compiled language using its standard library. | tricks=self-authored language+stdlib

### d-eventcore-cyrusmsk — 98000 users | µs=82 | RAM=475MB
transport=eventcore (epoll-based async driver, D), manual HTTP/1.1 over StreamSocketFD, TCP_NODELAY | sqlite=custom thin sqlite3 wrapper; WAL, sync=NORMAL, cache_size=-65536, mmap 256MB, temp_store MEMORY, wal_autocheckpoint=1000, foreign_keys OFF; prepared stmts held in app struct | conn=single-threaded event loop, keep-alive, close on fd pressure (fdCloseAt threshold) | alloc=per-conn inbuf/outbuf, delegate callbacks | design=Hand-rolled D HTTP/1.1 on eventcore's epoll driver with one shared connection + persistent prepared statements | tricks=connection-pressure-driven Connection: close shedding

### node-uwebsockets-zahidcakici — 97000 users | µs=90 | RAM=336MB
transport=uWebSockets.js native HTTP (C epoll core) with cork() writes | sqlite=better-sqlite3: WAL, NORMAL, busy_timeout, mmap 1G, cache 32M, temp_store, wal_autocheckpoint=4000, locking_mode=EXCLUSIVE | conn=one thread, keep-alive, uWS native accept loop | alloc=SQL builds whole JSON body so one string crosses into JS; cork() batches socket writes | design=uWS handler runs SQLite synchronously, writes group-committed at end of event-loop turn, responses only after COMMIT. | tricks=locking_mode=EXCLUSIVE (WAL index in heap, zero shm file-lock cost), 4x wal_autocheckpoint to cut blocking fsyncs, JSON fully assembled inside SQL (json_object + group_concat over ordered subquery), atomic conditional like insert

### java-springboot-bogdan-blaj — 90000 users | µs=90 | RAM=1172MB
transport=Spring Boot WebFlux (Netty), backlog/keepalive/nodelay/reuseaddr | sqlite=direct FFM sqlite3 binding (no JDBC), WAL exclusive, cache/mmap/temp_store/synchronous, prewarm pass | conn=framework keep-alive | alloc=Arena.global MemorySegments; response BytesSink/PartsSink streamed from sqlite3_column_blob | design=Spring Boot whose DB and response path bypass JDBC and serializers entirely: column blobs stream straight into byte sinks | tricks=column_blob→sink streaming, Arena.global unchecked segments, WAL exclusive mode, prewarm

### python-pypy-epoll-pranavds-codes — 90000 users | µs=94 | RAM=270MB
transport=raw epoll loop via select.epoll(1024), one thread | sqlite=busy_timeout + full pragma set (cache/journal/mmap/synchronous/temp_store) | conn=keep-alive with a keep-alive budget: above threshold responses carry Connection: close to stay under fd limit; SO_REUSEADDR, TCP_DEFER_ACCEPT=2, SOCK_NONBLOCK|SOCK_CLOEXEC accept | alloc=none notable | design=PyPy custom epoll HTTP server with SQLite inline and SQLite-built JSON. | tricks=tcp-defer-accept, keep-alive-budget-close-fallback, pypy-jit

### scala-netty-jacksonhoran — 90000 users | µs=92 | RAM=825MB
transport=netty epoll transport, hand-written HTTP codec in the pipeline, keepalive+nodelay | sqlite=full pragma set + prepared bind/column | conn=netty event loops, pooled connections | alloc=netty arena ByteBufs + pool/scratch | design=direct netty HTTP server with pooled ByteBuf allocation and pragma-tuned SQLite. | tricks=netty ByteBuf arena, hand-rolled codec

### typescript-bun-xxmohamed012 — 90000 users | µs=87 | RAM=301MB
transport=Bun.listen raw HTTP/1.1, one thread | sqlite=bun:sqlite, locking_mode EXCLUSIVE, WAL, cache -65536, journal_size_limit, JSON rendered by SQLite | conn=keep-alive | alloc=response read as BLOB so bytes never become a JS string | design=lean Bun raw-socket server with zero-copy-ish SQLite-rendered BLOB responses | tricks=BLOB response passthrough (no JS string materialization), EXCLUSIVE lock taken once at startup

### asm-epoll-FlavouredTux — 88000 users | µs=92 | RAM=189MB
transport=epoll (asm) | sqlite=WAL, busy_timeout, cache_size, mmap_size pragmas; prepare_v2 | conn=keep-alive, SO_REUSEPORT | alloc=scratch buffers | design=straight single-loop x86-64 asm epoll server with prepared SQLite reads. | tricks=SO_REUSEPORT

### go-gnet-kaikegm — 88000 users | µs=83 | RAM=313MB
transport=gnet event-driven engine (BuiltinEventEngine, epoll under the hood), WithMulticore(false) single loop | sqlite=bundled amalgamation; WAL, sync NORMAL, locking_mode=EXCLUSIVE, mmap 1GB, cache 16MB, temp MEMORY, automatic_index=0, secure_delete=0, cell_size_check=0, wal_autocheckpoint=10000 | conn=keep-alive capped at 62k fds with intrusive LRU eviction, SO_REUSEPORT present | alloc=zero-alloc fd-indexed arrays, scratch buffers | design=gnet single event-loop server with the most exhaustive disable-everything pragma set and an array-based LRU connection cap. | tricks=intrusive [65536] fd-indexed LRU list evicting oldest keep-alive conns, hardMaxConns 62000 leaving fd headroom, EXCLUSIVE locking

### lua-openresty-yar0slav — 88000 users | µs=101 | RAM=267MB
transport=nginx/OpenResty epoll event loop, Lua content handlers | sqlite=FFI to libsqlite3: open_v2 NOMUTEX, prepare_v3 PERSISTENT, WAL/cache/mmap/synchronous set | conn=nginx multi-worker fork, keep-alive, per-worker DB handle re-opened after fork | alloc=no copies: cjson + FFI buffers, OpenSSL HMAC into preallocated 32B buf | design=nginx+LuaJIT FFI server doing SQLite, JWT-HMAC and JSON all without leaving C. | tricks=prepare_v3-persistent, OPEN_NOMUTEX, atomic like via INSERT..SELECT WHERE EXISTS ON CONFLICT DO NOTHING, reuses nginx's own OpenSSL for HMAC

### archbtw-epoll-BlueFill — 85000 users | µs=99 | RAM=525MB
transport=epoll (C handler) | sqlite=WAL, pragmas, prepared statements, manual WAL checkpoint pacing | conn=keep-alive, single loop | alloc=malloc | design=Java "CompilerSparseTape" compiles request logic to a BF-style tape executed per request by a C epoll handler that passes precomputed response bodies through untouched. | tricks=micro-batched writes (64 reqs / 20ms tx window), manual WAL checkpoint every ~4000 frames, passthrough bodies bypassing tape, compiler-generated server

### rust-axum-tbsvttr — 76000 users | µs=106 | RAM=1118MB
transport=axum serve::IncomingStream on tokio, custom connection-info plumbing | sqlite=vendor-pinned sqlite amalgamation compiled to static lib via own build script; busy_timeout, cache/journal/mmap/synchronous, prepare_cached, sqlite3_open | conn=keep-alive, ulimit NOFILE, ordered DB actor with write batching (BEGIN IMMEDIATE…COMMIT, yield_now-based timerless batch collection) | alloc=pool | design=axum with a vendored custom-built SQLite and an ordered single-writer batching actor for writes. | tricks=vendored-custom-built-sqlite, begin-immediate-write-batching, timerless-yield-batching

### bun-yatta-psrockstar098 — 71000 users | µs=130 | RAM=213MB
transport=Bun.serve (Bun's epoll-based HTTP) + Yatta.js API framework | sqlite=bun:sqlite via Yatta DB layer: WAL, synchronous=NORMAL, busy_timeout; rawAll/rawGet/rawRun prepared reuse | conn=keep-alive (Bun default), idleTimeout 120s | alloc=JS GC | design=TypeScript server on Bun through the Yatta.js framework using raw prepared-statement helpers, no caching across requests. | tricks=framework-layer prepared reuse, tuned idle timeout

### c-epoll-benclawbot — 71000 users | µs=134 | RAM=409MB
transport=epoll_wait reactor with io_uring POLL_ADD readiness ops per fd | sqlite=pragmas (cache, mmap, synchronous, journal), bind/column | conn=keep-alive | alloc=per-conn | design=hybrid C server: epoll_wait drives the loop while client readiness comes from io_uring poll ops whose userdata carries a per-fd generation counter to reject stale events. | tricks=generation-tagged uring poll userdata, stale-event rejection

### c-fio-tbsvttr — 71000 users | µs=108 | RAM=646MB
transport=facil.io fio-stl HTTP server (fetched fio-stl.h, epoll-based loop) | sqlite=WAL, mmap_size, cache_size, prepare_v2 | conn=keep-alive capped at 60000, fd-limit-aware | alloc=pool | design=facil-io fio-stl HTTP front end whose keep-alive ceiling is tied to RLIMIT_NOFILE so oldest connections are retired before fd exhaustion. | tricks=connection shedding (retiring oldest keep-alive conns), RLIMIT-aware keepalive cap

### c-h2o-einhornimmond — 71000 users | µs=56 | RAM=331MB
transport=libh2o-evloop (multithreaded) | sqlite=WAL/synchronous/temp_store, binds | conn=pthread-per-core h2o accept contexts | alloc=h2o arena/pool allocator + scratch | design=h2o-based multithreaded server with a hermetic zig build of pinned h2o/libsodium/LibreSSL sources; run failed (93% errors). | tricks=zig pinned-source build, iovec responses

### c-iouring-einhornimmond — 71000 users | µs=51 | RAM=190MB
transport=io_uring full advanced (buf_ring, multishot recv, recv_multi, provided buffers, register_files/register_pbuf) | sqlite=WAL/synchronous/temp_store | conn=pthread workers, keep-alive | alloc=arena/pool/scratch allocator | design=advanced io_uring server from the h2o author reusing the zig pinned-source build style; run failed (92% errors). | tricks=provided buffer rings, zig-style pinned build

### c-libco-ssmurfgg04-gif — 71000 users | µs=74 | RAM=717MB
transport=io_uring (multishot) + epoll in vendored stack | sqlite=amalgamation with pragmas (cache_size, mmap_size, synchronous, busy_timeout) | conn=libco stackful coroutines per connection + fork(), keep-alive, setrlimit NOFILE | alloc=arena + pool + scratch | design=C server layering vendored libco (Tencent) stackful coroutines over io_uring; benchmark runs failed (err 0.93, floored score). | tricks=libco-coroutines,keepalive,scratch

### cpp-epoll-khalefa-ow — 71000 users | µs=134 | RAM=184MB
transport=raw epoll, single-thread event loop | sqlite=in-process sqlite3, pragmas (busy_timeout, cache_size, journal_mode, mmap_size, synchronous), bind/column, prepared via sqlite3 | conn=keep-alive, main thread + dedicated WAL-checkpoint thread | alloc=no explicit pool/arena | design=Single-threaded C++ epoll loop with a second thread doing WAL checkpoints; benchmark errored at rate 0.93. | tricks=dedicated WAL checkpoint thread, setrlimit NOFILE

### cpp-epoll_inmem-khalefa-ow — 71000 users | µs=131 | RAM=353MB
transport=raw epoll, single-thread event loop | sqlite=in-process, pragmas + mmap_size, WAL hook replaces auto-checkpoint | conn=keep-alive, main loop + checkpoint thread | alloc=none visible | design=Same epoll loop as sibling with memory-focused tuning and a custom sqlite3_wal_hook checkpointing policy. | tricks=sqlite3_wal_hook manual checkpoint, setrlimit NOFILE

### dart-rawsocket-C-Hatton — 71000 users | µs=134 | RAM=475MB
transport=dart:io ServerSocket event loop (no HttpServer), manual HTTP/1.1, TCP_NODELAY, backlog 4096 | sqlite=FFI (package:sqlite3); WAL, sync=NORMAL, cache, mmap, temp_store, busy_timeout pragmas; persistent prepared stmts | conn=single isolate async loop, keep-alive, close on demand | alloc=Dart GC, socket.add buffers | design=Single-isolate Dart server speaking HTTP itself with SQLite through FFI | tricks=SQLITE_OPEN_NOMUTEX (mutex:false) since one isolate owns the connection

### forth-gforth-FantasticForth — 71000 users | µs=124 | RAM=318MB
transport=gForth + C FFI epoll event loop (single process), manual HTTP/1.1 | sqlite=sqlite3 FFI; WAL, sync=NORMAL, busy_timeout, EXCLUSIVE, cache_size=-65536, mmap 0, temp_store MEMORY, journal_size_limit 64MB, wal_autocheckpoint 0 + off-path checkpointing; prepared stmts w/ bind/step/column accessors | conn=single epoll loop, keep-alive timeout=70, shed at 85% slot pool via Connection: close | alloc=O(1) free-list slot stack, pool/scratch regions | design=gForth server driven by an epoll FFI shim with a slot-pool connection layer and group commit | tricks=O(1) free-list connection slots, 85%-pressure shedding, off-path WAL checkpointing to dodge the 16MB growth cliff, EXCLUSIVE locking

### go-fib-sirkostya009 — 71000 users | µs=87 | RAM=674MB
transport=lesismal/fib HTTP engine (net/http-like, goroutine-per-conn under GOMAXPROCS(1)), no epoll/uring | sqlite=crawshaw.io/sqlite (CGo); WAL, mmap, temp_store, cache_size, wal_autocheckpoint pragmas | conn=keep-alive default of the framework | alloc=sync.Pool only | design=Framework submission with a ggen code-generated repository/domain layer (domain_ggen.go); run failed with 93% error rate so score is the floor. | tricks=GOMAXPROCS(1) + debug.SetMemoryLimit, code-generated DB layer (ggen), crawshaw sqlite bindings

### java-micronaut-Clickin — 71000 users | µs=121 | RAM=1293MB
transport=Micronaut (Netty) | sqlite=journal_mode/mmap_size/synchronous pragmas | conn=framework | alloc=pool | design=Micronaut service with pooled DB executor; benchmark runs failed (err 0.93) capping the score | tricks=none detected

### php-swoole-mattsplat — 71000 users | µs=94 | RAM=1025MB
transport=Swoole HTTP server (epoll core), err=0.93 (failed verification, capped score) | sqlite=PDO: WAL, NORMAL, busy_timeout, cache 64M, mmap 256M, temp_store | conn=1 worker, synchronous handlers, no coroutines, keep-alive | alloc=none notable | design=Swoole single-worker server with full pragma set; correctness tools (JSON_THROW_ON_ERROR, strict trim charset) but failed verification. | tricks=strict JS-matching trim regex, deliberate no-coroutine design (inline synchronous SQLite on one core)

### php-swoole-tzimpel — 71000 users | µs=101 | RAM=325MB
transport=Swoole SWOOLE_BASE, one worker on a single epoll loop (no reactor→worker IPC), err=0.93 (failed verification) | sqlite=PDO (chosen over ext-sqlite3 after measurement): WAL, NORMAL, mmap 512M, cache 32M | conn=1 worker + second Swoole Process as dedicated WAL checkpointer | alloc=precompiled error-string constants, PHP-side concatenation over SQL json_object (measured 12% cheaper) | design=inline synchronous SQLite with an offloaded checkpointer process so checkpoint fsyncs never stall the event loop. | tricks=dedicated checkpointer child process, PDO-over-ext-sqlite3 measured choice (avoids double-step/double-insert), atomic conditional like, measured rejection of SQL-side JSON rendering

### prolog-swipl-unorig-username — 71000 users | µs=120 | RAM=684MB
transport=epoll loop implemented in Prolog itself over a ~60-line C foreign library (epoll4pl: epoll_add/watch, fd_send with MSG_DONTWAIT partial writes), err=0.93 (failed verification) | sqlite=second C foreign library (sqlite4pl) wrapping prepare/bind/step, plain SQL | conn=single-threaded Prolog loop, read/write interest toggling per fd | alloc=none notable (C side returns strings) | design=entire server logic in SWI-Prolog driving raw fds through two tiny C shims; notable for language, failed correctness gate. | tricks=nonblocking fd_send returning remainder so idle conns hold no output buffer, epoll interest MOD between in/out/none per connection state

### ruby-async-cicloid — 71000 users | µs=111 | RAM=362MB
transport=Ruby Async gem (fiber scheduler) + FFI-bound epoll to park idle connections; custom HTTP framing | sqlite=WAL, synchronous, wal_autocheckpoint, bind/column via sqlite3 gem, sqlite_train.c PGO workload at install | conn=keep-alive, fibers per connection | alloc=jemalloc-linked Ruby, GC.compact + Process.warmup at startup | design=cicloid family baseline: Async fibers over a hand-rolled HTTP server, JIT-warmed before listening. | tricks=yjit-call-threshold-5, pre-listen-synthetic-warmup, gc-compact-process-warmup, sqlite-pgo-training

### rust-axum-connorw-dev — 71000 users | µs=74 | RAM=1131MB
transport=axum + hyper http1 serve_connection with TowerToHyperService, graceful shutdown, multi-thread tokio runtime | sqlite=rusqlite prepare_cached, busy_timeout, cache/journal/mmap/synchronous | conn=keep-alive with header-read timer, TCP_NODELAY, SO_REUSEADDR, tokio::spawn per conn | alloc=pool (rusqlite pool) | design=standard axum/hyper build with tuned pragmas and manual hyper connection serving; benchmark failed (err=0.93). | tricks=tcp-nodelay, manual-hyper-serve

### rust-axum-mjc — 71000 users | µs=57 | RAM=1551MB
transport=axum 0.8 + vendored hyper/tokio forks (custom revs), tokio current-thread runtime, custom server module (idle timeout, socket handling) | sqlite=rusqlite bundled + hooks, page_cache env default, mmap configurable, busy_timeout, page_size, WAL autocheckpoint | conn=keep-alive, read/write batching (limit 1024, 1ms collection window), jemalloc background threads | alloc=tikv-jemallocator global allocator with background threads, scratch buffers, writev batching | design=large custom axum codebase on vendored hyper/tokio forks with jemalloc and DB read/write batch collection windows; benchmark failed (err=0.93). | tricks=vendored-hyper-tokio-forks, jemalloc-background-threads, batch-collection-window, writev

### rust-axum-sham-404 — 71000 users | µs=104 | RAM=1587MB
transport=axum Router on tokio TcpListener (5 routes + fallback) | sqlite=rusqlite prepare_cached, busy_timeout, cache/journal/mmap/synchronous/temp_store, WAL autocheckpoint | conn=keep-alive via axum, TCP_NODELAY | alloc=scratch buffer reuse | design=axum app with a hand-rolled JSON writer (itoa, buffer reserved once, borrowed escaping, no serde Value tree); source is legitimate but benchmark failed with err=0.99. | tricks=hand-rolled-json-writer, no-serde-value-tree

### rust-epoll-fexaop — 71000 users | µs=143 | RAM=162MB
transport=custom Linux epoll reactor (MAX_FD 65536), iovec output batching | sqlite=rusqlite with pragmas (cache/journal/mmap/synchronous/temp_store), all DB on one ordered worker thread over a channel; sqlite3_bind/column | conn=keep-alive, batched reads (up to 64 requests per read), outstanding-op cap 8, TCP_NODELAY, SO_REUSEADDR, SO_REUSEPORT | alloc=zero-copy LUFP JSON cursor (borrows bytes, decodes escapes only when needed), scratch | design=hand-rolled epoll reactor with LUFP zero-copy JSON parser and a single ordered SQLite worker thread; PGO-trained via train_sqlite.c; benchmark failed (err=0.93). | tricks=lufp-zero-copy-json-cursor, ordered-db-worker-thread, batched-reads-per-read, pgo-training-workload, iovec-output

### tex-luatex-unorig-username — 71000 users | µs=133 | RAM=238MB
transport=LuaTeX process as event loop host; evio.c C module gives epoll + nonblocking sockets (replacing luasocket's 1024-fd select); responses returned by TeX macro expansion at end of tick in request order | sqlite=lsqlite3, WAL/mmap 1GB/cache -16000/busy_timeout, prepared statements reused | conn=single-process epoll, keep-alive | alloc=Lua tables, per-tick reply batch | design=HTTP server embedded inside LuaTeX's main loop (run failed: err=0.93) | tricks=TeX-as-event-loop with \xdef reply queue flushed via tex.sprint per tick, C epoll shim for fd limit, batched reply ordering

### typescript-deno-JakeAve — 71000 users | µs=67 | RAM=412MB
transport=Rust epoll poller (no crates, rustc cdylib) owns all sockets; JS thread blocks in a sync px_wait FFI call — Deno event loop bypassed entirely; eventfd wake from commit thread | sqlite=custom SQLite build (THREADSAFE=2, MEMSTATUS=0, O3 march=native) via FFI; synchronous=FULL, wal_autocheckpoint=0, mmap 1GB, cache -65536; render.c writes JSON straight into a buffer | conn=keep-alive; two connections (write + read), group commit (one COMMIT per poll batch), PASSIVE checkpoint every 100ms on C thread, held-open transactions, run failed: err=0.93 | alloc=(fd,offset,len) index batched into JS arrays | design=Deno app whose network and SQLite layers bypass the runtime via FFI: Rust poller, C commit/checkpoint threads, C JSON renderer | tricks=event-loop bypass via blocking FFI, eventfd commit wake, read/write conn split with 20ms read-txn refresh to avoid WAL page-cache drops, custom SQLite compile flags, C-side JSON rendering

### typescript-tinyjs-animuni-express — 71000 users | µs=132 | RAM=219MB
transport=Bun.serve with self-built TinyJS mini-framework (Next.js-style app/api file routing, precompiled to .tinyjs/server.mjs) | sqlite=bun:sqlite, busy_timeout/journal_mode/synchronous | conn=framework keep-alive (idleTimeout 120) | alloc=default | design=custom Express-like framework on Bun with file-based routing (run failed: err=0.93) | tricks=hand-rolled framework layer, framework compiled ahead to mjs

### fortran-microhttpd-tbsvttr — 70000 users | µs=120 | RAM=1134MB
transport=libmicrohttpd 1.0.2 MHD_USE_EPOLL external loop + suspend/resume, Fortran ISO_C_BINDING callbacks, conn limit 65000, 16KiB per-conn memory pool, 75s timeout | sqlite=prepared stmts at startup; WAL, sync=NORMAL, cache_size=-8192, mmap 256MB, EXCLUSIVE, foreign_keys ON | conn=MHD keep-alive, Connection: close at 60k conns, requests suspended until Fortran commits post-iteration | alloc=MHD pool (MUST_COPY responses), Fortran allocatables | design=Fortran business logic bridged into libmicrohttpd, with transaction-committed batches resumed by the bridge | tricks=MHD suspend/resume transaction parking (group commit shape), per-connection pool shrunk to 16KiB, idle-capacity regression-tested 15k-conn set

### cpp-drogon-hendy643 — 65000 users | µs=76 | RAM=814MB
transport=Drogon framework event loop | sqlite=Drogon DbClient with pragmas (busy_timeout, cache_size, journal_mode, mmap_size, synchronous) | conn=app().setThreadNum(cpus).run(), setrlimit NOFILE | alloc=framework defaults | design=Standard Drogon C++ app with tuned sqlite pragmas; framework overhead caps throughput. | tricks=framework,thread-num,nofile

### cpp-iouring-edwin-2024 — 65000 users | µs=44 | RAM=200MB
transport=io_uring (liburing): buf_ring, multishot recv, recv_multi | sqlite=prepare_v2 + bind/column, pragmas (busy_timeout, cache_size, journal_mode, mmap_size) | conn=keep-alive, nodelay+quickack, reuseport | alloc=buffer pool | design=Compact single-ring io_uring server with buffer ring and provided-buffer multishot recv; scored low (flagged run) but tiny RAM. | tricks=ring setup flags COOP_TASKRUN+SINGLE_ISSUER+DEFER_TASKRUN+CLAMP+CQSIZE

### csharp-aspnetcore-vijay-highlo — 65000 users | µs=82 | RAM=1278MB
transport=Kestrel Core + UseSockets, Native AOT | sqlite=sqlite compiled from source, statically linked; synchronous pragma | conn=Kestrel keep-alive, inline socket completions | alloc=none explicit | design=Native-AOT Kestrel Core with socket-thread inline completions so request continuations never hop to the thread pool. | tricks=DOTNET_SYSTEM_NET_SOCKETS_INLINE_COMPLETIONS=1, static-linked sqlite, Native AOT

### fsharp-oxpecker-delneg — 65000 users | µs=80 | RAM=1255MB
transport=Oxpecker on ASP.NET Core/Kestrel (endpoint routing), UnsafePreferInlineScheduling | sqlite=DImport bindings; WAL, sync=NORMAL, busy_timeout, cache -32768, mmap_size=1GB, temp_store, wal_autocheckpoint 0 | conn=Kestrel async keep-alive, reads run on socket thread | alloc=one reused ArrayBufferWriter under db gate, System.Text.Json Utf8JsonWriter, ArrayPool | design=Conventional Oxpecker/F# handler stack made fast via a perf-forked Oxpecker and big mmap page cache | tricks=delneg Oxpecker perf fork (allocation fixes in routing/response writing), single recycled JSON buffer guarded by db lock, mmap 1GB

### lean-c-iouring-loafecho — 65000 users | µs=41 | RAM=605MB
transport=io_uring via liburing 2.5, buf_ring + multishot + recv_multi + registered files, no framework | sqlite=unpatched pinned amalgamation, B-tree cursor reads, pragmas + prepare_v2 | conn=keep-alive(?), nodelay, reuseaddr; setrlimit NOFILE | alloc=pool + scratch | design=plain C io_uring server with Lean 4 spec/theorem verification beside it; correct but modest score | tricks=Lean 4 formal spec, B-tree cursor reads, SHA-pinned amalgamation

### node-net-barrard — 65000 users | µs=109 | RAM=483MB
transport=node:net raw TCP sockets, hand-parsed HTTP/1.1 (node:http deliberately avoided) | sqlite=node:sqlite built-in: WAL, synchronous, busy_timeout, cache 64M, mmap 256M, temp_store | conn=one event loop (Node), keep-alive, backlog, TCP_NODELAY | alloc=setReturnArrays to skip row objects; minimal per-request JS allocation | design=plain Node server where SQLite assembles the entire response JSON in SQL so one string crosses into JS per request. | tricks=SQL-side json_object/json_group_array response assembly, setReturnArrays, counting reason: node:http object/stream overhead was most CPU

### csharp-aspnetcore-devv-guru — 63000 users | µs=119 | RAM=1081MB
transport=Kestrel (CreateSlimBuilder, ConfigureKestrel) | sqlite=managed SqliteConnection with read-only JSON BLOB statements | conn=Kestrel keep-alive, setrlimit NOFILE | alloc=pool + scratch buffers | design=Kestrel app with source-generated JSON context and statements that return SQLite JSON as BLOB directly. | tricks=JSON-BLOB passthrough from SQLite, source-gen serializer (TypeInfoResolverChain)

### csharp-aspnetcore-maks-march — 63000 users | µs=131 | RAM=925MB
transport=Kestrel with raw IHttpApplication (no middleware pipeline) | sqlite=synchronous sub-ms queries via custom Db.cs | conn=Kestrel keep-alive | alloc=ConcurrentQueue<RequestContext> pool + ArrayPool<byte>.Shared | design=Bypasses ASP.NET middleware entirely, implementing Kestrel's IHttpApplication directly with pooled contexts and prebuilt JSON bytes. | tricks=direct IHttpApplication (pipeline bypass), ArrayPool rental

### java-quarkus-panama-raisinsfried — 57000 users | µs=100 | RAM=725MB
transport=Quarkus (framework, HTTP/2 advertised) | sqlite=FFM (Panama) NativeDb binding, pragma-tuned (busy_timeout/cache/mmap/synchronous) | conn=framework, backlog tuned | alloc=arena/pool | design=Quarkus resource layer over a Panama FFM SQLite binding that bypasses JDBC | tricks=Panama FFM binding, tuned Jackson setup

### typescript-bun-tbsvttr — 57000 users | µs=143 | RAM=301MB
transport=Bun HTTP server | sqlite=bun:sqlite, locking_mode EXCLUSIVE, WAL, mmap 256MB, cache -65536, db.query prepared | conn=keep-alive with connection-pressure shedding | alloc=default | design=Bun-native server whose distinguishing feature is load-shedding: closes connections (Connection: close) when pressure threshold hit | tricks=connectionPressure() backpressure detector, fd-exhaustion and connection-load test suite, once-keyed CryptoHasher copies

### typescript-fastify-melroy89 — 57000 users | µs=128 | RAM=1072MB
transport=Fastify (Node) | sqlite=better-sqlite3, WAL/mmap 256MB/cache -65536/foreign_keys, prepared statements, SQLite-rendered JSON via group_concat | conn=framework keep-alive, setrlimit NOFILE | alloc=default | design=idiomatic Fastify + better-sqlite3 app with no transport-level tuning | tricks=none notable

### ecko-stdhttp-sn — 55000 users | µs=139 | RAM=582MB
transport=Ecko std.http (built-in HTTP/1.1 server, language compiles at startup), direct listen | sqlite=std.sql builtin; sync=NORMAL, cache_size=-65536, locking_mode=EXCLUSIVE, WAL | conn=keep-alive 75s, cap 55,000 conns with idle-close eviction, ulimit self-raise to 65535 | alloc=Ecko runtime GC, text-built response bodies (no http.json) | design=Ecko stdlib-only server whose speed comes from EXCLUSIVE locking and connection-budget management | tricks=locking_mode=EXCLUSIVE before WAL (kills 2 fcntl/request), ECKO_HTTP_MAX_CONNS idle-longest eviction, response bodies as hand-built text

### go-nethttp-fi5HiE — 55000 users | µs=156 | RAM=1465MB
transport=stock net/http | sqlite=mattn/go-sqlite3 DSN: busy_timeout 5s, WAL, sync NORMAL, _mutex=no; split pools: read pool (_query_only=1, max(4, 2×GOMAXPROCS) conns) + single-conn write pool; PrepareContext cached stmts | conn=keep-alive (default) | alloc=sync.Pool | design=Clean net/http submission whose edge is the sqlite pool topology: mutex-free query-only readers against a one-connection writer. | tricks=_mutex=no + _query_only=1 DSN split, reader pool sized 2×GOMAXPROCS, one writer conn

### haskell-warp-staticfx — 55000 users | µs=107 | RAM=1587MB
transport=Warp 3.4.16 (WAI) with a hand-built minimal Connection via Warp.Internal | sqlite=direct-sqlite (C FFI binding) | conn=Warp keep-alive, setTimeout 120, blank ServerName | alloc=small custom write buffer inside the replaced Connection | design=Haskell WAI app that swaps Warp's connection layer for a minimal hand-rolled record (createWriteBuffer + own reader/writer) to cut library overhead | tricks=custom Warp Connection, exact-pinned dep set, hidden server name

### java-jdkhttpserver-razorree — 55000 users | µs=159 | RAM=1291MB
transport=JDK built-in com.sun.net.httpserver | sqlite=FFM downcalls into amalgamation compiled -DSQLITE_THREADSAFE=2, pragma-tuned (cache/mmap/synchronous/busy_timeout) | conn=keep-alive with ConnectionPolicy lease slots, nodelay + keepalive | alloc=arena/pool | design=JDK httpserver front with a hand-rolled FFM SQLite binding and explicit keep-alive lease accounting | tricks=critical FFM downcalls, SQLITE_THREADSAFE=2 mutexless build

### go-nethttp-tbsvttr — 53000 users | µs=168 | RAM=624MB
transport=stock net/http | sqlite=mattn/go-sqlite3 DSN: WAL, sync NORMAL, foreign_keys on, locking_mode=EXCLUSIVE, busy_timeout=0; cache 8MB + mmap 256MB per-conn; RETURNING and conflict-free INSERT..SELECT..ON CONFLICT upserts | conn=keep-alive with cap derived from /proc/self/limits Max-open-files minus headroom | alloc=pool | design=GOMAXPROCS(1) net/http server with a single EXCLUSIVE-locked sqlite connection, prepared statements, and an fd-budget-aware keep-alive cap. | tricks=NOFILE-derived keep-alive limit parsed from /proc/self/limits, debug.SetMemoryLimit(768MB), GOMAXPROCS(1), busy_timeout=0 under EXCLUSIVE lock, INSERT..RETURNING

### koru-orisha-denstad — 50000 users | µs=98 | RAM=166MB
transport=unknown from source: Koru DSL (.k) compiled by koruc to a Zig backend binary; no readable C/uring code | sqlite=not visible in DSL source | conn=not visible (SPEC env driven, foreground :80) | alloc=not visible | design=Koru DSL server (54 loc) compiled through koruc→Zig; only routes and hottest-first ordering visible in source | tricks=koruc DSL→Zig compilation, hottest-first ordered route emission

### c-epoll-Pranjay-kumar — 49000 users | µs=67 | RAM=1507MB
transport=epoll, accept4 SOCK_NONBLOCK | sqlite=WAL, busy_timeout, synchronous pragmas; bind/column | conn=keep-alive, single loop, fd-indexed client array | alloc=per-conn malloc | design=minimal single-loop C epoll server toggling EPOLLIN/EPOLLOUT per request state. | tricks=EPOLLOUT mod toggling

### csharp-aspnetcore-andrexx — 49000 users | µs=170 | RAM=846MB
transport=Kestrel (CreateSlimBuilder) minimal APIs | sqlite=sqlite journal_mode pragma only, managed access | conn=Kestrel keep-alive | alloc=pooled request features | design=Slim Kestrel minimal-API app with pooled feature collections; middling latency. | tricks=CreateSlimBuilder

### rust-hyper-dannie203 — 49000 users | µs=166 | RAM=1254MB
transport=hyper on tokio (epoll) framework | sqlite=full pragma set (journal_mode/cache_size/mmap_size/synchronous/temp_store/busy_timeout), prepared+bound | conn=tokio async, reader-connection pool via mpsc channel handoff | alloc=pooled connections | design=straightforward framework app; framework overhead (166µs) dominates the result. | tricks=reader-connection pool via channel

### python-fastapi-tejasnafde — 48000 users | µs=176 | RAM=583MB
transport=uvicorn + uvloop + httptools | sqlite=busy_timeout, cache/journal/mmap/synchronous/temp_store tuned, cached_statements=32 | conn=keep-alive 75s, backlog 4096, single thread, sync sqlite inline (no threadpool hop) | alloc=none notable | design=FastAPI whose endpoints are raw ASGI apps, skipping the middleware stack and per-request dependency solving. | tricks=raw-asgi-endpoints-bypass-middleware, no-threadpool-for-fast-lookups

### java-helidon-dglynch — 46000 users | µs=173 | RAM=1579MB
transport=Helidon (gradle framework) | sqlite=only synchronous pragma tuned | conn=framework | alloc=none detected | design=straightforward Helidon service with framework-managed everything, minimal tuning | tricks=none detected

### go-nethttp-NaveedZahoorKhan — 45000 users | µs=141 | RAM=1507MB
transport=stock net/http | sqlite=mattn/go-sqlite3: busy_timeout, WAL, sync NORMAL, cache 16MB/conn, mmap 1GB, temp MEMORY; mmap documented as whole-DB map so reads are memory access | conn=keep-alive | alloc=pool | design=net/http with a group-commit writer goroutine that drains all queued writes into one opportunistic transaction without added delay. | tricks=group-commit writer (single write-conn owner goroutine, batch-by-drain), 1GB mmap rationale documented

### python-granian-tbsvttr — 45000 users | µs=197 | RAM=709MB
transport=Granian RSGI (Rust hyper-based HTTP server hosting Python) | sqlite=cache 500, mmap 512MB, journal/synchronous tuned, locking_mode=EXCLUSIVE | conn=keep-alive (Granian managed), no separate tuning | alloc=orjson for any client-side JSON | design=compact RSGI app where response JSON is generated by SQLite itself via json_object() CAST AS BLOB, so Python never builds response strings. | tricks=db-generated-response-json, granian-rust-server, locking-mode-exclusive

### elixir-gentcp-auryn31 — 43000 users | µs=174 | RAM=1212MB
transport=OTP :socket NIFs (direct syscalls, no port round-trip), 32 acceptor processes, one process per connection, backlog 4096 | sqlite=esqlite NIF; WAL, sync=NORMAL, cache_size=-65536, mmap 256MB, locking_mode=EXCLUSIVE, foreign_keys ON; persistent prepared stmts | conn=gen_tcp-style keep-alive, connection-count atomic gate at 30,000 then close | alloc=BEAM GC, binary building | design=Process-per-connection Elixir server on the :socket NIF API with esqlite prepared statements | tricks=direct-syscall sockets via :socket, EXCLUSIVE locking, atomics-based keep-alive shedding, RETURNING stepped to '$done' before replying

### ruby-iodine-tbsvttr — 43000 users | µs=189 | RAM=1096MB
transport=iodine Rack server (facil.io epoll reactor), 1 thread 1 worker | sqlite=WAL, synchronous=NORMAL, locking_mode=EXCLUSIVE, cache 500, mmap 512MB | conn=keep-alive timeout/ping 75 | alloc=none notable | design=Rack app served by iodine's epoll reactor with exclusive DB locking to avoid WAL contention checks. | tricks=locking-mode-exclusive, iodine-epoll-reactor

### tcl-tclsh-unorig-username — 43000 users | µs=187 | RAM=564MB
transport=Tcl 8.7 event loop over its epoll notifier — ships a patch to Tcl's tclEpollNotfy.c adding an fd-indexed handler table (O(1) lookup replacing list search, enabling >1024 fds) | sqlite=Debian sqlite3 binding, WAL/mmap 256MB/cache -32000, statement cache 32, JSON built by SQLite, text passed as blobs | conn=single process, one fd per keep-alive client, ulimit 65536 | alloc=Tcl strings + precomputed error-response array | design=server written in Tcl with the interpreter itself patched for epoll fd scaling and speed | tricks=patched-interpreter fd table, custom critcl sha256c module, pre-keyed HMAC contexts (pads absorbed once), precomputed error responses, blob transport for UTF-8 exactness

### php-pype-dayne-valourite — 37000 users | µs=231 | RAM=329MB
transport=OpenSwoole (base mode, 1 worker serves its own connections, no reactor→worker hop) under the Pype framework | sqlite=framework PDO layer | conn=1 worker, keep-alive, backlog 8192 | alloc=none notable | design=Pype-on-OpenSwoole base-mode server; single worker keeps ~20% CPU vs multi-worker mode. | tricks=memory_limit=-1 to survive OpenSwoole's 64KB-per-connection receive buffers under thousands of idle keep-alive conns, JIT tracing, base-mode IPC elimination

### swift-vapor-Tabonx — 35000 users | µs=273 | RAM=475MB
transport=Vapor framework (SwiftNIO/epoll) | sqlite=minimal pragmas (synchronous), repository via Vapor StorageKey DI | conn=framework-managed keep-alive | alloc=framework pools | design=idiomatic full Vapor app (controllers, DTOs, bearer-token authenticator) with no low-level tuning | tricks=none notable

### d-vibe-http-cyrusmsk — 33000 users | µs=244 | RAM=1663MB
transport=vibe.d (libevent/fiber threadpool) URLRouter, HTTPServerSettings defaults | sqlite=d2sqlite3; WAL, sync=NORMAL, busy_timeout, cache_size=-65536, mmap 256MB, temp_store MEMORY; statements prepared inside handlers per request (no cache) | conn=vibe.d default (threadpool+fibers, keep-alive) | alloc=D GC, asdf JSON | design=Idiomatic vibe.d REST app, all performance from pragmas and framework defaults | tricks=none notable

### goose-native-tbsvttr — 32000 users | µs=44 | RAM=384MB
transport=epoll (io_uring init attempted but falls back to the epoll_net_* event loop) | sqlite=prepared bind/column, cache_size/mmap_size/synchronous/temp_store, journal_mode | conn=single-process epoll event loop | alloc=none detected | design=hand-written C server (net.c, json_fast.c, db.c) behind the compiled Goose front; plain epoll and plain SQL explain the low score | tricks=json_fast.c custom JSON writer, dedicated SQLite PGO trainer

### java-spring-boot-nb-99 — 32000 users | µs=239 | RAM=763MB
transport=Spring Boot WebFlux (Netty) | sqlite=sqlite-jdbc with busy_timeout/journal_mode/synchronous | conn=framework, NOFILE raised | alloc=pool | design=conventional WebFlux service on sqlite-jdbc with extensive ops scripts; framework overhead dominates | tricks=none detected

### go-iouring-pmatteo — 29000 users | µs=68 | RAM=326MB
transport=fully hand-rolled io_uring from Go (no liburing): numeric opcodes (readv/writev/sendmsg/accept/poll/link-timeout/cancel), buf_ring + multishot recv + multishot accept, feature probes (COOP_TASKRUN, SQPOLL-nonfixed), registered files with direct descriptors | sqlite=CGo; WAL, sync NORMAL, cache 8MB, temp MEMORY, wal_autocheckpoint=0 | conn=keep-alive, rearm queue for ended multishot recvs, setrlimit NOFILE | alloc=whole loop state in one GC-invisible arena (kernel timespec included), allocSlice[T] generics | design=Most complete raw Go io_uring implementation (zero: writev responses), but the run scored low (29k) despite clean err=0. | tricks=multishot poll armed on ring fd to chain wakeups without enter(), GC-free arena for all loop structs, direct-descriptor registered files, rearm queue

### java-quarkus-wolches — 29000 users | µs=164 | RAM=542MB
transport=Quarkus (framework) | sqlite=journal_mode/synchronous only | conn=dedicated AsyncDbWorker thread with ConnectionJob queue, separated read/write DAO connections | alloc=pool | design=Quarkus app serializing all DB work through one async worker with separate read and write connections | tricks=async DB worker queue, RW connection split

### erlang-cowboy-tbsvttr — 28000 users | µs=287 | RAM=1214MB
transport=Cowboy/Ranch (gen_tcp acceptors ×10, max_connections 60000), nodelay, backlog 4096 | sqlite=esqlite NIF; WAL, sync=NORMAL, cache_size=-65536, mmap 256MB, locking_mode=EXCLUSIVE, foreign_keys ON; persistent prepared stmts | conn=process per connection, keep-alive max 1e9 with keepalive-limit close header, ulimit -Sn raised to hard | alloc=BEAM GC, +S 1:1 single scheduler, hmbs tuning | design=Cowboy one-module server with esqlite prepared statements and scheduler count pinned to one core | tricks=atomics-based keepalive shed header, +S/+SDcpu scheduler pinning, RETURNING commit-before-reply discipline

### go-gin-lincolng4 — 27000 users | µs=147 | RAM=1600MB
transport=gin router on net/http (goroutine-per-conn), ReleaseMode, gin.New without logger | sqlite=mattn/go-sqlite3 DSN: busy_timeout, WAL, sync NORMAL; ConnectHook sets temp_store + mmap; SetMaxOpenConns(4) | conn=keep-alive (net/http default) | alloc=sync.Pool (gin built-in) | design=Plain gin + database/sql submission with a driver ConnectHook; scored lowest of the batch with 1.6GB RAM. | tricks=none beyond standard pragma/DSN tuning

### java-flash-relism — 25000 users | µs=144 | RAM=1464MB
transport=own "Flash 3.0.4" framework fetched from Maven (internals not in repo), JDK 21 | sqlite=pragma-heavy tuning (busy_timeout/cache_size/journal_mode/mmap_size/synchronous/temp_store/wal_autocheckpoint) via own Database/Sql layer | conn=framework-managed, keepalive present | alloc=none detected | design=clean-module app on the author's own Flash framework with hand-rolled JSON/JWT; framework overhead dominates | tricks=pragma-heavy tuning, own framework

### crystal-kemal-faustinoaq — 24000 users | µs=201 | RAM=126MB
transport=Kemal framework (Crystal HTTP) | sqlite=pragmas only (busy_timeout, cache_size, journal_mode, mmap_size, synchronous), no C-level statement use | conn=framework default | alloc=pool | design=Tiny Kemal app (193 LOC), framework-managed sockets; slow µs and failed validation. | tricks=none notable

### elisp-emacs-unorig-username — 24000 users | µs=300 | RAM=108MB
transport=GNU Emacs make-network-process server (select-based), :nodelay t, server backlog 1024 | sqlite=Emacs builtin sqlite (sqlite-open/pragma/select); WAL, sync=NORMAL; SQL via sqlite-select with parameters | conn=single-threaded accept-process-output loop, keep-alive, accept paused at 1000 conns | alloc=Emacs Lisp GC (gc-cons-threshold raised), string-buffer reassembly | design=The feed API served from Emacs' network-process filter loop with JSON assembled inside SQLite | tricks=SQL-side JSON assembly (json_object + group_concat), precomputed HMAC ipad/opad key pads, sentinel-driven accept pause/resume at the select fd ceiling

### go-nethttp-DblD — 24000 users | µs=240 | RAM=50MB
transport=stock net/http (goroutine-per-conn), explicitly labeled baseline entry | sqlite=mattn/go-sqlite3: WAL + sync NORMAL only; prepared *sql.Stmt for read pool; read-pool + 1-writer-conn shape | conn=keep-alive (net/http default) | alloc=sync.Pool | design=Deliberate minimal baseline: read pool + single write connection with pre-staged statements; scored 24k with 90% request errors. | tricks=none — intentionally standard library only

### jww-fiber — 24000 users | µs=193 | RAM=85MB
transport=Go fiber framework on fasthttp (no epoll/uring code in entry) | sqlite=standard pragmas (busy_timeout/cache_size/mmap_size/journal_mode/synchronous/temp_store) | conn=fasthttp keep-alive, framework worker goroutines | alloc=framework pool | design=conventional Go fiber/fasthttp app; 94% error rate so it never worked reliably | tricks=(none)

### lua-lunet-simbo1905 — 24000 users | µs=366 | RAM=38MB
transport=lunet framework: libuv + LuaJIT coroutine runtime (no epoll/uring in entry) | sqlite=synchronous pragma only visible | conn=libuv loop, coroutine-per-connection, worker threads | alloc=framework pool | design=lunet/libuv LuaJIT app; jsonic decoder warmed before loop starts to avoid FFI deadlock; 93% error rate | tricks=pre-event-loop FFI warmup

### rust-axum-DblD — 24000 users | µs=217 | RAM=51MB
transport=axum on tokio (HTTP/1.1), framework-served | sqlite=rusqlite prepared-statement cache, busy_timeout, journal_mode/synchronous | conn=small pool of read connections plus one dedicated write connection (serializes writes, avoids SQLITE_BUSY retries); blocking sqlite on tokio blocking pool | alloc=none notable | design=documented baseline: axum + rusqlite with a single-writer connection pool shape; benchmark errored (err=0.89). | tricks=single-writer-connection-serialization

### d-arsd-hybridcgi-cyrusmsk — 22000 users | µs=159 | RAM=1688MB
transport=arsd.cgi hybrid CGI/embedded HTTP server (D), library thread-pool dispatch | sqlite=arsd.sqlite; WAL, sync=NORMAL, busy_timeout, cache_size=-65536 (64MB), temp_store MEMORY, mmap_size=256MB; prepared Statements per worker | conn=thread pool, thread-local conn pool, keep-alive via library | alloc=D GC, appender buffers | design=D app on arsd's hybrid server with one SQLite connection + cached statements per worker thread | tricks=thread-local connection pooling for free via dispatch model

### php-symfony-pklebba — 21000 users | µs=428 | RAM=915MB
transport=FrankenPHP (Caddy) serving Symfony | sqlite=custom thin Db wrapper: WAL, cache, mmap, synchronous, temp_store, busy_timeout | conn=FrankenPHP workers, keep-alive | alloc=none notable | design=slim Symfony (custom controllers, minimal Db/Json classes) rather than full-framework ORM path. | tricks=hand-rolled PDO wrapper bypassing Doctrine, JSON response helpers, exception listener

### pascal-horse-viniabreu — 20000 users | µs=426 | RAM=270MB
transport=Horse framework default listener (epoll mention false-positive), FPC Delphi mode | sqlite=prepare_v2 prepared statements per thread, cache/mmap/synchronous pragmas | conn=cthreads enabled, threadvar per-thread DB handle + statements, keep-alive | alloc=hand-rolled TStringBuffer with doubling growth for response assembly | design=Pascal Horse app with per-thread SQLite handles and manual string-buffer JSON building. | tricks=threadvar per-worker statement reuse, manual JSON escaping into a doubling buffer

### c-iouring-Elephantpanda6 — 19500 users | µs=63 | RAM=109MB
transport=io_uring full advanced (buf_ring, multishot recv, recv_multi, register_files, register_pbuf) | sqlite=WAL, synchronous=NORMAL, cache_size=-65536, mmap_size=0, wal_autocheckpoint=0, prepare_v2 | conn=keep-alive, pthread per-ring net contexts | alloc=arena/pool + owned response buffers that outlive a closed conn | design=large well-structured io_uring server (protocol/sqlite_layer/uring_net split) that nonetheless ranked low — µs=63 at only 13% CPU suggests an underutilized/throttled run rather than a missing feature. | tricks=owned in-flight response buffers, pbuf ring

### crystal-kemal-krthr — 19000 users | µs=119 | RAM=1631MB
transport=Kemal framework | sqlite=pragmas (busy_timeout, cache_size, journal_mode, mmap_size), no prepared C API | conn=framework default | alloc=none visible | design=Minimal Kemal app; highest RAM in batch, no custom networking. | tricks=none notable

### csharp-aspnetcore-larsholm — 19000 users | µs=286 | RAM=439MB
transport=ASP.NET Core default (CreateBuilder, Kestrel) | sqlite=none visible in code | conn=framework default | alloc=none visible | design=Plainest ASP.NET Core entry, standard minimal hosting, no tuning. | tricks=none notable

### php-symfony-gnugat — 19000 users | µs=459 | RAM=1090MB
transport=FrankenPHP (Caddy) worker mode + Symfony runtime, 2 workers restarted every 500 requests | sqlite=PDO pragmas: busy_timeout, WAL, synchronous | conn=FrankenPHP worker threads, keep-alive | alloc=none notable | design=Symfony worker-mode API with an extensively tuned php.ini (PHP_INI_SCAN_DIR) but framework floor stays ~460 µs. | tricks=prime-number opcache.max_accelerated_files sized to file count, interned strings buffer 16, no try_files rewrite (direct to index.php), local-bench harness with ladder/experiment scripts

### octave-sockets-unorig-username — 18500 users | µs=488 | RAM=117MB
transport=GNU Octave interpreter over a 7-verb C++ oct-file bridge (ox.cc) that owns epoll, accept, nonblocking send with EPOLLOUT queueing | sqlite=via bridge: prepared statements reused, plain SQL | conn=single Octave loop, keep-alive, per-connection fd tracked in C++ | alloc=text cells across the bridge; queued output buffers in C++ | design=everything above byte movement is written in Octave (HTTP parse, JWT as matrix-arithmetic base64); C++ only does epoll, send, and SQLite. | tricks=base64 encode/decode as matrix multiplication, C++-queued partial writes flushed on EPOLLOUT, minimal-language novelty (488 µs/req is Octave-bound)

### kotlin-springboot-Mindstorm1750 — 18000 users | µs=323 | RAM=792MB
transport=Spring Boot framework stack (embedded server) | sqlite=pragmas only (journal_mode/mmap_size/synchronous) via DataSource config | conn=framework pool (threads) | alloc=framework pools | design=idiomatic Spring Boot Kotlin app; framework overhead dominates | tricks=(none)

### python-litestar-przwr — 16000 users | µs=391 | RAM=256MB
transport=uvicorn + Litestar (msgspec serialization) | sqlite=busy_timeout, cache/mmap/journal/synchronous/temp_store tuned | conn=keep-alive, single process | alloc=msgspec fast serialization | design=Litestar single-file app, stdlib-only beyond litestar/msgspec, with standard pragma tuning. | tricks=msgspec-serialization

### python-fastapi-still-rollin — 15000 users | µs=587 | RAM=112MB
transport=uvicorn (ASGI, FastAPI router) | sqlite=WAL, synchronous=NORMAL, mmap 256MB, cache -65536, temp_store=MEMORY, stdlib sqlite3 | conn=keep-alive, uvicorn default event loop, no worker tuning | alloc=none notable | design=plain FastAPI/uvicorn submission with well-chosen SQLite pragmas and no framework bypass. | tricks=none-notable

### php-codeigniter-melroy89 — 9500 users | µs=995 | RAM=626MB
transport=Caddy/FrankenPHP (embedded PHP) h1-only server, CodeIgniter 4 framework | sqlite=CodeIgniter DB layer, WAL only (minimal pragma tuning) | conn=2 FrankenPHP worker threads, keep-alive 5m | alloc=opcache 128M + JIT tracing buffer 64M | design=CodeIgniter behind FrankenPHP worker mode; framework overhead dominates (995 µs/req). | tricks=JIT tracing + opcache.validate_timestamps=0, GOMEMLIMIT/GOMAXPROCS=1/cgocheck=0 tuning of the Go host, idle timeouts

### scala-http4s-sideeffffect — 9500 users | µs=498 | RAM=1392MB
transport=http4s on cats-effect (JVM) | sqlite=JDBC with full pragma set incl. wal_autocheckpoint, mmap, busy_timeout, temp_store | conn=JDBC connection pool (ConnectionPool.scala) + effect runtime | alloc=framework pools | design=idiomatic functional Scala stack; JVM + framework overhead dominates (498µs). | tricks=none exotic

### ruby-rails-gambitboy — 9000 users | µs=1031 | RAM=257MB
transport=Puma on Rails (3 threads, 0 workers) | sqlite=via Rails/ActiveRecord, no pragma tuning found | conn=keep-alive threads, no fd tuning | alloc=none notable | design=stock Rails + Puma submission, framework overhead dominates. | tricks=yjit-enabled

### ruby-rails-tbsvttr — 9000 users | µs=1043 | RAM=305MB
transport=Puma on Rails (2 threads, reactor mode queue_requests=true) | sqlite=via Rails/ActiveRecord, no pragma tuning found | conn=keep-alive persistent_timeout 75, max_keep_alive 1e9 (removes Puma's default 999-request cap), ulimit -Sn raised to hard max | alloc=none notable | design=Rails on Puma tuned for connection reuse (reactor keeps idle conns, unbounded keep-alive count). | tricks=puma-reactor-mode, unlimited-max-keep-alive, ulimit-nofile

### zsh-ztcp-unorig-username — 8500 users | µs=1026 | RAM=35MB
transport=zsh ztcp (zsh/net/tcp) listening + zselect multiplexing + sysread/syswrite — one zsh process serves everything | sqlite=zsh/sqlite module in-process (zsqlite), WAL/mmap 256MB/cache -16000/busy_timeout, prepared statements reused, JSON built by SQLite | conn=zselect event loop, keep-alive one fd per client | alloc=shell arrays/typeset | design=the whole API including HMAC-SHA256 and JSON validation written in pure zsh arithmetic | tricks=zsh/sqlite loadable module, SHA-256/HMAC in shell integer arithmetic, SQLite-side JSON assembly (json_object/group_concat/json_each), zselect fd multiplexing

### sql-sqlite3cli-public — 7000 users | µs=1,298 | RAM=258MB
source-not-scanned (empty dir or unreadable)

### c-dreamcast-public — 6000 users | µs=1008 | RAM=319MB
transport=poll() loop under KallistiOS on SEGA Dreamcast | sqlite=SQLite reading the DB through vfs_hostfs (DB lives on host, served via emulator host-FS bridge), pragmas, temp_store | conn=keep-alive max 48 conns, single KOS thread | alloc=static conn array + buf_t | design=HTTP server running on Dreamcast hardware/emulator, reading SQLite over a host-filesystem VFS bridge and evicting longest-idle keep-alive conns to survive the 16MB RAM wall. | tricks=hostfs VFS bridge for SQLite, idle-conn eviction under RAM cap, on-screen traffic dashboard

### bash-socat-framegrace — 3500 users | µs=n/a | RAM=107MB
transport=socat TCP-LISTEN with fork per connection | sqlite=persistent sqlite3 CLI coprocess per worker (coproc fd I/O); WAL, synchronous=NORMAL, temp_store=MEMORY, busy_timeout=5000 | conn=keep-alive bash worker per conn, coproc survives across requests | alloc=n/a (bash strings) | design=bash worker parses HTTP/1.1 keep-alive and queries a persistent sqlite3 coprocess with zero subshells, spawned per connection by socat. | tricks=sqlite3 coproc instead of per-query fork, zero-subshell bash parsing, WAL pre-tuning at startup

### spice-ngspice-public — 500 users | µs=15,675 | RAM=29MB
transport=epoll socket loop inside the C "network card" d_cosim element of an ngspice simulation (behind nginx); epoll_wait pauses the simulated clock | sqlite=sqlite3 C lib linked into nic.so, one connection, prepare_v2, busy_timeout | conn=single-threaded epoll in the simulator process | alloc=none notable | design=HTTP parsing, routing, JWT HMAC-SHA256 and JSON validation/rendering all executed by a Verilog chip simulated in ngspice (Verilator cosim), bytes clocked over chip pins at a 100 MHz ring-oscillator clock — a circuit-as-server art piece, 15.7ms/req. | tricks=Verilog request chip, gate-level HMAC comparator (12 gates), SQLite rows passed over chip pins, XSPICE d_cosim ### sql-sqlite3cli-public — score=7000 µs=1,298 RAM=258MB (err=0.80) transport=bash `accept` loadable builtin, one keep-alive bash process per connection (behind nginx) | sqlite=sqlite3 CLI process pool (2 procs) fed via FIFOs; routing, JWT HMAC-SHA256 (recursive CTE), and full HTTP response rendering done in SQL; WAL, busy_timeout, temp_store MEMORY | conn=process-per-connection with idle-worker token FIFO + spawn FIFO; no fork on request path | alloc=shm tmpdir + FIFO pairs, alternating request files | design="the web application is SQL": bash only moves bytes, sqlite3 CLI does everything; sub-ms per request is impossible by construction. | tricks=HMAC-SHA256 in recursive CTE, FIFO token-passing worker pool, .once response files, alternating request files to avoid stale SQL stream tails ### swift-hummingbird-denizak — score=0 µs=— RAM=— (never ranked) transport=Hummingbird on SwiftNIO (NIOPosix epoll) | sqlite=C shim (CSQLite3) with prepared statements, full pragma set | conn=EL_THREADS event loops + READERS pooled SQLite read connections | alloc=allocator pool | design=framework server with a pool of reader connections and hand-rolled JSON writer; never ranked. | tricks=pooled read connections, hand-rolled JSON writer

### README.md — n/a users | µs=n/a | RAM=n/aMB
transport=n/a | sqlite=n/a | conn=n/a | alloc=n/a | design=not a submission — the submissions/ directory index README (157 bytes, no source). | tricks=none

### python-fastapi-cknutson12 — 0 users | µs=0 | RAM=0MB
transport=uvicorn with uvloop + httptools (never ranked; metadata blank) | sqlite=stdlib sqlite3: autocommit isolation_level=None, WAL, NORMAL, busy_timeout, mmap 1G, cache 64M, temp_store | conn=async handlers calling SQLite inline (threadpool deliberately rejected), keep-alive 75s, backlog 4096 | alloc=orjson, connection-level cached_statements | design=tuned FastAPI/uvicorn setup; correct pragmas but framework+Python floor, unranked. | tricks=lifespan=off, proxy_headers/server_header/access_log disabled, autocommit-per-INSERT for commit-before-response

### rust-mqbridge-marcomq — 71000ᶠ users | µs=109 | RAM=1,409MB
source-not-scanned (empty dir or unreadable)

### rust-uring-WyattAu — 0 users | µs=— | RAM=—MB
transport=none | sqlite=none | conn=none | alloc=none | source-not-readable | tricks=none

### swift-hummingbird-denizak —  users | µs= | RAM=MB
source-not-scanned (empty dir or unreadable)

### zig-iouring-marler8997 — 0 users | µs=— | RAM=—MB
transport=io_uring via custom UringIo abstraction with a task scheduler (handle never suspends), multishot recv, writev responses | sqlite=page_size pragma, WAL, busy_timeout, prepared statements | conn=keep-alive, threads, setrlimit NOFILE | alloc=scratch allocator | design=never ranked; scheduler-based io_uring app with group-commit batches and WAL-drain write backpressure | tricks=group commit with waiter events, checkpoint thread tracking wal_frames/backfilled with writes-drain gate, pre-keyed HMAC state copied per token



## Novel techniques (from the 12-agent source scan, deduped)

- ada-native-visseranalytics: hand-written Ada kernel-ABI io_uring binding (no liburing) that runtime-probes registration support and falls back to epoll; uses IORING_SETUP_DEFER_TASKRUN and multi-ring accept sharding.
- archbtw-epoll-BlueFill: micro-batches write requests into a 64-req / 20ms transaction window and paces manual WAL checkpoints; passes precomputed response bodies through, bypassing BF-tape execution.
- bash-socat-framegrace: keeps one persistent sqlite3 CLI coprocess (coproc) per worker fed over fds instead of spawning sqlite3 per query.
- brainfuck-iouring-harshitkhandelwal208: shards connections across 6 io_uring instances (×65472 slots) to cut single-reactor ring contention; runs a deferred recv/send/close state machine and raw io_uring syscalls without liburing.
- asm-epoll-HauLTCE: reuses one shared read transaction across an entire multi-event epoll batch; compiles the SQLite amalgamation with THREADSAFE=0 and SQLITE_OMIT_*/DQS=0 for a smaller hot path.
- asm-nasm-melroy89: enables IORING_SETUP_SQPOLL so a kernel thread drains the submission queue without enter() syscalls.
- c-dreamcast-public: runs the server on SEGA Dreamcast (KallistiOS) with SQLite reading the DB over a host-FS VFS bridge, and evicts longest-idle keep-alive connections to fit a 16MB RAM wall.
- c-epoll-benclawbot: tags io_uring POLL_ADD userdata with a per-fd generation counter so completions from closed/reused fds are recognized and dropped.
- c-ammarserver-AmmarkoV: the vendored AmmarServer framework selects epoll vs io_uring transport at runtime via an env variable.
- c-epoll-festoinc: forks a dedicated WAL checkpoint helper process that backs off adaptively by WAL log size (usleep ladder on nlog/nckpt).
- c-epoll-unorig-username: spawns the checkpoint child by re-exec'ing /proc/self/exe with a --ckpt argv instead of a separate binary.
- c-fio-tbsvttr: sheds load by retiring oldest keep-alive connections once the fd count approaches RLIMIT_NOFILE (keepalive_limit).
- c-epoll-patrickryankenneth: group-commits transactions through the io_uring front end using IORING_ENTER_EXT_ARG, and keeps a working epoll fallback toggled by env.
- c-iouring-meros: pacer deliberately defers event-loop rounds under load so bursts share one wake-up, one feed query and one transaction (cross-request /feed coalescing).
- c-iouring-meros: manually decomposes the reference feed join into 3 prepared statements (ids from created_at index → posts by id range → like counts by id range).
- c-iouring-jowinjestine: sets mmap_size=0 on purpose — the B-tree reader pins pages through pcache, so mapped pages would only be dead weight (rationale documented in source).
- c-iouring-le0nvfx: maintains a purpose-keyed feed btree with custom KeyInfo collation so a single cursor walk emits final feed rows, atop a custom WAL VFS over vendored sqlite 3.54.1.
- c-iouring-shivanshthapliyal: registers a custom "tds" VFS (unix-excl + WAL write coalescing) plus a pcache1 wrapper installed before sqlite3_initialize.
- c-iouring-public: sizes SO_REUSEPORT at one listener per ring and distributes accept re-arms in turn so uneven kernel hashing can't starve a busy ring.
- c-iouring-public: routes the write path (not just reads) through raw BtCursor write cursors with explicit CursorZero cleanup of overflow buffers.
- c-iouring-moneebullah25: builds with PGO (fprofile-generate/use + -fprofile-update=atomic + -fprofile-correction) and ships a plain-LTO binary if PGO fails.
- c-iouring-ssmurfgg04-gif: PGO traffic is generated programmatically (pgo/gen.c + train.c) rather than hand-driven.
- c-h2o-einhornimmond: hermetic zig build compiles pinned h2o + libsodium + LibreSSL sources into one server binary (build technique; both of this author's runs failed).
- rust-iouring-not-my-segfault: PGO training harness (bench/pgo_train.c) to profile-guide the compiler against realistic request traces.
- rust-iouring-unorig-username: fork+exec of self as a dedicated WAL checkpoint process, keeping checkpointing off the hot event loop.
- rust-iouring-unorig-username: copy-on-send rolling response arena — each send owns its bytes so a slow reader can never pin the arena.
- rust-iouring-WyattAu: complete custom B-tree SQLite engine written in Rust (page/varint/record/scan over mmap) replacing SQLite's SQL layer entirely.
- rust-epoll-scooter1337: dual selectable event-loop backends (io_uring vs epoll via --epoll) with a spin-wait mode, in one binary.
- rust-native-M3M0KA: live end-to-end io_uring self-test executed before enabling uring, with automatic epoll fallback.
- rust-native-M3M0KA: worker accept hand-off — a worker whose connection count hits the threshold leaves the epoll set so others win accepts.
- rust-mqbridge-marcomq: all JSON (incl. feed aggregation) rendered inside SQLite via json_object/json_group_array subqueries; group-commit batch transactions.
- spice-ngspice-public: entire HTTP/JWT/JSON stack implemented as a Verilog circuit simulated in ngspice with a 12-gate HMAC comparator; bytes transferred over chip pins.
- sql-sqlite3cli-public: JWT HMAC-SHA256 computed inside SQLite itself via a recursive CTE; sqlite3 CLI process pool on FIFOs with token-passing idle workers and alternating request files for stream safety.
- saad-web-jakobsaadbye: entire API written in a self-authored systems language (Saad) with LLVM -O3 and its own web/sqlite stdlib.
- tcl-tclsh-unorig-username: patches the Tcl interpreter's epoll notifier itself, adding an fd-indexed handler table for O(1) dispatch and >1024 fds
- tcl-tclsh-unorig-username: pre-keyed HMAC-SHA256 contexts built once (pads absorbed), reused per token via updates
- tex-luatex-unorig-username: uses LuaTeX's main loop as the event loop and returns response bodies through TeX macro expansion (\xdef), batched per tick
- tex-luatex-unorig-username: ships a C epoll shim (evio.c) to replace luasocket's select() and lift the 1024-fd cap
- zsh-ztcp-unorig-username: implements SHA-256/HMAC entirely in zsh integer arithmetic and talks to SQLite through an in-process zsh/sqlite module
- swift-iouring-akbashev: reads SQLite B-trees directly with sqlite3BtreeCursor inside the open transaction and narrows like-count index seeks to one-column probes
- swift-iouring-akbashev: scales registered-file io_uring by opening more rings bounded by NOFILE (up to ~1M direct descriptors) and passes completions in windows (256 or 1ms)
- swift-iouring-Tabonx: probes io_uring at startup and transparently falls back to a hand-rolled epoll server binary path
- typescript-deno-JakeAve: bypasses the Deno event loop by blocking the JS thread in a synchronous FFI epoll poller, woken by an eventfd when a commit lands
- typescript-deno-JakeAve: splits read/write SQLite connections with a 20ms read-transaction refresh so commits never drop the reader's page cache
- typescript-deno-JakeAve: compiles a custom SQLite (THREADSAFE=2, MEMSTATUS=0, -O3 -march=native) and renders response JSON in C (render.c) straight into a buffer
- typescript-bun-tbsvttr: sheds load under connection pressure by flipping responses to Connection: close instead of accepting fd exhaustion
- typescript-bun-xxmohamed012: returns SQLite-rendered JSON as a BLOB so response bytes never materialize as a JS string
- v-epoll-i098: cancels the armed multishot recv while the application is busy to push backpressure into the socket, then re-arms
- v-epoll-i098: coalesces request handling into one SQLite transaction bounded by a 200ms window, pooling fixed 8KB output blocks
- wat-sqlite-ext-delneg: the server process is a SQLite extension: hand-written x86-64 asm registers serve() which boots a WasmEdge VM running the whole HTTP server in WAT via raw syscalls
- wat-wasmedge-delneg: runs two WasmEdge VM instances (server + checkpointer) sharing the WAL-index through shm/futex host imports
- wat-wasmedge-delneg: reimplements the B-tree cursor layer inside WASM (pinned to SQLite 3.54.1) to skip the bytecode engine while keeping pager/WAL, with SQL fallback
- wat-wasmedge-delneg: moves WAL fdatasync to a 100ms helper thread so the request loop never pays for durability
- zig-epoll-unorig-username: scales horizontally by fork+execv of extra worker processes sharing a SO_REUSEPORT listener once a connection cap is hit
- zig-iouring-unorig-username: uses IORING_DEFER_TASKRUN plus direct accept with IORING_FILE_INDEX_ALLOC and an out-of-process forked checkpointer
- zig-iouring-marler8997: gates writes behind a WAL-drain barrier when frame count crosses a threshold, with a checkpoint thread that speeds up while draining
- zig-iouring-harshitkhandelwal208: builds a PGO training binary (pgo_train.c) to profile-guided-optimize the hot request path
- (many, incl. tcl, zsh, fastify, bun-xx, deno, wasmedge): renders the entire response JSON inside SQLite with json_object/group_concat so per-row application work disappears
- c-iouring-unorig-username: GCC PGO on the real server binary (train run with -fprofile-generate, then -fprofile-use -fprofile-partial-training) plus -flto -fno-plt -march=native link.
- c-iouring-unorig-username: dedicated pthread WAL-checkpoint worker decoupled from the request loop.
- c-libco-ssmurfgg04-gif: vendored libco stackful coroutines layered on top of io_uring multishot recv.
- c-uring-willwang: shared epoll EPOLLONESHOT "parking lot" over idle connections/ring fds so rings avoid CQE churn.
- c-uring-willwang: sqlite page_size pragma tuning to match the access pattern.
- c-uring-curvynes: fork()ed dedicated checkpoint process instead of in-loop checkpointing.
- c-rawuring-thehimalayanleo: B-tree cursor fast path that auto-falls back to plain SQL on anomalies (overflow payloads, schema changes).
- cider-iouring-pomilon: custom language compiled straight to freestanding object code linked with gcc -nostartfiles (no crt startup).
- cider-mither-pomilon: Mither codegen emits an allocation-free decision step invoked from the request path.
- cpp-eastl-io_uring-pgo-hendy643: PGO applied selectively to the sqlite3.c amalgamation; EASTL adaptation via global operator new[] overrides.
- cobol-gnucobol-unorig-username: out-of-band WAL checkpointing via a --ckpt CLI invocation mode.
- cpp-io_uring-0329-at: SEND_ZC zero-copy sends plus per-ring DEFER_TASKRUN placement (defer only on the ring that blocks in the wait) and HTTP request pipelining.
- cpp-iouring-edwin-2024: aggressive ring-creation flags combo (COOP_TASKRUN + SINGLE_ISSUER + DEFER_TASKRUN + CLAMP + CQSIZE) on a compact single-thread loop.
- cpp-uwebsockets-tbsvttr / -v2: TCP_CORK around response writes via uWebSockets.
- cpp-epoll_inmem-khalefa-ow: replaces SQLite auto-checkpoint with a sqlite3_wal_hook callback that checkpoints at a tracked WAL-frame threshold.
- cpp-epoll-khalefa-ow: offloads WAL checkpointing to a dedicated checkpoint thread so the request loop never blocks on it.
- crystal-epoll-faustinoaq: raw io_uring syscalls from Crystal (own Sqe/Cqe structs, no liburing) with fixed direct-descriptor sockets and a PGO training harness.
- crystal-rayo-faustinoaq: uses the Rayo framework's rayo/sqlite/group_commit built-in for write group-commit batching.
- csharp-aspnetcore-vijay-highlo: sets DOTNET_SYSTEM_NET_SOCKETS_INLINE_COMPLETIONS=1 / socket-thread inline continuations to remove a per-request context switch on the single core.
- csharp-aspnetcore-maks-march: implements Kestrel's IHttpApplication directly to skip the entire middleware pipeline, with a ConcurrentQueue context pool and ArrayPool byte rental.
- csharp-aspnetcore-devv-guru: SQLite JSON queries returned as BLOB passthrough (no deserialize/re-serialize) paired with a source-generated JSON serializer.
- csharp-epoll-gichamba: Native AOT build with runtime x86-64-v3/v2 ISA detection (IlcInstructionSet) despite the "epoll" name.
- csharp-iouring-jit-gichamba: JIT build of the same io_uring server shipping sqlite as a shared libsqlite3.so beside the binary.
- csharp-iouring-AlexandruLT: intentionally undersized provided-buffer pool so multishot recv terminates with ENOBUFS, used as kernel-side backpressure.
- csharp-iouring-oswaldosierra: raw-syscall io_uring in C# with compile-time struct-layout asserts against the kernel ABI and a MemGuard allocation tracker.
- csharp-iouring-AlexandruLT: multiple io_uring rings each with its own registered-socket table instead of one global ring.
- csharp-kestrel-mbobka: profile-guided-optimized sqlite3.c (two-pass gcc PGO trained on synthetic DB) plus compile-time SQLITE_OMIT_*/THREADSAFE=2 option pruning.
- csharp-kestrel-mbobka: SHUTDOWN hard-linked to CLOSE per slot as a kernel-6.8 fixed-file-release workaround for multishot recv.
- d-eventcore-cyrusmsk: threshold-driven fd-pressure Connection: close shedding (fdCloseAt) in a framework-free epoll loop.
- dart-rawsocket-C-Hatton: sqlite opened with mutex disabled (SQLITE_OPEN_NOMUTEX) because one isolate owns the connection.
- dexlang-iouring-ensamuel7: group commit — the whole request batch shares one BEGIN IMMEDIATE transaction committed before any response is sent.
- dexlang-iouring-tuned-ensamuel7: B-tree read engine continues the likes index cursor from the previous post's position (ping-pong) and steps posts back one row using consecutive ids, guarded by schema-cookie checks with SQL fallback.
- dexlang-iouring-tuned-ensamuel7: dedicated checkpoint connection running PASSIVE/RESTART checkpoints with journal_size_limit + autocheckpoint phase switch.
- ecko-stdhttp-sn: locking_mode=EXCLUSIVE taken once before WAL, eliminating per-request fcntl file-lock round trips (~5% CPU measured).
- ecko-stdhttp-sn: 55,000-connection cap that evicts the idle-longest connection to admit newcomers (language-level ECKO_HTTP_MAX_CONNS).
- elisp-emacs-unorig-username: response JSON assembled entirely inside SQL (json_object + group_concat), avoiding per-row Lisp string building.
- elixir-gentcp-auryn31: OTP :socket NIF accept/recv/send used for direct syscalls, avoiding port/program round-trips of classic gen_tcp.
- erlang-cowboy-tbsvttr: scheduler count and dirty-CPU schedulers pinned to one core (+S 1:1 +SDcpu 1:1) with heap builder block tuning.
- ficshscript-iouring-32bitx64bit: transparent-huge-page-backed pcache1 (25×2MB pages) through a custom SQLite build.
- ficshscript-iouring-32bitx64bit: custom fsc-wal and fsc-ck VFSes plus a checkpoint thread, replacing SQLite's unix VFS path.
- ficshscript-iouring-32bitx64bit: 96 pooled B-tree cursors in ping-pong triplets (32 per table) guaranteeing zero root-to-leaf re-seeks across feed/get/likes.
- ficshscript-iouring-32bitx64bit: single glibc malloc arena pinned + malloc_trim to avoid per-thread 64MB RSS arenas.
- ficshscript-iouring-32bitx64bit: ENOBUFS buffer-ring-empty recovery with bounded re-arms, and an ENOBUFS-bounded read scheduler (LIFO + aging) on the event loop.
- ficshscript-iouring-32bitx64bit: on-box GCC LTO+PGO build of SQLite with a version-script exporting only the 46 needed symbols.
- forth-gforth-FantasticForth: O(1) free-list stack for connection slot alloc/free, with 85%-pool-pressure shedding via Connection: close.
- forth-gforth-FantasticForth: off-path WAL checkpointing timed to keep the WAL under its 16MB growth cliff while holding EXCLUSIVE lock.
- fortran-iouring-oh-meh: adaptive batching wait — the loop's next io_uring wait asks for N completions or a µs timeout so one wakeup serves a whole pass, with ring compaction/dedup on parked lists.
- fortran-iouring-oh-meh: multi-ring io_uring layout with provided-buffer pressure tiers and a checkpoint thread on its own connection.
- fortran-microhttpd-tbsvttr: libmicrohttpd suspend/resume used to park in-flight requests while Fortran commits the batch, then resume queued responses.
- fsharp-kestrel-delneg: Kestrel hosting kept as a shell but its transport replaced by a custom io_uring IConnectionListenerFactory with an epoll twin.
- fsharp-kestrel-delneg: MSG_DONTWAIT sends that complete inside the submitting io_uring_enter (no extra ring pass for small responses).
- fsharp-oxpecker-delneg: builds Oxpecker from a perf-tuned fork (allocation fixes in routing/response writing/model binding) with one slower commit removed.
- fsharp-uring-delneg: TCP_DEFER_ACCEPT so connections only leave the accept queue once their first request bytes arrive.
- fsharp-uring-delneg: QUICKACK left off on listeners and inherited by accepted sockets, letting the response ACK the request instead of a bare ACK.
- fsharp-uring-delneg: WAL never rewound — bound at 4GB (or half free disk), removing checkpoint holds; readers only touch un-copied tail frames.
- fsharp-uring-delneg: custom pcache1 xRekey so truncate scans O(1) slots (page parked under number 0) and a VFS writing each commit's WAL frames with one pwrite.
- fsharp-uring-delneg: checkpoint thread at nice 19 signalled via eventfd, woken every 16,000 WAL frames; writes never wait for checkpoints.
- fsharp-uring-delneg: bounded 64-request passes with aging of the oldest held requests; group commit rate-capped at one commit per 20ms.
- fsharp-uring-delneg: OpenSSL HMAC-SHA256 with key ipad/opad blocks pre-hashed once at startup; signatures compared in constant time.
- go-epoll-Antheurus: listener pause/resume + idle-connection reaper as active load shedding, and a CGo shim (tq_run) that packs query rows into a Go byte buffer as native int64s to skip per-row CGo allocations.
- go-epoll-MegaPanchamZ: build-time PGO of a custom C sqlite engine (-fprofile-generate → train.c harness → -fprofile-use) plus direct Vdbe pResultRow struct access bypassing the sqlite3_column_* API.
- go-epoll-brady1408: parked-write queue with EPOLLOUT write-pause and a WAL-size-aware checkpoint cycle that bulk-checkpoints and restarts the WAL, driven by eventfd wakeups and cap-1 channels.
- go-epoll-champ3oy: SQLITE_THREADSAFE=2 mutex-free main sqlite connection confined to the event-loop thread with a separate checkpoint thread.
- go-epoll-kaikegm: same build-time PGO scheme as MegaPanchamZ applied to its C engine.
- go-epoll-unorig-username: single global output arena with in-place Content-Length back-patching after the body bytes are written.
- go-fib-sirkostya009: ggen code-generated repository/domain layer on top of lesismal/fib (run failed at 93% error rate).
- go-gnet-kaikegm: intrusive array-based fd-indexed LRU (no allocations) that evicts oldest keep-alive connections at a 62k-fd cap sized for NOFILE headroom.
- go-iouring-DblD: nice(5)-reniced checkpoint thread plus a WAL long-cycle round-robin checkpoint scheme with idle thresholds and three specialized connections.
- go-iouring-davidefrageri: custom VFS shim that coalesces each commit's WAL frames into a single pwrite.
- go-iouring-huykn: PRAGMA page_size=512 + encoding='UTF-16le' to shrink single-row read I/O, plus an integer-handle CGo bridge so pointers are never re-inspected.
- go-iouring-pmatteo: multishot poll armed on the ring's own fd to chain ring wakeups without extra enter() syscalls, with all loop state carved from one GC-invisible arena.
- go-iouring-quananh2503: epoll bridge over ring eventfds for idle-ring wakeups and a circular power-of-2 flat-arena buffer pool.
- go-iouring-trungdlp: pre-allocated reusable sqlite3Btree cursor array opened once per checkpoint pass.
- go-nethttp-NaveedZahoorKhan: group-commit writer goroutine that opportunistically drains already-queued writes into one transaction (no artificial batching delay).
- go-nethttp-fi5HiE: _mutex=no + _query_only=1 DSN pool split — 2×GOMAXPROCS mutex-free readers against a single-conn writer.
- go-nethttp-tbsvttr: keep-alive connection cap derived at runtime from /proc/self/limits Max-open-files, plus debug.SetMemoryLimit and GOMAXPROCS(1) pinning.
- goose-iouring-ahmadsh2007: IORING_SETUP_DEFER_TASKRUN + SINGLE_ISSUER + SUBMIT_ALL + CQSIZE ring flags plus sparse registered-file registration.
- goose-iouring-ahmadsh2007: dual PGO — whole-program and SQLite each profile-trained separately on a synthetic build-time DB.
- goose-iouring-anthknee: glibc malloc_trim to hand heap back to the OS after bursts.
- goose-iouring-anthknee: preallocated input-buffer module sized for worst-case request bodies.
- goose-iouring-davidhsv: dual PGO (separate SQLite and program training runs) like the other goose-iouring entries.
- goose-native-tbsvttr: dedicated SQLite-only PGO training binary (train_sqlite.c) separate from the app.
- goose-plod-kaitk: every connection held as an io_uring direct descriptor so the server runs past LimitNOFILE.
- goose-plod-kaitk: two-stage pgo-gcc (profile-generate training run, then profile-use build) applied to SQLite.
- haskell-warp-staticfx: hand-built minimal Warp Connection (Warp.Internal) with a small write buffer replacing the library's buffered writer.
- holyphp-io-uring-elifoxcoder: vendored own-language (HolyPHP→C11) compiler that generates the whole server.
- holyphp-io-uring-elifoxcoder: proxy-free direct listen on :80 (measured ~50% faster than the same server behind nginx).
- holyphp-io-uring-elifoxcoder: dense like-count histogram built by walking the likes_post_id_idx once, then seeking posts/authors.
- holyphp-io-uring-elifoxcoder: group-commit write policy batching DB writes.
- java-iouring-davidhsv: FFM Linker.Option.critical downcalls that skip the JVM state transition per call.
- java-jdkhttpserver-razorree: SQLite amalgamation compiled with -DSQLITE_THREADSAFE=2 (mutex-free) for single-owner use.
- java-jdkhttpserver-razorree: ConnectionPolicy lease slots reserving keep-alive capacity before promising another request.
- java-nio-giandinhthai: io_uring issued via hand-written FFM syscall stubs without liburing.
- java-nio-giandinhthai: multiple io_uring rings on one thread with GETEVENTS entered on every ring.
- java-nio-giandinhthai: B-tree cursor read path in C with prepared-SQL fallback kept behind it.
- java-quarkus-panama-raisinsfried: Panama FFM SQLite binding inside Quarkus, bypassing JDBC entirely.
- java-quarkus-wolches: single AsyncDbWorker queue serializing DB ops with separated read/write connections.
- java-springboot-bogdan-blaj: responses assembled by streaming sqlite3_column_blob bytes directly into custom BytesSink/PartsSink (zero-copy column-to-wire).
- java-springboot-bogdan-blaj: Arena.global segments dropping owner-thread/liveness checks on the hot path.
- java-uring-crux: Java FFM (java.lang.foreign) downcalls into io_uring with responses assembled in a caller-owned off-heap MemorySegment, plus automatic java.nio epoll fallback if the ring can't be created.
- julia-iouring-amanica: AOT-compiles Julia with juliac --trim so the event loop is native; WAL checkpointing runs in a C pthread that Julia's GC/scheduler never sees; PGO via a recorded training workload.
- julia-iouring_btree-amanica: dedicated C btree.c module implementing feed reads directly on sqlite3Btree cursors instead of SQL.
- kotlin-trikeshed-jnorthrup: FFM LiburingFacade with native/emulated/auto ring modes so the same server runs io_uring, an emulation layer, or other-platform epoll/kqueue; shared multiplatform targets.
- lean-derive-hargup (family): Lean 4 specification layer (invariants, contracts) mechanically emits the production C (app_gen.c) and build refuses if output drifts from checked-in generated code.
- lean-derive-batched-hargup: per-tick DB statement batching (batch_begin/batch_end) grouping SQLite work across requests.
- lean-derive-lowmem-hargup: codegen emits bounded sizing tables (MAX_RINGS/MAX_JOBS/sqe headers) to cap ring and job memory.
- lean-verified-soonhokong: custom SQLite VFS shim that coalesces WAL frame writes (header+page pairs) into single ≤64 KiB writes per commit, cutting write syscalls without touching SQLite semantics; PGO training binary; Lean-verified invariants checked at startup.
- lexlean-iouring-humuhumu33: fork()s a training client child at boot to generate realistic warmup traffic against itself.
- lisp-sbcl-heyitstony97-max: helper C thread lowered to SCHED_IDLE/nice 19 and hidden from SBCL's stop-the-world GC so checkpoints/memory monitoring never stall or stall the event loop; /proc/meminfo poller feeds a shared word.
- lua-lunet-simbo1905: warms jsonic's lazy FFI decoder before worker threads start to avoid a documented LuaJIT FFI load deadlock.
- lua-neovim-unorig-username: runs the whole HTTP+SQLite server inside headless Neovim (vim.loop event loop, LuaJIT FFI to libsqlite3/libcrypto).
- koru-orisha-denstad: authoring layer is a Koru DSL whose compiler (koruc) emits Zig and orders the emitted router as a hottest-first if-chain from the load model.
- kotlin-nio-3x3xX3N0N: explicit wal_autocheckpoint tuning in a pure-JVM entry (rare among framework submissions).
- luajit-iouring-asxpi: io_uring direct descriptors for accepted sockets (registered socket table, never counts against the process fd limit) plus multiple rings grown on demand, each holding ~65k connections.
- luajit-iouring-asxpi: io_uring driven entirely through raw LuaJIT FFI cdefs — no liburing, no C helper, no shim layer.
- mojo-iouring-oh-meh: user_data packed as op|ring|gen|slot bitfield with generation counters so stale/cross-ring completions are detected instead of corrupting slot state.
- mojo-iouring-oh-meh: accept loop pauses below 160MB MemAvailable and resumes above 256MB, throttling connections under memory pressure instead of OOMing.
- nish-std-amritk: profile-guided optimization — an instrumented build serves a training burst of the load-test mix, then the final build is compiled with the recorded profile.
- nish-std-amritk: adaptive request batching — after a busy pass, the next wait gathers up to N events or a microsecond-budget window so one wake-up amortizes BEGIN/COMMIT and submits across requests.
- objc-uring-delneg: multishot direct accept (accept keeps delivering new fds into one SQE) instead of accept-per-completion.
- objc-uring-delneg: forked checkpointer child process owns WAL checkpoint fsyncs so they never stall the serving workers.
- node-uwebsockets-zahidcakici: locking_mode=EXCLUSIVE keeps the WAL index in heap memory, removing shared-memory (-shm) file locking from every transaction.
- node-uwebsockets-zahidcakici: wal_autocheckpoint raised 4x (4000 pages) because each checkpoint costs two loop-blocking fsyncs.
- node-net-barrard / node-uwebsockets-zahidcakici / python-alphaapi-amogus-gggy: SQLite assembles the complete response JSON in SQL (json_object/json_group_array over an ordered subquery), so exactly one string crosses the language boundary per request.
- php-swoole-tzimpel: measured PDO against ext-sqlite3 and rejected the latter (SQLite3Stmt double-steps SELECTs and double-inserts RETURNING rows).
- php-pype-dayne-valourite: memory_limit=-1 specifically because OpenSwoole charges 64KB of RSS per idle keep-alive connection.
- php-codeigniter-melroy89 / php-symfony-gnugat: FrankenPHP worker mode with PHP JIT tracing, cgocheck=0, GOMEMLIMIT and prime-sized opcache tables to tune the Go+PHP host.
- lua-openresty-yar0slav: reuses the nginx process's own linked OpenSSL for HMAC instead of loading a second libcrypto; SQLite opened per nginx worker after fork with OPEN_NOMUTEX and prepare_v3 PERSISTENT.
- octave-sockets-unorig-username: base64url encode/decode performed as matrix arithmetic (3 bytes → one 24-bit integer → 4 base-64 digits) in Octave.
- octave-sockets-unorig-username: C++ bridge queues partial socket writes and flushes the remainder on EPOLLOUT so idle connections hold no output buffer.
- prolog-swipl-unorig-username: whole event loop, routing and JWT logic written in Prolog over two ~60-line C foreign libraries (epoll + sqlite); fd_send returns the unsent remainder for nonblocking writes.
- python-alphaapi-amogus-gggy: embeds the sqlite3 amalgamation inside a CPython extension and reads via B-tree cursors (BtCursor + KeyInfo) bypassing the SQL compiler; CAST(json AS BLOB) returns bytes to skip UTF-8 decode.
- nish-std-amritk / luajit-iouring-asxpi / mojo-iouring-oh-meh / node-uwebsockets-zahidcakici: per-wake-up transaction grouping — reads answered inside one read pass, writes queued and group-committed in a single BEGIN..COMMIT before any of the pass's responses are sent.
- php-swoole-tzimpel: measured SQL-side json_object rendering as ~12% more CPU than PHP-side concatenation and deliberately kept JSON assembly in PHP.
- python-fastapi-cknutson12: lifespan=off plus disabled proxy headers/server header/access log to strip uvicorn middleware overhead.
- python-pypy-iouring-kiwamizamurai: cffi API-mode binding exposes SQLite's internal B-tree layer (BtCursor, Mem, UnpackedRecord, KeyInfo) so Python does GETs through raw cursor traversal instead of SQL.
- python-pypy-iouring-kiwamizamurai: raw io_uring via hand-written cffi struct layouts (io_uring_params, io_uring_setup) — no liburing wrapper library.
- ruby-cring-cicloid: entire io_uring connection layer (multishot recv per connection, buffer ring, direct fds, shared send segments, one send in flight per conn) implemented as a Ruby C extension; Ruby fibers only for requests that must suspend.
- ruby-uring-cicloid: client sockets held as io_uring direct descriptors (accept_direct/close_direct in a sparse registered-file table) so they bypass RLIMIT_NOFILE; completions drained with peek_batch_cqe.
- ruby-cring-cicloid: framing layer duplicated in C byte-for-byte (same rejections as the Ruby http.rb path) so hot framing never re-enters Ruby.
- ruby-btreereads-cicloid: response documents rendered inside the C extension (Lite.feed/Lite.post) directly from B-tree cursor data, no intermediate Ruby strings for GET bodies.
- ruby-async-cicloid: YJIT call-threshold lowered to 5 plus a pre-listening warm-up that replays synthetic requests (real JWTs signed via libsodium) so error paths compile before traffic; GC.compact + Process.warmup at boot.
- ruby-async-cicloid: RUBY_GC_HEAP_* slot and free-ratio env tuning sized to the ~20-objects-per-request allocation rate to cut minor-GC frequency.
- ruby-async-cicloid: sqlite_train.c — instrumented SQLite build run against a synthetic challenge-schema workload at install time for profile-guided optimization of the exact statement mix.
- python-pypy-epoll-pranavds-codes: TCP_DEFER_ACCEPT=2 and a keep-alive budget that switches to Connection: close above a threshold so user count is not capped by the fd limit.
- python-granian-tbsvttr: response JSON assembled by SQLite itself (json_object CAST AS BLOB in SQL), eliminating Python-side response string building; Granian's Rust/hyper server hosts the Python RSGI app.
- python-fastapi-tejasnafde: FastAPI router mounts raw ASGI endpoint apps, bypassing the middleware stack and dependency-injection resolution entirely.
- ruby-iodine-tbsvttr: PRAGMA locking_mode=EXCLUSIVE on a single-process WAL DB to skip locking negotiation per transaction.
- rust-axum-mjc: vendored hyper and tokio forks at custom revs plus tikv-jemallocator with background threads; read/write request batching through a 1ms collection window.
- rust-axum-tbsvttr: write batching across BEGIN IMMEDIATE…COMMIT with yield_now-based timerless batch collection in a single ordered DB actor; SQLite amalgamation vendored, checksum-pinned, and compiled with its own build script.
- rust-epoll-fexaop: LUFP standalone JSON cursor parsing borrowed bytes with escape decoding only on demand and validation while retaining only used fields; all SQLite work funneled to one ordered worker thread over a channel.
- rust-axum-sham-404: hand-rolled JSON response writer (itoa into a reserved buffer, borrowed SQLite text escaping) avoiding serde_json's Value tree per response.
- rust-axum-DblD: one dedicated write connection serializes writes (single-writer shape) instead of retrying on SQLITE_BUSY.
- ruby-rails-tbsvttr: Puma queue_requests=true reactor mode plus max_keep_alive 1e9 to remove the default 999-request per-connection cap.

## Author-claimed techniques (leaderboard run-note footnotes)

- **scala-netty-jacksonhoran**: ʸ **scala-netty-jacksonhoran** stays on its merged #107 row. Its follow-up **#149** (`4430836`, rejects tokens without `exp`; held, not merged: it didn't beat the merged row) scored **83,000** (8,128 req/s, p95 325 / p99 627 ms, 0 err, 85 % CPU, 97 µs/req, 820 MB, 2026-11-01). CPU-bound: 85,000 failed the 2-minute probe on p95 (665 ms, 88 % CPU).
- **rust-native-M3M0KA**: ʳ **rust-native-M3M0KA** stays on its merged #265 row. Its follow-up **#266** (`6257d92`, off-loop WAL checkpointer; held, not merged: it didn't beat the merged row) scored **155,000** (15,143 req/s, p95 389 / p99 820 ms, 0 err, 96 % CPU, 59 µs/req, 1,326 MB, 2026-11-02). CPU-bound: 200,000 passed the 2-minute probe but the 5-minute holds from 200,000 down to 163,000 all failed on p95/p99 at 96 % 
- **swift-iouring-Tabonx**: ᶻ **swift-iouring-Tabonx** stays on its merged #173 row. Its follow-up **#293** (`38868fc`; held, not merged: it didn't beat the merged row, it tied it) also held **219,000** (21,352 req/s, p95 16.9 / p99 567 ms, 0 err, 63 % CPU, 27 µs/req, 692 MB, 2026-11-05). 230,000 passed the 2-minute probe but failed the 5-minute hold on p99 (1.21 s at 67 % CPU, 0 errors); 240,000 failed the 2-minute probe on
- **dexlang-iouring-tuned-ensamuel7**: ᵝ **dexlang-iouring-tuned-ensamuel7** stays on its merged #279 row. Its follow-up **#324** (`77d6003`, dex v0.9.31, leaner JSON writer, like-index fast path; held, not merged: it didn't beat the merged row) scored **190,000** (18,631 req/s, p95 225 / p99 338 ms, 0 err, 76 % CPU, 38 µs/req, 649 MB, 2026-11-05). 200,000 passed the 2-minute probe but failed the 5-minute hold on p99 (2.2 s at 81 % CPU
- **rust-iouring-tbsvttr**: ᵟ **rust-iouring-tbsvttr** stays on its merged #323 row. Its follow-up **#325** (`f87f432`, PCACHE2 max-key truncate filter, coalescing WAL shim VFS, interpolated B-tree descent for /feed; held, not merged: it didn't beat the merged row) scored **250,000** (24,128 req/s, p95 36.4 / p99 158.8 ms, 0 err, 70 % CPU, 26 µs/req, 1,225 MB, 2026-11-05). 260,000 and 280,000 failed the 2-minute probe on p99
- **objc-uring-delneg**: ᵋ **objc-uring-delneg** is scored at its follow-up PR **#326** (`1baccb2`, merged: 64 answers per pass, 10 ms group-commit window, TCP_DEFER_ACCEPT); 300,000 failed the 2-minute probe on p99 (8.0 s at 87 % CPU, 0 errors). Its merged #154 code (`1fe6941`, stock SQLite 3.54.1) held 280,000 (26,741 req/s, p95 35 / p99 227 ms, 79 % CPU, 2026-10-31) and its earlier #154 run (`10067c1`, with a SQLite so
- **bun-yatta-psrockstar098**: ᵠ **bun-yatta-psrockstar098** stays on its merged #179 row. Its follow-up **#329** (`ebc7969`, Bun.CryptoHasher JWT verify, local JSON helper, ASCII length fast path; held, not merged: it didn't beat the merged row, it tied it) also held **71,000** (6,551 req/s, p95 51.6 / p99 73.8 ms, 0.93 % err = connect timeouts, 91 % CPU, 130 µs/req, 212 MB, 2026-11-06). 75,000 passed the 2-minute probe but fa
- **c-iouring-le0nvfx**: ᵡ **c-iouring-le0nvfx** is scored at its follow-up PR **#352** at commit **`3e10490`** (bigger recv/drain batches, PCACHE2 truncate-skip wrapper); above the merged #341's 210,000, but not merged: the head moved during the run. The newer head **`db02644`** held **200,000** (19,683 req/s, p95 12.9 / p99 85.7 ms, 0 errors, 71 % CPU, 875 MB, 2026-11-07; 210,000 and 220,000 failed their 2-minute probes
- **v-epoll-i098**: ᵂ **v-epoll-i098** stays on its merged #191 row. Its follow-up **#342** (`4c2205c`, C row JSON straight from B-tree pages, 4 ms batch window, smaller socket buffers; held, not merged: it didn't beat the merged row) scored **240,000** (23,181 req/s, p95 103.5 / p99 735.0 ms, 0 err, 77 % CPU, 30 µs/req, 686 MB, 2026-11-07). 250,000 failed the 2-minute probe on p99 (9.96 s at 83 % CPU, 0 errors); 260
- **go-iouring-trungdlp**: ᶿ **go-iouring-trungdlp** is scored at its follow-up PR **#343** (`39efd02`, merged: PCACHE2 page-cache wrapper, per-request C JSON, build flags, 1 ms batch window); 280,000 failed the 2-minute probe on p99 (2.73 s at 86 % CPU, 0 errors). Its merged #339 code held **260,000** (24,933 req/s, p95 104.5 / p99 280.0 ms, 82 % CPU, 2026-11-06). Its follow-up **#346** (`96a03ad`, asm trampoline instead o
- **go-iouring-davidefrageri**: ᴰ **go-iouring-davidefrageri** is scored at its follow-up PR **#354** (`7ffa625`, merged: four-ring latency, accept cancel on spill, real fallocate, checkpoint thread at nice 5); 280,000 failed the 2-minute probe on p99 (4.77 s at 83 % CPU, 0 errors). Its merged #351 code (`07004d1`) held **250,000** (24,053 req/s, p95 94.6 / p99 271.7 ms, 78 % CPU, 2026-11-07). An earlier #354 head (`6de54ca`, ch
- **rust-iouring-rkkautsar**: ᴿ **rust-iouring-rkkautsar** is scored at its follow-up **#355** at commit **`2daf238`** (one B-tree read transaction reused across passes), merged 2026-11-09 after the author reverted the PR to that commit. The re-run there held **300,000** again with 0 errors; 310,000 failed the 2-minute probe on p95/p99 (393 ms / 1.03 s at 97 % CPU, 0 errors) and 320,000 on p95/p99 (679 ms / 1.60 s at 99 % CPU)
- **c-iouring-unorig-username**: ᴺ **c-iouring-unorig-username** stays on its merged #290 row. Its follow-up **#362** (`177f00e`, parked requests served newest first with an 8 s age cap, `journal_size_limit=0`, read-only segments `mlock`ed; held, not merged: it didn't beat the merged row, it tied it) also held **280,000** (26,658 req/s, p95 44.9 / p99 749.7 ms, 0 err, 78 % CPU, 26 µs/req, 710 MB, 2026-11-08). 290,000 and 300,000 
- **kotlin-nio-3x3xX3N0N**: ᴷ **kotlin-nio-3x3xX3N0N** stays on its merged #83 row. Its follow-up **#377** (`9ab23cc`, rejects tokens without a numeric `exp`, two-step /feed, checkpointer thread through `PRAGMA wal_checkpoint`, 2 ms group-commit window, 3 workers; held, not merged: it didn't beat the merged row) scored **110,000** (10,812 req/s, p95 85.7 / p99 331.6 ms, 0 err, 95 % CPU, 82 µs/req, 636 MB, 2026-11-10). CPU-bo
- **goose-iouring-ahmadsh2007**: ᴳ **goose-iouring-ahmadsh2007** stays on its merged #291 row. Its follow-up **#395** (`f963d02`, rings made at startup, ≤1,024 connections answered per pass, newest first for 15 s after a loop stall, 4 ms pass wait; held, not merged: it didn't beat the merged row) scored **230,000** (22,354 req/s, p95 32.6 / p99 285.6 ms, 0 err, 67 % CPU, 28 µs/req, 999 MB, 2026-11-11). 240,000 failed the 2-minute
- **c-iouring-jowinjestine**: ᴸ **c-iouring-jowinjestine** is scored at its follow-up PR **#486** (`5b6bfd3`, merged 2026-11-17: #484's code plus a governor that shrinks the receive buffers of newly accepted connections on its own listeners when its cgroup reports memory pressure): 300,000 held at 83 % CPU, 0 errors; 310,000 failed the 2-minute probe on p95/p99 (2.09 / 2.90 s at 89 % CPU) and 320,000 on p95/p99 (1.35 / 1.61 s 
- **swift-iouring-akbashev**: ᴬ **swift-iouring-akbashev** is scored at its follow-up PR **#376** (`77d91a7`, merged 2026-11-09: checkpointer at nice 5, bulk PASSIVE checkpoints with the database file synced before writes are held, 64 MiB `SQLITE_FCNTL_CHUNK_SIZE`): 300,000 held at 92 % CPU, 0 errors; 310,000 failed the 2-minute probe on p99 (19.4 s, 98 % CPU) and 320,000 on p99 (7.1 s). Its open follow-up **#380** (`e520dc0`:
- **asm-btree-ninhnv**: ᴮ **asm-btree-ninhnv** is scored at its follow-up PR **#388** (`1960322`, merged 2026-11-10: checkpoint rounds only while the WAL is short and still gaining, 1 ms loop wait instead of 4 ms): 280,000 held at 82 % CPU, 0 errors; 290,000 failed the 2-minute probe on p99 (735 ms), 300,000 on p99 (1.78 s). Its merged #373 code held **260,000** (24,997 req/s, p95 27.6 / p99 59.3 ms, 72 % CPU, 2026-11-10
- **fsharp-uring-delneg**: ᴱ **fsharp-uring-delneg** is scored at its follow-up PR **#437** (`da7cf01`, merged 2026-11-18: #427's `a46ab62` plus `TCP_QUICKACK` off on its own listeners and the checkpoint thread at nice 19, `CKNICE`): 310,000 held at 83 % CPU, 0 errors, 823 MB; 320,000 failed the 2-minute probe on p99 (2.03 s). Before that it was scored at its follow-up PR **#398** (`8921ed9`, merged 2026-11-13: the write wi
- **saad-web-jakobsaadbye**: ᴶ **saad-web-jakobsaadbye** is scored at its follow-up PR **#389** (`a46a663`, merged 2026-11-10: Saad compiler pinned to `4e4439f`, LLVM build at `-O3`): 100,000 held at 93 % CPU, 0 errors; 105,000 passed the 2-minute probe but failed the 5-minute hold on p99 (2.15 s), 110,000 failed the 2-minute probe on p99 (933 ms). Its merged #375 code held **93,000** (9,114 req/s, p95 218.3 / p99 590.5 ms, 9
- **wat-wasmedge-delneg**: ᵒ **wat-wasmedge-delneg** is scored at its follow-up **#288** (`a5c516a`, shim VFS + checkpointer through public SQLite APIs; merged 2026-11-04): 220,000 held at 72 % CPU (31 µs/req, 913 MB); 230,000 and 240,000 failed the 2-minute probe on p99 (1.0 s / 2.5 s, 0 err, 73–80 % CPU), 320,000 on `connection refused`. An earlier #288 run (`df9da40`, smaller checkpoint batches, code pages `mlock`ed) tie
- **c-iouring-public**: ᵇ **c-iouring-public** is scored at its merged #158 code (`68bb947`). Its follow-up **#252** (`2535aa5`, reads through cursed-sqlite-turbo on stock SQLite; held, not merged: it scored below the merged row, and its own bytecode executor is an open rule 2 / ruling 8 question for Arjay) held **270,000** (25,856 req/s, p95 40.2 / p99 332 ms, 0 err, 75 % CPU, 26 µs/req, 876 MB, 2026-11-04): 280,000 fai
- **ruby-uring-cicloid**: ᵛ **ruby-uring-cicloid** is scored at its merged #197 code (`b5ab6fb`). Its follow-up **#301** (`1d34d47`, `URING_RINGS` 2 → 4; held, not merged: it scored below the merged row) held **120,000** (11,712 req/s, p95 272 / p99 627 ms, 0 err, 90 % CPU, 71 µs/req, 672 MB, 2026-11-04): 125,000 and 130,000 failed on p99 (1.2 s / 2.8 s, 0 err, 90–91 % CPU), 140,000 on p99 (4.0 s) and 160,000 on timeouts (
- **c-uring-willwang**: ᵁ **c-uring-willwang** is scored at its merged #403 code (`0142ba2`). Its follow-up **#409** (`3bee708`, an optional AF_XDP + lwIP transport behind `start.sh --bypass`, which the rig doesn't use, so the benchmarked binary is #403's code; the PR was closed by its author during the run, so it can't be merged) held **270,000** (25,882 req/s, p95 31.4 / p99 266.4 ms, 0 err, 80 % CPU, 28 µs/req, 1,467 
- **typescript-tinyjs-animuni-express**: ᵀ **typescript-tinyjs-animuni-express** is scored at its merged follow-up **#410** (`048312f`, a native `Bun.serve` transport feeding TinyJS's handler, rebased on `main`), 42/42 tests: 75,000 failed the 5-minute hold on timeouts (1.59 % err) and 78,000 the 2-minute probe (1.36 %). Its first version, #382 (`e6a08ba`), held 43,000 (4,219 req/s, p95 138.1 / p99 584.6 ms, 0 err, 86 % CPU, 2026-11-11);
- **luajit-iouring-asxpi**: ᴵ **luajit-iouring-asxpi** stays on its merged #436 row. Its follow-up **#453** (`5124d8f`, reads answered first, writes committed at most every 10 ms, kept read transactions, a public `SQLITE_CONFIG_PCACHE2` wrapper; not merged: it scored below the merged row) held **230,000** (22,288 req/s, p95 76.8 / p99 207.7 ms, 0 err, 69 % CPU, 29 µs/req, 1,078 MB, 2026-11-15), 42/42 tests: 240,000 failed th
- **lua-neovim-unorig-username**: ⱽ **lua-neovim-unorig-username** stays on its merged #443 row. Its follow-up **#463** (`4dbd5cf`, constant-time JWT signature compare, reads on a second SQLite connection, its own copy of Ubuntu's `libsqlite3.so.0`; not merged: it scored below the merged row) held **100,000** (9,826 req/s, p95 54.2 / p99 122.6 ms, 0 err, 88 % CPU, 83 µs/req, 489 MB, 2026-11-15), 42/42 tests. CPU-bound: 105,000 and
- **julia-iouring-amanica**: ᶰ **julia-iouring-amanica** is scored at its follow-up PR **#518** at commit **`1040330`** (writes wait while the last write commit is under 20 ms old so they share one commit; merged 2026-12-04, above #472's 220,000 row): **257,000** (24,728 req/s, p95 83.2 / p99 341.6 ms, 0 err, 81 % CPU, 30 µs/req, 1,064 MB, 2026-12-04), 42/42 tests: 260,000 and 270,000 passed the 2-minute probe, but 270,000 fa
- **go-iouring-DblD**: ᵉ **go-iouring-DblD** stays on its merged #498 row. Its follow-up **#523** (`a0a8a72`, profile-guided build recorded by `build.sh` on a scratch database, a look ahead at connections, faster JSON writers; not merged: it scored below the merged row) held **266,000** (25,524 req/s, p95 21.1 / p99 191.8 ms, 0 err, 72 % CPU, 26 µs/req, 1,348 MB, 2026-11-19), 42/42 tests: the 280,000 5-minute hold faile
- **brainfuck-iouring-harshitkhandelwal208**: ᶴ **brainfuck-iouring-harshitkhandelwal208** stays on its merged #493 row. Its follow-up **#535** (`398c007`, growable response buffers, JSON escaping, replies held until the batch commits, profile-guided build recorded by `build.sh` on a scratch database; not merged: it scored below the merged row) held **150,000** (14,724 req/s, p95 98.5 / p99 160.4 ms, 0 err, 76 % CPU, 48 µs/req, 616 MB, 2026-1
- **rust-axum-sham-404**: ᶭ **rust-axum-sham-404** stays on its merged #524 row. Its follow-up **#536** (`6407a0f`, `Connection: close` once the open-connection count nears the fd limit; not merged: it scored below the merged row) held **65,000** (6,371 req/s, p95 182.5 / p99 469.7 ms, 0 err, 92 % CPU, 134 µs/req, 1,084 MB, 2026-11-20), 42/42 tests. CPU-bound before the fd limit: 68,000 and 70,000 failed the 2-minute probe
- **zig-iouring-unorig-username**: ᶾ **zig-iouring-unorig-username** stays on its merged #190 row. Its follow-up **#545** (`3b4ac89`, a Zig port of the same author's c-iouring-unorig-username design: SQLite B-tree reads, group commit, checkpoint worker; not merged: it scored below the merged row) held **220,000** (21,480 req/s, p95 14.6 / p99 81.5 ms, 0 err, 63 % CPU, 27 µs/req, 1,155 MB, 2026-11-28), 42/42 tests: 230,000 failed th
- **asm-iouring-unorig-username**: ᶽ **asm-iouring-unorig-username** stays on its merged #206 row. Its follow-up **#546** (`db3a2d9`, a fix for a slot leaked on every close plus a port of the same author's c-iouring-unorig-username design: SQLite B-tree reads, group commit, checkpoint thread; not merged: it scored below the merged row) held **240,000** (23,212 req/s, p95 33.6 / p99 189.9 ms, 0 err, 72 % CPU, 28 µs/req, 624 MB, 2026
- **goose-iouring-anthknee**: ᶹ **goose-iouring-anthknee** stays on its merged #473 row. Its follow-up **#552** (`179b060`, shim VFS buffering page writes during FULL checkpoints, batched author lookups and a second likes-index cursor to skip empty like scans; not merged: it scored below the merged row) held **250,000** (24,111 req/s, p95 37.5 / p99 596.4 ms, 0 err, 70 % CPU, 26 µs/req, 1,132 MB, 2026-11-28), 42/42 tests: 260,
- **kotlin-trikeshed-jnorthrup**: ᵚ **kotlin-trikeshed-jnorthrup** stays on its merged #298 row. Its follow-up **#554** (`1c3383b`, mmap off, a 48 MiB page cache, a larger WAL checkpoint gate, a lower-priority checkpoint thread and `mlock` of its own code pages; not merged: it scored below the merged row) held **155,000** (15,257 req/s, p95 33.3 / p99 67.5 ms, 0 err, 49 % CPU, 30 µs/req, 729 MB, 2026-11-28), 42/42 tests: 160,000 f
- **elixir-gentcp-auryn31**: ᶥ **elixir-gentcp-auryn31** stays on its merged #555 row. Its follow-up **#563** (`6cf4442`, idle connections hibernated between requests, 2 KiB receive buffers, `wal_autocheckpoint=10000`; not merged: it scored below the merged row) held **39,000** (3,803 req/s, p95 469.7 / p99 678.7 ms, 0 err, 94 % CPU, 230 µs/req, 470 MB, 2026-11-30), 42/42 tests: 40,000 failed the 2-minute probe on p95/p99 (1.
- **ficshscript-iouring-32bitx64bit**: ᵜ **ficshscript-iouring-32bitx64bit** is scored at its follow-up PR **#592** (`7df841c`, merged 2026-12-08: streaming checkpoint VFS, 50 MiB THP page cache, split-phase `DEFER_TASKRUN`, LTO + PGO built on the box): 310,000 held at 72 % CPU, 0 errors, 654 MB; 320,000 failed the 2-minute probe on p99 (3.99 s). Before that it was scored at PR **#583** (`6c92a20`, 2026-12-07): 300,000 held at 70 % CPU
- **nish-std-amritk**: ᵑ **nish-std-amritk** is scored at PR **#566** (`56c280d`). Follow-up PR **#600** (`a44df21`, Nish 0.62.1, a periodic `malloc_trim` and `BATCH_US` 1000, 2026-12-09): **210,000** held 5 min (20,583 req/s, p95 10.5 / p99 117.8 ms, 59 % CPU, 0 errors, 866 MB; 220,000 failed the 2-minute probe on p99 (1.45 s)), so it's below the merged row and isn't merged. (Its earlier commits scored 235,000 (`d51eb9
- **php-symfony-gnugat**: ᵔ **php-symfony-gnugat** is scored at PR **#338** (`9c22b83`). Follow-up PR **#602** (`d42bc11`, Symfony 8.2.0 stable, FrankenPHP 1.13.6, dependency updates, 2026-12-09): **18,000** held 5 min (1,770 req/s, p95 125.0 / p99 341.6 ms, 88 % CPU, 0 errors, 1,044 MB; 18,500 and 19,000 failed the 2-minute probe on p95/p99), 42/42 tests, so it's below the merged row and isn't merged.
