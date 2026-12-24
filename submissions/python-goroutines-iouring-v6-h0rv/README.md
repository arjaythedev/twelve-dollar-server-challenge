# Python with goroutines on io_uring, sixth version

Nginx or direct: this server speaks HTTP/1.1 directly on `0.0.0.0:80` and does not need Nginx. This entry follows `python-goroutines-iouring-v5-h0rv`, which held 230,000 users. The handler, the token checks and the write queue are plain Python in `server.py`.

These things changed since v5.

* An ordinary request costs one call into Python. TonIO reads the request, calls the handler in `server.py`, and writes the reply. The connection owns no Python object. A request that is not ordinary, e.g., one that arrives in parts, goes to the Python code of goroutines as before.
* When more than 128 requests are waiting, the newest are answered first. The section "Who is answered first" explains this.
* The read transaction stays open between two writes, and so do the pages it used. The section "How reads work" explains this.
* `/feed` takes its rows from the end of the `posts` table when that gives the same posts as the newest index.
* A write returns a `go.Later` instead of a coroutine. One task per batch commits it and gives every request in the batch its reply.
* The loop waits for 256 completions or 4 ms, up from 128 completions or 2 ms.
* The memory of a closed connection is freed while other connections stay idle. In v5 it could stay in use.
* The token check hashes the key once at start. No token and no result of a check is kept.

I ran v5 and this version in turn on 15 of GitHub's machines with Linux 6.8. The server had one CPU, and another program took enough of that CPU to keep it about as busy as I expect on the box. Each run had a 60 second ramp and a 2 minute hold, and it was scored as a whole with the limits of the challenge.

| Version | Users | Runs that passed |
|---|---|---|
| v5 | 240,000 | 11 of 15 |
| v6 | 270,000 | 15 of 15 |
| v6 | 280,000 | 14 of 15 |
| v6 | 290,000 | 8 of 15 |

This version used 17% less CPU per request at 270,000 users than v5 at 240,000, which is the median of the 15 machines. With 330,000 users the server was too slow to pass on both machines I tried, but it gave no errors and did not stop.

These runs do not predict the result on the box. v5 failed at 240,000 users there.

Versions: free threaded CPython 3.15.3, SQLite 3.55.0, [goroutines](https://github.com/h0rv/python-goroutines) and [a fork of TonIO](https://github.com/h0rv/tonio), both installed from pinned Git commits. The commits are set at the top of `build.sh` as `TONIO_REV` and `GOROUTINES_REV`. They are commits of the io_uring branches of the two libraries. TonIO is written in Rust and is compiled from source with its `Cargo.lock`, which pins every crate it uses, including `httparse`. `install.sh` installs uv 0.13.15 and Rust 1.99.1 from checksummed releases. `build.sh` reads the two Git locations from `TONIO_GIT` and `GOROUTINES_GIT`, and they default to the public repositories on GitHub.

The interpreter is free threaded CPython 3.15.3 with the GIL off, and `start.sh` runs it with `-X gil=0`. `build.sh` asks uv for the python-build-standalone interpreter, as the merged entry `python-goroutines-h0rv` does. That interpreter is the only prebuilt binary in the build. If the maintainers want CPython built from the python.org tarball instead, that is a change to `install.sh` and `build.sh` only.

## What this entry needs, and how it was checked

This entry needs Linux 6.1 or newer with io_uring enabled. `server.py` passes `backend="uring"` to `go.serve_http`. If the kernel or the sandbox does not allow io_uring, the server stops at start with a clear error message that says it does not fall back to epoll. It never switches to epoll by itself. It needs nothing else from the box: no sysctl, no `ulimit` change and no root at run time.

Docker blocks io_uring with its default settings. For that reason this entry was not run under `test/run.sh` in a container. In Docker, the server stops at start with the io_uring error described above. If the benchmark box runs the server in a container that blocks io_uring, please check that first.

I checked it on GitHub's x86 machines with Linux 6.8 and the files of Ubuntu 24.04. `install.sh` ran as root and `build.sh` as a normal user. The server then ran from `start.sh` as a normal user, and all 42 checks of `test/test.sh` passed. They passed with a limit of 65,535 descriptors, with a soft limit of 1,024, and with a soft and hard limit of 1,024.

`start.sh` sets two environment variables, `MIMALLOC_ALLOW_LARGE_OS_PAGES` and `GLIBC_TUNABLES`. They let Python and the C library ask the kernel for large pages for their own memory. They change no setting of the machine.

## Direct descriptors and the limit on open connections

Accepted connections are io_uring direct descriptors. A direct descriptor lives in a table that is registered with the ring, so it takes no slot in the process descriptor table. The server uses several rings on one thread. Each ring has a table as large as the process descriptor limit (`RLIMIT_NOFILE`, which is 65,535 under the challenge's service settings), because the kernel does not accept a larger table. A ring stops taking new connections 1,024 slots before its table is full, and the next ring takes them. Every ring that holds connections is entered on every pass of the loop. So the number of open connections is not bounded by the process descriptor limit. Accepts are armed only while a table has free slots, so a connection is never taken from the listen queue without a free slot. Two listening sockets share the port through `SO_REUSEPORT`. The server asks the kernel how many connections wait in each listen queue and submits accepts for those only. The listening sockets have `TCP_QUICKACK` off, so the kernel acknowledges the first request of a connection together with its reply. A failed accept is printed to the service log. This design follows other entries that hold many connections, and the maintainers' comments on fixed file accepts in #239, #313, #442, #454, #466 and #483.

The server keeps at most `OPEN_LIMIT` connections open, which is 340,000 unless the environment variable `OPEN_LIMIT` says otherwise. The limit exists because memory is the bound. The SQLite page cache is 64 MB. The server opens every ring that this limit needs when it starts.

Direct sockets are still kernel file objects, so the kernel setting `fs.file-max` still applies to a server that does not run as root. When the kernel refuses a new socket for that reason, the server keeps serving the connections it has. It probes with a single accept every 50 ms, and it arms its full set of accepts again once the probe succeeds.

## What is general and what is specific to this challenge

Three parts are general libraries that know nothing about this challenge. goroutines and TonIO are the runtime, and `go.serve_http` accepts TCP connections, frames HTTP/1.1 requests and calls one handler per request. The ring in TonIO does this itself for ordinary requests of any server, and it knows no route. `tonio.http` is a native parser for the head of an HTTP/1.x request, a thin layer over the `httparse` crate. It returns the method, path, a few headers you ask for by name, the content length and the size of the head, and it rejects malformed heads.

One part is specific to this challenge. `btreedb.c` is a read module for this exact schema. It is not a general SQLite driver. Its pinned plan in `challenge_plan.h` names the `users`, `posts` and `likes` tables, their columns and the JSON shape of `/feed` and `/posts/:id`, and it falls back to plain SQL for any other schema.

## How it works

The server runs in one process. One thread serves every request, and two more threads only checkpoint the database. `go.run(main, threads=0)` runs the event loop on the main thread. For each request the loop calls the handler in `server.py` with the parsed head and the body. The handler routes the request, checks the token and queries the database. For a read it returns the reply at once. For a write it returns a `go.Later`, and the batch sets the reply after its commit. I wrote the handler, the JWT checks and the write queue in Python, in `server.py`. A slow query or commit delays the other requests, because they share the serving thread.

Each connection keeps one multishot receive armed. A pass of the loop waits for 256 completions or 4 ms before it returns from the kernel, so one system call serves many requests. The wait adds up to 4 ms to a reply.

Python's cycle collector is off after the start. Requests make no reference cycles, and all other objects are freed as usual when nothing refers to them.

## Who is answered first

One pass of the loop answers at most 128 requests. When no more than 128 are waiting, all of them are answered in that pass, and the order changes nothing.

When more are waiting, the server is behind, and it answers the newest request first. Most clients then still get a quick reply during a short overload. A reply that is more than 40 ms late also costs the kernel an extra packet, so answering the oldest first makes the backlog last longer.

The cost is that some requests wait longer than they would in order. To bound this, a request that has waited 8 seconds gets every fourth answer. No request is dropped for its age, and the replies on one connection stay in order. The rule looks only at how long requests have waited. It applies to any client and any path.

At the open connection limit the accept loop waits. The parser supports `Content-Length` but not chunked request bodies. A request with a chunked body, a head over 16 KiB, a body over 16 KiB, a bare CR, an obsolete folded header line or a malformed header line gets a 400 reply and the connection is closed. An HTTP/1.0 request is answered and the connection is then closed. Before it closes a connection that still has requests waiting, the server reads the waiting input, so the kernel does not reset the connection and cut off the reply. A bare LF line end is accepted, as RFC 9112 allows.

## How reads work

`btreedb.c` is a small C extension. It compiles the SQLite 3.55.0 amalgamation, downloaded by `build.sh` and checked against a pinned SHA-256, into one module. The module runs ordinary SQL for writes and for anything unusual. For `GET /feed` and `GET /posts/:id` it reads SQLite's pages instead of running a query. It reads the newest 20 posts, the author of each post and the like counts from the `posts`, `users` and `likes` tables and indexes, and builds the JSON.

The read transaction stays open after a read. The next read uses the same transaction, and so it sees the same committed data. Every SQL statement on this connection ends the transaction first, and a write is an SQL statement. This connection makes all the writes, so a read always sees every committed write. While the transaction is open, the module also keeps its hold on the pages it used, up to 1,024 of them, so the next read does not have to ask the page cache for them. Only the hold is kept. Every request reads its rows from the pages again and builds its own reply. Several merged entries also keep one read transaction open for many requests.

`/feed` has two ways to find the newest posts. The first walks the newest index. The second reads the last 20 rows of the `posts` table together with their ids. The module uses the second way only after it has compared both and found the same posts. It then remembers the range of ids it has checked, and checks the time of each new post against the one before it. If a post is changed, removed, added out of order or has an earlier time, the module goes back to the index.

These things are kept between requests:

* The read plan, which is the root page numbers of the five tables and indexes involved and the exact text of their `CREATE` statements.
* The open read transaction and its hold on pages, until the next SQL statement.
* The range of ids described above.
* The size of the last reply, which is used to reserve memory for the next one.

Whenever a read transaction begins, the module compares the database's schema cookie with the one the plan was built for. If the cookie changed, the plan is built again from `sqlite_schema` and checked against the pinned text. If any text differs, or a row is shaped in an unexpected way (an overflow page, a value of the wrong type, a post without an author), that read runs the same SQL as the original server instead. No row, reply or count is remembered. Prepared statements are reused, which only keeps query plans.

Writes use the same connection as reads. The first write of a batch waits 20 ms, and every write that arrives in that time joins it, up to 256. The batch is one transaction. Each reply is sent only after the commit returns, and the transaction never yields in the middle. If 4,096 writes are already waiting, a new write gets HTTP 503, so admission stays bounded. Every write verifies the token signature and expiry again. The database uses WAL with `synchronous=NORMAL` (rule 6).

Automatic checkpoints are off. After every 8,192 writes the serving thread wakes the checkpoint thread, which has its own connection and runs at the lowest priority. All connections use SQLite's `unix-excl` VFS, which keeps the WAL index in the memory of this process. The thread runs a passive checkpoint while writes go on. If the WAL holds 65,536 frames or more, about 256 MB, the thread then runs four more rounds. Each round flushes the WAL with `fdatasync`, runs a passive checkpoint and flushes the database, so that little is left at the end. A third thread then takes the lock that commits also take and runs one last passive checkpoint, so SQLite can start the WAL from the beginning again. That thread keeps the normal priority, because commits wait for it. Reads never wait for any of these steps. The server only calls `PRAGMA wal_checkpoint(PASSIVE)` and `fdatasync`. It does not change the database file or the WAL itself.

I tested crashes on the same machines. Sixty-four writers posted and liked while the server was killed with SIGKILL 21 times. In one round every flush took 300 ms longer. In 12 rounds the limits were set very low, so that the WAL started again up to 31 times before the kill, and in 6 of these every flush took 20 ms longer. After each kill `PRAGMA integrity_check` returned `ok`, and every post that had been acknowledged with 201 was in the database. That was 264,320 posts in total.

## Rules 5 and 7, and the SQLite interfaces used

Rule 5: every request reads current data from SQLite's pages while it is served, in a read transaction that sees every committed write. The pages come from SQLite's own pager, page cache and WAL. There is no response cache, no result cache and no copy of any table, and the plan holds only page numbers and schema text. Rule 7: nothing detects the load test and nothing is written for the seed data. The plan describes the schema that the challenge fixes (rule 3). A different database file with that schema works the same way, and any other schema runs the plain SQL. The schema and data are not changed.

The module follows the rulings in `LEADERBOARD.md` that reading through SQLite's B-tree functions is allowed and that writing SQLite's internal state from outside is not. It assigns to no field of any SQLite structure. The exact list, from the source:

* B-tree functions: `sqlite3DbNameToBtree`, `sqlite3BtreeBeginTrans`, `sqlite3BtreeCommit`, `sqlite3BtreeRollback` and `sqlite3BtreeTxnState`.
* Functions that are private to SQLite's B-tree code and only read pages: `getAndInitPage`, `releasePageNotNull`, `findCell`, `findCellPastPtr` and `get4byte`. The module asks for pages with `PAGER_GET_READONLY`, as `sqlite3BtreeTableMoveto` does. The merged entries #245 and #486 read pages with the same functions. v5 used them for the authors of `/feed`, and this version uses them for every page.
* Fields of `MemPage` that are read: `aData`, `aCellIdx`, `nCell`, `maskPage`, `maxLocal`, `aDataEnd`, `leaf`, `childPtrSize`, `intKey`, `nOverflow` and `hdrOffset`. The module also reads `pBt` of `Btree`.
* The public `sqlite3_*` API for opening the database, prepared statements, the update hook and the writes.

The module also gives SQLite a page cache through the public option `SQLITE_CONFIG_PCACHE2`. It is SQLite's own page cache with one change. When SQLite splits a page, it may park a page for a moment under the number of the page that holds the lock bytes. SQLite's cache then believes that it holds a page past the end of the database, and every later commit searches the whole cache for such pages. The changed cache files a parked page under 0, which is no page's number. This needs a page size of 4,096 bytes, and a database with another page size does not open.

`check_strict_api.sh` and `check_no_sqlite_writes.sh` guard this. `build.sh` runs them before it compiles. The build stops if the source calls a private pager or B-tree function that is on the deny list, reads a denied field, or assigns to a member of any structure that is not the module's own.

## Credits

The B-tree read path is ported from merged entries, and their techniques are credited in the header of `btreedb.c`. From `python-alphaapi-amogus-gggy`: the use of the B-tree API, the record decoder, the JSON escaping table and walking consecutive post ids backwards. From `python-pypy-iouring-kiwamizamurai` (#284), whose plan came from `c-iouring-pavlyhalim` (#245): walking the newest index, counting likes with one range scan, and falling back to SQL for any record that is not shaped as expected. From `rust-iouring-kensac` (#264): using a range scan only when the ids are close together, a seek per post otherwise, a larger page cache without mmap, and pinning the schema before decoding. From `c-iouring-pavlyhalim` (#245) and `c-iouring-jowinjestine` (#486): finding many rows of one table level by level.

These ideas are new in this version, and they come from other entries.

* Answering the newest requests first, and at most a fixed number in one pass, comes from `objc-uring-delneg` and `fsharp-uring-delneg`. `cpp-io_uring-0329-at` does this too.
* Turning `TCP_QUICKACK` off on the listening sockets comes from `fsharp-uring-delneg` (#437). `nish-std-amritk`, `ficshscript-iouring-32bitx64bit` and `cpp-io_uring-0329-at` do this too.
* The page cache with the changed page number comes from `c-iouring-pavlyhalim` (#245), and the way it is done here from `fsharp-uring-delneg`.
* Keeping one read transaction open for many requests is done by `c-iouring-pavlyhalim`, `rust-iouring-kensac`, `fsharp-uring-delneg`, `nish-std-amritk` and `ficshscript-iouring-32bitx64bit`.
* Opening all the rings at start comes from `nish-std-amritk`.

The checkpoint follows other entries too. `c-iouring-pavlyhalim` (#245) runs its checkpoint thread at nice 19. `c-iouring-jowinjestine` (#486) copies the WAL in the background until little is left, and finishes on a thread with a higher priority. Its README credits `rust-iouring-kensac` (#264) for that.

## Check it

On Linux 6.1 or newer with io_uring enabled, from the challenge root, with `seed/feed.db` present:

```sh
d=submissions/python-goroutines-iouring-v6-h0rv
sudo bash "$d/install.sh"
bash test/run.sh "$d"
```

`test/run.sh` runs on the host, so it needs a host kernel that allows io_uring. `build.sh` needs network access to GitHub, crates.io, PyPI, sqlite.org and the uv download host. The build runs as a normal user and compiles TonIO with one job to limit memory. The module is built with `-O3 -flto`.
