# Python with goroutines, TonIO and SQLite B-tree reads

Nginx or direct: this server speaks HTTP/1.1 directly on `0.0.0.0:80` and does not need Nginx. It is a second entry from the same author, next to `python-goroutines-h0rv`. That entry uses the standard library `sqlite3` module. This one reads the feed and single posts through SQLite's B-tree functions.

Versions: free threaded CPython 3.15.3, SQLite 3.55.0, [goroutines](https://github.com/h0rv/python-goroutines) and [a fork of TonIO](https://github.com/h0rv/tonio), both installed from pinned Git commits. The commits are set at the top of `build.sh` as `TONIO_REV` and `GOROUTINES_REV`. TonIO is written in Rust and is compiled from source with its `Cargo.lock`. `install.sh` installs uv 0.13.15 and Rust 1.99.1 from checksummed releases.

The interpreter is free threaded CPython 3.15.3 with the GIL off, and `start.sh` runs it with `-X gil=0`. `install.sh` installs uv 0.13.15 from a checksummed release. `build.sh` asks uv for the python-build-standalone interpreter, as the merged entry `python-goroutines-h0rv` does. That interpreter is the only prebuilt binary in the build. If the maintainers want CPython built from the python.org tarball instead, that is a change to `install.sh` and `build.sh` only.

## How it works

The server runs in one process on one thread. `go.run(main, threads=0)` runs the coroutines on the main thread, which also polls for I/O. TonIO accepts connections and watches idle sockets with epoll. goroutines starts one task per connection. The tasks parse HTTP, check tokens, query the database and write replies. I wrote the HTTP parser, the handlers, the JWT checks and the write queue in Python, in `server.py`. Everything runs on the main thread, so a slow query or commit delays the other requests.

At 50,000 open connections the server replies to new connections with `Connection: close`. At 60,000 the accept loop waits, which leaves room under the file descriptor limit. The parser supports `Content-Length` but not chunked request bodies.

## How reads work

`btreedb.c` is a small C extension. It compiles the SQLite 3.55.0 amalgamation, downloaded by `build.sh` and checked against a pinned SHA-256, into one module. The module runs ordinary SQL for writes and for anything unusual. For `GET /feed` and `GET /posts/:id` it reads the database file through SQLite's own B-tree functions instead of running a query. It opens its cursors at the start of each request, reads the newest 20 posts, the author of each post and the like counts from the `posts`, `users` and `likes` tables and indexes, builds the JSON, and closes the cursors. SQLite's code is not patched, and the module never writes to SQLite's data structures. It only reads cursor and page fields, and every cursor move goes through SQLite.

The only thing kept between requests is the read plan: the root page numbers of the five tables and indexes involved, and the exact text of their `CREATE` statements. At the start of every read the module compares the database's schema cookie with the one the plan was built for. If the cookie changed, the plan is built again from `sqlite_schema` and checked against the pinned text. If any text differs, or a row is shaped in an unexpected way (an overflow page, a value of the wrong type, a post without an author), that read runs the same SQL as the original server instead. No row, response or count is remembered. Prepared statements are reused, which only keeps query plans.

This follows the rulings in `LEADERBOARD.md` that reading through SQLite's B-tree cursor API is allowed (rules 2 and 3) and that the code must work for any request (rule 7). Each request reads current data from SQLite while it is served (rule 5). The schema and data are not changed (rule 3).

Writes use the same connection. Up to 64 writes share one transaction after a 1 ms wait. Each reply is sent only after the commit returns, and the transaction never yields in the middle. The database uses WAL with `synchronous=NORMAL` (rule 6). If 512 writes are already waiting, a new write gets HTTP 503. Every write verifies the token signature and expiry again.

## Credits

The B-tree read path is ported from merged entries, and their techniques are credited in the header of `btreedb.c`. From `python-alphaapi-amogus-gggy`: the use of the B-tree API, the record decoder, the JSON escaping table and walking consecutive post ids with a previous step. From `python-pypy-iouring-kiwamizamurai` (#284), whose plan came from `c-iouring-pavlyhalim` (#245): walking the newest index, counting likes with one range scan, and falling back to SQL for any record that is not shaped as expected. From `rust-iouring-kensac` (#264): using a range scan only when the ids are close together, a seek per post otherwise, a larger page cache without mmap, and pinning the schema before decoding. What is new here is the packaging: one connection that also runs the writes, a plan kept as data in `challenge_plan.h`, and the schema cookie check on every read.

## Check it

From the challenge root, with `seed/feed.db` present:

```sh
d=submissions/python-goroutines-btree-h0rv
sudo bash "$d/install.sh"
bash test/run.sh "$d"
```

`build.sh` needs network access to GitHub, crates.io, PyPI, sqlite.org and the uv download host. The build runs as a normal user and compiles TonIO with one job to limit memory.
