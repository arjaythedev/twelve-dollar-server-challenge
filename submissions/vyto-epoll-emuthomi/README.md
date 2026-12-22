# Vyto + vyto/net/server + SQLite

| | |
|---|---|
| Language | [Vyto](https://github.com/vytolang/vyto), at the commit pinned in `build.sh`. `vytoc` compiles Vyto to C99 and builds it with GCC 13.3 (Ubuntu 24.04's `build-essential`), `--release` (`-O2`) |
| Framework | `vyto/net/server`, Vyto's standard library HTTP/1.1 server: an `epoll` reactor per worker, pre-forked workers sharing the port over `SO_REUSEPORT` |
| SQLite | 3.53.4, the amalgamation vendored in that Vyto commit, through `vyto/db/sqlite`, compiled into the binary |
| Other dependencies | none. HMAC-SHA256, base64url and JSON come from Vyto's standard library |
| **Nginx or direct** | **Direct**: serves `HOST:PORT` itself (`0.0.0.0:80` on the benchmark box) |

## Running it

```bash
sudo bash install.sh   # apt: build-essential, git
bash build.sh          # fetches Vyto at the pinned commit, builds vytoc, then bin/server
SQLITE_PATH=... JWT_SECRET=... HOST=0.0.0.0 PORT=80 bash start.sh
```

`build.sh` writes only inside this folder (`deps/`, `bin/`, `.vyto-cache/`).

## Design

The whole server is `server.vt`, about 270 lines.

- **Processes.** A supervisor, two workers and a checkpointer:
  - **The supervisor** restarts a worker that dies.
  - **Two workers** each run one `epoll` loop and call SQLite inline. Every query is an indexed lookup
    that takes microseconds. There are two because, serving directly, every user holds a keep-alive
    connection and `LimitNOFILE=65535` applies to each process: one worker would stop near 65,000
    users. On one vCPU the second worker costs about 5% more CPU per request.
  - **The checkpointer** is described below.
- **Checkpoints happen off the request path.** `main()` starts the same binary again with
  `--checkpoint`. That process runs a `PASSIVE` checkpoint every 50 ms, so the fsyncs a checkpoint
  needs happen there and not in a worker's event loop. It exits when the server does.
  - The workers checkpoint themselves only at 65,536 pages (256 MB of WAL), which bounds the WAL if
    the checkpointer falls behind.
  - Under steady writes, a passive checkpoint never quite reaches the end of the WAL, so the WAL does
    grow to that bound. A worker then finishes the small remainder and the WAL starts over.
  - Before this, with SQLite's default of 1,000 pages, a worker spent most of its time waiting in fsync.
- **Durable writes** (rule 6). WAL with `synchronous=NORMAL`. Each write is its own transaction, and
  the response is sent after it commits.
- **Statements are prepared once per worker and reset as soon as their rows are read.** A statement
  left on a row keeps its connection's read transaction open. A later write on that connection, after
  the other worker has committed, would fail with `SQLITE_BUSY` without waiting.
- **The database is opened in the worker**, on its first request, because a SQLite connection must
  not cross a `fork`.
- **Idle connections hold no buffers.** Each worker lends the connection it is serving one receive
  buffer and one output buffer, and takes them back when that connection's turn ends. A connection
  keeps a buffer of its own only for a request still arriving or a reply the socket hasn't taken yet.
  15,000 kept-alive connections that have each fetched `/feed` add about 5.5 MB to the server.
- **No caching** (rule 5). Every request runs its query, and every token's HMAC-SHA256 is computed.
  Nothing derived from a request is kept.
- **Responses are written straight into one buffer.**
  - JSON is built with a `StringBuilder`.
  - Column values come from SQLite without an intermediate value per cell.
  - Strings are escaped in place.
  - The status line and `Date` header are cached; the date is refreshed once a second.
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
- **HTTP/1.1** with keep-alive, pipelining, `Connection: close` and HTTP/1.0. Idle connections are kept
  for 70 s; the challenge asks for at least 65.
- **No tuning outside the process** (rule 11).

## Local measurements

See the pull request description.

## License

MIT, under the repo's [license](../../LICENSE).
