# Python with goroutines, TonIO on io_uring and SQLite B-tree reads

Nginx or direct: this server speaks HTTP/1.1 directly on `0.0.0.0:80` and does not need Nginx. It is an entry from the same author, next to `python-goroutines-h0rv`. That entry uses the standard library `sqlite3` module. This one runs the sockets on an io_uring ring and reads the feed and single posts through SQLite's B-tree functions. It is the same code as `python-goroutines-btree-h0rv`, except that it calls `go.serve(..., backend="uring")` and pins the io_uring branches of the two libraries.

Versions: free threaded CPython 3.15.3, SQLite 3.55.0, [goroutines](https://github.com/h0rv/python-goroutines) and [a fork of TonIO](https://github.com/h0rv/tonio), both installed from pinned Git commits. The commits are set at the top of `build.sh` as `TONIO_REV` and `GOROUTINES_REV`. TonIO is written in Rust and is compiled from source with its `Cargo.lock`, which pins every crate it uses, including `httparse`. `install.sh` installs uv 0.13.15 and Rust 1.99.1 from checksummed releases.

The interpreter is free threaded CPython 3.15.3 with the GIL off, and `start.sh` runs it with `-X gil=0`. `build.sh` asks uv for the python-build-standalone interpreter, as the merged entry `python-goroutines-h0rv` does. That interpreter is the only prebuilt binary in the build. If the maintainers want CPython built from the python.org tarball instead, that is a change to `install.sh` and `build.sh` only.

## io_uring requirement

This entry requires io_uring and has no fallback. `server.py` passes `backend="uring"` to `go.serve`. If the kernel or the sandbox does not allow io_uring, the server stops at start with the message `backend='uring' does not fall back to epoll ... io_uring is not available here`. It never switches to epoll by itself. The ring needs Linux 6.1 or newer, because it uses `DEFER_TASKRUN` and `SINGLE_ISSUER`, and it must run on the main thread with `threads=0`, as `server.py` does.

It needs nothing from the box. There is no sysctl, no `ulimit` change and no root at run time. The server creates one ring with 4096 submission entries and 65536 completion entries, and one provided buffer ring of 4096 buffers of 1 KiB. It registers no fixed buffers or files, so the pinned memory limit (`RLIMIT_MEMLOCK`) does not apply to it on current kernels. On a kernel before 5.12, where ring memory is counted against that limit, the rings are about 1.3 MiB for the two ring arrays, which is under the usual default of 8 MiB, and the 4 MiB buffer memory is ordinary user memory.

I could not run this entry under `test/run.sh`. The Docker setup I have blocks io_uring, so there I only checked that `install.sh` and `build.sh` finish and that the server stops with the message above.

## What is general and what is specific to this challenge

Three parts are general libraries that know nothing about this challenge. goroutines and TonIO are the runtime, and `go.serve` accepts TCP connections and runs one handler per connection. With `backend="uring"` the accept, receive and send calls go through the ring, and the handler code is the same as with epoll. `tonio.http` is a native parser for the head of an HTTP/1.x request, a thin layer over the `httparse` crate. It returns the method, path, a few headers you ask for by name, the content length and the size of the head, and it rejects malformed heads. `server.py` calls it once per request.

One part is specific to this challenge. `btreedb.c` is a read module for this exact schema. It is not a general SQLite driver. Its pinned plan in `challenge_plan.h` names the `users`, `posts` and `likes` tables, their columns and the JSON shape of `/feed` and `/posts/:id`, and it falls back to plain SQL for any other schema.

## How it works

The server runs in one process on one thread. `go.run(main, threads=0)` runs the coroutines on the main thread, which also polls for I/O. `go.serve` accepts connections on the ring, and the handler runs once per connection. The handler reads bytes, hands them to `tonio.http`, checks tokens, queries the database and writes replies. I wrote the handlers, the JWT checks and the write queue in Python, in `server.py`. Everything runs on the main thread, so a slow query or commit delays the other requests.

At 50,000 open connections the server replies to new connections with `Connection: close`. At 60,000 the accept loop waits, which leaves room under the file descriptor limit. The parser supports `Content-Length` but not chunked request bodies. A request head over 16 KiB, a body over 16 KiB, a bare CR, an obsolete folded header line and a malformed header line are all refused by closing the connection. A bare LF line end is accepted, as RFC 9112 allows.

## How reads work

`btreedb.c` is a small C extension. It compiles the SQLite 3.55.0 amalgamation, downloaded by `build.sh` and checked against a pinned SHA-256, into one module. The module runs ordinary SQL for writes and for anything unusual. For `GET /feed` and `GET /posts/:id` it reads the database file through SQLite's own B-tree functions instead of running a query. It opens its cursors at the start of each request, reads the newest 20 posts, the author of each post and the like counts from the `posts`, `users` and `likes` tables and indexes, builds the JSON, and closes the cursors.

The only thing kept between requests is the read plan: the root page numbers of the five tables and indexes involved, and the exact text of their `CREATE` statements. At the start of every read the module compares the database's schema cookie with the one the plan was built for. If the cookie changed, the plan is built again from `sqlite_schema` and checked against the pinned text. If any text differs, or a row is shaped in an unexpected way (an overflow page, a value of the wrong type, a post without an author), that read runs the same SQL as the original server instead. No row, response or count is remembered. Prepared statements are reused, which only keeps query plans.

Writes use the same connection. Up to 64 writes share one transaction after a 1 ms wait. Each reply is sent only after the commit returns, and the transaction never yields in the middle. The database uses WAL with `synchronous=NORMAL` (rule 6). If 512 writes are already waiting, a new write gets HTTP 503. Every write verifies the token signature and expiry again.

## Rules 5 and 7, and the SQLite interfaces used

Rule 5: every request reads current data from SQLite while it is served. The read starts a read transaction and reads each page through SQLite's own pager and WAL. There is no response cache, no result cache and no copy of any table, and the plan holds only page numbers and schema text. Rule 7: nothing detects the load test and nothing is written for the seed data. The plan describes the schema that the challenge fixes (rule 3). A different database file with that schema works the same way, and any other schema runs the plain SQL. The schema and data are not changed.

The module follows the rulings in `LEADERBOARD.md` that reading through SQLite's B-tree cursor API is allowed and that writing SQLite's internal state from outside is not. It calls only the `sqlite3Btree*` function family and a few helpers of the public SQLite code, and it assigns to no field of any SQLite structure. The exact list, from the source:

* B-tree functions: `sqlite3DbNameToBtree`, `sqlite3BtreeCursorSize`, `sqlite3BtreeCursorZero`, `sqlite3BtreeCursor`, `sqlite3BtreeCloseCursor`, `sqlite3BtreeBeginTrans`, `sqlite3BtreeCommit`, `sqlite3BtreeRollback`, `sqlite3BtreeTxnState`, `sqlite3BtreeEof`, `sqlite3BtreeTableMoveto`, `sqlite3BtreeIndexMoveto`, `sqlite3BtreeFirst`, `sqlite3BtreeLast`, `sqlite3BtreeNext`, `sqlite3BtreePrevious`, `sqlite3BtreePayloadSize`, `sqlite3BtreePayloadFetch` and `sqlite3BtreeIntegerKey`.
* `sqlite3KeyInfoAlloc` and `sqlite3KeyInfoUnref`, used to describe an index to `sqlite3BtreeCursor`. The key info is used exactly as SQLite returns it.
* The public `sqlite3_*` API for opening the database, prepared statements, and the writes.

No static function of the pager or the B-tree is called, and no macro of theirs is used. After a cursor is positioned, the module reads the entry under it from the cursor's page. That reads the fields `pPage`, `ix`, `iPage`, `aiIdx` and `apPage` of `BtCursor` and `aData`, `aCellIdx`, `nCell`, `maskPage`, `maxLocal`, `aDataEnd`, `leaf` and `childPtrSize` of `MemPage`. These are reads only. The cursor, the pages and the key info are never assigned to. The only SQLite typed memory the module fills in is the key record (`Mem` and `UnpackedRecord`) that it owns and passes to `sqlite3BtreeIndexMoveto`. Reading these fields is a step past the pure public cursor calls, so I want to say it plainly. A build that reads no cursor or page field at all exists in the same source (`-DBT_PURE`, which gets payloads from `sqlite3BtreePayloadFetch`), and I can ship that one instead if the maintainers prefer it.

`check_strict_api.sh` and `check_no_sqlite_writes.sh` enforce this. `build.sh` runs them before it compiles, and the build stops if the source calls any static pager or B-tree function, reads a field outside the list above, or assigns to a member of any structure that is not the module's own.

## Credits

The B-tree read path is ported from merged entries, and their techniques are credited in the header of `btreedb.c`. From `python-alphaapi-amogus-gggy`: the use of the B-tree API, the record decoder, the JSON escaping table and walking consecutive post ids with a previous step. From `python-pypy-iouring-kiwamizamurai` (#284), whose plan came from `c-iouring-pavlyhalim` (#245): walking the newest index, counting likes with one range scan, and falling back to SQL for any record that is not shaped as expected. From `rust-iouring-kensac` (#264): using a range scan only when the ids are close together, a seek per post otherwise, a larger page cache without mmap, and pinning the schema before decoding. What is new here is the packaging: one connection that also runs the writes, a plan kept as data in `challenge_plan.h`, and the schema cookie check on every read.

## Check it

From the challenge root, with `seed/feed.db` present:

```sh
d=submissions/python-goroutines-iouring-h0rv
sudo bash "$d/install.sh"
bash test/run.sh "$d"
```

`build.sh` needs network access to GitHub, crates.io, PyPI, sqlite.org and the uv download host. The build runs as a normal user and compiles TonIO with one job to limit memory. The module is built with `-O3 -flto`.
