# Python with goroutines, TonIO on io_uring and SQLite B-tree reads

Nginx or direct: this server speaks HTTP/1.1 directly on `0.0.0.0:80` and does not need Nginx. This entry is an experiment. It is the same program as `python-goroutines-btree-h0rv`, except that the sockets run on io_uring instead of epoll. The B-tree reads, the writes and the request handling are the same. The changes in `server.py` are the call to `go.serve`, which asks for the io_uring backend with direct descriptors, and an explicit limit on open connections.

Versions: free threaded CPython 3.15.3, SQLite 3.55.0, [goroutines](https://github.com/h0rv/python-goroutines) and [a fork of TonIO](https://github.com/h0rv/tonio), both installed from pinned Git commits. The commits are set at the top of `build.sh` as `TONIO_REV` and `GOROUTINES_REV`. They are commits of the io_uring branches of the two libraries. TonIO is written in Rust and is compiled from source with its `Cargo.lock`, which pins every crate it uses, including `httparse`. `install.sh` installs uv 0.13.15 and Rust 1.99.1 from checksummed releases. `build.sh` reads the two Git locations from `TONIO_GIT` and `GOROUTINES_GIT`, and they default to the public repositories on GitHub.

The interpreter is free threaded CPython 3.15.3 with the GIL off, and `start.sh` runs it with `-X gil=0`. `build.sh` asks uv for the python-build-standalone interpreter, as the merged entry `python-goroutines-h0rv` does. That interpreter is the only prebuilt binary in the build. If the maintainers want CPython built from the python.org tarball instead, that is a change to `install.sh` and `build.sh` only.

## What this entry needs, and how it was checked

This entry needs Linux 6.1 or newer with io_uring enabled. `server.py` passes `backend="uring"` to `go.serve`. If the kernel or the sandbox does not allow io_uring, the server stops at start with a clear error message that says it does not fall back to epoll. It never switches to epoll by itself. It needs nothing else from the box: no sysctl, no `ulimit` change and no root at run time.

Docker blocks io_uring with its default settings. For that reason this entry was not run under `test/run.sh` in a container. I verified it only in a local QEMU guest running Ubuntu 24.04 with its own Linux 6.8 kernel. In that guest I ran `install.sh` as root and `build.sh` as a normal user, started the server with `start.sh` under a limit of 65,535 descriptors, and ran `test/test.sh` against it. The build fetched the pinned commits from the public repositories, and all 42 checks passed. They also passed with a soft limit of 1,024 descriptors, and with a soft and hard limit of 1,024. In Docker, `install.sh` and `build.sh` complete on arm64 and amd64, and the server then stops at start with the io_uring error, as described above. If the benchmark box runs the server in a container that blocks io_uring, the server will stop at start with the error described above, so please check that first.

## Direct descriptors and the limit on open connections

Accepted connections are io_uring direct descriptors. A direct descriptor lives in a table that is registered with the ring, so it takes no slot in the process descriptor table. The server uses several rings on one thread. Each ring has a table as large as the process descriptor limit (`RLIMIT_NOFILE`, which is 65,535 under the challenge's service settings), because the kernel does not accept a larger table. A ring stops taking new connections 1,024 slots before its table is full, and the next ring takes them. Every ring that holds connections is entered on every pass of the loop. So the number of open connections is not bounded by the process descriptor limit. Accepts are armed only while a table has free slots, so a connection is never taken from the listen queue without a free slot. Eight listening sockets share the port through `SO_REUSEPORT`, and each keeps 64 accepts in flight, which is 512 in total. One listen queue holds at most 4,096 waiting connections, so eight queues carry a ramp of new connections that one queue would drop. The first run of this entry had one listener and 64 accepts, and it stopped at 71,000 users with TCP connect timeouts while the CPU was at 39%. A failed accept is now printed to the service log. This design follows other entries that hold many connections, and the maintainers' comments on fixed file accepts in #239, #313, #442, #454, #466 and #483.

The server keeps at most `OPEN_LIMIT` connections open, which is 200,000 unless the environment variable `OPEN_LIMIT` says otherwise. The limit exists because memory is the real bound now. I measured between 3.4 and 4.2 KB per open connection for the kernel socket and the handler together. At the upper figure, 200,000 connections take about 840 MB. The SQLite page cache is set to 64 MB, and the interpreter with its buffers takes about 100 MB. That is about 1.0 GB in total, which leaves about half of a 2 GB box for the system and for anything else that runs there. Above the limit, `go.serve` stops accepting, and new connections wait in the kernel's listen queue until a connection closes. Four rings cover this limit. Each ring's table is as large as the soft descriptor limit and there are at most 16 rings. When the soft limit is under 65,535 and the hard limit is higher, the server raises its own soft limit at start. When the rings still cannot hold `OPEN_LIMIT` connections, the server lowers the limit to what they hold.

Direct sockets are still kernel file objects, so the kernel setting `fs.file-max` still applies to a server that does not run as root. When the kernel refuses a new socket for that reason, the server keeps serving the connections it has. It probes with a single accept every 50 ms, and it arms its full set of accepts again once the probe succeeds.

## What is general and what is specific to this challenge

Three parts are general libraries that know nothing about this challenge. goroutines and TonIO are the runtime, and `go.serve` accepts TCP connections and runs one handler per connection, using TonIO's io_uring TCP stream. `tonio.http` is a native parser for the head of an HTTP/1.x request, a thin layer over the `httparse` crate. It returns the method, path, a few headers you ask for by name, the content length and the size of the head, and it rejects malformed heads. `server.py` calls it once per request.

One part is specific to this challenge. `btreedb.c` is a read module for this exact schema. It is not a general SQLite driver. Its pinned plan in `challenge_plan.h` names the `users`, `posts` and `likes` tables, their columns and the JSON shape of `/feed` and `/posts/:id`, and it falls back to plain SQL for any other schema.

## How it works

The server runs in one process on one thread. `go.run(main, threads=0)` runs the coroutines on the main thread, which also polls for I/O. `go.serve` accepts connections, and the handler runs once per connection. The handler reads bytes, hands them to `tonio.http`, checks tokens, queries the database and writes replies. I wrote the handlers, the JWT checks and the write queue in Python, in `server.py`. Everything runs on the main thread, so a slow query or commit delays the other requests.

At the open connection limit the accept loop waits. The parser supports `Content-Length` but not chunked request bodies. A request with a chunked body, a head over 16 KiB, a body over 16 KiB, a bare CR, an obsolete folded header line or a malformed header line gets a 400 reply and the connection is closed. An HTTP/1.0 request is answered and the connection is then closed. Before it closes a connection that still has requests waiting, the server reads the waiting input, so the kernel does not reset the connection and cut off the reply. A bare LF line end is accepted, as RFC 9112 allows.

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

On Linux 6.1 or newer with io_uring enabled, from the challenge root, with `seed/feed.db` present:

```sh
d=submissions/python-goroutines-iouring-h0rv
sudo bash "$d/install.sh"
bash test/run.sh "$d"
```

`test/run.sh` runs on the host, so it needs a host kernel that allows io_uring. `build.sh` needs network access to GitHub, crates.io, PyPI, sqlite.org and the uv download host. The build runs as a normal user and compiles TonIO with one job to limit memory. The module is built with `-O3 -flto`.
