# Nish / standard library

Front: **direct** (serves `HOST:PORT` itself, `0.0.0.0:80` on the benchmark box)

Nish (a statically typed TypeScript subset compiled to native code through
LLVM), built with clang-18 and lld-18 from LLVM 18. The compiler runs on
Node.js 22.18.0 at build time only; the server is one native binary. Every
import is Nish's own standard library: `nish:net` for sockets and io_uring
ring slots, `nish/net/prefork` for the processes, `nish/sqlite` (the SQLite
amalgamation the compiler vendors, read through its B-tree cursors and
written through prepared statements), `nish/json` and `nish/json-tokenizer`,
`nish/bytes` and `nish/crypto/hmac`. No third-party package is used, and
SQLite is unmodified.

**Builds with Nish 0.76.0.** Changes since the version of this entry that
scored 295,000 (#606), and earlier changes since 240,000, each measured on a
replica of the box (same CPU model, kernel and limits, load from a separate
machine) or in instructions a request:

- **The log is left to grow instead of starting again every 64 MiB**
  (`src/main.ts`): starting it again needs the writes held until the
  checkpointer has copied and synced the last frames, which at 270,000 users
  came about three times every 10 s, for up to 240-330 ms, and the held writes
  then went in one commit that kept the loop from its reads. A wait past
  40 ms makes the clients' kernels send their ACKs alone, and the extra
  packets can grow a short stall into seconds of them. Now the log may take
  half the disk space free at startup, at most 8 GiB (`WAL_HOLD_FRAMES`), as
  FicshScript's and HolyPHP's do. Reaching the limit works as before: writes
  are held once and the log starts again. With it:
  - the checkpointer drops the frames it has copied from the kernel's page
    cache (`WAL_DROP`), all but the first 64 MiB, and the file is cut to that
    when the log starts again (`WAL_LIMIT_KIB=65536`). A frame is not a whole
    page, so writing over a dropped one reads it back from the disk first,
    in the serving loop (81 ms, seen in a trace);
  - it runs every 2 s, not every 250 ms (`CHECKPOINT_MS`): each run syncs the
    log, and a commit that meets the sync waits for it (10-42 ms);
  - writes gather for 12 ms, not 5 (`WRITE_WIN_MS`), so there are fewer
    commits. They are still answered only after their `COMMIT` returns.
  - A process killed under load leaves a longer log, which SQLite reads
    through on the next open. Killed with `kill -9` after 400,000 confirmed
    posts, it kept all of them and `integrity_check` passed.

  On the replica, seconds of a 165-second hold at 270,000 users with a p99
  over 40 ms: 31, 34 and 58 with the old settings, 8, 9, 9 and 34 with these
  (the 34 is one run with an 18-second pile-up, whose cause is not known).
  Whole runs that passed the test's limits: 1 of 3 before, 2 of 4 now, and 2
  of 3 at 285,000.
- **Requests gather for up to 2 ms or 128 events (`BATCH_US=2000`,
  `BATCH_MIN=128`; were 1000 and 64)** (`src/main.ts`): fewer waits and
  wakes a request. On the replica, one server alternating the two settings
  every 4 s: 218 ± 51 fewer user and 412 ± 276 fewer kernel cycles a request
  at 300,000 users, of about 41,000; 203 ± 95 and 806 ± 420 at 250,000.
- **Connection rows read ahead of the batch** (`warm` in `src/server.ts`):
  each wait's connections have their rows read once before any is served, so
  the cache misses overlap instead of queueing. Same method: 428 to 471
  fewer user cycles a request in three runs, about 3% of the user cycles.
- **Post heads and numbers written in one go** (`src/out.ts`): a post object
  is written with one bounds check, and numbers eight digits at a time.
  About 6% fewer user instructions a request, and little time. Responses
  are byte-identical to the previous build's over 2,002 requests.
- **Nish 0.76.0** (`install.sh`): the same instructions a request as 0.74.0
  within 0.3% and the same bytes over 2,002 requests.
- **Nish 0.74.0**: each ring connection's state sits in its
  slot's own 128-byte record, so a completion touches one or two cache lines
  instead of several arrays. On the replica at 300,000 users, app CPU is
  within the run-to-run spread of 0.73.0's (57.5/49.6% vs 56.3/53.3%).
- **Nish 0.73.0**: the cursors are reopened with
  `reopenCursorCode`, whose answer packs into a word. `reopenCursor` left
  32 bytes in the serving loop's arena on every call, about 17,000 a second
  at 285,000 users, so the process's memory grew for as long as it served
  (on the replica 134 MB to 245 MB over a 5-minute hold); now it levels off
  once SQLite's page cache is full. The ring listeners also prefetch each
  completion's connection state.
- **Settings to hold less memory for the file system, off by default**
  (`src/main.ts`): `PAGE_DROP=1` drops the database file's pages from the
  kernel's page cache after each checkpoint that copied the whole log;
  `WAL_LIMIT_KIB=0` sets `journal_size_limit=0`, so the WAL file is cut
  when the log starts again; `CACHE_KIB=51200` is a 50 MiB page cache. All
  three on, the replica's memory peak at 285,000 users fell from 782-783 MB
  to 656-657 MB, but the box scored 230,000 with them (814 MB peak; 240,000
  missed on p95/p99 at 65% CPU), and on the replica `PAGE_DROP` doubled the
  checkpointer's disk writes (1.13 GB against 0.57 GB over a 2-minute hold).
- **Nish 0.72.0** (`install.sh`): small io_uring receives are held as
  views of the ring's buffer instead of copied out; small responses are
  sent from per-ring arena pages instead of 8 KiB pool chunks, so steady
  traffic no longer allocates send buffers (on the replica at 300,000 users
  the old pool allocated about one new chunk every 30 sends, and the arena
  build allocated none after the ramp); and the index range count counts
  back from where its cursor stands. Exact user instructions per
  load.js-shaped iteration (60,000 iterations, 2 runs each): 40.47K-40.51K
  on 0.71.0, 38.96K-39.04K on 0.72.0; user cycles 10.34K-10.60K against
  9.35K-9.44K. `test/test.sh` 42/42 on the replica.

- **Nish 0.71.0**: a cursor call on a handle other than the
  last one checks its slot inline instead of making two more calls; a
  request's io_uring and socket crossings cost fewer instructions; and the
  runtime's ring tables and SQLite's 64 MiB page cache sit on transparent
  huge pages again, now committed in full before they are advised, so no
  page fault while serving makes the kernel compact memory. (Nish 0.70.0
  advised first and faulted in later: at 300,000 users, with the box's
  memory nearly all in socket buffers, each such fault compacted memory
  synchronously, 200-545 compaction stalls a 5-minute run, and the
  benchmark box scored 270,000 for it.) Exact user instructions per
  load.js-shaped iteration (60,000 iterations, 2 runs each): 41.79K on
  0.69.0, 40.42K on 0.71.0. On the replica at 300,000 users, 3 interleaved
  rounds: CPU per event 8.63-8.81 µs against 8.55-9.96 µs on 0.69.0, and
  kswapd scanned 0.3K-2.7K pages a run against 6.3K-12K. A trace of the
  kernel's compaction events over a run found the server compacting only
  while it reserves its rings at startup (3 compactions, 0.01 ms in all),
  none while serving. `test/test.sh` 42/42 on the replica.

- **Nish 0.69.0** (`install.sh`): the release whose cursors step to and seek
  a table row without a second call into SQLite, and whose index range count
  reads each entry where it lies on the page and hands all its counts back in
  one call. With the cuts below, exact user instructions per load.js-shaped
  iteration (60,000 iterations, 3 interleaved runs each): 47.3K on 0.68.0
  before them, 41.7K now. `test/test.sh` 42/42 on the replica; responses
  byte-identical to the 0.68.0 build.
- **Cheaper record decoding and post writing** (`src/rec.ts`, `src/out.ts`,
  `src/server.ts`): the record header decode is unrolled by field; the feed
  and single-post paths read the fields they use straight from the decoded
  slots; a post object's head makes one room check for all its keys; integers
  are written two digits a step. 47.3K to 44.9K instructions per iteration
  on 0.68.0.

- **Nish 0.68.0** (`install.sh`): the release whose SQLite index range
  count searches the leaf its cursor already sits on instead of descending
  from the root, which is where each post's like count starts. Exact user
  instructions per load.js-shaped iteration (feed, a post from an older
  feed, 15% like, 2% create; 60,000 iterations, 2 runs each): 49.3K on
  0.67.0, 47.0K on 0.68.0. `test/test.sh` 42/42 on the replica.
- **Single posts read through the id-slot cursors** (`src/server.ts`):
  `GET /posts/:id` picks its posts and users cursors by `id & 31`, the slots
  a feed in the same read transaction left on that post and its author.
  Exact user instructions per load.js-shaped iteration: 50.9K to 49.3K.

- **Nish 0.67.0** (`install.sh`, `src/fd.ts`): the release with a faster
  SQLite index range count (integer keys compared in place), a faster JSON
  string writer and array codegen. Its file calls now answer a `Result`, so
  `src/fd.ts` wraps `fileOpen`/`fileReadAt` back to an fd or -1. On the
  replica at 300,000 users with a 20% CPU hog (the setting that fails like
  the benchmark box), 4 interleaved rounds each: 0.66.0 passed 2/4 (p99 760,
  735, 2,303, 1,079 ms), 0.67.0 passed 2/4 (p99 491, 553, 2,312, 1,780 ms).
  `test/test.sh` 42/42.

- **Author cursors kept by post id (`ID_SLOTS=1`, `AUTHOR_AFTER=0`)**
  (`src/server.ts`): the per-position users cursors are now chosen by
  `id & 31` instead of the post's place in the feed, and used from a pass's
  first feed instead of its third. A post keeps its slot while newer posts
  push it down the feed, so a repeat read of its author finds the cursor
  already on the row instead of descending the users table, as the
  ficshscript entry's cursor pools do. On the replica at 310,000 users
  (4 rounds each, interleaved): 4 of 4 passes at a median 8.75 µs per event
  without the carry-over below and 3 of 4 at 8.56 with it, against 3 of 4
  at 9.20 for neither and 4 of 4 at 8.79 for the carry-over alone.
- **Read-transaction carry-over back on (`KEEP_READ_MS=20`, was 0)**
  (`src/main.ts`): a read-only pass leaves its read transaction, and the
  cursors opened in it, open for the next pass, for up to 20 ms or until the
  pass's writes commit, as the two entries at 310,000 do. A pass then skips
  its `BEGIN`, its `COMMIT` and reopening four cursors. It was turned off
  when it came with a 20 ms write window and a separate RESTART checkpointer,
  both since gone. On the replica, in 2-minute probes interleaved with the
  same build at 0 (4 rounds each): at 300,000 users it passed 4 of 4 against
  3 of 4 and served an event for a median 7.94 µs against 9.65; at 310,000,
  in two batches, it passed 7 of 8 against 7 of 8, at 8.25 and 8.79 µs
  against 8.79 and 9.20. On the benchmark box (`51de439`) it held 290,000
  with p95 24.9 ms / p99 345 ms and 810 MB, against p95 27.8 / p99 672 ms
  and 1,132 MB for the same build at 0 (`4e1b244`); both failed 300,000 on
  p99 (1.78 s and 1.42 s).
- **`SO_RCVBUF` stays at 16 KiB (`RCVBUF=16384`)** (`src/main.ts`): the
  receive buffer decides more on the benchmark box than on the replica,
  where no size between 8 KiB and the kernel's default measured apart. On
  the box, with the same loop: 8 KiB (`e380e05`) held 195,000, 32 KiB
  (`2dca33f`) 280,000 and the kernel's default (`7e76e24`) 230,000, against
  290,000–300,000 with 16 KiB. Too small a buffer shrinks the window Linux
  6.8 advertises (the buffer times the share of a packet's memory that is
  payload, a few percent for a request of a hundred-odd bytes); why larger
  ones also did worse is not established.
- **An overload queue, off by default (`LIFO_DEPTH=0`)** (`src/server.ts`):
  with `LIFO_DEPTH` set, a loop that is behind reads arrivals into a queue
  and serves them oldest first. It switches to newest first once more than
  `LIFO_DEPTH` are queued, or once the oldest has waited `LIFO_AGE_MS`
  (FicshScript switches at 35 ms). While newest first, an eighth of each
  pass goes to the oldest once they have waited `QUEUE_AGE_MS` (the idea is
  [fsharp-uring-delneg](../fsharp-uring-delneg)'s bounded passes). On the
  replica, with a real-time process taking 30% of the core at 300,000 users,
  `LIFO_DEPTH=1024 LIFO_AGE_MS=35` answered most requests inside the 40 ms
  after which Linux acknowledges a request on its own: 2 of 3 runs passed
  against 0 of 3 without it (p95 11-94 ms against 643-952 ms), with
  0.029-0.038 delayed ACKs per segment in against 0.072-0.082. The
  benchmark box disagreed: on by default (`215cbec`) it held 266,000,
  at 25 µs a request and 1,349 MB against 23 µs and 876 MB without the queue.
  There the box stays saturated through the hold, so the requests the
  queue makes wait only wait longer (280,000 failed the hold on p99,
  3.83 s), and every queued request's input is read into the server's
  memory. It is kept as a setting and left off.
- **5 ms write window (`WRITE_WIN_MS=5`; 12 ms since)** (`src/main.ts`): writes are
  gathered for up to 5 ms (or 256 of them) and committed as one group,
  instead of one group a pass (about every 2.6 ms at 300,000 users). On a local rig at
  300,000 users the time spent committing fell from 4.3% of the core to
  3.1–3.4%, the log restarted about a third less often (so writes were held
  for a restart a third less often), and with a real-time-priority process
  taking 35% of the core p95 went from 49–51 ms to 33–43 ms. The cost is up
  to 5 ms on a write: with the core otherwise idle, whole-run p95 went from
  3.8 to 5.3–5.8 ms and p99 from 6 to 9 ms.

- **Checkpointer at `nice` 10 instead of 19** (`src/main.ts`): at `nice` 19
  a server short of CPU starved the checkpointer, so the WAL grew towards the
  65,536-frame inline backstop (about 270 MB of log plus its page-cache copy)
  and the server held writes waiting for a process that could not run. On a
  local rig with a real-time-priority process taking 35–40% of the core, the
  WAL peaked at 49,000–64,000 frames at `nice` 19 and at about 17,000 at
  `nice` 10; latency in those runs and CPU a request in calm runs did not
  measurably change.

- **Pre-allocated 5 × 65,535-slot io_uring rings (`RING_RESERVE=327000`)**
  (`src/main.ts`): pre-allocates 5 exact wide rings (`327,675` slots, avoiding
  an unused 6th ring) at startup instead of lazily creating the 5th ring at
  `262,140` connections mid-ramp, eliminating the `io_uring_setup` /
  `io_uring_register_files` event-loop stall that caused listen-queue overflows
  (`+2,176` to `+3,276`) and multi-second ramp p99 spikes at `>=280,000` users.

- **Nish 0.66.0 coalesced WAL VFS (`nish-wal`) and `x86-64-v3` + SQLite build flags**
  (amritk/nish#3072; `build.sh`, `src/out.ts`, `src/server.ts`):
  Nish 0.66.0 registers a transparent Linux `sqlite3_vfs` wrapper over stock
  `unix` that coalesces sequential 24-byte WAL frame header + 4 KiB page
  writes into a single `<=124 KiB` `pwrite64` and flushes on every commit
  frame, `xShmBarrier`, `xShmLock` unlock, `xSync`, `xRead`, `xTruncate`,
  `xFileSize`, and `xClose` (unmodified SQLite, full durability before
  responding). `build.sh` compiles with `--cpu x86-64-v3` and
  `NISH_SQLITE_CFLAGS="-march=x86-64-v3 -DSQLITE_DEFAULT_LOOKASIDE=512,32 -DSQLITE_TEMP_STORE=3"`;
  and `src/out.ts` / `src/server.ts` write JSON keys as inline literal bytes
  with a small-int fast path and a packed 80-byte `Req` struct. Together these
  cut `pwrite64` syscalls by ~79% and app CPU from `25` to `23 µs/req` on the
  benchmark box.

- **Read-transaction carry-over off (`KEEP_READ_MS=0`; on again since, see
  above)** (`src/server.ts`,
  `src/main.ts`): an earlier version batched writes for 20 ms and kept
  `TX_READ` open across passes. Ending the read transaction every pass keeps
  the `PASSIVE` checkpointer unblocked; with the window at 0 as well it cut
  290K `HOLD p99` by `-60%` (`231 → 92.8 ms`, `max 669 → 390 ms`, `-1.0` CPU
  pt) and passed 310K (`HOLD p95 171 / p99 660 ms`, `778 MB`, `0` listen
  overflows) on the 32%-IRQ replica. The window has since gone back up to
  5 ms (above); the carry-over stays off.

- **Nish 0.65.0 io_uring tuning (`WAIT_CHUNK=256`, `BATCH_US=1000`, `SLOTS=350000`)**
  (amritk/nish#2972, #2998, #3001, #3015; `src/server.ts`, `src/main.ts`):
  uses a 2-tier `rbuf` LIFO cache (`NR_RECV_FIRST=256` B + `rcache2=512` B) so
  100% of `GET` and `POST` requests skip `malloc`/`free` while keeping backlog
  `rbuf` RSS 4× smaller than `1,024` B (eliminating the 320K/350K global
  OOM-kill while still draining kernel socket buffers); trims
  `UR_SENDPOOL_MAX` (512 → 128 per ring, saving ~15–18 MiB across 5–6 rings);
  raises `ACCEPT_DEPTH` (32 → 256) and `NISH_POLL_CHUNK` (64 → 256); and adds
  a dedicated `nish_uring_poll()` + `nish_uring_drain_efd()` path so busy
  pumps skip `epoll_wait` and `eventfd` reads (`-70.5%` fewer network syscalls
  at 250K: `166,076 → 49,049` / 10 s, `-56%` `io_uring_enter`, `-94%`
  `epoll_wait`, `-95%` `read`). On the 30%-IRQ replica, this passed a 260K
  5-minute hold (`pass=true`, `49.5%` app CPU, `p95 28.6 ms / p99 406.3 ms`,
  `0` errors, `0` listen overflows) and held 320K with `0` errors, `0` listen
  overflows, `870 MB` peak RAM, and `+13.5%` more HOLD reqs than
  `rust-iouring-kensac`. Also retries transient `pollWaitBatchUs` errors
  (`-11`, `-12`, `-16`) alongside `-4` (`EINTR`).

- **Passive-only WAL restart (`WAL_HOLD_FRAMES=16384`, a larger limit since; `WAL_HOLD_MAX_MS=400`)**
  (`src/server.ts`, `src/main.ts`): removes the separate `RESTART` checkpointer
  process and never runs `PRAGMA wal_checkpoint(RESTART)`. Instead, the single
  low-priority checkpointer runs `PASSIVE` checkpoints only; once the WAL reaches
  `16,384` frames and the checkpointer has backfilled within `1,024` frames of
  the tail (or past `32,768` frames), the serving loop briefly holds incoming
  writes while reads keep serving at full speed until `nBackfill >= mxFrame`
  (capped at `400 ms`), after which the next normal write batch restarts the
  WAL at frame 1 inside SQLite's own `walRestartLog`. Eliminates `RESTART`
  write-lock stalls (`maxHeldMs=0` across every 10 s window); on strictly
  alternating 250K probes this cut `HOLD p99` from `1,136–1,843 ms` to
  `732–745 ms` and `sys` CPU by `1.0–6.9` points (`19.20–22.62` →
  `18.70–19.29 µs/req`).
- **Nish 0.62.2 io_uring send-chunk sizing** (amritk/nish#2957, #2961): halves
  per-send chunk size (`UR_CHUNK` 16 KiB → 8 KiB, `UR_SENDPOOL_MAX` 1,024 → 512
  per ring) while keeping the double-pump batching of 0.61.0 (~5,000 passes/10 s,
  ~48 events/pass). On the grader box this cut peak memory by ~560 MB
  (1,642 MB → ~1,080 MB).
- **Table-tail feed scan (`FEED_TAIL`, default on for single-worker)**
  (`src/server.ts`, `src/main.ts`): reads the 20 newest posts directly from the
  tail of the `posts` table B-tree (`posts.last()` + `posts.previousRowid()`)
  instead of scanning `posts_created_at_id_idx` and seeking back into `posts`
  for every row. At startup `verifyFeedTail()` checks that the top 20 table-tail
  rowids match `posts_created_at_id_idx` byte-for-byte, and `noteTailStamp()`
  permanently falls back to the index path if any new post's `created_at`
  steps backwards. Cuts `GET /feed` user instructions by 8.0% (45,478 → 41,824
  instr/req).
- **Periodic `malloc_trim(0)` (`TRIM_MS`, 15 s)**: returns freed glibc heap
  pages from ramp bursts back to the OS. Together with `FEED_TAIL` and Nish
  0.62.2, 3-rep strictly alternating 230K probes on the replica dropped from
  18.49 to 17.28 µs/req (-6.6% total CPU) and peak memory from 749 to 676 MB,
  and a 5-minute 230K hold passed with p95 7.93 ms / p99 70.74 ms (WHOLE
  p99 113.92 ms, 0 errors, 40.6% app CPU / 16.69 µs/req).
- **One transaction per pass for reads and writes (`ONE_TX`)**: when a pass
  has both reads and writes, its read transaction stays open and upgrades on
  the first write instead of committing and reopening with `BEGIN IMMEDIATE`,
  cutting `sys` CPU by ~1.2% across 240K probes.
- **Cheaper HTTP parsing and no `Date` header** (`src/http.ts`): `lineEnd`
  checks `\r\n` directly (halving `skipJsonPlain` calls per line), only the
  four used headers are scanned/trimmed, and dropping the `Date` header also
  drops `nish/net/http1-server` (and 30+ unused stdlib modules) from the build.
- **`PASS_ROUNDS=1` and `QUICKACK=0` defaults**: serving one 64-event wait per
  pass eliminates extra `pollWait(..., 0)` empty-pump syscalls and cuts peak
  ramp `maxPassMs` from 500–886 ms down to 12–34 ms; disabling `TCP_QUICKACK`
  on the listener saves bare ACKs.
- **Lower memory footprint** (`src/http.ts`, `src/main.ts`): `Conns`
  pre-allocates `free` and grows `pend`/`out` on demand (`SLOTS=350000`), and
  the checkpointer and restarter use `PRAGMA cache_size=16`. Together with the
  CPU cuts above, 240K 2-minute probes dropped from 55.6% to 48.5% app cgroup
  CPU (-7.1 points, matching `rust-iouring-kensac`) and WHOLE p99 from
  1,803 ms to 1,093 ms with zero `TcpExtTCPMemoryPressures`.
- **Startup lock wait (`src/main.ts`)**: `open()` sets `busy_timeout=5000`
  before applying startup pragmas (then resets to 0 for serving/checkpointing)
  so the three processes do not race on `PRAGMA journal_mode=WAL` at boot.
- **The checkpointer at `nice` 19, every 250 ms** rather than at the serving
  process's priority every 50 ms: it copies the log in time the server leaves
  idle. At 250,000 users the 5-minute holds went from failing (p99 1.0–5.8 s)
  to passing (613 and 857 ms).
- **Its RESTART in a process of its own at normal priority**, which only
  reads the WAL index header and starts the log again once the low-priority
  copy is within 1,024 frames of the end, so the RESTART holds the write lock
  only for that tail.
- **Per-position cursors**: the k-th author and the k-th post of a feed each
  read through their own cursor, so feeds of the same pass that share posts
  find SQLite's cursor already on the row (its same-key fast path) instead of
  descending the tree. The cursors are reopened in each read transaction, so
  nothing is kept from one transaction to the next.
- **`created_at` bound by the server** (`src/stamp.ts`, the schema default's
  `strftime('%Y-%m-%dT%H:%M:%fZ', 'now')` format, checked byte for byte
  against SQLite's) and no `RETURNING`: the id is `last_insert_rowid()`.
  35% fewer instructions a create.
- **A like's post found by a seek** of the pass's posts cursor in the read
  phase rather than a SQL lookup in the write transaction.
- **A flat-claims fast path for tokens**: a payload that is one flat object of
  plain strings and integers is read in one scan; any other shape goes to the
  full tokenizer (3,010 payloads, including every edge case, compared with
  the tokenizer: no difference).
- **`pollWaitBatchUs`** (Nish 0.57.0): a wait that has its first event
  takes up to 250 µs more for 64 events in the same io_uring enter, rather
  than a small pass being followed by a 1 ms sleep.
- **`SO_RCVBUF` of 16 KiB** on the listener, which accepted sockets inherit:
  less kernel memory per connection near the box's 2 GB.
- **`Cursor.nextRowid` and `previousRowid`** (Nish 0.56.0, passed by value
  since 0.58.0) step the feed's index walk and its post reads.
- **Rows decoded by this entry's own `Rec`** (`src/rec.ts`) rather than
  `nish/sqlite`'s `RowRecord`: 5.9% fewer instructions a request, identical
  responses.
- **Passes of up to `PASS_ROUNDS` (16) waits**: a wait that came back full
  (64 events) is taken again at once, so a loop behind the load serves its
  backlog with one read transaction and one COMMIT for up to 1,024 events.

Together these took the feed from about 70,000 to 45,000 user-space
instructions a request and the like from 41,000 to 33,000.

```sh
sudo bash install.sh
bash build.sh
SQLITE_PATH=/path/to/feed.db JWT_SECRET=twelve-dollar-challenge HOST=0.0.0.0 PORT=80 bash start.sh
```

## Design

- **One process on io_uring ring slots.** Serving direct, every k6 user holds
  a keep-alive connection, and `LimitNOFILE=65535` caps one process's
  descriptors. So the listener accepts into io_uring ring slots
  (`NET_LISTEN_RING` in `nish:net`) rather than descriptors: a connection is a
  slot in a ring's file table, and one serving process holds up to `SLOTS`
  (400,000) of them. `NET_LISTEN_RING_WIDE` makes each ring 65,536 slots
  rather than 16,384, so 300,000 connections sit in five rings, not
  nineteen: the loop pays one `io_uring_enter` a busy ring each pass, and
  while busy it sleeps in its first ring rather than in epoll. A supervisor starts that process and one checkpointer,
  and restarts neither. Nish's runtime also registers the rings' provided
  buffers the way Ubuntu's 6.8.0-136 and later kernels accept (Launchpad
  #2162843), so a kernel update on the box would not drop it to the fallback.
- **Fallback.** Before any worker starts, a probe child opens a ring listener
  on a loopback port. Where the kernel refuses rings, or with `RING=0`, the
  supervisor starts `WORKERS` (5) processes on descriptors instead, each
  holding at most `SLOTS` (60,000). Either way each serving process binds
  `HOST:PORT` with `SO_REUSEPORT` and `TCP_NODELAY` and runs one
  single-threaded loop with its own SQLite connection.
- **HTTP/1.1 of its own** (`src/http.ts`), over `nish:net`'s `netRead` and
  `netWrite`. A request's head is parsed where it was read, in one shared
  buffer, its lines found sixteen bytes at a time by `nish/bytes`'s
  `skipJsonPlain` kernel, which stops at CR and LF. A connection's whole state
  is one 32-byte row of one array, so a request touches one cache line of it;
  only a connection with a head or body not yet whole, or with output the
  socket did not take, holds a buffer, drawn from a pool and given back. A
  response's head is written into room kept in front of its body, and the
  two leave in one `netWrite`. Readiness is level-triggered and stays armed,
  so a request costs no re-arm. Pipelined requests are served in order; one
  behind a write waits for that write's commit. An idle connection is never
  closed.
- **Passes that gather.** Each wait for events, once its first event is in,
  waits up to `BATCH_US` (2 ms) more for `BATCH_MIN` (128) events, in one
  io_uring enter (`pollWaitBatchUs`). Requests that arrive meanwhile are
  served together: fewer waits and system calls a request, and one COMMIT
  for more writes. With `BATCH_US=0` the loop instead waits `BATCH_MS` (1 ms)
  on an empty poll set after a pass of fewer than `BATCH_MIN` events. A wait answers at most
  64 events; one that came back full is taken again at once, up to
  `PASS_ROUNDS` (16) waits a pass.
- **One read transaction per pass.** A pass's first read opens a `BEGIN`
  and the pass ends it, so the pass's reads share one snapshot and one WAL
  read lock. Its cursors are opened in it, into `Cursor` objects
  made once (`Database.reopenCursor`): there is no garbage collector, and a
  new object a pass stayed allocated.
- **Posts through SQLite's B-tree cursors.** `GET /feed` takes the 20 newest
  ids from `posts_created_at_id_idx` from its first entry, which is exactly
  `(created_at DESC, id DESC)` order. Their like counts come first, as one
  walk of `likes_post_id_idx` when the ids span less than 256 (a seek each
  otherwise). Then each post is read in the feed's order and written straight
  into the answer: a post whose id is one below the last one's is the
  cursor's previous row, on the leaf the last read left, any other a seek.
  A row is copied out whole with `Cursor.record`, SQLite's record format as
  stored, and decoded by `Rec` (`src/rec.ts`): every record these tables
  hold has a one-byte header and one- or two-byte serial types, decoded into
  plain fields; any other shape goes to `nish/sqlite`'s `RowRecord`, which
  decodes it as SQLite does. Its author is a seek in `users`. The feed reads in phases: all twenty posts, then all twenty
  authors, then the JSON, so each phase's code and B-tree pages stay hot
  rather than alternating per post (1.5% less CPU a request).
  A post or author that is missing, which the reference query's JOIN would
  drop, hands the request to SPEC.md's reference query. Each cursor open
  checks the table's or index's columns against `sqlite_schema`, so a
  different schema is refused, not misread; then, or with `CURSORS=0`, the
  reads go through SQL. Every response is byte for byte the SQL path's.
- **Durable group commit.** A pass's writes go as one group after its reads:
  `BEGIN IMMEDIATE`, each post's or like's `INSERT`, one `COMMIT` (WAL,
  `synchronous=NORMAL`), and each response is sent only after that `COMMIT`
  returns (rule 6). If the group fails it is rolled back and every write in it
  answers 500. `busy_timeout` is 0: a group that finds the write lock taken
  (the checkpointer's RESTART) stays queued, and every pass tries it again.
- **Likes as a lookup and a one-row insert.** The post is looked up first,
  by a seek of the posts cursor in the pass's read transaction (or, when that
  read did not happen, by SQL inside the group's write transaction), then
  `INSERT … VALUES … ON CONFLICT DO NOTHING`. An `INSERT … SELECT` may write many rows, so SQLite gives it a
  statement journal, which inside a group copied each page the group had
  already changed.
- **Checkpoints off the request path.** The checkpointer, a process at
  `nice` `CHECKPOINT_NICE` (10), runs a PASSIVE checkpoint every
  `CHECKPOINT_MS` (2,000), which never waits for the server or makes it
  wait for a lock. The log grows until it holds `WAL_HOLD_FRAMES` frames (as
  many as fit in half the disk space free at startup, at most 8 GiB, at
  least 64 MiB). Then the serving loop holds new writes, at most
  `WAL_HOLD_MAX_MS` (400) at a time, while reads go on; the checkpointer,
  which has been syncing the database file since the log was seven eighths
  full, copies the last frames, and the next write starts the log again. A
  log that is fully copied in a quiet moment starts again by itself.
  The serving process's `wal_autocheckpoint`, a quarter above the limit, is
  only a backstop: one that fires runs inside a commit and syncs both files
  there. `WAL_HOLD_FRAMES=0` brings back the earlier design, a second
  process running RESTART checkpoints every `RESTART_FRAMES` (16,384) frames.
- **Rows straight into JSON.** Text goes from the record into the response
  through `nish/json`'s `jsonPutString`, whose runtime kernel finds the bytes
  to escape and copies the rest in blocks of 16, 8 or 4 bytes. The post
  object's keys are pre-encoded.
- **Clocks once a pass.** The Date header and every token's `exp` check read
  the pass's one wall-clock reading.
- **Tokens.** HS256 over an HMAC keyed once with `JWT_SECRET`; each signature
  copies the two keyed states. Signature, `alg` (HS256 only) and `exp`
  (required) are checked on every request, then `sub` (a positive integer
  string) and `username` (a string). base64url is decoded four characters at
  a time by table. Nothing is cached between requests.
- **Request bodies.** A full JSON tokenizer (invalid UTF-8 and trailing bytes
  are malformed; the last `body` wins, as in `JSON.parse`), trimmed with
  JavaScript's `trim()` whitespace set and counted in code points, the unit of
  the schema's `CHECK`.
- **A 64 MiB page cache** on rings (16 MiB a process on descriptors), which
  measured 2.4% less CPU a request than 16 MiB.

**Profile-guided build.** `build.sh` first builds the server instrumented
(`--pgo-generate`), makes a synthetic database with the challenge's schema
(`train/train.mjs db`: 2,000 users, 20,000 posts, 80,000 likes from a fixed
generator, with text JSON must escape), serves the load test's request mix
on loopback for 10 s (`train/train.mjs load`, tokens signed with a throwaway
secret), and builds `bin/feed` with the profile that run recorded
(`--pgo-use`); it covers the SQLite amalgamation too. The training never
opens the seed or any database but its own, and `EXIT_AFTER_MS` (0, never)
exists only so the instrumented process returns from its loop and writes
its profile. If any step fails, the server is built without a profile;
`PGO=0` skips training. Measured 4.5% less CPU a request.

Built with `--allow-panics`: since 0.44.0 Nish refuses by default any index or
arithmetic it cannot prove in range, and with the flag those sites keep the
run-time check every earlier release compiled.

No caches of responses, rows or tokens; no schema, kernel or CPU tuning. The
process only raises its own soft descriptor limit to the hard one.

Optional settings, with their defaults: `RING` (1; 0 keeps descriptors),
`CURSORS` (1; 0 reads posts through SQL), `ONE_TX` (1; 0 commits reads before
writes), `BATCH_MIN` (128), `BATCH_MS`
(1; 0 never waits), `PASS_ROUNDS` (1; extra non-blocking waits per pass), `WORKERS` (1 on rings, 5 on descriptors), `SLOTS`
(350000 on rings, 60000 on descriptors) per process, `CACHE_KIB` (65536 on
rings, 16384 on descriptors) SQLite page cache per process, `PAGE_DROP` (0;
1 drops the database file's pages from the page cache after a checkpoint
that copied the whole log), `WAL_LIMIT_KIB` (65536; -1 keeps the WAL file whole,
otherwise the size it is cut to when it starts again), `MMAP_MIB` (0),
`BATCH_US` (2000; 0 uses `BATCH_MS`),
`CHECKPOINT_MS` (2000), `WAL_HOLD_FRAMES` (the frames that fit in half the free disk space, at most 8 GiB; 0 uses the RESTART checkpointer), `WAL_DROP` (1; 0 keeps copied frames in the page cache), `WRITE_WIN_MS` (12), `RESTART_FRAMES` (16384), `AUTOCHECKPOINT` (4 × `RESTART_FRAMES`, or a quarter above `WAL_HOLD_FRAMES` when that is more),
`CHECKPOINT_NICE` (10; the checkpointer's `nice`), `CKPT_SPLIT` (1; 0 runs the
RESTART in the checkpointer), `AUTHOR_CURSORS` and `POST_CURSORS` (1; 0 reads
through one shared cursor), `STAMP` (1; 0 lets SQLite write `created_at` and
reads it back with `RETURNING`), `LIKE_SEEK` (1; 0 looks the post up by SQL),
`AUTHOR_AFTER` (0; the feeds a pass serves through the shared author cursor
before the per-position ones), `ID_SLOTS` (1; 0 keys those cursors by feed
position), `RCVBUF` (16384; 0 keeps the kernel's
default), `QUICKACK` (0; 1 leaves `TCP_QUICKACK` on), `RING_RESERVE` (327000;
pre-allocates rings for this many connections at startup, 0 disables), `TRIM_MS` (15000;
`malloc_trim(0)` interval in ms, 0 disables),
`LIFO_DEPTH` (0, no queue; queued requests past which an overloaded loop serves the
newest first), `LIFO_AGE_MS` (0, never; the oldest queued request's wait
after which it serves the newest first too), `QUEUE_AGE_MS` (8000; the wait after which the
oldest queued requests get an eighth of each pass, 0 never), `QUEUE_ALWAYS`
(0; 1 sends every pass through the queue, for tests),
`ACCEPT_MAX` (0; on descriptors, the most connections accepted a readiness event, 0 for no limit), `STATS` (0; 1 prints the
loop's and the checkpointer's counters every 10 s, the queue's length, peak and newest-first passes among them).

## Measured

Local figures, not official scores: an AMD Ryzen 9 9950X (Linux 7.3). The
server is pinned to one core with `taskset`, its SMT sibling left idle, and a
Go load generator on the other cores gives `bench/load.js`'s user model (a
feed, one of its posts, a like 15% of the time and a new post 2% of the
time, each user on its own keep-alive connection) with its think times
scaled. Loopback conntrack is off, as the box has none. CPU is the core's
busy time, and the server processes' own user and system time, divided by
the requests completed. The same harness ran
[rust-iouring-kensac](../rust-iouring-kensac) (310,000 on the leaderboard)
for reference.

300,000 connections at about 96,000 requests a second, a 5-minute hold:

| Server | Core per request | Process per request | p99 | Errors |
| --- | ---: | ---: | ---: | ---: |
| this entry, Nish 0.46.0 (the code before this version) | 10.5 µs (saturated) | 8.2 µs | 285 ms | 0 |
| this entry | 7.5–7.7 µs (72–74% of the core) | 5.2–5.4 µs | 2.5 ms | 0 |
| rust-iouring-kensac | 6.7 µs (64%) | 3.9 µs | 2.7 ms | 0 |

What took it there, measured A/B on this harness:

- Nish's io_uring runtime re-entered the ring while the kernel flagged
  pending task work, which under steady load meant about 11
  `io_uring_enter` calls a request at 150,000 connections. It now stops once
  an entry reaps fewer than 16 completions: 1.5 calls a request, and 15% less
  of the process's CPU a request there. At 300,000 connections and 96,000
  requests a second, where passes are fuller, the two measured the same.
- This server's own HTTP/1.1 in place of `nish/net/http1-server` cut cache
  misses a request by 14% and user cycles by 3–10%.
- Reading rows with `Cursor.record` and decoding them here, `jsonPutString`,
  the feed read in its own order through `previous()` and one clock read a
  pass each took 1–5% off user cycles or instructions.

All 42 checks of `test/test.sh` pass. The cursor path answers byte for byte
as the SQL path (`CURSORS=0`) does for the feed and 1,500 posts across the
seed, and 2,303 bodies with every escape JSON needs at every offset read
back as `JSON.stringify` writes them.

## Credits

Ideas taken from other submissions, each written here from the idea, not the
code:

- [fsharp-uring-delneg](../fsharp-uring-delneg): serving the newest requests
  first once a pass of backlog has built up, with a share for the oldest.
- [c-epoll-unorig-username](../c-epoll-unorig-username): one SQLite
  transaction per loop pass; a checkpoint helper process that keeps
  checkpoints off the request path; and starting more processes on the same
  port past the descriptor limit (the five-process design `RING=0` keeps).
- [rust-iouring-kensac](../rust-iouring-kensac): reading posts through
  SQLite's own B-tree cursors rather than its bytecode engine, decoding the
  record format directly; holding every connection in one io_uring process;
  holding writes while a checkpoint catches up so the WAL can start again;
  the feed's like counts (and, through SQL, its rows) as one range walk of the
  index when the ids lie close together; one send per response; a 64 MiB page
  cache; and letting a loop pass gather for about a millisecond.
- [c-iouring-moneebullah25](../c-iouring-moneebullah25): a profile-guided
  build trained on the box against a synthetic database.
- [rust-iouring-kensac](../rust-iouring-kensac) and
  [c-iouring-pavlyhalim](../c-iouring-pavlyhalim): retrying a refused
  provided-buffer registration with a nonzero reserved word, for Ubuntu's 6.8
  kernels (in Nish's runtime).

- [fsharp-uring-delneg](../fsharp-uring-delneg),
  [objc-uring-delneg](../objc-uring-delneg) and
  [cpp-io_uring-0329-at](../cpp-io_uring-0329-at): a cursor per position in
  the feed, and binding `created_at` rather than reading it back.
- [rust-iouring-kensac](../rust-iouring-kensac),
  [fsharp-uring-delneg](../fsharp-uring-delneg),
  [mojo-iouring-oh-meh](../mojo-iouring-oh-meh),
  [swift-iouring-akbashev](../swift-iouring-akbashev),
  [c-iouring-jowinjestine](../c-iouring-jowinjestine),
  [c-iouring-pavlyhalim](../c-iouring-pavlyhalim) and
  [cpp-io_uring-0329-at](../cpp-io_uring-0329-at): a checkpointer at the
  lowest priority.
- [rust-iouring-kensac](../rust-iouring-kensac),
  [c-iouring-jowinjestine](../c-iouring-jowinjestine) and
  [swift-iouring-akbashev](../swift-iouring-akbashev): a like's post found by
  a B-tree seek.
- [c-iouring-jowinjestine](../c-iouring-jowinjestine),
  [fsharp-uring-delneg](../fsharp-uring-delneg) and
  [cpp-io_uring-0329-at](../cpp-io_uring-0329-at): a 16 KiB `SO_RCVBUF` and
  disabling `TCP_QUICKACK` on the listener.
- [rust-iouring-kensac](../rust-iouring-kensac) and
  [fsharp-uring-delneg](../fsharp-uring-delneg): one io_uring wait with a
  minimum count of completions and a sub-millisecond bound.
- [cpp-io_uring-0329-at](../cpp-io_uring-0329-at),
  [objc-uring-delneg](../objc-uring-delneg),
  [rust-iouring-kensac](../rust-iouring-kensac),
  [c-iouring-jowinjestine](../c-iouring-jowinjestine),
  [swift-iouring-akbashev](../swift-iouring-akbashev) and
  [fsharp-uring-delneg](../fsharp-uring-delneg): sharing one transaction per
  pass across reads and writes (`ONE_TX`).
- [rust-iouring-kensac](../rust-iouring-kensac),
  [fsharp-uring-delneg](../fsharp-uring-delneg),
  [mojo-iouring-oh-meh](../mojo-iouring-oh-meh),
  [c-iouring-pavlyhalim](../c-iouring-pavlyhalim) and
  [cpp-io_uring-0329-at](../cpp-io_uring-0329-at): omitting the `Date`
  response header.
- [cpp-io_uring-0329-at](../cpp-io_uring-0329-at) and
  [c-iouring-jowinjestine](../c-iouring-jowinjestine): periodic
  `malloc_trim(0)` to return freed heap pages after ramp bursts.
- [rust-iouring-kensac](../rust-iouring-kensac): a minimal SQLite page cache
  (`cache_size=16`) on the checkpoint helper connections, draining kernel TCP
  receive queues into tight per-request buffers (avoiding 3–4 KiB `skb`
  buildup without inflating user-space `anon` RSS), and higher single-shot
  accept depth on ramps.
- [mojo-iouring-oh-meh](../mojo-iouring-oh-meh) and
  [cpp-io_uring-0329-at](../cpp-io_uring-0329-at): scanning the tail of the
  `posts` table B-tree for `GET /feed` when `created_at` is monotonic with
  `id` (`FEED_TAIL`).
- [mojo-iouring-oh-meh](../mojo-iouring-oh-meh),
  [rust-iouring-kensac](../rust-iouring-kensac) and
  [cpp-io_uring-0329-at](../cpp-io_uring-0329-at): passive-only WAL restart
  by briefly holding writes at a soft frame watermark while reads continue,
  letting the next normal write restart the WAL at frame 1 without a
  `RESTART` checkpoint lock (`WAL_HOLD_FRAMES`).
- [fsharp-uring-delneg](../fsharp-uring-delneg),
  [ficshscript-iouring-32bitx64bit](../ficshscript-iouring-32bitx64bit) and
  [julia-iouring_btree-amanica](../julia-iouring_btree-amanica): 20 ms write-
  window group commit (`WRITE_WIN_MS=20`) and carrying `TX_READ` across
  read-only passes while no write has committed (`KEEP_READ_MS=20`).
- [ficshscript-iouring-32bitx64bit](../ficshscript-iouring-32bitx64bit):
  coalescing sequential WAL frame header + page writes via a `sqlite3_vfs`
  wrapper over stock `unix` (implemented in Nish 0.66.0's `nish-wal` VFS), and
  compiling SQLite with `-march=x86-64-v3 -DSQLITE_DEFAULT_LOOKASIDE=512,32 -DSQLITE_TEMP_STORE=3`.
- [ficshscript-iouring-32bitx64bit](../ficshscript-iouring-32bitx64bit):
  dropping the database file's checkpointed pages from the kernel's page
  cache, `journal_size_limit=0`, and a 50 MiB page cache (the settings
  `PAGE_DROP`, `WAL_LIMIT_KIB=0` and `CACHE_KIB=51200`, off by default);
  a log that may grow to half the free disk space, at most 8 GiB, its copied
  frames dropped from the page cache; and the 12 ms write window.

[c-iouring-pavlyhalim](../c-iouring-pavlyhalim) and
[c-epoll-unorig-username](../c-epoll-unorig-username) were also built and run
under this entry's load harness, as reference points for its local figures;
no code of theirs is used. SPEC.md's reference SQL is the fallback for the
feed and the SQL path's query for a single post.
