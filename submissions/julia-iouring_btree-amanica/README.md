# julia-iouring_btree-amanica

**SQLite B-tree reads** variant of [julia-iouring-amanica](../julia-iouring-amanica/): the same server, with
GET /feed, GET /posts/:id and the post check before a like read through SQLite's own B-tree functions
instead of prepared statements. Everything else (transport, HTTP, JWT, group commit, checkpoints) is
unchanged; the sections below that say "public C API only" describe the original entry.

Box result of the first version (#543, `570c189`): 200,000 users, against 210,000 for the original at the
same base (#518, `a19d62f`). This version also carries the original's later changes (#518 `e4b4d12` to
`6378581`):
- `PRAGMA mmap_size=0`: pages through SQLite's own cache, not a memory map (the original: 210k → 219k on the box).
- SQLite compiled with `-fno-semantic-interposition`, and profile-guided. Here SQLite is compiled inside
  `csrc/btree.c`, so the training run (`csrc/sqlite-train.c`, built with `-DJR_TRAIN_BTREE`) links that
  object and does its feed, post and like-check reads through the B-tree functions, as this server does.
- The loop waits for 64 completions (or 1 ms) before a pass, and JSON strings are escaped 8 bytes at a time.

Since #572 (210,000 on the box): a **write window**. A POST waits, like during a checkpoint hold, until the last
commit that wrote is 20 ms old; the waiting POSTs then run in one pass and share one commit, so a page several of
them change goes to the WAL once. Reads don't wait. The box failed on p99 at only 72% CPU, and locally with the
server's disk writes capped at 20 MB/s (`IO_WBPS=20mb`, 220k users) the long waits came from write holds when the
WAL reached 15,000 pages. With the window: WAL bytes per request ~690 → ~578 (-16%), time held 30-34 → 21-22 s per
2.5 min, p99 677-681 → 334-412 ms (2 runs each); at 300k without the cap p99 48 ms. Also tried, no gain: holding
only the last 1,000 frames after a checkpoint (`TAIL_PAGES`), and checkpointing nonstop (`CKLOOP=on`).

Since #573 (266,000 on the box; 280k held 2 minutes but not 5, refused connections): **all 5 io_uring rings
are opened at startup**, and a ring other than ring 0 is entered only when it has work. Locally a 5-minute 280k
run failed the same way, and its log showed why: each ring opened mid-ramp (at 180k and 242k connections: a 16 MB
buffer pool, the slot arrays, the mmaps, on the loop thread) set off passes of 400-1,500 ms, receives that ran
out of buffers (ENOBUFS, 164-568k), and clients timing out. A ring with no connection is not
entered. At 280k for 5 minutes (2 runs each): rings on demand failed 2 of 2 (p99 5.9-6.2 s); 5 rings passed 1 of
2 here (the failure in a noisy stretch of the host) and 2 of 2 on julia-iouring-amanica (p99 51-58 ms, worst
pass 35-59 ms vs 83-143 ms on demand). Entering ring 1-4 only when the kernel flags work
(`IORING_SETUP_TASKRUN_FLAG`, `JR_TASKRUN_SKIP=on`) passed 2 of 2 but cost CPU (81-90% vs 73-86%): off.
On the box, #573's code with rings on demand failed its 5-minute holds with refused connections (the process
gone, not slow). The likely cause: a ring opened mid-run needs a 1 MB contiguous kernel allocation, which can fail near the
2 GB wall, and that error ended the process. Rings now open at startup, and a ring that can't be opened
mid-run is logged and skipped (the open connections keep being served) instead of ending the process. On the box
this held 230,000 (`b95afc8`) and then 250,000 (`76a296c`: p99 474 ms at 76% CPU; 260k and 280k failed the
2-minute probe on p99, 1.35-1.47 s, with 0 errors). `67ad5af` (nish-std-amritk's checkpoint holds, below) held
270,000 (p99 179 ms at 80% CPU, 28 µs/req; merged as #608). Also tried: starting the disk's
writeback of the WAL every 8 MB (`WALKICK_MB`): with the disk capped at 20 MB/s it halved the time writes were
held, but with 300 write IOPS it stalled the checkpoint thread and the WAL grew to 245k pages; left off.

After #573's 266,000 run: **nish-std-amritk's checkpoint holds** (#606). Writes are held for the tail of a checkpoint
(no more than 1,024 frames left) once the WAL has 16,384 frames, and the full hold, for the whole
backlog, comes only at 32,768 frames (was 15,000). At 280k for 5 minutes, 3 of 3 valid pairs: p99
28/30/36 ms vs 45/46/53 ms, and writes were held about half as long (10.7 s vs 23 s). Also tried this
round, no gain: `TCP_DEFER_ACCEPT` with `TCP_QUICKACK=0` on the listener (`DEFACC`/`QUICKACK0`),
`SO_RCVBUF=16384` on the listener (`RCVBUF`), and the feed read from the end of the posts table
(`FEED_TAIL=on`: p99 not consistently better, and a 0.6-0.9 s startup check).

Since #608 (270,000 on the box, at 80% CPU and 28 µs/req, where nish-std-amritk runs at 23): tried two more of
nish-std-amritk's #607 changes, now **off by default**. Coalesced WAL writes (`WALBUF=on`): SQLite writes each WAL
frame as two `pwrite`s (a 24-byte header, then the page); a VFS wrapped around `unix-excl` (`jr-walbuf` in
`csrc/shim.c`, public VFS API only) gathers the writes that follow on from each other and writes them in one at
the end of each commit (before any read, sync or shared-memory call on the WAL); at 280k for 5 minutes 1.87 million
WAL writes became 38,000 `pwrite`s (-98%). And SQLite compiled with `-march=x86-64-v3` and
`SQLITE_DEFAULT_LOOKASIDE=512,32` (`SQLITE_OPT=`). Locally (2 rounds, 280k, 5 min) both together gave p99 26/28 ms,
CPU 67/69%, vs 466 (one outlier)/27 ms, 71/67% without. On the box (`fb69c08`, both on) it held only 230,000
(p99 933 ms, 72% CPU, 30 µs/req vs 28 at #608), so the local gain did not carry over; both were turned off again.
Also tried from #607, no gain here: a 5 ms write window instead of 20 (p99 77/54 vs 30 ms, 5-8% more WAL bytes)
and the checkpoint thread at nice 10 instead of 19.
A 50 ms write window (`WWIN_MS=50`) was no better either: p99 104/192 vs 148/140 ms at 270k with the disk capped at
20 MB/s (2 runs each), and 56 vs 30 ms (p95 30 vs 17) at 280k uncapped (1 run each).
Small CPU changes are measured as user instructions per request (`perf stat -p` on the server for 40 s at
200,000 users, alternating runs A, B, B, A; runs of one arm agree within ~200). Writing an integer's digits without
`ndigits` first (`putint!`): 41,300/41,550 → 40,470/40,290 (-2.5%); then two digits per division, unsigned:
40,380/40,320 → 39,970/40,050 (-0.85%). Parsing the request headers in one pass (`parse_req!`: each line's
`\r` found 8 bytes at a time, instead of a byte scan for `\r\n\r\n` over the whole header and then another per
line): 39,880/40,030 → 38,810/38,900 (-2.8%); the same results on ~300,000 well-formed and cut-off requests,
and a bare `\r` in a header is now rejected (RFC 9112 allows it). Not kept: a JSON-escape scan of 16 bytes at a
time with SSE2 in C instead of 8 at a time in Julia (+280: the strings are short, and the `ccall` costs as much).
Also off (`JR_PCACHE_MB`, dev only): SQLite's page cache in one 80 MB block on 2 MiB huge pages
(`SQLITE_CONFIG_PAGECACHE` + `MADV_HUGEPAGE`; ficshscript-iouring-32bitx64bit, fsharp-uring-delneg). Page-table
walks per request fell 14.4 → 11.0/11.2 and user cycles 30,500/30,970 → 29,830/30,440 (~-1.8%, ~0.7% of all
cycles: the kernel's TCP send path is most of the rest), for 55 MB more RSS.
Writing each feed row with one capacity check and pointer stores (`put_jrow!` with `wlit`/`wint`/`wjson` in
src/buf.jl: each 8-byte word of a JSON string is stored while it is checked for characters to escape, the last
1-7 bytes as one overlapping word, no `memcpy` call per piece): 38,980/38,870 → 35,810/35,840 user instructions
(-8%), user cycles 30,800/30,720 → 28,340/28,700 (-7%), CPU per request 22.0/22.1 → 21.4/21.4 µs (-2.6%);
byte-identical to the old writer on 400,000 random strings and integers.
Authors read through 32 users cursors chosen by post id & 31 (csrc/btree.c `upool`; ficshscript-iouring-32bitx64bit
#621, `CUR_POST_USER`): every feed in a transaction shows the same 20 posts, so each author is read through the
cursor that read it last, and `sqlite3BtreeTableMoveto` returns at once when the cursor is already on the row
(no search). Only SQLite's cursor position carries over, within one transaction; each read still fetches the
row from SQLite. 35,840/35,710 → 27,600/27,340 user instructions (-23%), user cycles 28,880/28,530 →
23,750/23,290 (-18%), CPU per request 21.7/21.7 → 20.2/20.3 µs (-6.7%); 42/42, btreediff 10,961 checks, 0
mismatches. Then the posts too, through 32 posts cursors (`ppool`, #621's `CUR_POST_POOL`): a repeat post needs no
search, and the cursors stay on their rows while Julia writes the JSON, so the text is no longer copied out
first (two ids on one slot, possible only after deletes, go the old way). 27,530/27,420 → 26,330/26,430 user
instructions (-4%), user cycles 23,510/23,510 → 22,670/22,710 (-3.5%); 42/42, btreediff 0 mismatches.

Julia 1.13.3, compiled ahead of time (`juliac --trim`) · no framework · SQLite 3.54.1 (amalgamation compiled from source, called with `ccall`) ·
JWT HMAC from Ubuntu's OpenSSL 3 (`libssl3t64`) · **direct** (no Nginx: serves `0.0.0.0:80`)

One Julia thread runs an io_uring event loop through raw syscalls; SQLite is the pinned amalgamation,
used through its public C API only (no B-tree reads). Locally (1 CPU / 2 GB container, wrk-based users
with think time) it holds 225,000–275,000 users and passes 300,000 about half the time, depending on how
busy the laptop is; running a leaderboard entry through the same harness on the same nights suggests
roughly 250–290k on the benchmark box. See "Running locally" for how that was measured.

## How it works

- Single thread, no libuv, no Tasks. Transport (`TRANSPORT` in `config.sh`, default `auto`):
  - **io_uring** through raw syscalls (no liburing). Sockets are direct descriptors in the rings' file
    tables, not process fds, so `LimitNOFILE=65535` doesn't cap connections: a new ring opens when one is
    full. Multishot receives into a provided-buffer ring (an idle connection holds no buffer), 4096
    accepts in flight, sends from refcounted arenas, close = shutdown linked to close.
  - **epoll** fallback (level-triggered, raw fds) when io_uring is unavailable (seccomp, old kernel); capped
    at ~65k connections by the fd limit.
- HTTP/1.1 parsed in place in one read buffer shared by all connections; responses written straight into
  a shared output buffer (no intermediate objects, no JSON library). An idle connection holds no buffers;
  0 bytes allocated per request, so the GC does not run under load.
- No Julia packages: the server uses only Base and `ccall`.
- **Compiled ahead of time** with `--trim` (`build.sh`): Julia's own juliac build script, which ships in the
  pinned Julia tarball (`share/julia/test/trimming/juliac-buildscript.jl`; JuliaC.jl is the packaged front
  end to it), compiles `src/app.jl` and everything reachable from it into a 2.5 MB executable, linked
  against libjulia. Built for the CPU it is built on (`--cpu-target=native`, as the JIT would; generic
  x86-64 was ~6% slower). Boot to a healthy `/health` 3.6–4.3 s → 72–91 ms; server RSS at 250k users
  480 → 234 MB, GC time per minute 66 → 5 ms; req/s the same (blast medians 50.6k JIT, 51.4k AOT).
  To be trimmable, logging writes straight to fd 1 instead of `println(stdout, …)` (`stdout` is an
  abstract `IO`). The dev-only `JR_*` switches are constants, so they are fixed when it's built. If the
  build fails, `start.sh` runs `src/main.jl` on the JIT instead (`JR_AOT=0` forces that).
- JWT HS256 verified on every request with libcrypto's HMAC: one `HMAC_CTX` keyed once at startup and
  re-initialised per token (the key pads are hashed once), so each token still gets its full HMAC but
  skips OpenSSL 3's per-call setup in one-shot `HMAC()`: 2.0 → 0.66 µs per token (`dev/ct.sh jwtbench`).
- SQLite through its public C API only: prepared statements for every read and write (no B-tree internals).
  WAL checkpoints run on a background thread, so their fsyncs don't block the event loop.
- Group commit (io_uring): all writes of one event-loop pass share one transaction, committed before the
  loop hands any reply to the kernel, so each 201 still waits for its commit (rule 6). Max req/s went up
  ~48% (blast 30k → 45k); at 150k users p95 fell from 4–27 ms to 1.5–3.7 ms.
- Reads share the pass's transaction too: one WAL snapshot per pass instead of one per statement (~3 per
  GET /feed). Each request still runs its own queries (rule 5). /feed alone: 18–20 → 12–13 µs; at 200k
  users, CPU at the same request rate 89–98% → 83–93% (3 alternating pairs, lower in each).
- GET /feed: when the 20 newest posts have consecutive ids (the usual case), their like counts come from
  one range scan instead of 20 lookups; otherwise the plain query. Same JSON, live data on every request.
  Blast ~+12% req/s; at 200k users p95 fell from 12–43 ms to 4–18 ms.

## B-tree reads (this variant)

- `csrc/btree.c` `#include`s the **unmodified** pinned amalgamation, so SQLite's own `sqlite3Btree*`
  functions are reachable (they are `static` in the amalgamation); the public API is exported as before.
  It only *calls* them (`BeginTrans`, `Cursor`, `TableMoveto`, `IndexMoveto`, `First`, `Next`,
  `PayloadSize`/`PayloadFetch`/`Payload`, `IntegerKey`, `CloseCursor`) and reads the bytes they return.
  It writes no field of SQLite's structures (no `BtCursor.ix`, page or connection fields); its only
  inputs it builds itself are a `KeyInfo` from `sqlite3KeyInfoAlloc` and an `UnpackedRecord` for
  `IndexMoveto`, as SQLite's own callers do. No own file-format engine, no patch to SQLite.
- Reads run inside the event-loop pass's transaction (begun with `BEGIN`): the first B-tree read of a
  transaction starts SQLite's read transaction (a WAL snapshot) and opens 4 cursors; they are closed
  before every COMMIT/ROLLBACK. Each request still does its own reads (rule 5): like counts and rows are
  read at the request, from the current snapshot.
- GET /feed: the 20 newest ids from `posts_created_at_id_idx` (created_at DESC, id DESC) from its first
  entry; like counts in one walk of `likes_post_id_idx` when the ids lie within 256 of each other (the
  usual case: ids and created_at both grow with every insert), else one seek per post; rows: one seek to
  the lowest id and then the next rows when the ids are contiguous, else a seek each; authors by rowid
  in `users`. A post whose user is missing (the SQL join would skip it) falls back to the SQL query.
- Any B-tree call that fails makes that read fall back to the same request's SQL statement (cursors
  closed, reopened by the next read), so an unexpected error costs one slower read, not a 500.
- Records are decoded from SQLite's record format (varint serial types); startup checks the exact
  column layout, index order and UTF-8 encoding, and refuses to start on anything else.
- Writes, BEGIN/COMMIT and /health stay on SQL. `JR_BACKEND=sql` (dev A/B, `dev/ct.sh BACKEND=sql`)
  builds the original's prepared-statement reads instead.
- `dev/ct.sh btreediff` (`dev/btreediff.jl`) compares both backends byte for byte (10,960 checks: seed,
  reads mixed with inserts and likes in one transaction, after a checkpoint, non-contiguous newest ids,
  a post without its user, injected B-tree failures (SQL fallback), a record on overflow pages, and
  1,500 write+read passes with the server's checkpoint thread running on its own connection: 899
  checkpoints under the read snapshots) and times them in-process, hot cache, one thread:

| per call (µs) | SQL statements | B-tree reads |
|---|---|---|
| GET /feed | 19.4 | 10.6 |
| GET /posts/:id | 2.32 | 1.76 |
| post exists (like) | 0.61 | 0.49 |

Same local harness, both backends alternating (2026-11-19): blast (1,024 connections, no think time)
72.6k / 73.2k req/s vs 56.8k / 58.2k (+27%); 260,000 users both pass at 26.5k req/s, at 72% vs 84% CPU
(p95 9.8 vs 14.5 ms). B-tree: 330,000 users passed (33.7k req/s, p95 32 / p99 180 ms, 83% CPU); a
300,000 run failed once on a memory stall at the end of ramp-up (the 2 GB cgroup limit), as the
original also does at 300k about half the time. A 5-minute hold at 300,000 (2026-11-22, host freshly
rebooted) passed: 31.1k req/s, p95 54 / p99 174 ms, 0 errors, 92% CPU, cgroup memory peak 1.4 GB.
Further 5-minute holds: 300,000 passed twice more (p95 43 and 36 ms) and failed once at p95 561 ms
(94% CPU); 330,000 failed on CPU (p95 1.03 s at 93%). So on this harness the ceiling is about 300,000 and
CPU-bound, no longer memory. A smaller page cache (`cache_size` 8 MB instead of 64 MB) lowered the container's
memory peak by 150-350 MB at the same req/s; with no throughput gain it stays at 64 MB.
btreediff also passes on a database grown by a stress run (with its 62 MB WAL not yet checkpointed).

## Credits

The code is our own, in Julia, but most of the design follows what other entries found and wrote up. Thanks to:

- **The video walkthrough of the top 10** ("218 Developers COMPETE to max out a $12 server") and its
  maintainer: the overall lessons (io_uring direct descriptors over several rings to get past the 65k fd
  limit, serving directly without Nginx, bounded loop passes, group commit, checkpoints off the event loop,
  no allocation on the request path).
- **[fsharp-kestrel-delneg](../fsharp-kestrel-delneg/)**: checkpoints on their own thread and connection,
  holding writes (reads go on) once the WAL reaches 15,000 frames, letting that thread restart the WAL so
  the header `fsync` stays off the loop, and the Ubuntu 6.8.0-147 workaround for
  `IORING_REGISTER_PBUF_RING` (retry with `resv[0]=1`). Via the original entry's later commits:
  `mmap_size=0`, SQLite built with `-fno-semantic-interposition` and profile-guided (their
  `sqlite-train.c` structure), and waiting for a batch of completions before a pass.
- **[fsharp-uring-delneg](../fsharp-uring-delneg/)** (#437): the write window (writes commit at most once per
  20 ms). With **[rust-iouring-kensac](../rust-iouring-kensac/)** (#264): the checkpoint thread at nice 19, and every connection opened with SQLite's `unix-excl` VFS
  (the WAL index in process memory, no `-shm` file, no file locks per transaction).
- **[ficshscript-iouring-32bitx64bit](../ficshscript-iouring-32bitx64bit/)** (#583): opening the rings at
  startup rather than mid-ramp, and entering a secondary ring only when it has work (`ring_needs_enter`:
  SQEs, `IORING_SQ_TASKRUN`, `IORING_SQ_CQ_OVERFLOW`). The WAL writeback kick we tried and left off is theirs
  too, after fsharp-uring-delneg and c-iouring-jowinjestine (#486). The listener's `TCP_DEFER_ACCEPT`
  that we tried and left off is also theirs.
- **[nish-std-amritk](../nish-std-amritk/)** (#606, #607): the checkpoint holds: writes held for the last 1,024
  frames once the WAL has 16,384, and the full hold only as a cap at 32,768; the coalesced WAL writes (their
  `nish-wal` VFS) and SQLite built for `x86-64-v3` with a 512 x 32 lookaside, which we tried and left off.
- **[rust-epoll-scooter1337](../rust-epoll-scooter1337/)**: the feed range scan: find the 20 newest ids,
  fetch rows and like counts with range scans when they are close together, and fall back to the plain
  query otherwise. Ours is a narrower variant (only consecutive ids; the counts come from one scan).
  Also, with crystal-epoll-faustinoaq: one transaction per loop pass for the reads as well as the writes.
- **[crystal-epoll-faustinoaq](../crystal-epoll-faustinoaq/)**: no garbage collection on the request path,
  multishot receives into a provided-buffer ring (an idle connection holds no buffer), and responses sent
  from arenas that stay pinned until the kernel has finished sending.
- **[asm-epoll-umitaltintas](../asm-epoll-umitaltintas/)**: single-shot accepts kept in flight instead of
  one multishot accept, which stalled under bursts.
- **[rust-iouring-kensac](../rust-iouring-kensac/)** (#264): the shape of the B-tree layer in
  `csrc/btree.c`: the amalgamation compiled in the same file, cursors opened per transaction after
  `sqlite3BtreeBeginTrans`, the schema/layout checks at startup, the `KeyInfo`s built with
  `sqlite3KeyInfoAlloc`, and the `IndexMoveto` seek to the first entry >= a key (`seek_ge`). Ours counts
  likes entry by entry through `sqlite3BtreeNext` (no cursor field written) and decodes rows itself.
- **[c-iouring-meros](../c-iouring-meros/)** and **[c-iouring-pavlyhalim](../c-iouring-pavlyhalim/)**:
  not borrowed from, but run through our local harness to compare this machine with the leaderboard.

## Files

| File | |
|---|---|
| `config.sh` | pinned versions (Julia, SQLite) and build switches |
| `install.sh` | root: build-essential, curl, unzip, openssl; the official Julia tarball (sha256 checked) |
| `build.sh` | user: downloads the SQLite amalgamation (SHA3-256 checked), compiles `build/libjr.so`, then the server ahead of time into `build/server` |
| `start.sh` | runs `build/server` (or `src/main.jl` on the JIT if there is none) |
| `src/` | the server |
| `csrc/btree.c` | the SQLite amalgamation (included unmodified) + the B-tree read layer, compiled into `build/libjr.so` |
| `csrc/shim.c` | WAL checkpoints on a background thread (public SQLite API), compiled into `build/libjr.so` |
| `dev/` | **development only**: local test and benchmark tooling (podman, k6/wrk, `tools.jl`), see below |
| `stress-results.csv` | every local stress run, one row each (written by `dev/`) |

## Running locally

Everything in `dev/` (and `stress-results.csv`) exists only to test and benchmark while developing. The
submission itself is `install.sh`, `build.sh`, `start.sh`, `config.sh` and `src/`: none of them use `dev/`,
and the benchmark box never runs it. The dev tools' Julia package (JSON.jl) lives in `dev/`'s own project
environment; the server has no package dependencies.

Needs podman (rootless is fine), Julia on the host for `dev/tools.jl` (records runs and builds the table
below; its own pinned environment in `dev/Project.toml`, installed on first use; juliaup's `1.13` channel
is used if present, or set `JULIA_DEV`), plus `seed/feed.db` (from the repo root: `bash seed/make-seed.sh`).
Everything runs from this folder, in containers that mimic the box: Ubuntu 24.04, server limited to
1 CPU / 2 GB / no swap / nofile 65535. Each run copies the submission fresh into the container, so local
build output never leaks in.

```bash
dev/ct.sh test                                    # build + start + the 42 checks, as CI does
LABEL="what changed" dev/ct.sh stress 10000 1m    # one k6 run with 10k users → a row in stress-results.csv
LABEL="what changed" dev/ct.sh ladder 2500 20000  # double users until a run fails, then bisect to within 5%
GEN=blast LABEL="what changed" dev/ct.sh stress 256 30s  # cheap max-throughput run, 256 connections
GEN=blast LABEL="what changed" dev/ct.sh ladder          # connections 16 → 16384 (mostly shows queueing, see caveats)
GEN=users LABEL="what changed" dev/ct.sh --debug stress 80000 1m # 80k users with think time; --debug checks they all connected
GEN=users LABEL="what changed" dev/ct.sh ladder         # users 10k → 320k
dev/ct.sh report                                  # rebuild the results tables below from the CSV
dev/ct.sh shell                                   # shell inside the Ubuntu 24.04 dev image
dev/ct.sh clean                                   # remove stress containers left by an interrupted run
```

Three load generators (`GEN`):

| `GEN` | What it runs | N means | Generator memory | Use it for |
|---|---|---|---|---|
| `k6` (default) | `bench/load.js`, the scoring's own script | virtual users | ~0.3 MB per user: this 32 GB host tops out near 20k | the real traffic shape, small scale |
| `blast` | wrk + `dev/blast.lua`, no think time | open connections | a few MB | max req/s at 1 CPU, comparing optimizations |
| `users` | wrk + `dev/users.lua`, with think time | users (one connection each) | ~22 KB per user | many open connections at realistic req/s |

How they differ:

- **`k6`** is what the scoring runs. Each virtual user is one person on one keep-alive connection, with
  its own token, following a fixed sequence: GET /feed → think 3–7 s → GET /posts/:id (a post from that
  feed) → think 3–8 s → like it (15%) → write a post (2%) → idle 5–15 s → repeat. That is ~2.17 requests
  per ~20.5 s loop, about 0.106 req/s per user. Users ramp up linearly over `RAMP_UP`. Each user is a
  JavaScript VM, hence the memory: it can't reach the user counts this server handles.
- **`blast`** is closed-loop: each connection sends its next request the moment the previous reply
  arrives. Every request is drawn at random with the same weights as a k6 loop (feed 1 : post 1 :
  like 0.15 : create 0.02), with a post id from the last feed that wrk thread saw and a token from a
  random sample of 1,000 users per thread. It keeps the server saturated, so it measures throughput;
  its latency is mostly queueing (latency ≈ connections ÷ req/s).
- **`users`** is `blast` plus a random pause of 3–16 s (mean 9.5 s) before every request, so one
  connection sends about 0.105 req/s, like a k6 user. It's a cheap stand-in for k6 at 100k+ users, with
  two differences: wrk's Lua state is per thread, not per connection, so there is no per-user sequence
  (the pause and request type are drawn independently each time); and each wrk process opens all its
  connections at once, so the ramp is a series of bursts (one per shard, spread over `RAMP_UP`) rather
  than k6's smooth line. The memory is mostly wrk itself: an 8 KB receive buffer per connection plus the
  response buffers it keeps (the script reads feeds for post ids), and ~4 KB of kernel socket state.

All three run on this host, outside the server's 1-CPU/2 GB container, so they don't use the server's
CPU budget, but they do compete for the host's memory (see caveats).

Every run starts a fresh server on a fresh copy of the seed database (like the scoring), checks the same
thresholds (p95 < 500 ms, p99 < 1 s, errors < 1%), samples server CPU / RSS every 2 s, and records the boot
time (`start.sh` → first healthy `/health`). Raw output goes to `results/<time>-<gen><N>/` (gitignored).

wrk runs as several parallel processes (shards) in one generator container: `CONNS_PER_SHARD` (5000) or
`SHARDS` sets how many, `WRK_THREADS` (4) the threads in each. Each shard connects to its own `127.0.0.x`
(the server binds `0.0.0.0`), so one client address never runs out of its ~64k ephemeral ports. For `users`,
shard start times are spread over `RAMP_UP`, because wrk opens all its connections at once.

`--debug` (first argument, e.g. `dev/ct.sh --debug stress 60000`) also counts the server's open connections
(`users` runs then fail if fewer than 99% of users connected) and makes the server log allocation/GC stats
every 10 s (`JR_DEBUG=1`; bytes per request should stay 0). Off by default so measuring costs nothing. CPU
and memory are always sampled from the host side (cgroup files, `/proc`), outside the server's 1-CPU budget.
The CSV's `debug` column says which mode a run used.

The server's database copy lives on a per-run podman volume on the host's disk (`DATA=volume`, the default).
`DATA=overlay` puts it on the container's own fuse-overlayfs instead, where throughput measured about twice
as high (probably cheaper checkpoint fsyncs, not verified), so numbers there may flatter the server: runs
before 2026-11-08 used it.

Other settings: `NOTES` (free text in the row), `RAMP_UP` (30s, k6 and users), `WARMUP` (5s, blast),
`CPUS` / `MEM` (1 / 2g), `SECCOMP=default` (podman's default profile, which blocks io_uring).

Caveats:
- Don't run two stress runs at once, and close heavy apps first: the generator shares the host. If the
  host runs short of memory, the generator stalls, and so does the server: its first touch of new memory
  waits behind the host's swap writes (seen at 200k users, 2026-11-11). The run then fails for reasons
  unrelated to the server. A note is printed when a run fails while server CPU stayed below 85%. A low
  `vm.swappiness` (e.g. 10) makes the host drop file cache before swapping, which helps a little; record
  host changes like that in `NOTES`.
- Keep k6 users below about (free MB ÷ 0.3) and `users` below about (free MB ÷ 0.022) (`free -m`),
  leaving a few GB for the server and page cache.
- Blast's "est. users" (req/s × 10.6, the leaderboard ratio) is inflated: this desktop core is faster than
  the benchmark's shared Xeon vCPU, and blast does not include the cost of holding hundreds of thousands of
  idle connections. Compare blast numbers with each other only.
- Blast is closed-loop, so once the server is saturated, more connections only add queueing:
  latency ≈ connections ÷ req/s. The useful blast number is the saturated req/s (a single run at
  256 connections is enough). The blast ladder's "highest passing" just marks where that queue passes 500 ms.

### Calibrating against the leaderboard

`ENTRY=<folder> dev/ct.sh stress ...` runs another submission through the same harness (its rows go to
`calibration.csv`, not to the table below). With a ramp like `load.js`'s (`RAMP_UP=60s
CONNS_PER_SHARD=2000 WRK_THREADS=2`), 1-minute `users` steps on this laptop, on two nights:

| entry | leaderboard | 2026-11-15: passes / fails | 2026-11-16: passes / fails |
|---|---:|---|---|
| c-iouring-pavlyhalim (#245) | 295,000 | 275,000 / 300,000 | 275,000 and 300,000 / – |
| julia-iouring-amanica (this) | – | 225,000 (2 of 2), 250,000 (1 of 2) / 250,000 (1 of 2) | 275,000 (all), 300,000 (3 of 5) / 300,000 (2 of 5: p95 516, 673 ms) |
| c-iouring-meros (#137) | 235,000 | – / 175,000, with idle CPU | not run |

The second night the host had more memory to spare and both entries passed more; ours moved up more
(the 300,000 runs include the HMAC change below, which passed 2 of 2). Taking each night's gap to
pavlyhalim: roughly 250–290k on the box. At 300,000 pavlyhalim's CPU averaged 60%, ours 80%: most of
that gap is its B-tree reads, which this entry doesn't use.
pavlyhalim's local limit matches its score, so the laptop and this ramp are a fair stand-in for the box.
meros fails here far below its score while its CPU is mostly idle, so something in this harness doesn't
suit it, and it isn't used for calibration. With the default, burstier ramp (5,000 connections per wrk
shard at once) both C entries fail lower still, while this entry passed 275,000: its accept path copes
with bursts, so burst-ramp numbers flatter it. Our failures at 225–250k are single stalls (one write
blocked for 1–4 s while the whole host stalled), not steady overload.

### Tried and dropped

Measured one at a time, kept only if they helped: SQLite at `-O3`, `-march=x86-64-v3`, extra
`SQLITE_OMIT_*` options, SQLite PGO (0–7% even as an upper bound), `mmap_size=0` (no throughput change,
worse p95), a larger page cache, a smaller write-hold threshold (4,000 WAL pages: 3× the holds, worse
everywhere), restarting the WAL from the checkpoint thread after every catch-up (more fsyncs, worse
latency), prefaulting buffers (moves page faults, doesn't remove them). A writer thread (a C pthread with
its own connection commits the POSTs in batches while the loop keeps serving reads; replies still wait for
the commit) was a draw against group commit on the loop: 8 of 9 runs passed each way at 225–275k users,
and it used 3–4 points more CPU. It stays in the code behind `WRITER=on` (`JR_WRITER=on`), off by default.
Reading text columns through one `sqlite3_column_value` instead of `sqlite3_column_text` + `_bytes` made
no difference to GET /feed (18.4 → 17.9 µs, noise).

## Progress

<!-- results:begin -->
Best local result per change. Raw runs: [stress-results.csv](stress-results.csv); how to run: above.
Blast req/s (max throughput at 1 CPU): median of the passing runs (they vary ~10%), with % change against the
previous change and the number of runs. Changes under ~10% are noise unless they repeat.
k6 / wrk users = highest passing run (not always a full ladder). k6 is capped near 20k users on this host;
wrk users (`GEN=users`, think time per connection) are cheap, so they reach the connection limits.

| change | k6 users | wrk users (server RSS) | blast req/s |
|---|--:|--:|--:|
| epoll baseline | 19,350 | – | – |
| epoll + heap-hint 512M | 10,000 | 60,000 (990 MB) | 23,832, n=12 |
| P3: shared buffers | – | 60,000 (315 MB) | 21,288 (-11%), n=6 |
| P4: io_uring | – | 175,000 (396 MB) | 24,699 (+16%), n=4 |
| P5.2: checkpoint auto | – | – | 11,448 (-54%), n=3 |
| P5.2: checkpoint thread | – | – | 32,668 (+185%), n=3 |
| P5.3: write hold | – | 225,000 (460 MB) | 30,557 (-6%), n=1 |
| P5.3b: restart loop | – | 175,000 (426 MB) | – |
| P5.3b: restart thread | – | 175,000 (428 MB) | – |
| P5.3c: restart hold | – | 175,000 (433 MB) | – |
| P5.3c: restart catchup | – | – | – |
| P5.4: group off | – | 150,000 (418 MB) | 30,472 (-0%), n=3 |
| P5.4: group on | – | 150,000 (420 MB) | 45,018 (+48%), n=3 |
| P5.4: users step | – | 200,000 (451 MB) | – |
| P5.7: hold_pages 15000 | – | 150,000 (415 MB) | 46,284 (+3%), n=3 |
| P5.7: hold_pages 4000 | – | 150,000 (418 MB) | 40,831 (-12%), n=3 |
| P5.5: feed plain | – | 200,000 (453 MB) | 43,079 (+6%), n=6 |
| P5.5: feed range | – | 200,000 (442 MB) | 50,609 (+17%), n=5 |
| P7: 5 min hold | 15,000 | 175,000 (442 MB) | – |
| P5.7: mmap 256M | – | 225,000 (467 MB) | 47,735 (-6%), n=3 |
| P5.7: mmap off | – | 225,000 (430 MB) | 48,335 (+1%), n=3 |
| P5.9: writer smoke | – | 20,000 (372 MB) | – |
| P5.9: writer thread | – | 275,000 (446 MB) | – |
| P5.9: writes on loop | – | 275,000 (507 MB) | – |
| calib: ours smooth | – | 275,000 (498 MB) | – |
| P7.1: hmac ctx | – | 300,000 (506 MB) | 54,773 (+13%), n=3 |
| P7.1: hmac oneshot | – | 300,000 (497 MB) | 52,991 (-3%), n=3 |
| P2: aot generic cpu | – | – | 48,639 (-8%), n=3 |
| P2: jit | – | 250,000 (480 MB) | 51,076 (+5%), n=6 |
| P2: aot native | – | 250,000 (234 MB) | 51,396 (+1%), n=3 |
| P8.2: read txn per pass | – | 250,000 (234 MB) | 52,437 (+2%), n=2 |
| P8.2: read txn off | – | 250,000 (238 MB) | 50,815 (-3%), n=3 |
| P8.5: batch 32 | – | 200,000 (197 MB) | – |
| P8.5: batch off | – | 200,000 (196 MB) | – |
| P8.5: batch 128 | – | 200,000 (211 MB) | – |
| P8.6: journal_size_limit=0 | – | 225,000 (204 MB) | – |
| P8.6: journal_size_limit default | – | 225,000 (199 MB) | – |
| HEAD aot+8.2 | – | 240,000 (209 MB) | – |
| btree A/B: btree | – | 260,000 (237 MB) | 72,876 (+43%), n=2 |
| btree A/B: sql | – | 260,000 (242 MB) | 57,483 (-21%), n=2 |
| btree probe | – | 330,000 (282 MB) | – |
| btree hold 5m | – | 300,000 (273 MB) | – |
| grow db for btreediff | – | 100,000 (146 MB) | – |
| cache A/B: 64MB | – | 300,000 (272 MB) | – |
| cache A/B: 8MB | – | 300,000 (240 MB) | – |
| io calib: none | – | 220,000 (195 MB) | – |
| io calib: wbps20 | – | 220,000 (195 MB) | – |
| io calib: wbps10 | – | – | – |
| io calib: wiops300 | – | – | – |
| io calib: cpus0.65 | – | 220,000 (176 MB) | – |
| io calib: wbps15 | – | 220,000 (232 MB) | – |
| calib c65w20: new | – | 220,000 (201 MB) | – |
| excl A/B w20: old | – | 220,000 (192 MB) | – |
| excl A/B w20: new | – | 220,000 (243 MB) | – |
| excl A/B: old | – | 300,000 (218 MB) | – |
| excl A/B: new | – | 300,000 (214 MB) | – |
| tail A/B w20: off | – | 220,000 (227 MB) | – |
| tail A/B w20: 1000 | – | 220,000 (238 MB) | – |
| tail A/B: off | – | 300,000 (216 MB) | – |
| tail A/B: 1000 | – | 300,000 (222 MB) | – |
| wwin A/B w20: 0 | – | 220,000 (228 MB) | – |
| wwin A/B w20: 20 | – | 220,000 (223 MB) | – |
| wwin A/B w20: 20+ckloop | – | 220,000 (193 MB) | – |
| wwin A/B: 0 | – | – | – |
| wwin A/B: 20 | – | 300,000 (210 MB) | – |
| wwin A/B: 20+ckloop | – | 300,000 (225 MB) | – |
| kick A/B w20: off | – | 220,000 (238 MB) | – |
| kick A/B w20: 8mb | – | 220,000 (225 MB) | – |
| kick A/B: off | – | 280,000 (202 MB) | – |
| kick A/B: 8mb | – | 280,000 (208 MB) | – |
| kick A/B wiops300: off | – | – | – |
| kick A/B wiops300: 8mb | – | – | – |
| kick A/B w20: 32mb | – | 220,000 (184 MB) | – |
| 5m hold: 280k | – | – | – |
| prering A/B 5m: 1 | – | – | – |
| prering A/B 5m: 5 | – | 280,000 (241 MB) | – |
| prering A/B 5m: 5+skip | – | 280,000 (223 MB) | – |
| defaults 5m: prering+skip | – | 280,000 (230 MB) | – |
| fault: ring 2 refused | – | – | – |
| defaults 5m: nonfatal ring | – | 280,000 (225 MB) | – |
| nish hold A/B 5m: ours | – | 280,000 (214 MB) | – |
| nish hold A/B 5m: tail1024 min16384 cap32768 | – | 280,000 (226 MB) | – |
| sockopt A/B: off | – | 280,000 (215 MB) | – |
| sockopt A/B: defacc+quickack0 | – | 280,000 (216 MB) | – |
| feedtail A/B: off | – | 280,000 (212 MB) | – |
| feedtail A/B: on | – | 280,000 (256 MB) | – |
| renamed: ours | – | 280,000 (223 MB) | – |
| rcvbuf A/B 5m: 16384 | – | 280,000 (268 MB) | – |
| nish ideas A/B: ours | – | 280,000 (227 MB) | – |
| nish ideas A/B: wwin 5ms | – | 280,000 (232 MB) | – |
| nish ideas A/B: cknice 10 | – | 280,000 (268 MB) | – |
| nish ideas A/B: x86-64-v3 lookaside 512;32 | – | 280,000 (222 MB) | – |
| walbuf A/B: ours | – | 280,000 (221 MB) | – |
| walbuf A/B: walbuf | – | 280,000 (224 MB) | – |
| walbuf A/B: v3 | – | 280,000 (226 MB) | – |
| walbuf A/B: walbuf+v3 | – | 280,000 (231 MB) | – |
| perf profile 280k | – | 280,000 (232 MB) | – |
| hold A/B 20mb: cap 32768 | – | – | – |
| hold A/B 20mb: cap 262144 | – | – | – |
| hold A/B 20mb: cap 262144 + waldrop | – | – | – |
| wwin50 A/B 20mb: 20 | – | 270,000 (276 MB) | – |
| wwin50 A/B 20mb: 50 | – | 270,000 (307 MB) | – |
| wwin50 A/B: 20 | – | 280,000 (239 MB) | – |
| wwin50 A/B: 50 | – | 280,000 (222 MB) | – |
| ipr old | – | 200,000 (185 MB) | – |
| ipr new | – | 200,000 (189 MB) | – |
| perf instr profile 200k | – | 200,000 (185 MB) | – |
| ipr swar | – | 200,000 (191 MB) | – |
| ipr sse | – | 200,000 (191 MB) | – |
| ipr pair | – | 200,000 (191 MB) | – |
| perf kernel profile 200k | – | 200,000 (185 MB) | – |
| ipr off | – | 200,000 (184 MB) | – |
| ipr on | – | 200,000 (242 MB) | – |
| ipr pre_w | – | 200,000 (191 MB) | – |
| ipr w | – | 200,000 (187 MB) | – |
| ipr pre_pool | – | 200,000 (185 MB) | – |
| ipr pool | – | 200,000 (194 MB) | – |
| ipr ppool | – | 200,000 (189 MB) | – |
<!-- results:end -->
