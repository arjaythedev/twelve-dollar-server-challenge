# Blood + io_uring + SQLite

One thread of Blood on io_uring, with SQLite compiled into a small C shim. Direct on port 80.

| | |
|---|---|
| Language | [Blood](https://github.com/anomalyco/blood) 0.0.19 (early pre-alpha, released 2026-12-22), the official release archive, SHA-256 pinned; built with `--opt 3` |
| Framework | none: hand-written HTTP/1.1, JSON and JWT; HMAC-SHA256 is Blood's `std.crypto` |
| io_uring | liburing 2.15, built from the pinned tarball; needs Linux 6.1+ |
| SQLite | 3.54.1 amalgamation, SHA-256 pinned, compiled into `src/shim.c` with GCC 13 (`-O3 -march=native`), not patched |
| C | `src/shim.c`, 632 lines: wrappers for liburing's inline prep helpers, SQLite's file-private B-tree calls, a checkpoint thread, the code lock. No request logic |
| **Nginx or direct** | **Direct** on `HOST:PORT` (`0.0.0.0:80` on the box) |

This is the design of [mojo-iouring-oh-meh](../mojo-iouring-oh-meh) and
[fortran-iouring-oh-meh](../fortran-iouring-oh-meh) (same author) in another new language, with
only plumbing in C. The hot path (parsing, auth, JSON, record decoding, the query plans, the
event loop) is Blood.

Blood's own README says it is early pre-alpha, that its ownership checker has known gaps and
that its cryptography is unaudited. This is a benchmark entry, not a recommendation.

## Running it

```bash
sudo bash install.sh   # GCC and Clang from apt, the 120 MB official Blood release into /opt/blood
bash build.sh          # fetches + verifies SQLite and liburing, runs the tests, builds bin/server
SQLITE_PATH=... JWT_SECRET=... HOST=0.0.0.0 PORT=80 bash start.sh
```

`start.sh` runs in the foreground and reads only the SPEC.md variables (plus
`FEED_TABLE_OVERRIDE`, `FEED_NBUFS_OVERRIDE` and `FEED_WAL_HOLD_OVERRIDE`, test-only knobs for
forcing tiny descriptor tables, few provided buffers and early WAL holds; never set on the box).

`build.sh` runs `blood test` first (token checks against signed vectors, the request parser, JSON
validation, the writer, record decoding) and stops if a test fails.

After building, `python3 test_batch.py` here, with the challenge seed present, drives the
server over a socket on a private copy of the database: multi-buffer posts, repeat likes, mixed
pipelines, input after a terminal request, rows on overflow pages, 3,000 requests waiting at
once, and the committed feed after killing the server. It does so twice, the second time with
16 receive buffers.
`FEED_WAL_HOLD_OVERRIDE=12 python3 test_batch.py` does the same through frequent WAL restarts.

## How Blood does this

- **Checks stay on.** An overflow, an index out of range or a broken `requires` stops the server,
  so arithmetic on anything a client controls is written not to overflow: lengths are compared
  before they are subtracted, numbers are parsed with a digit limit, and the response writer
  drops a write that does not fit and reports it.
- **Requests are ordinary slices.** The kernel receives into buffers the shim owns. Each receive
  (at most 512 bytes) is copied once into memory Blood owns and the buffer goes straight back,
  so HTTP, JSON and tokens are parsed as bounds-checked `[u8]`, and nothing is read from memory
  the kernel may write.
- **C memory goes through one type.** Blood makes no slice over memory it did not allocate.
  `Mem` in `src/bytes.blood` is an address and a length, and every read, copy and sub-range is
  checked against the length. SQLite's rows, response arenas and the per-batch scratch use it.
- **C interop** is one `extern service` in `src/shim.blood`. A function that reaches C says so
  with `needs { Shim }`, raw memory needs `std.Unsafe`, and `main` provides both. The parsers and
  the token check need neither. The shim never calls back.
- **Failures are typed.** Running out of memory is a `Fatal` that ends in `main` with a message;
  everything a request can cause is a value that becomes a response.
- **No Blood tasks or threads.** The only second thread is the shim's checkpointer.
- **What was slow.** The first version decoded rows a byte at a time, each byte with its own check,
  in functions that were not inlined; that was over a third of the server's CPU. Numbers are now
  range-checked once, one-byte varints have a short path, and counting likes reads only an index
  entry's first column.

## Design

The design is the Mojo entry's as of its open PR #319, whose README has the long form and the
measurements behind each choice (the one on `main` describes the earlier merged revision). In
short:

- **One thread.** The event loop, HTTP, JWT, JSON and SQLite reads all run on one thread. A second
  C thread only runs passive WAL checkpoints, at nice 19. SQLite is built `THREADSAFE=2` for that.
- **Rings.** Accepted sockets are io_uring direct descriptors, so `LimitNOFILE=65535` caps one
  ring's table, not the server. Rings open lazily, each with `RLIMIT_NOFILE - 64` slots, up to 16.
  Flags: `SINGLE_ISSUER`, `DEFER_TASKRUN`, `TASKRUN_FLAG`, `CQSIZE`, `SUBMIT_ALL`,
  `CLAMP`.
- **Accept** is one-shot direct accepts (`IORING_FILE_INDEX_ALLOC`), up to 64 in flight in all
  and never more than the current ring has free slots; accepting moves to the next ring when
  one fills.
- **Connections** take 40 bytes each in a per-ring table that grows with the highest slot in use.
- **Receive** is multishot into provided buffers, 2,048 × 512 bytes per ring. Idle connections
  hold no buffer. Requests that span receives are assembled in a per-connection buffer.
- **A backlog waits in the server, not in its sockets.** An unread request costs about 4 KB of
  kernel memory in its socket and 512 bytes in a receive buffer. When a receive finds no buffer,
  its ring hands the kernel 10,240 spare ones (5 MB) until two seconds after the last such miss;
  before that their pages are never touched. A pass handles at most 1,024 receives per ring, and
  the rest wait in arrival order while finished sends, closes and accepts go ahead of them.
  Receives that found no buffer are armed again oldest first, no more per pass than buffers were
  handed back (or 256). The first revision armed all of them each pass, and most failed again.
- **Send** is normally one `SEND` per response from an arena the batch writes into; if the
  kernel takes only part, the rest is sent again. Pipelined requests are answered in order, one
  send in flight per connection. Constant error responses are built once.
- **Batches form when busy.** After a pass that handled 8 or more completions, the next wait asks
  for 32 completions or 250 µs (with several rings live: a 250 µs pause after `epoll_wait`), so
  one wake-up and its `BEGIN`/`COMMIT` and submits are shared.
- **Group commit.** After a write commit, writes arriving in the next 5 ms share a transaction,
  which is committed early once a pass ends with 64 or more queued. Reads go on from committed
  state. A write's response is built only after its `COMMIT` and holds its place in the
  connection's response queue from the moment it is parsed, so a pipelined write and read are
  answered in request order. A failed commit turns the batch's writes into 500s.
- **The WAL** is kept short by restarts: past 8,192 frames the loop holds its writes until the
  checkpoint thread reports the log backfilled or a 1 s timeout passes (looked at once per
  pass), and the next write after a backfill restarts it. If the log still reaches 16,384 frames,
  the loop truncates it itself, which waits for the disk.
- **Closing** is a `SHUTDOWN` hard-linked to the direct-descriptor `CLOSE`, issued only when
  no send is in flight. There is no idle timeout and no eviction: the server closes a
  connection after a response that ends it, when the peer closes, or when a send or receive
  fails or cannot be queued. A guard pauses accepting when `MemAvailable` drops under 160 MB
  and resumes above 256 MB.
- **The binary's code and read-only data are locked in RAM** as far as the memlock limit goes
  (`mlock`, the binary first, then shared libraries; the server logs the total), so reclaim near
  the memory wall does not make the loop fault its own code back in from disk.

## SQLite

- Pragmas: `journal_mode=WAL`, `synchronous=NORMAL`, `cache_size=-32768` (32 MiB), `mmap_size=0`,
  `temp_store=MEMORY`, `wal_autocheckpoint=0`. VFS `unix-excl`, so the WAL index is in heap memory
  and a transaction takes no fcntl lock.
- **Reads walk the B-tree.** `GET /feed` is the last 20 rows of the posts tree by rowid, one range
  scan of `likes_post_id_idx` for all 20 like counts, and a rowid seek into `users` per row.
  `GET /posts/:id` is a rowid seek plus the same two lookups. The calls are SQLite's own
  (`sqlite3BtreeTableMoveto`, `IndexMoveto`, `Next`, `Previous`, `PayloadFetch`), through its
  pager, WAL and locking, inside the batch's transaction; only the bytecode engine is skipped, as
  the organizer allowed for the Lean entry. Record decoding is `src/record.blood`.
- The feed plan is only right when post ids are dense and `created_at` never decreases with id.
  The server checks both with SQL at startup, and after every insert, while that plan is in
  use, by reading the previous row back from SQLite and comparing it with the `RETURNING` values.
  The only thing kept between requests is one boolean saying which plan to use; it flips to the
  reference SQL query for good if a check ever fails. No data is remembered across requests.
- **Writes** are the reference `INSERT ... RETURNING` and `INSERT ... ON CONFLICT DO NOTHING`,
  group-committed; every 201 waits for its `COMMIT`.
- A post whose author has no `users` row is left out, as the reference query's join leaves it
  out: `GET /posts/:id` answers 404, and the first feed that meets one switches to the
  reference SQL query for good.

## Auth and HTTP

- HS256 only; `exp` required and checked against the batch's clock; `sub` must be a positive
  integer string; `username` is used as-is. The key's inner and outer pad states are hashed once
  at startup and copied for each token; a token is verified afresh on every request that needs
  one, and no result is kept.
- The parser reads the request line, `Authorization`, `Content-Length` and `Connection`; everything
  else is skipped. A head over 8 KB or a declared body over 16 KB gets a 413 and the connection
  closes (a `Content-Length` of more than 18 digits is a 400). `Transfer-Encoding` is refused with
  a 400. The connection closes after the response to `Connection: close`, and to HTTP/1.0 unless
  it asks for `keep-alive`; a `Connection` value that lists several options is not taken apart.
- JSON member names and the token's `alg` and `sub` are compared after unescaping, so
  `"bo\u0064y"` is `body`. A request body that is not valid UTF-8 is malformed JSON. An `exp`
  written with an exponent is refused. A token's three parts must be unpadded base64url with no
  stray bits in the last character.

## Measurements

None of this was measured on the benchmark's own hardware, so there is no estimate of a score here.
The first revision, before backlogs waited in the server (#645), scored 270,000 there. The probes
and load generators behind these numbers are not part of this folder.

The first revision on x86-64 (this one has not run there outside CI): rented servers with one
shared Intel vCPU, 1,967 MB and no swap (Ubuntu 24.04), with nine separate load generators running
the benchmark's user model in Python over real connections.

- `install.sh` on a clean machine: 36 s. `build.sh`: 74 s with its downloads, peak 492 MiB.
  `test/run.sh`: 42/42.
- 220,000 users at normal pace, a 60 s ramp and 120 s hold, three runs alternating with the Mojo
  entry of PR #319: no errors in any run; p99 270, 459 and 367 ms here, 77, 1,004 and 2,769 ms for
  Mojo. CPU per request was about the same for both.
- 310,000 users at 60% of normal pace, a 90 s ramp and 300 s hold: 7.0 million requests, no errors,
  p95 12 ms, p99 54 ms, process memory at most 66 MB.
- 310,000 users at normal pace: every run failed, four of this entry and four of Mojo. These
  machines ran out of CPU, requests queued up, and in seven of the eight runs memory then ran out.
- The stall probe and a 40 s malformed-input run described below also passed here.

In a 4-vCPU arm64 virtual machine (Ubuntu 24.04); the clean build, the idle connections and the
comparison with the Mojo entry are the first revision's:

- Clean `build.sh` held to one CPU and 1,900 MB without swap: 18 to 34 s, peak 363 to 384 MB (GCC
  compiling SQLite; the Blood steps peak lower).
- `test/run.sh`: 42/42.
- A backlog against the first revision, server on one core, 80,000 connections that always have a
  request waiting, three runs each: 53 to 74 MB of socket memory against 274 to 281, 62 to 63 MB
  of process memory against 43 to 47, 5.2 to 5.7 µs of CPU per request against 5.7 to 6.5.
- Overload against the first revision, four runs each: 120,000 connections, 45,000 requests/s for
  14 s, the server held to 20% of one core and 555 MB for the process and its sockets. The first
  revision was killed for memory after 3 or 4 s every time. This one lasted the 14 s every time.
  In two runs the clients then waited: every request was answered, and it had caught up after 5 s.
  In the other two they all hung up at once, and it was killed for memory too.
- Normal load against the first revision, eight alternating runs each: with 512 connections and
  no pauses 5.46 µs of CPU per request against 5.44; at 30,000 requests/s over 4,000 connections
  12.7 against 13.4 on one ring and 13.7 against 13.3 on five, both within the runs' spread.
- Lifecycle probes (fragmented 500-character POST, mixed pipelines, half-close, pipelined
  `Connection: close`, a POST during a forced WAL hold): all pass.
- Stall probe with exact accounting (every connection sends while the server is `SIGSTOP`ped;
  some half-close, some send a like ahead of a GET, some a POST then a `Connection: close` GET
  then trailing bytes; responses are identified by post id): 6,000 connections on one ring,
  6,000 with 16 buffers, 1,000 over 16 rings of 64 slots with 16 buffers each, and 900 over 16
  rings of 64 slots: all exact.
- 24,000 idle keep-alive connections over loopback: all answered, twice; the process grew from
  5.0 to 9.0 MB on one ring and to 12 MB over three.
- Malformed input: two servers (one with tiny tables and early WAL holds) for 45 s, sending
  extreme and mutated requests, whole and in pieces, weighted half towards nearly valid posts and
  likes: 15,200 connections and 319 posts created; both servers stayed up and both databases
  passed `integrity_check`.
- Saturation with the benchmark's mix of requests, server pinned to one core, 512 connections
  over loopback, alternating with the Mojo entry of PR #319 on the same machine: 5.1 to 5.2 µs of
  CPU per request against 5.6 to 5.7 for Mojo (192,000 to 193,000 requests/s against 175,000 to
  177,000).

## Honesty notes

- This is a port, not a new design: the Mojo entry's loop, plans and recovery logic as of its PR
  #319. The C shim is that entry's with small changes and one fix: a reopened cursor no longer
  keeps a freed list of overflow pages, which crashed the server on rows longer than a page.
- Where the Mojo original raises or carries on, this returns an error: a feed, post or like
  whose read SQLite fails is a 500 and not an empty feed, a zero count or a 404 (the health
  check answers 503), and a send or receive that cannot be queued closes its connection.
- A read pipelined behind a write on the same connection can see the state from before that
  write, even though its response follows the write's. Reads run when parsed; writes normally
  commit at the end of a pass or within the 5 ms grouping window, later during a WAL hold. A
  client that waits for each response, as the benchmark's does, sees its acknowledged writes.
- Nothing limits how many responses one connection can have queued, so a client that pipelines
  without reading can make the server hold memory for them. The benchmark's clients read.
- A failed check stops the process. The malformed-input runs above found none, and the port was
  read for arithmetic that a client could push out of range, but that is testing, not proof.
- If the kernel ever refused to take a receive buffer back, the loop would not notice and that
  ring would have one buffer fewer; no run here showed it.

## Layout

```
package.blood           the package: entry point, C symbols, the libraries it links
src/main.blood          environment, startup
src/server.blood        event loop, rings, connection table, batches, routing
src/db.blood            transactions, feed/post plans on B-tree cursors, writes, WAL holds
src/http.blood          request parser
src/jwt.blood           base64url, HS256 verification
src/jsonscan.blood      JSON validation, the "body" field, JWT payload fields
src/record.blood        SQLite record format
src/resp.blood          response arenas and headers
src/bytes.blood         byte helpers, checked C memory, the writer, JSON escaping
src/shim.blood          the C shim's declarations
src/feed_tests.blood    unit tests (run by build.sh)
src/shim.c              liburing helpers, SQLite B-tree calls, checkpoint thread, code lock
test_batch.py           socket-level test of batches, pipelines and durability (run by hand)
```
