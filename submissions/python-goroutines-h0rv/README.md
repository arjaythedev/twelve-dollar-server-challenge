# Python with goroutines and TonIO

This server speaks HTTP/1.1 directly on `0.0.0.0:80`, without Nginx. It runs on free threaded CPython 3.15.3 with the GIL disabled. I wrote the HTTP parser, request handlers, JWT checks and write queue in Python. The server uses SQLite 3.55.0 through the standard library `sqlite3` driver.

The build uses uv to install [goroutines 0.2.0rc2.dev1](https://github.com/h0rv/python-goroutines/tree/26e5e54fe73eb2cbef7d75be60b47b8b7fd7e4d8) and [a fork of TonIO 0.10.7](https://github.com/h0rv/tonio/tree/d294ca02cce88e06cf8332ca53676518a486d4e7) from pinned Git commits. TonIO uses Rust to schedule coroutines, manage timers and own TCP sockets. Its Linux transport accepts clients, reads and writes bytes, and watches idle sockets with epoll. It does not parse HTTP or run application logic.

## How it works

The box has one CPU, so I use one application worker in one process. The main thread watches for I/O. The worker owns one SQLite connection and runs each query synchronously. That keeps the transaction code simple, but a slow query or commit can delay other requests.

In `streams.py`, the worker tries to read or write on a nonblocking socket first. It registers the socket with TonIO only if it has to wait. Eight Linux listeners share the same port with `SO_REUSEPORT`. Each has its own queue for incoming connections. `TCP_DEFER_ACCEPT` lets Linux wait for request data before waking the worker.

The worker accepts one socket at a time. It can handle a complete GET immediately and send the header and body together. It uses `go.detach` when a request needs more data, a write must wait for a commit, or a reply cannot be sent immediately. An idle connection goes back to TonIO instead of keeping a waiting coroutine. The worker gives other coroutines a turn after 64 accepts or 16 consecutive requests on one connection.

At 50,000 retained connections the server normally closes new connections after replying. Existing clients can keep using their sockets. At 60,000 admitted connections the listeners wait for space. This leaves room under the file descriptor limit. The parser supports `Content-Length`, but not chunked request bodies.

Each read queries SQLite for current data. SQLite builds the JSON for each post and joins the 20 newest posts in order. Python reads the result as bytes, so it does not have to decode and encode the same JSON. The server keeps no responses or query results between requests. It verifies the signature and expiration of every bearer token on a write.

The first writer waits on a 1 ms timer so up to 64 writes can share a commit. Each write has its own SQL statement and reply. The worker does not yield during the transaction. It releases successful replies only after SQLite commits. The database uses WAL with `synchronous=NORMAL`. If 512 writes are already waiting, the server returns HTTP 503 for a new write.

## Local results

I tested on a MacBook Pro with an Apple M5 (10 CPU cores) and 24 GB of memory. I ran Linux ARM64 containers in OrbStack. Docker limited the server to one CPU and 2 GiB of memory with no swap. A separate Go client used up to three CPUs and 2 GiB on the same machine over loopback.

I used a fresh copy of the seed database for each run. The client ramped up to 460,000 virtual users over 60 seconds, then measured five minutes. Users paused between requests, so they did not each hold an open socket. The client followed the challenge request mix and included connection setup in latency. These are local measurements, not scores from the official k6 test.

| Run | Requests | Requests/s | p50 | p95 | p99 | Errors | Peak server RSS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 14,575,251 | 48,584 | 12.11 ms | 30.88 ms | 41.84 ms | 0 | 181.1 MiB |
| 2 | 14,571,196 | 48,571 | 12.26 ms | 32.95 ms | 145.42 ms | 0 | 176.6 MiB |

The client peaked at 54,637 and 60,849 open sockets respectively. I repeated the second run after the client hit its file descriptor limit. At 465,000 users, the client recorded 74 connection errors in 14,673,518 requests.

## Run the checks

On Ubuntu 24.04 x86_64, run these commands from the challenge root. If you do not already have `seed/feed.db`, run `bash seed/make-seed.sh` first. The seed and test scripts need Node.js 18 or newer, sqlite3, curl, jq and openssl.

The installer downloads uv 0.13.15 and Rust 1.99.1. The build runs as a normal user and compiles TonIO from source with one build job to limit memory use.

```sh
d=submissions/python-goroutines-h0rv
sudo bash "$d/install.sh"
bash test/run.sh "$d"
```

`test/run.sh` builds the server, starts it on `127.0.0.1:3000` with a fresh database, runs the checks and stops it. For the benchmark, `start.sh` runs in the foreground with the `HOST`, `PORT`, `SQLITE_PATH` and `JWT_SECRET` values from the challenge. It needs no other settings or services.
