# ISPC + io_uring + SQLite

One thread of ISPC on io_uring, with SQLite compiled into a small C shim. Direct on port 80.

| | |
|---|---|
| Language | [ISPC](https://github.com/ispc/ispc) 1.32.0, Intel's compiler for a C dialect whose functions run on a gang of vector lanes; the official release archive, SHA-256 pinned; built with `-O3 --target=avx2-i8x32` |
| Framework | none: hand-written HTTP/1.1, JSON, JWT and SHA-256 |
| io_uring | liburing 2.15, built from the pinned tarball; needs Linux 6.1+ |
| SQLite | 3.54.1 amalgamation, SHA-256 pinned, compiled into `src/shim.c` with GCC 13 (`-O3 -march=native`), not patched |
| C | `src/shim.c`: wrappers for liburing's inline prep helpers, SQLite's file-private B-tree calls, a checkpoint thread, the code lock, and the text constants. No request logic |
| **Nginx or direct** | **Direct** on `HOST:PORT` (`0.0.0.0:80` on the box) |

ISPC is made for numeric kernels called from C or C++. Here it is the whole server, `main` included.

## Running it

```bash
sudo bash install.sh   # GCC from apt, the 120 MB official ISPC release into /opt/ispc
bash build.sh          # fetches + verifies SQLite and liburing, runs the tests, builds bin/server
SQLITE_PATH=... JWT_SECRET=... HOST=0.0.0.0 PORT=80 bash start.sh
```

`start.sh` runs in the foreground and reads only the SPEC.md variables (plus
`FEED_TABLE_OVERRIDE`, `FEED_NBUFS_OVERRIDE` and `FEED_WAL_HOLD_OVERRIDE`, test-only knobs for
forcing tiny descriptor tables, few provided buffers and early WAL holds; never set on the box).

`build.sh` runs `build/tests` first (SHA-256 and signed token vectors, the request parser, JSON
validation, the writer with an escape in every lane, record decoding, number formatting) and
stops if a check fails.

After building, `python3 test_batch.py` here, with the challenge seed present, drives the server
over a socket on a private copy of the database: multi-buffer posts, repeat likes, mixed
pipelines, input after a terminal request, rows on overflow pages, like counts that span many
index pages, small and odd databases compared with the reference query, 3,000 requests waiting
at once, and the committed feed after killing the server. It does so twice, the second time with
16 receive buffers. `FEED_WAL_HOLD_OVERRIDE=12 python3 test_batch.py` does the same through
frequent WAL restarts.

## What runs in lanes

A gang is 32 lanes of a byte on x86-64. Most of a server is one thing at a time (`uniform` in
ISPC), and SQLite is read row by row. These parts are not:

- **Counting likes** (`count_leaf` in `src/db.isph`). The likes of the 20 newest posts are the
  last entries of `likes_post_id_idx`. A gang decodes 32 entries of a leaf page at once; they are
  in order, so each post's likes are a run, and only the runs' ends are looked at one by one. It
  matters most when the newest posts are well liked. Under the benchmark's user model they hardly
  are, since a user likes a post 6 to 15 seconds after seeing it, when it has left the feed.
- **The feed's numbers** (`to_digits` in `src/feed.isph`). The 20 ids and 20 like counts are all
  known before the first row is read, and become decimal digits together.
- **Strings** (`copy_clean` in `src/bytes.isph`) are copied and checked for characters JSON must
  escape in the same pass, 32 bytes at a time. Only a string that has one is copied again slowly.
- **Searching** (`find`, `same`, `valid_utf8`): line ends, separators, paths, and the UTF-8 check
  of a posted body.

What ISPC asked for, in case someone else tries this:

- Every function here is `unmasked`. ISPC otherwise has to assume that some lanes are off, and
  turns each vector load and store into a branch per lane; the first version of the feed was
  slower than the scalar one for that reason.
- There are no string or character constants, so the text lives in `src/text.h`, which C compiles
  and ISPC declares.
- For a target with byte lanes a number has the smallest type that holds it, and enums are
  unsigned. Both can bite: the tests cover the places where they did.

## Design

The server is the design of [mojo-iouring-oh-meh](../mojo-iouring-oh-meh),
[fortran-iouring-oh-meh](../fortran-iouring-oh-meh) and [blood-iouring-oh-meh](../blood-iouring-oh-meh)
(same author), and `src/shim.c` started as the last one's. In short:

- **One thread.** The event loop, HTTP, JWT, JSON and SQLite reads all run on one thread. A second
  C thread only runs passive WAL checkpoints, at nice 19. SQLite is built `THREADSAFE=2` for that.
- **Rings.** Accepted sockets are io_uring direct descriptors, so `LimitNOFILE=65535` caps one
  ring's table, not the server. Rings open lazily, each with `RLIMIT_NOFILE - 64` slots, up to 16.
- **Accept** is one-shot direct accepts, up to 1,024 in flight and never more than the current
  ring has free slots; accepting moves to the next ring when one fills.
- **Connections** take 40 bytes each in a per-ring table whose pages are touched as slots are used.
- **Receive** is multishot into provided buffers, 2,048 × 512 bytes per ring. Idle connections
  hold no buffer. A request is parsed where it was received; one that spans receives is assembled
  in a buffer of its own.
- **A backlog waits in the server, not in its sockets.** When a receive finds no buffer, its ring
  hands the kernel 10,240 spare ones until two seconds after the last such miss. A pass handles at
  most 1,024 receives per ring, and the rest wait in arrival order while finished sends, closes
  and accepts go ahead of them.
- **Send** is one `SEND` per response from an arena the batch writes into. Pipelined requests are
  answered in order, one send in flight per connection.
- **Batches form when busy.** After a pass that handled 8 or more completions, the next wait asks
  for 32 completions or 250 µs, so one wake-up and its transaction and submits are shared.
- **Group commit.** After a write commit, writes arriving in the next 5 ms share a transaction,
  which is committed early once 64 are queued. A write's response is built only after its `COMMIT`.
- **The WAL** is kept short by restarts: past 8,192 frames the loop holds its writes until the
  checkpoint thread reports the log backfilled or 1 s passes, and the next write restarts it. If
  the log still reaches 16,384 frames, the loop truncates it itself.
- **Closing** is a `SHUTDOWN` hard-linked to the `CLOSE`, issued only when no send is in flight.
  Accepting pauses when `MemAvailable` drops under 160 MB and resumes above 256 MB.
- **The binary's code and read-only data are locked in RAM** as far as the memlock limit goes.

## SQLite

- Pragmas: `journal_mode=WAL`, `synchronous=NORMAL`, `cache_size=-32768` (32 MiB), `mmap_size=0`,
  `temp_store=MEMORY`, `wal_autocheckpoint=0`. VFS `unix-excl`.
- **Reads walk the B-tree** with SQLite's own cursor calls (`sqlite3BtreeLast`, `Previous`,
  `TableMoveto`, `IndexMoveto`, `PayloadFetch`), through its pager, WAL and locking, inside the
  batch's transaction; only the bytecode engine is skipped. `GET /feed` is the last 20 rows of the
  posts tree, their likes, and a rowid seek into `users` per row. `GET /posts/:id` is a rowid seek
  plus the same two lookups.
- **Index leaf pages are read in place, and SQLite's cursor is never written.** Counting likes
  asks SQLite for the cursor's page and position and reads that page's cells. Between pages the
  cursor moves by SQLite's own seek and step. A cell of a form the vector code does not expect is
  read through the cursor by itself.
- The feed plan is only right when post ids are dense and `created_at` never decreases with id.
  The server checks both with SQL at startup, and after every insert by reading the previous row
  back from SQLite. The only thing kept between requests is one boolean saying which plan to use;
  it flips to the reference SQL query for good if a check ever fails. A feed that is not 20 posts
  with an author each is answered by that query too. No data is remembered across requests.
- **Writes** are the reference `INSERT ... RETURNING` and `INSERT ... ON CONFLICT DO NOTHING`,
  group-committed; every 201 waits for its `COMMIT`.

## Auth and HTTP

- HS256 only; `exp` required and checked against the batch's clock; `sub` must be a positive
  integer string; `username` is used as-is. The key's inner and outer pad states are hashed once
  at startup and copied for each token; a token is verified afresh on every request that needs
  one, and no result is kept.
- The parser reads the request line, `Authorization`, `Content-Length` and `Connection`; everything
  else is skipped. A head over 8 KB or a declared body over 16 KB gets a 413 and the connection
  closes. `Transfer-Encoding` is refused with a 400. The connection closes after the response to
  `Connection: close`, and to HTTP/1.0 unless it asks for `keep-alive`.
- JSON member names and the token's `alg` and `sub` are compared after unescaping. A request body
  that is not valid UTF-8 is malformed JSON. An `exp` written with an exponent is refused. A
  token's three parts must be unpadded base64url with no stray bits in the last character.

## Measurements

None of this was measured on the benchmark's own hardware, so there is no estimate of a score
here. The load generator and the comparison script are not part of this folder.

On x86-64: a rented server held to one Intel vCPU (Xeon Platinum 8168) and 1,977 MB, with no swap
(Ubuntu 24.04), and nine separate machines running the benchmark's user model in Python over real
connections. Every run has a 60 s ramp and a fresh process and database. Percentiles are of the
hold, without its first 10 s.

| Users | Hold | Requests/s | p95 | p99 | Failed requests | |
|---|---|---|---|---|---|---|
| 300,000 | 5 min | 31,738 | 7 ms | 22 ms | 0 | 10.6 million requests |
| 310,000 | 5 min | 32,794 | 9 ms | 22 ms | 0 | |
| 310,000 | 5 min | | | | | killed for lack of memory after 159 s, see below |
| 330,000 | 70 s | 33,375 | 1,384 ms | 1,987 ms | 0 | too slow: the CPU is full |

- In the failed run Ubuntu's firmware updater (`fwupd-refresh`) started 146 s in, on the only CPU.
  Requests queued up, memory ran out 13 s later and the kernel killed the server. The two runs
  that held were made afterwards, with that timer masked. This close to the limit, a few seconds
  without enough CPU are fatal.
- An almost identical earlier build and the Blood entry (PR #645) each ran once at 300,000 users
  with a 60 s hold. Both held, and CPU per request was the same: 27.4 µs here and 27.2 there, for
  the whole machine. A profile shows about four fifths of the time in the kernel and 12% in this
  program, so what the lanes save hardly shows in the total.
- `install.sh`: 19 s. A clean `build.sh`: 48 s with its downloads, 5,303 unit checks.
  `test/run.sh`: 42/42. `test_batch.py`: 10/10, and again with `FEED_WAL_HOLD_OVERRIDE=12`.

Compared with the Blood entry, which checks bounds and overflows: the same random requests (valid,
malformed, pipelined, cut in pieces) went to both servers, each on its own copy of the database,
and every reply was compared byte for byte. Two known differences were left out: a read pipelined
behind a write, which may be answered from before or after that write, and a request with two
different `Content-Length` headers, which this server refuses. Over 22,202 connections no reply
differed, and the databases ended up equal and passed `integrity_check`.

In a 4-vCPU arm64 virtual machine, with 16 lanes: `test/run.sh` 42/42 and `test_batch.py` 10/10,
also with 700-slot descriptor tables, which spread its connections over several rings.

## Honesty notes

- The event loop and recovery logic are a port. What is new here is the language and the parts
  that run in lanes.
- ISPC checks no bounds and no overflow. Lengths are compared before they are used, the writer
  drops what does not fit and reports it, and vector loads reach at most 64 bytes past a buffer,
  which every buffer has room for; SQLite's memory is read a vector at a time only within a page
  of memory. The comparison with the Blood entry above, which does check, is testing, not proof.
- The SHA-256 is plain FIPS 180-4 code of this entry's own. The signature is compared without an
  early exit, but nothing else was done against timing attacks.
- A read pipelined behind a write on the same connection can see the state from before that
  write, even though its response follows the write's. A client that waits for each response, as
  the benchmark's does, sees its acknowledged writes.
- Nothing limits how many responses one connection can have queued, so a client that pipelines
  without reading can make the server hold memory for them. The benchmark's clients read.

## Layout

```
src/server.ispc         event loop, rings, connection table, batches, routing, startup
src/feed.isph           GET /feed
src/db.isph             transactions, cursors, records, posts, like counts, writes, WAL holds
src/response.isph       response arenas, headers
src/http.isph           request parser
src/json.isph           JSON validation, the "body" field, token fields
src/jwt.isph            SHA-256, base64url, HS256 verification
src/bytes.isph          types, vector helpers, the bounded writer
src/text.h              text constants, for C and ISPC
src/shim.c              C: io_uring, SQLite, the checkpoint thread
src/tests.ispc          unit tests (texts in test_text.h)
test_batch.py           socket tests
```
