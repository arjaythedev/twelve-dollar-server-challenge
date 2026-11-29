# java-nio-giandinhthai

Java 21, **one** event-loop thread (the one core), hand-written HTTP/1.1 parser, strict JSON parser and HS256 JWT check.
**Direct** (no Nginx): binds `$HOST:$PORT`. Java's foreign-function API is a preview feature in 21, so the server runs
with `--enable-preview`. There are no libraries and no JDBC.

- **Direct system calls.** The event loop calls `epoll_wait`, `accept4`, `read` and `send` itself through the
  foreign-function API instead of `java.nio` `Selector`/`SocketChannel`. Connections are plain file descriptors in an
  array, so a connection costs a few small objects and 200k idle connections fit in a fixed 160 MB heap.
- **SQLite from source.** `build.sh` compiles SQLite 3.46.1 from the official amalgamation (pinned URL + SHA-256,
  `gcc -O2`) and the server calls it directly. WAL, `synchronous=NORMAL`, prepared statements reused.
  No caching of any kind: every request reads SQLite, and the JWT signature is verified on every request.
- **SQLite builds the response JSON** (`json_object` / `json_group_array`): one native call and one column per request.
  The bytes are copied from SQLite's buffer into the send buffer. (Alternatives I measured and dropped: `printf`/`||`
  string building is 10-15% slower; `sendmsg` zero-copy and a range-scan like count gave no gain.)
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
- Keep-alive, pipelining and Content-Length bodies. Idle connections are never closed while there is room.
- **File-descriptor limit.** The server reads its open-file limit and stops accepting 256 below it, so `accept` never fails
  and the loop never spins. While users wait in the listen queue it answers with `Connection: close`, so clients reconnect
  and a waiting user takes the freed slot. More users than descriptors can be served, one slot at a time.
- `start.sh` raises the soft open-file limit to the hard limit and fixes the heap (no heap-growth full GCs).

Measured on one pinned core, 2 GB cgroup, 200k concurrent users: about 21k req/s, p95 between 10 and 140 ms, no errors
(250k users fails: the core is full). About 40 microseconds of CPU per request, so one core tops out near 25k req/s.
