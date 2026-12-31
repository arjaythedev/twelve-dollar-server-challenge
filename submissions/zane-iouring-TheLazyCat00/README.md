# Zane, no framework: io_uring + SQLite B-tree reads

One thread serves everything. The program is written in [Zane](https://github.com/zane-lang/compiler):
the event loop, the HTTP/1.1 parser, HS256 verification, SQLite's record format, the queries of the
feed and of a post, the JSON, and the group commit. Two small C files under it reach the kernel and
SQLite, because Zane has no io_uring package and no database driver.

| | |
|---|---|
| Language | Zane v0.81 (the official release, SHA-256 checked by `install.sh`) and its standard library v0.33 (pinned by commit) |
| Framework | none |
| Driver | none: SQLite 3.54.1's amalgamation, SHA-256 checked and unmodified, compiled into the program |
| Nginx or direct | **Direct**: the server listens on `HOST:PORT` itself |
| Needs | Linux 6.1 or later with io_uring allowed. There is no epoll fallback |

## Layout

| Path | Content |
|---|---|
| `src/feed/server.zn` | the event loop, the routes, the responses, the group commit |
| `src/feed/request.zn` | HTTP/1.1 requests |
| `src/feed/token.zn` | JSON Web Tokens: SHA-256, HMAC, Base64, the claims |
| `src/feed/store.zn` | reads from B-trees, SQLite's record format, writes, the write-ahead log |
| `src/net/` | the package around io_uring |
| `src/sqlite/` | the package around SQLite |
| `test/edges.py` | cut and pipelined requests, tokens, text, and a `kill -9` under load |
| `bench/` | a load generator with the user model of `bench/load.js`, for hundreds of thousands of connections on one machine |

## Reads

`GET /feed` and `GET /posts/:id` skip SQLite's SQL engine and walk its B-trees, inside a SQLite read
transaction. `src/sqlite/binding.c` includes the amalgamation, so that it can call the B-tree
functions that SQLite keeps private.

- The feed takes the first 20 entries of `posts_created_at_id_idx`, whose order is the feed's
  `ORDER BY`. It then looks up the 20 posts and their 20 authors by row number, and counts all the
  likes in one walk over a range of `likes_post_id_idx`.
- A lookup first tries the place that a row has when the row numbers of a leaf have no gaps, and
  checks the number it finds there. SQLite's own search runs when the guess is wrong.
- Each of the 20 places in the feed has a cursor of its own for its author. Within one read
  transaction, the next feed mostly finds each cursor on the page it needs, and reads the row there
  again without a search from the root. All cursors close when the transaction ends.
- The records of all posts reach Zane as one string, and so do those of all authors. Copying each
  record on its own cost 40 allocations for each feed.
- Every request reads its rows while it is served. The server keeps no response, no row and no
  verified token from one request to the next. It keeps prepared statements, cursors and the page
  numbers of the trees.
- When a post in the feed has no author, or the numbers of the 20 posts lie more than 511 apart, the
  SQL query of `SPEC.md` answers instead. At its start the server checks the columns of the tables
  and indexes it decodes.

## Writes

Writes are the SQL statements of `SPEC.md`. The server gathers them for up to 15 ms and commits them
in one transaction. It writes the responses only after `COMMIT` has returned, with `journal_mode = WAL`
and `synchronous = NORMAL`. When the commit fails, each of them gets a 500.

SQLite starts its write-ahead log over only when a write begins after all of the log is copied into the
database. That copying would stall every client, so a second thread of low priority does it. Once the
log reaches 64 MB, the thread copies it while the server goes on. The server then holds its writes,
and the thread copies the few pages added since. The thread also makes the first write of the new log,
which sets `user_version` to the value it has, because SQLite flushes the disk during that write. A hold
therefore lasts for three flushes. It may take 640 ms for a log of 64 MB, and longer for a longer log,
so that a slow disk cannot make the log grow without end.

## Connections

- io_uring runs with `SINGLE_ISSUER` and `DEFER_TASKRUN`. Each accepted socket is a direct descriptor,
  a slot in the table of a ring. A table holds as many sockets as the process may open files (65,535),
  so the server opens another ring when one is nearly full.
- Each connection has one multishot receive, into buffers that all connections of a ring share. An idle
  connection takes under 32 bytes of the server's own memory. The kernel's part, measured at 310,000
  connections, is about 1.6 KB.
- Polls return at least 10 ms apart. The latency limits leave room for that, and each wake-up then
  serves hundreds of requests. A server that is too busy to keep this pace never sleeps.
- Responses are written straight into the memory the kernel sends from.
- The kernel acknowledges a request together with its response instead of in a segment of its own
  (`TCP_QUICKACK` is off), as long as the response follows within 40 ms.
- Eight listeners share the port, because the kernel caps each listen queue at 4,096 connections.
- The program locks its own code in memory. With no swap, the kernel would drop those pages first when
  memory runs short.

## Ideas taken from other entries

- `ficshscript-iouring-32bitx64bit`: a cursor for each place in the feed, and no `TCP_QUICKACK`.
- `fsharp-kestrel-delneg`: a longer log and longer holds, because the time of a hold is the time of the
  disk's flushes, and the first write of a new log on the thread that copies. Its notes also give the flush times of the benchmark box.
- `rust-iouring-kensac`: the second registration of a buffer ring on Ubuntu's 6.8.0-136 and later,
  several listeners, and the copy of the log in two passes.

## Development

```bash
bash build.sh --check                                   # type-checks the Zane code
python3 test/edges.py bin/feed CHALLENGE/seed/feed.db   # the edges, some 15 seconds
bash bench/run.sh CHALLENGE 250000 20 1 30              # 250,000 connections for 20 seconds
```

## Measurements

One machine ran both the server, on one core of a 2.1 GHz Xeon with at most 1,700 MB of memory, and the
load generator of `bench/`, on three other cores. The benchmark box of the challenge has another CPU,
another kernel and a real network, so these numbers do not predict a score.

320,000 users for 45 seconds after a ramp of 45 seconds, with 100 ms added to every flush of the disk.
The two builds took turns, three times each. "Before" is commit `0c73c65`.

| | Before | Now |
|---|---|---|
| p95 | 220, 124, 327 ms | 141, 28, 295 ms |
| p99 | 413, 231, 494 ms | 286, 42, 404 ms |
| CPU for a request, in the server's code | 6.1, 6.0, 6.9 µs | 5.8, 5.2, 6.5 µs |
| Log at the end | 395, 394, 234 MB | 68, 66, 69 MB |

Runs differ this much because other machines share the processor. With a fast disk, the earlier build held
350,000 users for five minutes (p95 189 ms, p99 330 ms). With 100 ms for each flush, neither build did:
the core was full, and p95 passed 750 ms in both.

## Notes on Zane's C interface

- Passing a `core` `String` to a foreign verb copies the string's value on every call (Zane v0.81).
  `src/net/net.zn` therefore declares the verbs that write a response on `@primitives$String`. That took
  the server's own time for a request from 9.7 µs to 7.4 µs.
- The C files avoid `strtol`, `strtoul` and `sscanf`. Current glibc headers rename them to `__isoc23_*`,
  which the linker in Zane's release does not know. The compiler then links with `zig cc` instead, and
  the program needs a newer glibc.
