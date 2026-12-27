# Python with goroutines on io_uring, fifth version

Nginx or direct: this server speaks HTTP/1.1 directly on `0.0.0.0:80` and does not need Nginx. This entry is built from `python-goroutines-iouring-v3-h0rv`, which held 230,000 users at 34 µs of CPU per request. It does not use the longer wait of `python-goroutines-iouring-v4-h0rv`, which held 209,000. The handler, the token checks and the write queue are plain Python in `server.py`.

These things changed since v3.

* Commits wait far less for the checkpoint. The WAL can only start again from its beginning when all of it is copied, and commits have to pause for that. In v3 that pause included most of the disk work. Now the checkpoint thread copies and flushes the WAL in four rounds while commits go on. Each round is shorter than the one before. A second thread then takes the lock that commits need and copies only the few frames that are left.
* `/feed` finds the authors of its 20 posts together. It reads each page of the `users` table once, even when several authors are on the same page.
* Writes wait 20 ms and share one transaction, up from 10 ms.
* Reads are answered directly in the request handler, with fewer function calls.
* The two libraries do less work for each request. goroutines makes one check for a whole request on an idle connection, and TonIO builds the reply in one buffer. TonIO also makes fewer system calls when several rings are open.

I measured the CPU cost by running v3 and this entry at the same time in one guest, each on its own CPU with its own load client at 40,000 users, and trading the CPUs every 20 seconds for 400 seconds. This entry used 8.2% less CPU per request, with a 95% interval of 8.1 to 8.5%. Its p95 was 8.7 ms and v3's was 5.6 ms, because writes wait longer.

I measured the pause at 240,000 users in a guest with a disk limited to 3,000 operations and 25 MB per second. Commits waited 888 to 1,667 ms for the v3 checkpoint and 0 to 3 ms for the new one. That test ran both checkpoints on the v3 build.

These are measurements on an arm64 laptop. They show direction and rough size, and they do not predict the result on the box.

Versions: free threaded CPython 3.15.3, SQLite 3.55.0, [goroutines](https://github.com/h0rv/python-goroutines) and [a fork of TonIO](https://github.com/h0rv/tonio), both installed from pinned Git commits. The commits are set at the top of `build.sh` as `TONIO_REV` and `GOROUTINES_REV`. They are commits of the io_uring branches of the two libraries. TonIO is written in Rust and is compiled from source with its `Cargo.lock`, which pins every crate it uses, including `httparse`. `install.sh` installs uv 0.13.15 and Rust 1.99.1 from checksummed releases. `build.sh` reads the two Git locations from `TONIO_GIT` and `GOROUTINES_GIT`, and they default to the public repositories on GitHub.

The interpreter is free threaded CPython 3.15.3 with the GIL off, and `start.sh` runs it with `-X gil=0`. `build.sh` asks uv for the python-build-standalone interpreter, as the merged entry `python-goroutines-h0rv` does. That interpreter is the only prebuilt binary in the build. If the maintainers want CPython built from the python.org tarball instead, that is a change to `install.sh` and `build.sh` only.

## What this entry needs, and how it was checked

This entry needs Linux 6.1 or newer with io_uring enabled. `server.py` passes `backend="uring"` to `go.serve_http`. If the kernel or the sandbox does not allow io_uring, the server stops at start with a clear error message that says it does not fall back to epoll. It never switches to epoll by itself. It needs nothing else from the box: no sysctl, no `ulimit` change and no root at run time.

Docker blocks io_uring with its default settings. For that reason this entry was not run under `test/run.sh` in a container. I verified it only in a local QEMU guest running Ubuntu 24.04 with its own Linux 6.8 kernel. In that guest I ran `install.sh` as root and `build.sh` as a normal user, started the server with `start.sh` under a limit of 65,535 descriptors, and ran `test/test.sh` against it. The build fetched the pinned commits from the public repositories, and all 42 checks passed. They also passed with a soft limit of 1,024 descriptors, and with a soft and hard limit of 1,024. In Docker, `install.sh` and `build.sh` complete on arm64 and amd64, and the server then stops at start with the io_uring error, as described above. If the benchmark box runs the server in a container that blocks io_uring, the server will stop at start with the error described above, so please check that first.

## Direct descriptors and the limit on open connections

Accepted connections are io_uring direct descriptors. A direct descriptor lives in a table that is registered with the ring, so it takes no slot in the process descriptor table. The server uses several rings on one thread. Each ring has a table as large as the process descriptor limit (`RLIMIT_NOFILE`, which is 65,535 under the challenge's service settings), because the kernel does not accept a larger table. A ring stops taking new connections 1,024 slots before its table is full, and the next ring takes them. Every ring that holds connections is entered on every pass of the loop. So the number of open connections is not bounded by the process descriptor limit. Accepts are armed only while a table has free slots, so a connection is never taken from the listen queue without a free slot. Eight listening sockets share the port through `SO_REUSEPORT`, and each keeps 64 accepts in flight, which is 512 in total. One listen queue holds at most 4,096 waiting connections, so eight queues carry a ramp of new connections that one queue would drop. The first run of this entry had one listener and 64 accepts, and it stopped at 71,000 users with TCP connect timeouts while the CPU was at 39%. A failed accept is now printed to the service log. This design follows other entries that hold many connections, and the maintainers' comments on fixed file accepts in #239, #313, #442, #454, #466 and #483.

The server keeps at most `OPEN_LIMIT` connections open, which is 300,000 unless the environment variable `OPEN_LIMIT` says otherwise. The limit exists because memory is the bound. The earlier entry peaked at 1,016 MB with 170,000 users on the box, which is about 6 KB per user for the kernel socket, the connection record, the coroutine and everything else. This version has no coroutine per connection. In my guest its process used 109 MB at 80,000 users where the earlier loop used 199 MB, which is about 1.1 KB less per connection. At about 5 KB per user, 300,000 connections take about 1.5 GB of the 2 GB. This figure is an estimate, and the box will show the real one. The SQLite page cache is 64 MB. The transport starts with one ring and opens the next one when every ring it has is within 1,024 slots of full. Opening a ring took 0 to 8 ms in my tests, and the server logs each one.

Direct sockets are still kernel file objects, so the kernel setting `fs.file-max` still applies to a server that does not run as root. When the kernel refuses a new socket for that reason, the server keeps serving the connections it has. It probes with a single accept every 50 ms, and it arms its full set of accepts again once the probe succeeds.

## What is general and what is specific to this challenge

Three parts are general libraries that know nothing about this challenge. goroutines and TonIO are the runtime, and `go.serve_http` accepts TCP connections, frames HTTP/1.1 requests and calls one handler per request, using TonIO's io_uring TCP stream. `tonio.http` is a native parser for the head of an HTTP/1.x request, a thin layer over the `httparse` crate. It returns the method, path, a few headers you ask for by name, the content length and the size of the head, and it rejects malformed heads. `server.py` calls it once per request.

One part is specific to this challenge. `btreedb.c` is a read module for this exact schema. It is not a general SQLite driver. Its pinned plan in `challenge_plan.h` names the `users`, `posts` and `likes` tables, their columns and the JSON shape of `/feed` and `/posts/:id`, and it falls back to plain SQL for any other schema.

## How it works

The server runs in one process. One thread serves every request, and two more threads only checkpoint the database. `go.run(main, threads=0)` runs the event loop on the main thread. `go.serve_http` accepts connections, reads bytes, hands them to `tonio.http` and calls the handler in `server.py` with the parsed head and the body. The handler routes the request, checks the token and queries the database. For a read it returns the reply at once, and the library writes it to the socket inside the same completion callback, so no coroutine is created or resumed. For a write it returns a coroutine, which waits for its batch to commit. I wrote the handler, the JWT checks and the write queue in Python, in `server.py`. The loop in `go.serve_http` is Python as well. A slow query or commit delays the other requests, because they share the serving thread.

Each connection keeps one multishot receive armed. A pass of the loop waits for 128 completions or 2 ms before it returns from the kernel, so one system call serves many requests. The wait adds about 2 ms to the median reply time.

At the open connection limit the accept loop waits. The parser supports `Content-Length` but not chunked request bodies. A request with a chunked body, a head over 16 KiB, a body over 16 KiB, a bare CR, an obsolete folded header line or a malformed header line gets a 400 reply and the connection is closed. An HTTP/1.0 request is answered and the connection is then closed. Before it closes a connection that still has requests waiting, the server reads the waiting input, so the kernel does not reset the connection and cut off the reply. A bare LF line end is accepted, as RFC 9112 allows.

## How reads work

`btreedb.c` is a small C extension. It compiles the SQLite 3.55.0 amalgamation, downloaded by `build.sh` and checked against a pinned SHA-256, into one module. The module runs ordinary SQL for writes and for anything unusual. For `GET /feed` and `GET /posts/:id` it reads the database file through SQLite's own B-tree functions instead of running a query. It opens its cursors at the start of each request, reads the newest 20 posts, the author of each post and the like counts from the `posts`, `users` and `likes` tables and indexes, builds the JSON, and closes the cursors.

The only thing kept between requests is the read plan: the root page numbers of the five tables and indexes involved, and the exact text of their `CREATE` statements. At the start of every read the module compares the database's schema cookie with the one the plan was built for. If the cookie changed, the plan is built again from `sqlite_schema` and checked against the pinned text. If any text differs, or a row is shaped in an unexpected way (an overflow page, a value of the wrong type, a post without an author), that read runs the same SQL as the original server instead. No row, response or count is remembered. Prepared statements are reused, which only keeps query plans.

Writes use the same connection as reads. The first write of a batch waits 20 ms, and every write that arrives in that time joins it, up to 256. The batch is one transaction. Each reply is sent only after the commit returns, and the transaction never yields in the middle. If 4,096 writes are already waiting, a new write gets HTTP 503, so admission stays bounded. Every write verifies the token signature and expiry again. The database uses WAL with `synchronous=NORMAL` (rule 6).

Automatic checkpoints are off. After every 8,192 writes the serving thread wakes the checkpoint thread, which has its own connection and runs at the lowest priority. All connections use SQLite's `unix-excl` VFS, which keeps the WAL index in the memory of this process. The thread runs a passive checkpoint while writes go on. If the WAL holds 65,536 frames or more, about 256 MB, the thread then runs four more rounds. Each round flushes the WAL with `fdatasync`, runs a passive checkpoint and flushes the database, so that little is left at the end. A third thread then takes the lock that commits also take and runs one last passive checkpoint, so SQLite can start the WAL from the beginning again. That thread keeps the normal priority, because commits wait for it. Reads never wait for any of these steps. The server only calls `PRAGMA wal_checkpoint(PASSIVE)` and `fdatasync`. It does not change the database file or the WAL itself.

I tested crashes in the guest. Sixty-four writers posted and liked while the server was killed with SIGKILL 21 times. In one round every flush took 300 ms longer. In 12 rounds the limits were set very low, so that the WAL started again up to 33 times before the kill. After each kill `PRAGMA integrity_check` returned `ok` and every post that had been acknowledged with 201 was in the database, which was 295,227 posts in total.

## Rules 5 and 7, and the SQLite interfaces used

Rule 5: every request reads current data from SQLite while it is served. The read starts a read transaction and reads each page through SQLite's own pager and WAL. There is no response cache, no result cache and no copy of any table, and the plan holds only page numbers and schema text. Rule 7: nothing detects the load test and nothing is written for the seed data. The plan describes the schema that the challenge fixes (rule 3). A different database file with that schema works the same way, and any other schema runs the plain SQL. The schema and data are not changed.

The module follows the rulings in `LEADERBOARD.md` that reading through SQLite's B-tree cursor API is allowed and that writing SQLite's internal state from outside is not. It calls only the `sqlite3Btree*` function family and a few helpers of the public SQLite code, and it assigns to no field of any SQLite structure. The exact list, from the source:

* B-tree functions: `sqlite3DbNameToBtree`, `sqlite3BtreeCursorSize`, `sqlite3BtreeCursorZero`, `sqlite3BtreeCursor`, `sqlite3BtreeCloseCursor`, `sqlite3BtreeBeginTrans`, `sqlite3BtreeCommit`, `sqlite3BtreeRollback`, `sqlite3BtreeTxnState`, `sqlite3BtreeEof`, `sqlite3BtreeTableMoveto`, `sqlite3BtreeIndexMoveto`, `sqlite3BtreeFirst`, `sqlite3BtreeLast`, `sqlite3BtreeNext`, `sqlite3BtreePrevious`, `sqlite3BtreePayloadSize`, `sqlite3BtreePayloadFetch` and `sqlite3BtreeIntegerKey`.
* `sqlite3KeyInfoAlloc` and `sqlite3KeyInfoUnref`, used to describe an index to `sqlite3BtreeCursor`. The key info is used exactly as SQLite returns it.
* The public `sqlite3_*` API for opening the database, prepared statements, and the writes.

* For the authors of `/feed`, the module also calls functions that are private to SQLite's B-tree and pager code: `getAndInitPage`, `releasePageNotNull`, `findCell`, `findCellPastPtr`, `get4byte` and `sqlite3PagerRef`. It asks for pages with `PAGER_GET_READONLY`. `sqlite3BtreeTableMoveto` finds a page the same way. The versions before this one did not call them. The merged entries #245 and #486 read pages with the same functions.

After a cursor is positioned, the module reads the entry under it from the cursor's page. That reads the fields `pPage`, `ix`, `iPage`, `aiIdx`, `apPage` and `pBt` of `BtCursor` and fields of `MemPage` such as `aData`, `aCellIdx`, `nCell`, `maskPage`, `maxLocal`, `aDataEnd`, `leaf`, `childPtrSize`, `intKey`, `nOverflow`, `hdrOffset` and `pDbPage`. These are reads only. The cursor, the pages and the key info are never assigned to. The only SQLite typed memory the module fills in is the key record (`Mem` and `UnpackedRecord`) that it owns and passes to `sqlite3BtreeIndexMoveto`. A build that calls no private function and reads no cursor or page field exists in the same source (`-DBT_PURE`), and I can ship that one instead if the maintainers prefer it.

`check_strict_api.sh` and `check_no_sqlite_writes.sh` guard this. `build.sh` runs them before it compiles. The build stops if the source calls a private pager or B-tree function that is on the deny list, reads a denied field, or assigns to a member of any structure that is not the module's own.

## Credits

The B-tree read path is ported from merged entries, and their techniques are credited in the header of `btreedb.c`. From `python-alphaapi-amogus-gggy`: the use of the B-tree API, the record decoder, the JSON escaping table and walking consecutive post ids with a previous step. From `python-pypy-iouring-kiwamizamurai` (#284), whose plan came from `c-iouring-pavlyhalim` (#245): walking the newest index, counting likes with one range scan, and falling back to SQL for any record that is not shaped as expected. From `rust-iouring-kensac` (#264): using a range scan only when the ids are close together, a seek per post otherwise, a larger page cache without mmap, and pinning the schema before decoding. From `c-iouring-pavlyhalim` (#245) and `c-iouring-jowinjestine` (#486): finding many rows of one table level by level, which `/feed` uses for its authors. What is new here is the packaging: one connection that also runs the writes, a plan kept as data in `challenge_plan.h`, and the schema cookie check on every read.

The checkpoint follows other entries too. `c-iouring-pavlyhalim` (#245) runs its checkpoint thread at nice 19. `c-iouring-jowinjestine` (#486) copies the WAL in the background until little is left, and finishes on a thread with a higher priority. Its README credits `rust-iouring-kensac` (#264) for that.

## Check it

On Linux 6.1 or newer with io_uring enabled, from the challenge root, with `seed/feed.db` present:

```sh
d=submissions/python-goroutines-iouring-v5-h0rv
sudo bash "$d/install.sh"
bash test/run.sh "$d"
```

`test/run.sh` runs on the host, so it needs a host kernel that allows io_uring. `build.sh` needs network access to GitHub, crates.io, PyPI, sqlite.org and the uv download host. The build runs as a normal user and compiles TonIO with one job to limit memory. The module is built with `-O3 -flto`.
