# Rattle + io_uring + SQLite

One thread of Rattle on io_uring, with SQLite compiled into a small C shim. Direct on port 80.

| | |
|---|---|
| Language | [Rattle](https://github.com/anthropics/rattle) at commit `3237c14` (a research preview, published 2026-12-17), Rust dialect, built with `--unproved` at `-O3` where the machine allows it |
| Framework | none: hand-written HTTP/1.1, JSON, JWT and SHA-256 in Rattle |
| io_uring | liburing 2.15, built from the pinned tarball; needs Linux 6.1+ |
| SQLite | 3.54.1 amalgamation, SHA-256 pinned, compiled into `src/shim.c` with GCC 13 (`-O3 -march=native`), not patched |
| C | `src/shim.c`, 627 lines: wrappers for liburing's inline prep helpers, SQLite's file-private B-tree calls, a checkpoint thread, the code lock. No request logic |
| **Nginx or direct** | **Direct** on `HOST:PORT` (`0.0.0.0:80` on the box) |

This is the design of [mojo-iouring-oh-meh](../mojo-iouring-oh-meh) and
[fortran-iouring-oh-meh](../fortran-iouring-oh-meh) (same author), ported to the newest language
on the board: Rattle was two days old when this was written. The earlier entries asked whether
a three-month-old language and a 1957 one can hold the design the top of the leaderboard shares,
with only plumbing in C. This one asks it of a language whose compiler has no release yet. The
hot path (parsing, auth, SHA-256, JSON, record decoding, the query plans, the event loop) is
Rattle.

## The compiler is an unofficial build

Please read this before judging the entry against rule 10.

- Rattle is published as source only. Its compiler is written in Rattle and bootstraps from a
  proof assistant; upstream gives four to six hours on 12 cores with 32 GiB of memory for that.
  It cannot be built on the box, within the hour or within 2 GB.
- So `install.sh` downloads a prebuilt toolchain, as other entries do for their languages. The
  difference is who built it: **not the language's own project, but this entry's author.** It
  is the output of upstream's `bootstrap.sh` on upstream's unchanged source at the commit above,
  published with the build scripts, the notices and the checksums at
  [oh-meh/rattle-unofficial-build](https://github.com/oh-meh/rattle-unofficial-build).
  `install.sh` pins the archive's SHA-256.
- The archive holds the compiler and the standard library's crates already compiled by it (the
  server links their code). The server itself, SQLite and liburing are compiled from source on
  the box. The compiler needs AVX2, which `install.sh` checks for.
- Anyone can check it by running the three scripts there and comparing the checksum of
  `bin/rattle`. The bootstrap rebuilds the compiler with itself and requires the last two
  builds to match byte for byte, which this build did; whether a run on another machine gives
  the same bytes has not been tested.
- If a compiler built by the entrant is outside rule 10, this entry is outside it, and should
  wait until upstream publishes binaries. Nothing else here depends on that build: the
  server's source is in this folder and is compiled on the box.

Two more things follow from Rattle being what it is:

- **Nothing here is proved.** Rattle's point is verification, and this entry uses none of it.
  The source has no contracts, the build passes `--unproved`, and upstream says Rattle makes no
  guarantees for such a build. A program that calls C would have no theorem over the whole
  executable in any case. This is Rattle as a systems language and a code generator.
- Upstream says Rattle is not security audited and should not be used for deployment. This is
  a benchmark entry, not a recommendation.

## Running it

```bash
sudo bash install.sh   # build-essential from apt, the 58 MB Rattle toolchain into /opt/rattle (under a minute)
bash build.sh          # fetches + verifies SQLite and liburing, builds bin/server (about 30 s on one core)
SQLITE_PATH=... JWT_SECRET=... HOST=0.0.0.0 PORT=80 bash start.sh
```

`start.sh` runs in the foreground and reads only the SPEC.md variables (plus
`RATTLE_TABLE_OVERRIDE`, `RATTLE_NBUFS_OVERRIDE` and `RATTLE_WAL_HOLD_OVERRIDE`, test-only knobs
for forcing tiny descriptor tables, few provided buffers and early WAL holds; never set on the box).

`build.sh` compiles and runs `bin/selftest` first (SHA-256 and HMAC test vectors, token checks,
the request parser, JSON validation, the writer, record decoding) and stops if a check fails.

After building, `python3 test_batch.py` here, with the challenge seed present, drives the
server over a socket on a private copy of the database: multi-buffer posts, repeat likes, mixed
pipelines, input after a terminal request, and the committed feed after killing the server.
`RATTLE_WAL_HOLD_OVERRIDE=12 python3 test_batch.py` does the same through frequent WAL restarts.

### `-O3` on a 2 GB machine

Rattle's `-O3` reserves about 9 GiB of address space for its tables and touches about 70 MB of
it. The largest table is one block of 1,926 MiB, and a kernel with the default overcommit
setting refuses a block larger than the machine's memory plus swap. The benchmark box shows
1,967 MiB, so `-O3` should fit there by 41 MiB; a 2 GB server that shows 1,914 MiB refused it.
`build.sh` therefore tries `-O3` and, if that step fails for this or any other reason, compiles
the same code at Rattle's dev level and says so. Both builds pass everything below. In the
saturation runs the dev build used 10 to 25 % more CPU per `GET /feed` and about 7 % more per
`GET /posts/:id`.

## How Rattle does this

- **The Rust dialect.** `src/main.rt` starts with `#![dialect(Rust)]`, which the modules inherit:
  an overflow, an index out of range or an oversized shift panics, and `as` truncates. The
  source uses nothing outside that dialect, so with that one line removed and the files
  renamed to `.rs` it also compiles with rustc (edition 2024), which gave a second compiler
  to compare against (see Measurements).
- **A panic stops the server**, so arithmetic on anything a client controls is written not to
  overflow: lengths are compared before they are subtracted, numbers are parsed with a digit
  limit, SHA-256 uses `wrapping_add`, and the response writer drops a write that does not fit
  and reports it instead of indexing past its buffer.
- **C interop** is one `unsafe extern "C"` block per module, with raw pointers and integers
  only; calls that take no pointer are declared `safe fn`. The one shared struct is the
  completion record, `#[repr(C)]`. The shim never calls back.
- **Linking** goes through the system's linker once. `rattle imports` writes an object that
  names the C functions the crate calls, GCC links it with the shim and liburing into an
  ordinary executable, and `rattle link --image` adds the Rattle code to that image. libc
  starts the process. The program starts no Rattle thread; the only second thread is the
  shim's checkpointer.
- **Memory it does not own.** The connection table is `calloc`ed by the shim and viewed as a
  slice of 48-byte `#[repr(C)]` records, so untouched slots cost no memory. Received bytes are
  parsed in place in io_uring's provided buffers. Responses are written into arenas allocated
  once and reused.
- **Bounds checks stay on.** The one place they were costly at the dev level was the JSON
  writer's eight-bytes-at-a-time scan, which now checks its range once and loads the word
  with one unaligned read.

## Design

The design is the Mojo entry's as of its open PR #319, whose README has the long form and the
measurements behind each choice (the one on `main` describes the earlier merged revision). In
short:

- **One thread.** The event loop, HTTP, JWT, JSON and SQLite reads all run on one thread. A second
  C thread only runs passive WAL checkpoints, at nice 19. SQLite is built `THREADSAFE=2` for that.
- **Rings.** Accepted sockets are io_uring direct descriptors, so `LimitNOFILE=65535` caps one
  ring's table, not the server. Rings open lazily, each with `RLIMIT_NOFILE - 64` slots, up to 16.
  Flags: `SINGLE_ISSUER`, `DEFER_TASKRUN`, `TASKRUN_FLAG`, `CQSIZE`, `SUBMIT_ALL`.
- **Accept** is one-shot direct accepts (`IORING_FILE_INDEX_ALLOC`), up to 64 in flight in all
  and never more than the current ring has free slots; accepting moves to the next ring when
  one fills.
- **Receive** is multishot into provided buffers, 2,048 × 512 bytes per ring, parsed in place; the
  buffer goes back at the end of the batch. Idle connections hold no buffer. Requests that span
  receives are assembled in a per-connection buffer.
- **Send** is normally one `SEND` per response from an arena the batch writes into; if the
  kernel takes only part, the rest is sent again. Pipelined requests are answered in order, one
  send in flight per connection. Constant error responses are built once.
- **Batches form when busy.** After a pass that handled 8 or more completions, the next wait asks
  for 32 completions or 250 µs (with several rings live: a 250 µs pause after `epoll_wait`), so
  one wake-up and its `BEGIN`/`COMMIT` and submits are shared.
- **Group commit.** After a write commit, writes arriving in the next 5 ms share a transaction,
  which is committed early once a pass ends with 64 or more queued. Reads go on from committed state. A write's response is
  built only after its `COMMIT` and holds its place in the connection's response queue from the
  moment it is parsed, so a pipelined write and read are answered in request order. A failed
  commit turns the batch's writes into 500s.
- **The WAL** is kept short by restarts: past 8,192 frames the loop holds its writes until the
  checkpoint thread reports the log backfilled or a 1 s timeout passes (looked at once per
  pass), and the next write after a backfill restarts it.
- **Closing** is a `SHUTDOWN` hard-linked to the direct-descriptor `CLOSE`, issued only when
  no send is in flight. There is no idle timeout and no eviction: the server closes a
  connection after a response that ends it, when the peer closes, or when a send or receive
  fails or cannot be queued. A guard pauses accepting when `MemAvailable` drops under 160 MB
  and resumes above 256 MB.
- **The binary's code and read-only data are locked in RAM** as far as the memlock limit
  goes (`mlock`, the binary first, then shared libraries; the server logs the total and
  warns if the binary itself was only partly locked, and serves either way), so reclaim near the memory wall does not make the loop fault its
  own code back in from disk.

## SQLite

- Pragmas: `journal_mode=WAL`, `synchronous=NORMAL`, `cache_size=-32768` (32 MiB), `mmap_size=0`,
  `temp_store=MEMORY`, `wal_autocheckpoint=0`. VFS `unix-excl`, so the WAL index is in heap memory
  and a transaction takes no fcntl lock.
- **Reads walk the B-tree.** `GET /feed` is the last 20 rows of the posts tree by rowid, one range
  scan of `likes_post_id_idx` for all 20 like counts, and a rowid seek into `users` per row.
  `GET /posts/:id` is a rowid seek plus the same two lookups. The calls are SQLite's own
  (`sqlite3BtreeTableMoveto`, `IndexMoveto`, `Next`, `Previous`, `PayloadFetch`), through its
  pager, WAL and locking, inside the batch's transaction; only the bytecode engine is skipped, as
  the organizer allowed for the Lean entry. Record decoding is `src/record.rt`.
- The feed plan is only right when post ids are dense and `created_at` never decreases with id.
  The server checks both with SQL at startup, and after every insert, while that plan is in
  use, by reading the previous row back from SQLite and comparing it with the `RETURNING` values. The only thing kept between
  requests is one boolean saying which plan to use; it flips to the reference SQL query for good
  if a check ever fails. No data is remembered across requests.
- **Writes** are the reference `INSERT ... RETURNING` and `INSERT ... ON CONFLICT DO NOTHING`,
  group-committed; every 201 waits for its `COMMIT`.
- A post whose author has no `users` row is left out, as the reference query's join leaves it
  out: `GET /posts/:id` answers 404, and the first feed that meets one switches to the
  reference SQL query for good.

## Auth and HTTP

- HS256 only; `exp` required and checked against the batch's clock; `sub` must be a positive
  integer string; `username` is used as-is. HMAC-SHA256 is in `src/sha256.rt` with the key's
  inner and outer pad states hashed once at startup; a token is verified afresh on every
  request that needs one, and no result is kept.
- The parser reads the request line, `Authorization`, `Content-Length` and `Connection`; everything
  else is skipped. A head over 8 KB or a declared body over 16 KB gets a 413 and the connection
  closes (a `Content-Length` of more than 18 digits is a 400). `Transfer-Encoding` is refused with a 400. The connection closes after the response
  to `Connection: close`, and to HTTP/1.0 unless it asks for `keep-alive`; a `Connection` value
  that lists several options is not taken apart.
- JSON member names and the token's `alg` and `sub` are compared after unescaping, so
  `"bo\u0064y"` is `body`. An `exp` written with an exponent is refused. A token's three parts
  must be unpadded base64url with no stray bits in the last character.

## Measurements

All on rented x86-64 servers (AMD EPYC Genoa, Ubuntu 24.04, kernel 6.8.0-155), none on the
benchmark's hardware. The benchmark's user model has not been run against this entry at any
scale, so there is no estimate of a score here.

On a 1 vCPU / 2 GB server (1,914 MiB visible, no swap):

- `install.sh` took 6 s. From a clean folder, `build.sh` and the suite together took 32 s with
  a peak of 363 MB (GCC compiling SQLite; the Rattle steps peak at 72 MB and take under a
  second).
- `test/run.sh`: 42/42, for the dev build that this server falls back to and for the `-O3`
  build (compiled with 53 MiB of swap added for that step only, to give the kernel the benchmark
  box's 1,967 MiB limit).
- Lifecycle probes (fragmented 500-character POST, mixed pipelines, half-close, pipelined
  `Connection: close`, a POST during a forced WAL hold): all pass.
- Stall probe with exact accounting (every connection sends while the server is `SIGSTOP`ped;
  some half-close, some send a like ahead of a GET, some a POST then a `Connection: close` GET
  then trailing bytes; responses are identified by post id): 6,000 connections on one ring,
  1,000 over 16 rings of 64 slots with 16 buffers each, and 900 over 16 rings of 64 slots: all
  exact, everything answered within 0.33 s of `SIGCONT`.
- 47,582 keep-alive connections held from a second server over the network, one request on
  each, then a second on each: all answered. The process grew by 5.2 MB (about 114 bytes per
  connection) and the kernel's slab by 196 MB. With `LimitNOFILE=16448`, 48,695 connections
  spread over three rings, all answered. An earlier run of the same test at about 45,000
  connections had this entry growing by 5.1 MB and the two entries below by 8.8 MB each, with
  the same slab growth for all three.

On a 16-vCPU shared-core server:

- Malformed input: four processes for 60 s each against the `-O3` build and against the dev
  build with tiny tables and early WAL holds, sending extreme and mutated requests (number
  limits in ids, lengths and token claims; truncated and oversized heads and bodies; broken
  tokens and JSON; byte flips; everything also in pieces): about 50,700 connections, the server
  stayed up and healthy throughout.
- Saturation, server pinned to one core, `wrk` with 256 connections over loopback on other
  cores, 10 s, two or three rounds each, all built on that machine:

| | `GET /feed` req/s | `GET /posts/:id` req/s | RSS |
|---|---|---|---|
| this entry, `-O3` | 34,800 - 38,800 | 63,800 - 65,300 | 9.7 MB |
| this entry, dev level | 30,500 - 31,400 | 59,000 - 61,000 | 9.6 MB |
| the same source compiled by rustc 1.99 nightly `-O` | 37,400 - 37,700 | 65,200 - 65,900 | 9.9 MB |
| mojo-iouring-oh-meh (`main`) | 31,900 - 33,100 | 62,000 - 64,300 | 21 MB |
| fortran-iouring-oh-meh (`main`) | 25,600 - 28,000 | 63,400 - 63,700 | 18 MB |

  The cores are shared, so the spread between rounds is as wide as most of the gaps. What
  these ranges support: on the feed, Rattle's `-O3` is about level with rustc on this code and
  not slower than the two merged entries of the same design, and the dev build is about level
  with the Mojo one; on single posts all five are close (59,000 to 66,000). On the benchmark
  box most of a request's cost is the kernel's, so this says little about a score.

## Honesty notes

- This is a port, not a third design: the Mojo entry's loop, plans and recovery logic as of its
  PR #319 were translated function by function. Its C shim is reused with a `calloc` wrapper
  added, an unused logging helper removed, and three fixes: SQLite copies bound text, buffer
  hand-backs carry a tag of their own, and a ring that fails to open is torn down. The design
  is the constant; the language, its compiler and the error handling listed below changed.
- Where the Mojo original raises or carries on, this returns an error: a feed, post or like
  whose read SQLite fails is a 500 and not an empty feed, a zero count or a 404 (the health
  check answers 503), a send or receive that cannot be queued closes its connection, and
  requests are assembled up to the parser's own limits.
- The compiler is an unofficial build by this entry's author, and nothing is proved; see the
  section at the top.
- Which optimization level the box gets depends on 41 MiB of headroom in a kernel heuristic.
  Both levels were tested; only the dev level was built on a machine of the box's size without
  help.
- Nothing above 48,695 simultaneous connections has been run with this build, and the benchmark's
  user model has not been run at all. The memory wall behaviour is inherited from the design,
  not measured here.
- A read pipelined behind a write on the same connection can see the state from before that
  write, even though its response follows the write's. Reads run when parsed; writes normally
  commit at the end of a pass or within the 5 ms grouping window, later during a WAL hold. A
  client that waits for each response, as the benchmark's does, sees its acknowledged writes.
- Nothing limits how many responses one connection can have queued, so a client that pipelines
  without reading can make the server hold memory for them. The benchmark's clients read.
- A panic aborts the process. The malformed-input run above found none, and the port was read
  for arithmetic that a client could push out of range, but that is testing, not proof, in a
  language built for proof.
- Ubuntu's 6.8 kernels reject `IORING_REGISTER_PBUF_RING`, so this uses `IORING_OP_PROVIDE_BUFFERS`.
  If the kernel ever refused to take a buffer back, the loop would not notice and that ring
  would have one buffer fewer; no run here showed it.

## Layout

```
src/main.rt      event loop, rings, connection table, batches, routing
src/db.rt        transactions, feed/post plans on B-tree cursors, writes, WAL holds
src/http.rt      request parser
src/jwt.rt       base64url, HS256 verification
src/sha256.rt    SHA-256 and HMAC
src/jsonscan.rt  JSON validation, the "body" field, JWT payload fields
src/record.rt    SQLite record format
src/resp.rt      response arenas and headers
src/bytes.rt     byte helpers, the writer, JSON escaping
src/uring.rt     extern declarations for the shim's ring and libc functions
src/selftest.rt  unit checks for the leaf modules (built and run by build.sh)
src/shim.c       the C shim: liburing helpers, SQLite B-tree calls, checkpoint thread, code lock
test_batch.py    socket-level test of batches, pipelines and durability (run by hand)
```
