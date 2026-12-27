# Python with goroutines on io_uring, fourth version

This server speaks HTTP/1.1 directly on `0.0.0.0:80` and does not need Nginx. The previous entry, `python-goroutines-iouring-v3-h0rv`, held 230,000 users at 34 µs of CPU per request.

## What changed in v4

On the challenge box, 230,000 connections need four io_uring rings. In v3, TonIO could enter the kernel seven times per pass of the loop. With `lazy_rings=True`, TonIO enters each extra ring at most once per pass and skips idle rings. The loop can wait for 128 completions on the first ring or 4 ms, up from 2 ms. It then handles the completions from all the rings together.

The Python handler is unchanged. TonIO handles socket I/O and `goroutines.serve_http` runs the HTTP loop. A read returns directly from the handler. A write waits for its batch to commit while the loop serves other requests.

I compared both settings in one Linux guest on an arm64 laptop. Each server had its own CPU and load client. I used smaller tables to force four rings at 40,000 users per server and swapped CPUs for the second round. With both changes, CPU ticks fell from 667 to 586 and from 605 to 536. Median reply time rose from about 1.3 ms to about 5.8 ms. Neither server returned errors. These are local measurements, not a score on the box.

## Changes in earlier versions

The following measurements are from the earlier entries. In v3 I made three changes to v2.

* Commits no longer wait for the checkpoint thread except when the WAL is restarted. The v2 entry checkpointed after every 256 writes, about six times a second at 210,000 users, and each time it held the lock that commits take for three disk flushes. On a slow disk that pause is about a second, which is the p99 the box reported. This entry checkpoints after every 8,192 writes and takes the lock only once the WAL holds 65,536 frames, about 256 MB. The checkpoint thread also runs at the lowest priority, because it shares the one CPU with the serving thread.
* The queue holds 4,096 writes before a 503, up from 2,048.
* `btreedb` is compiled with profile guided optimisation. `build.sh` compiles it once with instrumentation, runs `pgo_train.py`, and compiles it again with the recorded profile. `pgo_train.py` makes a small database of its own with the challenge schema and runs the server's read and write functions on it. It does not read the seed database and nothing from it is kept except the compiler's profile.

I tested the first change with a library that delays every `fsync` by 300 ms. With the v2 settings the p99 of a write was 924 ms. With the settings of this entry it was 39 ms over 190,442 writes, and 0.2% of the writes took more than 100 ms, all of them at the one moment the WAL was restarted. I measured the profile guided build by running two servers at the same time in one guest, each on its own CPU with its own load client, and then swapping the CPUs. It used 2 to 3% less CPU per request in each of four rounds. I tried four other changes the same way and left them out because they made no measurable difference: a page cache wrapper that skips the truncate scan at commit, a VFS that writes the WAL once per commit, sends without completion entries, and a shorter like count.

In v2 I made the following changes to the first entry.

* Writes wait 10 ms and up to 256 of them share one transaction. Before, the wait was 1 ms and the batch was 64.
* A second thread copies the WAL into the database, so the serving thread does not stop for a checkpoint.
* The library runs the HTTP loop from ring completions (`go.serve_http`). A read is answered by a plain function call, with no coroutine.
* The transport opens rings as connections need them, and the connection limit is 300,000.
* Each connection keeps one multishot receive armed, and a pass of the loop waits for 128 completions or 2 ms before it returns from the kernel. The earlier entry queued a new receive after every request and entered the kernel about twice per request.

I compared each change with the version before it by running two servers at the same time in one guest, each on its own CPU with its own load client, and then swapping the CPUs. The write settings used 5 to 7% less CPU per request and `go.serve_http` used 9 to 10% less. Together they used 12 to 13% less than the settings of the earlier entry. On top of that, multishot receive used 2 to 4% less, a wait of 64 completions or 1 ms used 10 to 12% less, and 128 completions or 2 ms used a further 9% less. At 70,000 users per server, multishot with the 128 completions or 2 ms wait used 18 to 19% less than the same server without them. The wait adds about 2 ms to the median reply time. The wait sizes come from the READMEs of the leading io_uring entries, which use between 32 completions or 250 µs and 256 completions or 1 ms. These are measurements on an arm64 laptop at 40,000 users per server, so they show direction and rough size only. I tried five other changes the same way and left them out because they did not help: a short batch wait of 32 completions or 250 µs, a 320 MB page cache, a memory mapped database, a 20 ms write wait, and garbage collector settings.

## Versions

The server uses free threaded CPython 3.15.3, SQLite 3.55.0, [goroutines](https://github.com/h0rv/python-goroutines) and [a fork of TonIO](https://github.com/h0rv/tonio), both installed from pinned Git commits. The commits are set at the top of `build.sh` as `TONIO_REV` and `GOROUTINES_REV`. They are commits of the io_uring branches of the two libraries. TonIO is written in Rust and is compiled from source with its `Cargo.lock`, which pins every crate it uses, including `httparse`. `install.sh` installs uv 0.13.15 and Rust 1.99.1 from checksummed releases. `build.sh` reads the two Git locations from `TONIO_GIT` and `GOROUTINES_GIT`, and they default to the public repositories on GitHub.

The interpreter is free threaded CPython 3.15.3 with the GIL off, and `start.sh` runs it with `-X gil=0`. `build.sh` asks uv for the python-build-standalone interpreter, as the merged entry `python-goroutines-h0rv` does. That interpreter is the only prebuilt binary in the build. If the maintainers want CPython built from the python.org tarball instead, that is a change to `install.sh` and `build.sh` only.

## What this entry needs, and how it was checked

This entry needs Linux 6.1 or newer with io_uring enabled. `server.py` passes `backend="uring"` to `go.serve_http`. If the kernel or the sandbox does not allow io_uring, the server stops at start with a clear error message that says it does not fall back to epoll. It never switches to epoll by itself. It needs nothing else from the box: no sysctl, no `ulimit` change and no root at run time.

Docker blocks io_uring with its default settings. I use a local QEMU guest running Ubuntu 24.04 with Linux 6.8. I run `install.sh` as root and `build.sh` as a normal user, start the server with `start.sh` and run `test/test.sh` against it.

## Direct descriptors and the limit on open connections

Accepted connections are io_uring direct descriptors. A direct descriptor lives in a table that is registered with the ring, so it takes no slot in the process descriptor table. The server uses several rings on one thread. Each ring has a table as large as the process descriptor limit (`RLIMIT_NOFILE`, which is 65,535 under the challenge's service settings), because the kernel does not accept a larger table. A ring stops taking new connections 1,024 slots before its table is full, and the next ring takes them. The process descriptor limit bounds each table, not the total number of open connections. Accepts are armed only while a table has free slots, so a connection is never taken from the listen queue without a free slot. Eight listening sockets share the port through `SO_REUSEPORT`, and each keeps 64 accepts in flight, which is 512 in total. One listen queue holds at most 4,096 waiting connections, so eight queues carry a ramp of new connections that one queue would drop. The first run of this entry had one listener and 64 accepts, and it stopped at 71,000 users with TCP connect timeouts while the CPU was at 39%. A failed accept is now printed to the service log. This design follows other entries that hold many connections, and the maintainers' comments on fixed file accepts in #239, #313, #442, #454, #466 and #483.

The server keeps at most `OPEN_LIMIT` connections open, which is 300,000 unless the environment variable `OPEN_LIMIT` says otherwise. The limit exists because memory is the bound. The earlier entry peaked at 1,016 MB with 170,000 users on the box, which is about 6 KB per user for the kernel socket, the connection record, the coroutine and everything else. This version has no coroutine per connection. In my guest its process used 109 MB at 80,000 users where the earlier loop used 199 MB, which is about 1.1 KB less per connection. At about 5 KB per user, 300,000 connections take about 1.5 GB of the 2 GB. This figure is an estimate, and the box will show the real one. The SQLite page cache is 64 MB. The transport starts with one ring and opens the next one when every ring it has is within 1,024 slots of full. Opening a ring took 0 to 8 ms in my tests, and the server logs each one.

Direct sockets are still kernel file objects, so the kernel setting `fs.file-max` still applies to a server that does not run as root. When the kernel refuses a new socket for that reason, the server keeps serving the connections it has. It probes with a single accept every 50 ms, and it arms its full set of accepts again once the probe succeeds.

## What is general and what is specific to this challenge

Three parts are general libraries that know nothing about this challenge. goroutines and TonIO are the runtime, and `go.serve_http` accepts TCP connections, frames HTTP/1.1 requests and calls one handler per request, using TonIO's io_uring TCP stream. `tonio.http` is a native parser for the head of an HTTP/1.x request, a thin layer over the `httparse` crate. It returns the method, path, a few headers you ask for by name, the content length and the size of the head, and it rejects malformed heads. `server.py` calls it once per request.

One part is specific to this challenge. `btreedb.c` is a read module for this exact schema. It is not a general SQLite driver. Its pinned plan in `challenge_plan.h` names the `users`, `posts` and `likes` tables, their columns and the JSON shape of `/feed` and `/posts/:id`, and it falls back to plain SQL for any other schema.

## How it works

The server runs in one process. One thread serves every request, and a second thread only checkpoints the database. `go.run(main, threads=0)` runs the event loop on the main thread. `go.serve_http` accepts connections, reads bytes, hands them to `tonio.http` and calls the handler in `server.py` with the parsed head and the body. The handler routes the request, checks the token and queries the database. For a read it returns the reply at once, and the library writes it to the socket inside the same completion callback, so no coroutine is created or resumed. For a write it returns a coroutine, which waits for its batch to commit. I wrote the handler, the JWT checks and the write queue in Python, in `server.py`. The loop in `go.serve_http` is Python as well. A slow query or commit delays the other requests, because they share the serving thread.

At the open connection limit the accept loop waits. The parser supports `Content-Length` but not chunked request bodies. A request with a chunked body, a head over 16 KiB, a body over 16 KiB, a bare CR, an obsolete folded header line or a malformed header line gets a 400 reply and the connection is closed. An HTTP/1.0 request is answered and the connection is then closed. Before it closes a connection that still has requests waiting, the server reads the waiting input, so the kernel does not reset the connection and cut off the reply. A bare LF line end is accepted, as RFC 9112 allows.

## How reads work

`btreedb.c` is a small C extension. It compiles the SQLite 3.55.0 amalgamation, downloaded by `build.sh` and checked against a pinned SHA-256, into one module. The module runs ordinary SQL for writes and for anything unusual. For `GET /feed` and `GET /posts/:id` it reads the database file through SQLite's own B-tree functions instead of running a query. It opens its cursors at the start of each request, reads the newest 20 posts, the author of each post and the like counts from the `posts`, `users` and `likes` tables and indexes, builds the JSON, and closes the cursors.

The only thing kept between requests is the read plan: the root page numbers of the five tables and indexes involved, and the exact text of their `CREATE` statements. At the start of every read the module compares the database's schema cookie with the one the plan was built for. If the cookie changed, the plan is built again from `sqlite_schema` and checked against the pinned text. If any text differs, or a row is shaped in an unexpected way (an overflow page, a value of the wrong type, a post without an author), that read runs the same SQL as the original server instead. No row, response or count is remembered. Prepared statements are reused, which only keeps query plans.

Writes use the same connection as reads. The first write of a batch waits 10 ms, and every write that arrives in that time joins it, up to 256. The batch is one transaction. Each reply is sent only after the commit returns, and the transaction never yields in the middle. If 4,096 writes are already waiting, a new write gets HTTP 503, so admission stays bounded. Every write verifies the token signature and expiry again. The database uses WAL with `synchronous=NORMAL` (rule 6).

Automatic checkpoints are off. After every 8,192 writes the serving thread wakes the checkpoint thread, which has its own connection. Both connections use SQLite's `unix-excl` VFS, which keeps the WAL index in the memory of this process. The thread first runs a passive checkpoint while writes go on. If the WAL then holds 65,536 frames or more, it takes a lock that commits also take and runs a second passive checkpoint, which copies the few frames that arrived meanwhile, so SQLite can start the WAL from the beginning again. Reads never wait for either step. A checkpoint thread with a short hold on writes is what several of the leading entries describe in their READMEs, and this follows them.

To test recovery, I run 64 clients that post and like while I kill the server with SIGKILL. After each kill I run `PRAGMA integrity_check` and check that every post acknowledged with 201 is in the database.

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
d=submissions/python-goroutines-iouring-v4-h0rv
sudo bash "$d/install.sh"
bash test/run.sh "$d"
```

`test/run.sh` runs on the host, so it needs a host kernel that allows io_uring. `build.sh` needs network access to GitHub, crates.io, PyPI, sqlite.org and the uv download host. The build runs as a normal user and compiles TonIO with one job to limit memory. The module is built with `-O3 -flto`.
