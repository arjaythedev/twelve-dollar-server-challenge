# c-epoll-festoinc

A single-threaded `epoll` + SQLite implementation of the $12 Server Challenge API.

| | |
|---|---|
| **Language / compiler** | C (GCC 13/14, `-O3 -march=native -fno-plt -fno-semantic-interposition`, PGO) |
| **Framework** | none: hand-written HTTP/1.1, JSON, JWT (HS256), base64url |
| **SQLite** | 3.54.1 amalgamation, included in the server translation unit (`SQLITE_THREADSAFE=0`) |
| **Reads** | fixed plans on SQLite's own B-tree cursors (`sqlite3Btree*`), prepared SQL fallback |
| **Other dependencies** | none (SHA-256/HMAC and JSON are in `server.c`); PGO falls back to a plain build if the seed is absent |
| **Nginx or direct** | **Direct** on `HOST:PORT` (`0.0.0.0:80` on the challenge box) |
| **Tests** | 42/42 pass with `bash test/run.sh submissions/c-epoll-festoinc` |

## Running it

```bash
sudo bash install.sh          # apt: build-essential, curl, unzip
bash build.sh                 # downloads pinned SQLite, builds bin/server
SQLITE_PATH=/path/feed.db JWT_SECRET=twelve-dollar-challenge \
  HOST=0.0.0.0 PORT=80 bash start.sh
```

Configuration is exactly the challenge contract:

| Variable | Default | Notes |
|---|---|---|
| `SQLITE_PATH` | `feed.db` | the fresh copy of `seed/feed.db` |
| `JWT_SECRET` | `twelve-dollar-challenge` | HS256 key |
| `HOST` / `PORT` | `127.0.0.1` / `3000` | `0.0.0.0` / `80` when serving direct |
| `WORKERS` | 3 direct, 1 on loopback | worker processes sharing the port with `SO_REUSEPORT` |
| `SCHED_BATCH` | unset | opt in to `SCHED_BATCH` for workers (throughput, not tail latency) |
| `STATS` | unset | log per-worker pass/request/fast-path counters once a second |
| `DEBUG_CKPT` | unset | set to 1 to log WAL checkpoint stats |

`WORKERS` matters because the challenge gives each process `LimitNOFILE=65535`.
One process can hold ~65k keep-alive connections. When serving direct, the
default is three workers; when running behind Nginx (which keeps only 64
connections) the default is one worker. The #578 official run held 209,000 with
three workers but had 0.70% connect timeouts, and 220,000 failed the hold on
1.31% timeouts. Each worker therefore creates **four `SO_REUSEPORT` listeners**
(12 accept queues with three workers, ~49k aggregate backlog) so a busy worker
cannot fill one 4,096-deep queue during the ramp. A fourth process was tested
and raised CPU/request from 38 to 41 µs, so the default stays at three.

## Design

- **One event loop per worker process.** The challenge box has one vCPU; each
  worker is a single thread with one `epoll` loop. Workers use the default
  scheduler: `SCHED_BATCH` is opt-in (`SCHED_BATCH=1`) because it trades tail
  latency for throughput, and the score is p95/p99. Every query is an indexed
  lookup that takes microseconds, so SQLite is called inline on the loop.
- **Bounded work per turn.** A worker handles at most 512 epoll events and at
  most 256 accepts per pass. That keeps one worker from owning the CPU for a
  long batch; the checkpoint helper and the other workers get a turn. A 1 ms
  yield every 200 ms guarantees the low-priority checkpoint process can run even
  under continuous load.
- **Four listeners per worker.** Each worker creates four `SO_REUSEPORT`
  listeners and adds all of them to its epoll set. The aggregate accept backlog
  is what rides out a connection ramp; one 4,096-deep queue per worker is easy
  to fill while that worker is busy.
- **Batched transactions.** Reads share one SQLite read transaction for up to
  1 ms of event-loop passes, so the sparse official workload does not pay a
  `BEGIN`/`COMMIT` per request. A write ends the read transaction and opens one
  `BEGIN IMMEDIATE`; consecutive writes share it, and the response is still
  held until the commit in `flush_batch()` or before the next read. A shared
  write generation restarts the read snapshot if another worker commits, so a
  read after a write still sees the write immediately (the 42 tests enforce
  this).
- **Hand-written HTTP/1.1** with keep-alive and pipelined requests. Idle
  connections own no user-space buffers: there is one shared 64 KB read buffer,
  and a connection only gets its own buffer while it holds a partial request or a
  response the socket could not take yet. This is what lets a process hold tens
  of thousands of keep-alive clients in a 2 GB box.
- **B-tree read fast path.** The amalgamation is `#include`d in `server.c`, so
  SQLite's internal B-tree cursor API is visible. `/feed` and `GET /posts/:id`
  run fixed plans directly on those cursors: scan
  `posts_created_at_id_idx` for the newest ids, walk the `posts` table backwards
  when the ids are consecutive, seek `users` by rowid, and count likes with one
  range scan of `likes_post_id_idx`. Every page is still read through SQLite's
  pager/WAL/page cache inside a read transaction (rule 5); only the SQL bytecode
  interpreter is skipped. Any surprise (overflowing record, missing row, a wide
  id span, unexpected schema) falls back to the prepared SQL statement, so the
  fast path cannot change semantics.
- **Prepared statements for writes and fallback**, with
  `SQLITE_PREPARE_PERSISTENT`. WAL + `synchronous=NORMAL`, `mmap_size=0`, and
  an 8 MB page cache per worker. With mmap, every page fetch also pays a
  WAL-index lookup and SQLite cannot keep the parsed B-tree header; the page
  cache is the better trade at this working-set size.
- **Durable writes before the response.** Writes share one `BEGIN IMMEDIATE`
  transaction until the next read request or the end of the pass; the 201/200
  response is queued but not sent until that commit returns. A transient
  `SQLITE_BUSY`/`SQLITE_LOCKED` is retried (both `BEGIN` and `COMMIT`, and the
  write statement) with a 1 s deadline instead of becoming a 500. The 500s seen
  in the first benchmark were write-lock waits, not logic errors.
- **Checkpoints off the request path, in two phases.** A helper process forked
  before the database is opened runs `wal_checkpoint(PASSIVE)` at nice 10 and
  adapts its sleep to the log size. When the log reaches 4,096 frames it asks
  the workers to pause (a bounded 300 ms hold; reads and writes both stop for
  this short reset), waits for active transactions to drain, and runs
  `RESTART` to reset the log. Phase 1 copied the bulk while requests were
  running, so the hold only copies the delta; without it, continuous readers
  keep PASSIVE from ever resetting the log. The serving processes keep
  `wal_autocheckpoint=0`; the helper is restarted by the first worker if it
  dies, so the WAL cannot grow without a bound.
- **No caching across requests (rule 5).** Every request runs its SQL and every
  token's HMAC is computed and compared. The only precomputed value is the
  HMAC key schedule derived from `JWT_SECRET`; it does not depend on a request.
- **Fast response path.** Responses are built into a 16 MB arena, HTTP headers
  are formatted without `printf`, and JSON strings take an SSE2 fast path that
  `memcpy`s the common no-escape case.

## Correctness details

- Auth is checked before the post id on `/posts/:id/like`, as specified.
- JWT: exactly three base64url parts, HS256 only, signature verified with
  HMAC-SHA256, `exp` checked, then `sub` must be a positive integer string and
  `username` must be a string.
- JSON request bodies are parsed with a small recursive-descent parser (escapes,
  `\uXXXX` and surrogate pairs included), trimmed, and length-checked by UTF-8
  code points.
- `created_at` is returned exactly as stored; SQLite's column default supplies
  the new value.
- The golden feed/post response bytes match `test/golden/*.json` exactly.

## Local benchmark notes

Measured on a 4-vCPU Xeon Silver 4314 development machine with the server pinned
to one CPU (`taskset -c 0`) and k6 on the other three. These are not the
challenge box's numbers, but they are useful for tuning:

The included `bench_c.c` is a small epoll load generator that follows the same
mix without think time, so it can actually saturate the server (k6 on three
cores tops out around 10–13k req/s and becomes the bottleneck). With the server
pinned to **one** CPU and `bench_c` on the other three:

| Workload | Request rate | µs/req (measured CPU) | p99 |
|---|---:|---:|---:|
| mixed, 1 worker, 200 connections | **48–56k req/s** | 17–20 | 9–12 ms |
| mixed, 3 workers, 200 connections | **48–52k req/s** | 18–20 | 9–13 ms |
| mixed, 3 workers, 5,000 connections | **42–49k req/s** | 21–24 | 158–203 ms |
| mixed, 4 workers, 5,000 connections | **~42k req/s** | ~24 | ~200 ms |

The 5,000-connection rows use `LIKE_RANDOM=1`, so most likes are first-time
inserts (a harsher write mix than the official user model). The 200-connection
rows are closer to a saturated CPU test. The dev box was shared (load average
3–5 on 4 vCPUs) during these runs, so the ranges are wide. PGO measured about
5–10% lower µs/req on the single-worker runs; the 3-worker runs were within the
box noise.

The WAL file grows to roughly 30–64 MB and is reused; `nlog` stays in the
hundreds/thousands after checkpoints. The helper adapts to the log size and is
restarted if it dies. At the challenge's user model (~2.2 requests per iteration
and ~20 s of think time), 30k req/s is roughly 300k users.

For comparison, before the B-tree fast path the same machine did ~10–13k req/s
at 40–70 µs/req. The fast path cut `/feed` from ~73 to ~42 µs and the mixed
load from ~44 to ~26 µs per request.

The development box is shared (load average 3–5 on 4 vCPUs), so repeated runs
vary by more than 20%. A dedicated 1-vCPU benchmark box should be steadier than
this.

## Deploying on a 2 GB VPS

See [`deploy/README.md`](deploy/README.md) for a step-by-step systemd deployment
and a k6 load-test recipe. The short version:

```bash
# build and install the service (as root, once)
sudo bash install.sh
bash build.sh
sudo useradd --system --home /opt/feed --shell /usr/sbin/nologin deploy || true
sudo mkdir -p /opt/feed/bin
sudo cp bin/server /opt/feed/bin/
sudo cp ../../seed/feed.db /opt/feed/feed.db
sudo cp deploy/feed-server.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now feed-server
```

## What is next

This revision fixes the 500s and the tail-latency knobs. The remaining gap to
the 250k+ entries is CPU per request and the 65,535-descriptor per-process cap:

1. **One process + io_uring direct descriptors.** This is the remaining
   architectural step: 4–8 rings of 65k descriptors, multishot accept/recv with
   provided buffers, and one thread. It removes the per-process fd cap and the
   three-process context switching, and it batches recv/send/accept syscalls
   that the sparse official workload otherwise pays per request.
2. **Socket buffer caps.** Measure `ss -m` at 150k+ connections; cap
   `SO_RCVBUF`/`SO_SNDBUF` if kernel socket memory is the 2 GB ceiling.
3. **Feed inner-loop work.** The feed is still the most expensive endpoint
   (~23 µs local vs ~12 µs for health/post). The B-tree cursors are now reused
   inside a read transaction; the next step is reducing the 20 post/user lookups
   and the likes range scan.
