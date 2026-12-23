# Vyto + io_uring + SQLite

| | |
|---|---|
| Language | [Vyto](https://github.com/vytolang/vyto), at the commit pinned in `build.sh`. `vytoc` compiles Vyto to C99 and builds it with GCC 13.3 (Ubuntu 24.04's `build-essential`), `--release` (`-O2`) |
| Framework | none. The event loop, HTTP/1.1 parsing and routing are in `server.vt`, over `vyto/net/uring`, Vyto's standard library binding for io_uring |
| io_uring | `vyto/net/uring` calls the kernel's three io_uring system calls directly: no liburing |
| SQLite | 3.53.4, the amalgamation vendored in that Vyto commit, through `vyto/db/sqlite`, compiled into the binary |
| Other dependencies | none. HMAC-SHA256, base64url and JSON come from Vyto's standard library |
| **Nginx or direct** | **Direct**: serves `HOST:PORT` itself (`0.0.0.0:80` on the benchmark box) |

Needs Linux 6.1 or newer with io_uring enabled. Ubuntu 24.04's 6.8 kernel has it on by default.

## Running it

```bash
sudo bash install.sh   # apt: build-essential, git
bash build.sh          # fetches Vyto at the pinned commit, builds vytoc, then bin/server
SQLITE_PATH=... JWT_SECRET=... HOST=0.0.0.0 PORT=80 bash start.sh
```

`build.sh` writes only inside this folder (`deps/`, `bin/`).

## Design

The whole server is `server.vt`. What it does with io_uring is in `vyto/net/uring` (one Vyto file and
one C file in the Vyto repo): the C side prepares submissions, submits, waits, copies completions out
in bulk and keeps the receive buffers fed. Everything else, including what each completion means, is
Vyto.

- **One process, one thread, and no file descriptor per connection.**
  - An accepted socket goes into the ring's own table of "direct" descriptors, not the process's file
    table. The process uses 16 descriptors however many clients are connected.
  - A table may be as large as `RLIMIT_NOFILE`, so the server raises its own soft limit to the hard
    one (65,535 under the service's `LimitNOFILE`). When a table is nearly full it opens another ring
    in the same thread, up to 16. Measured here: 70,000 connections, two rings, 16 descriptors.
  - The epoll entry needed a second worker process to get past 65,000 connections. This needs none.
- **Accepts.** Eight `SO_REUSEPORT` listeners, because each listen queue is capped at `somaxconn`.
  Sixteen single-shot accepts are kept in flight on each, and only while the ring has room for them.
  A multishot accept can't be stopped before its table fills, and the accept that finds the table
  full has already taken the connection off the queue, so the kernel can only reset it.
- **Receives.**
  - One multishot receive stays armed for the life of a connection. Each chunk lands in a buffer the
    kernel takes from a ring of 2,048 × 2 KB, and goes back as soon as it is parsed. Idle connections
    hold no buffer.
  - Requests are parsed where the kernel put them. A request split across chunks is copied into a
    buffer of the connection's own until the rest arrives.
  - If the buffer ring runs dry (`ENOBUFS`), the receive is armed again once the pass has returned
    its buffers.
- **A pass is a batch, and a batch is one transaction (group commit).**
  - Each loop pass takes every completion the rings have. The first request in it that touches the
    database runs `BEGIN`, and every read and write in the pass runs inside that transaction. The pass
    ends with one `COMMIT`.
  - Every response of the pass is written into one shared output buffer. Only after `COMMIT` returns
    are the sends submitted, so a 201 always means its row is committed (rule 6).
  - If `COMMIT` fails, nothing from the pass is sent, and its connections are closed.
  - When the last pass was busy, the wait asks for a batch: a third of the open connections, at most
    64, or 1 ms, whichever comes first. That delays when responses leave, never what they say.
- **Sends.**
  - One send in flight per connection keeps responses in order; anything later queues behind it.
  - A send from the shared output buffer doesn't wait for a slow reader (`MSG_DONTWAIT`). Whatever it
    couldn't send moves to a buffer of the connection's own, so one client that isn't reading never
    pins the buffer every other connection's responses are in.
  - A client that pipelines far more than it reads (256 KB unsent) stops being read: its receive is
    cancelled, and it resumes once its output drains.
- **Closing.** The connection's armed receive is cancelled by its tag, then its slot is closed. Every
  operation's 64-bit tag carries the slot's generation, so a late completion for a slot's previous
  connection is recognised and dropped. Its buffer still goes back to the ring.
- **Checkpoints happen off the request path.** `main()` starts the same binary again with
  `--checkpoint`, and that process runs a `PASSIVE` checkpoint every 50 ms. The fsyncs a checkpoint
  needs happen there, never in the event loop. The server only checkpoints itself at 65,536 pages
  (256 MB of WAL), which bounds the WAL if the helper falls behind.
- **SQLite.** WAL with `synchronous=NORMAL`, and a 64 MB page cache: with one process there is one
  cache. `mmap` measured worse, because SQLite then makes a page object on every access instead of
  finding one in its cache.
  - Statements are prepared once and reset as soon as their rows are read.
  - The queries are the reference ones from SPEC.md.
- **No caching** (rule 5). Every request runs its query, and every token's HMAC-SHA256 is computed.
  Nothing derived from a request is kept.
- **Responses are written straight into the pass's buffer.**
  - JSON is built with a `StringBuilder`.
  - Column values come from SQLite without an intermediate value per cell.
  - Strings are escaped in place.
  - The `Date` header is formatted once a second.
- **JWTs.**
  - HS256 only: the header's `alg` is checked, and `none` is rejected.
  - The signature is compared in constant time.
  - `exp` is required.
  - `sub` must be a positive integer string and `username` a string.
- **Input handling.**
  - Ids must be positive decimal integers, digits only.
  - The body is trimmed of ASCII whitespace.
  - The 500-character limit counts Unicode code points, which is what SQLite's `length()` counts.
  - JSON escapes, including `\u` surrogate pairs, are decoded.
- **HTTP/1.1**:
  - keep-alive and pipelining (answered in order);
  - `Connection: close`, HTTP/1.0 (closed unless it asks for keep-alive);
  - `Expect: 100-continue`;
  - a head over 8 KB gets 431, a body over 64 KB 413, and `Transfer-Encoding` 501, each followed by
    a close.
  - Idle keep-alive connections are never closed.
- **No tuning outside the process** (rule 11).

## Local measurements

See the pull request description.

## License

MIT, under the repo's [license](../../LICENSE).
