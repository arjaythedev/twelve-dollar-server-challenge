# java-nio-giandinhthai

Java 21, **one** event-loop thread (the one core), hand-written HTTP/1.1 parser, strict JSON parser and HS256 JWT check.
**Direct** (no Nginx): binds `$HOST:$PORT`. Java's foreign-function API is a preview feature in 21, so the server runs
with `--enable-preview`. There are no libraries and no JDBC.

- **io_uring through the foreign-function API.** The event loop drives the network with io_uring (`Uring.java`, raw
  `io_uring_setup/enter/register` and `mmap` calls, no liburing, no JNI) instead of `java.nio` or epoll. Each connection is a
  slot in a ring's registered ("fixed") file table, not a file descriptor, so the process's open-file limit (65,535 on the
  benchmark box) does not cap the number of connections: 250k connections use about 20 real fds. One ring's table cannot
  exceed that limit, so rings are created lazily, about 65k connections each, and ring 0 watches the others.
  Per connection there is one multishot `recv` into a shared provided-buffer ring (an idle connection owns no buffer) and at
  most one `send` in flight, from a staging slab. Accepts are multishot too. The HTTP parser, JWT check and SQLite code are
  unchanged by this.
- **SQLite from source.** `build.sh` compiles SQLite 3.46.1 from the official amalgamation (pinned URL + SHA-256,
  `gcc -O2`) and the server calls it directly. WAL, `synchronous=NORMAL`, prepared statements reused.
  No caching of any kind: every request reads SQLite, and the JWT signature is verified on every request.
- **Reads go through SQLite's B-tree cursor API.** `GET /feed` and `GET /posts/:id` are read by `csrc/btread.c`, which
  `build.sh` compiles into the same `libsqlite3.so` as the pinned amalgamation (the B-tree functions are `static` there).
  It walks the same indexes and tables with SQLite's own cursors (stock 3.46.1, no source patch, no writes to SQLite's
  private fields), inside the same read transaction and page cache, and writes the JSON straight into a buffer. It is
  byte-identical to the SQL's `json_object` output; anything unexpected (a row that does not decode, an oversized feed)
  falls back to the SQL (`json_object` / `json_group_array`, one native call and one column per request). Nothing is
  cached: every request walks the B-trees again. Feed 21 microseconds instead of 38, one post 1.3 instead of 3.9.
  (`printf`/`||` string building in SQL is 10-15% slower; `sendmsg` zero-copy and a range-scan like count gave no gain.)
- **One read transaction per loop pass**, so the many reads in a pass share one snapshot and one lock round trip.
- **Writes on a second thread with its own connection, group-committed.** Every queued like/create shares one
  `BEGIN IMMEDIATE ... COMMIT`, and a reply is sent only after `COMMIT`, so a 201 always means the row is committed.
  The event loop keeps serving reads while a commit is slow (disk). A connection with a write in flight parses nothing
  further until its reply is out (keeps replies in order). Group commit uses less CPU per write than one commit each
  (25 vs 59 microseconds per like in a SQLite-only test).
- **Large SQLite page cache** (96 MB reader, 64 MB writer). It lives in our process, so the kernel cannot evict the
  hot pages when memory is tight. Measured miss rate in the load pattern: about 0%.
- **Background WAL checkpoint** (PASSIVE, every 500 ms, own connection), with `wal_autocheckpoint=0`: no commit waits for
  a checkpoint, and the WAL cannot grow without limit under heavy write load.
- Keep-alive, pipelining and Content-Length bodies. Idle connections are never closed by the server.
- `start.sh` raises the soft open-file limit to the hard limit and fixes the heap (no heap-growth full GCs).

Measured on one pinned core, 2 GB cgroup, 200k concurrent users: about 21k req/s, p95 between 10 and 140 ms, no errors
(250k users also passes locally: 26k req/s, p95 14 ms). About 40 microseconds of CPU per request, so one core tops out near 25k req/s.
