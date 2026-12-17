# Winnow · C++20, SQLite and direct HTTP

Winnow reads a timeline by walking SQLite's creation index once and **counting likes for a page in post-ID order**. It then emits the posts in the original time order. This gives nearby IDs the benefit of a shared cursor walk within one request. Each subsequent request starts from the database again.

## Runtime

Direct server on `HOST:PORT`, normally `0.0.0.0:80` in the challenge. No Nginx, external service, database schema changes, host tuning or connection to the load generator. The other two settings are `SQLITE_PATH` and `JWT_SECRET`. The database must already exist and use the challenge schema.

| Component | Version or source |
|---|---|
| Target | Ubuntu 24.04 x86-64, GCC/G++ 13, GNU C11 and C++20 |
| Network | Handwritten HTTP/1.1, Ubuntu liburing-dev 2.5-1build1 and an epoll fallback |
| Storage | [SQLite 3.55.0 amalgamation](https://www.sqlite.org/2026/sqlite-amalgamation-3550000.zip) and its C API |
| JSON | [yyjson 0.13.0](https://github.com/ibireme/yyjson/tree/6447536015f3d600f3d65323b10976103b337ca7) for input, a small serializer for the specified output order |
| HMAC | Ubuntu 24.04's OpenSSL 3.0 libcrypto, with distribution security updates |
| Build | Bash and Ubuntu's Python 3.12 standard library. No pip packages. |

The source downloads in `deps.py` are pinned by digest, including the SQLite ZIP's SHA3-256 and per-file SHA-256 values for yyjson. The compiler and distribution libraries use Ubuntu's Noble package stream. All generated files stay in `build/`.

## Run with the challenge harness

From the repository root on a fresh challenge machine, run the installer once as root. Build and start as a normal user using the repository harness.

```sh
sudo bash submissions/cpp-uring-lyjlcbhtq/install.sh
bash seed/make-seed.sh
bash test/run.sh submissions/cpp-uring-lyjlcbhtq
```

For a manual run, use the environment from the [API specification](../../SPEC.md). From this directory, run `bash build.sh` followed by `bash start.sh`. The startup log identifies the selected transport and read path. To compare implementations locally, passing `-DWINNOW_PORTABLE_SQL` to the C++ compilation selects prepared SQL for every read. `-DWINNOW_EPOLL` forces epoll on Linux.

## What happens on a request

### From an idle connection to a response

One application thread services up to six io_uring fixed-file tables. Each table reserves at most 57,344 slots, capped by the existing soft limit. The theoretical total of 344,064 slots is an allocation ceiling. Actual capacity depends on CPU, memory, socket state and the benchmark. The process never raises resource limits.

An idle connection occupies a compact slot. Six groups of 1,024 receive buffers of 2 KiB are available on demand. A completed receive borrows a buffer only long enough to copy its bytes into an active request. A short write resumes at the correct byte. Once the response is sent, the input parser handles any pipelined bytes in order or releases the cleared strings for reuse. At most 256 small cleared workspaces are retained.

Accepts reserve a specific fixed descriptor slot. Receive-buffer exhaustion goes to a retry queue. Each ring gets a bounded turn, with the starting ring rotating. An idle receive expires after 120 seconds and a stalled active request after 30 seconds. Pending database replies stay owned by the application until commit. If the kernel cannot initialize the rings or register their tables, the same handler runs on epoll. The fallback is limited by ordinary descriptors. An I/O dispatch failure after startup is fatal.

### Reads

* `/health` executes `SELECT 1`. Each feed or post lookup opens a fresh set of SQLite cursors. A short prepared statement establishes the read snapshot if there is no pending write transaction.
* `sqlite_unit.c` includes the **unchanged** amalgamation, followed by `read_accel.inc` in the same translation unit. Only schema metadata and comparison keys persist. SQLite performs the seeks, cursor movement, locking, page access and WAL visibility. There is no custom pager, file engine, direct cursor field mutation or second copy of any table.
* The creation index provides the newest 20 IDs in the requested order. A stack-local permutation gives an ascending list of IDs for counting likes. Count matching index entries, keep walking over consecutive targets and seek over gaps. When emitting adjacent decreasing post IDs, verify the preceding row's integer key before using it.
* Overflow records, an unexpected schema, a changed schema cookie or a cursor mismatch cause the partially written JSON to be discarded and the complete request to run through a prepared SQL query. Text needed after a cursor operation is copied before that operation. The private API is specific to the exact SQLite release and has a compile-time version guard.
* The only long-lived database optimizations are SQLite's own page cache, memory mapping, reusable statements and the schema plan. Every request fetches its own data. Every authenticated request verifies its own HS256 signature and checks the token claims.

### Writes

The first write opens `BEGIN IMMEDIATE` and starts a four-millisecond deadline. The application checks the deadline even under continuous traffic. It also asks for a flush at 32 attempted writes or 192 deferred requests. These thresholds are checked at event-batch boundaries. The insert statement for a new post uses the schema timestamp default and is stepped through `SQLITE_DONE`. The unique pair constraint determines first versus repeat likes.

All work during the transaction, including reads which may see its changes, waits for the commit result. On a failed commit the application rolls back an outstanding transaction and replaces every deferred response with HTTP 500. The database uses WAL, synchronous NORMAL, foreign keys, a 100 ms busy timeout and a second connection dedicated to passive checkpoints. The WAL hook wakes the checkpoint thread after about 4,096 additional frames. It never handles a client request.

## Credit and limits

The [kensac submission](../rust-iouring-kensac/README.md) and the [maintainer's notes](../../LEADERBOARD.md) motivated fixed-file networking and SQLite cursor access. This implementation was independently written for the challenge using OpenAI Codex, which designed, generated and checked the code for the participant. The challenge submission is MIT licensed. SQLite is in the public domain and yyjson is MIT licensed. Upstream sources retain their own notices.

HTTP parsing is scoped to this benchmark's five routes and small JSON bodies. It has 16 KiB limits on headers and decoded bodies. The repository's test script and the organizer's held-load runs are the checks that determine admission and ranking. No measured capacity is claimed here.
