# d-iouring-cyrusmsk

A single-threaded Linux io_uring feed server written in D. It serves the
internet directly on `0.0.0.0:80`, with no Nginx in front.

- `during` 0.8.0 io_uring event loop with multishot accept, provided-buffer multishot
  receive, direct descriptor slots, batching and spill-over rings for large
  connection counts.
- In-tree SQLite 3.53.2 amalgamation plus a thin B-tree shim (`csrc/shim.c`) for reads
  and ordinary SQL for writes, compiled with `SQLITE_THREADSAFE=2` and
  `synchronous=NORMAL` in WAL mode. A background thread runs checkpoints while
  the event loop keeps serving reads.
- One transaction per event-loop batch, with responses submitted only after
  commit; checkpoint holds delay writes without blocking reads.
- A hand-written JSON writer that scans strings eight bytes at a time and writes
  into reserved capacity, plus a strict single-pass parser for JWT payloads and
  request bodies.
- HS256 verification and a small SHA-256/HMAC implementation avoid per-request
  JWT allocations.

Build with `bash build.sh`; run with `SQLITE_PATH=... JWT_SECRET=... bash start.sh`.
