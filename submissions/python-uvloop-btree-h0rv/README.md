# Python asyncio on uvloop with SQLite B-tree reads

Nginx or direct: this server speaks HTTP/1.1 directly on `0.0.0.0:80` and does not need Nginx.

Versions: free threaded CPython 3.15.3, SQLite 3.55.0, uvloop 0.24.0.

The interpreter is free threaded CPython 3.15.3 with the GIL off, and `start.sh` runs it with `-X gil=0`. `install.sh` installs uv 0.13.15 from a checksummed release. `build.sh` asks uv for the python-build-standalone interpreter, as the merged entry `python-goroutines-h0rv` does. That interpreter is the only prebuilt binary in the build. If the maintainers want CPython built from the python.org tarball instead, that is a change to `install.sh` and `build.sh` only.

## Dependencies

uvloop 0.24.0 is installed from PyPI as a prebuilt wheel for CPython 3.15 free threaded. `requirements.txt` pins the exact version and the SHA-256 of the x86_64 and aarch64 wheels, and `build.sh` installs with `--require-hashes --only-binary :all:`. Merged entries install other compiled packages from PyPI wheels in the same way (for example uvloop, httptools and orjson in `python-fastapi-cknutson12` and `python-fastapi-still-rollin`, and Granian in `python-granian-tbsvttr`). If the maintainers want uvloop built from its source archive, that needs a change to `build.sh` only. `build.sh` checks that importing it does not turn the GIL back on.

## How it works

The server is one `asyncio.Protocol` class on one thread. `data_received` parses the request and answers reads right away with one `transport.write` per reply. A write is added to the current batch, and one timer of 1 ms commits the batch and then sends every reply. No task or future is created for a request or a connection. I wrote the HTTP parser, the handlers, the JWT checks and the write queue in Python, in `server.py`. Everything runs on one thread, so a slow query or commit delays the other requests.

A client that sends more than 32 KiB behind a pending write has its reading paused. At 50,000 open connections new connections get `Connection: close` after their reply. At 60,000 the server closes extra connections at once. The listen backlog is 4096. The parser supports `Content-Length` but not chunked request bodies.

## What is general and what is specific to this challenge

uvloop and `asyncio` are the general runtime. The request parser is plain Python in `server.py`. TonIO has a native parser for the head of an HTTP/1.x request, but this entry does not use TonIO, so it keeps its own Python parser and stays a plain uvloop server. The one part specific to this challenge is `btreedb.c`. It is a read module for this exact schema and not a general SQLite driver. Its pinned plan in `challenge_plan.h` names the `users`, `posts` and `likes` tables, their columns and the JSON shape of `/feed` and `/posts/:id`, and it falls back to plain SQL for any other schema.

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
d=submissions/python-uvloop-btree-h0rv
sudo bash "$d/install.sh"
bash test/run.sh "$d"
```

`build.sh` needs network access to PyPI, sqlite.org and the uv download host. SQLite 3.55.0 is built from the pinned amalgamation into the `btreedb` extension with gcc `-O3 -flto`.
