# C++20 and C with io_uring

Direct HTTP/1.1 on HOST and PORT. No Nginx or web framework. The build targets
Ubuntu 24.04 x86-64 with GCC 13, liburing 2.5, Jansson 2.14 and OpenSSL 3.0.13.
The SQLite 3.54.1 amalgamation is SHA-256 checked before compilation.
Linux must permit io_uring with direct accept, multishot receive, provided buffers and deferred
task execution. There is no fallback for containers that prohibit io_uring.

Run from the repository root with a fresh seed database.

```sh
sudo bash submissions/c-uring-festoinc/install.sh
bash test/run.sh submissions/c-uring-festoinc
```

For direct service, supply SQLITE_PATH, JWT_SECRET, HOST (IPv4) and PORT to
start.sh. The service expects the challenge schema and exclusive ownership
of writes to the database.

## Network and transaction scheduling

Six SO_REUSEPORT listeners each have a separate ring and sparse fixed file
table. At a 65,535 file limit, the tables provide 393,210 slots in aggregate.
This is a capacity estimate. Hash imbalance, CPU, kernel memory and the
latency budget all limit how many clients can actually be served.

One thread visits all six rings per round. After a round with fewer than
64 completions, one ring can wait for up to 900 microseconds. The first
ring rotates to spread the wait. Heavier rounds skip the timer. TCP deferred
accept avoids waking the server for a handshake before data is available.

Each socket has a multishot receive. Idle sockets hold no request buffer.
Receives borrow 2 KiB blocks from the ring. A stream object retains partial
requests and separates in-flight output from queued pipeline replies. Only
one send is active per socket. The server stops accepting pipeline input
when queued output exceeds 1 MiB. On local close, it cancels any active
receive and waits for the final completion before recycling the file slot.

The first positive receive opens a transaction. All later requests in that
round see writes in processing order. Each ring queues sends after its own
submission step, so none of those sends can reach the kernel until the next
round, after COMMIT. WAL runs with synchronous=NORMAL. A separate process
performs passive checkpoints every 180 ms and retries after 20 ms if it
falls behind. If the log exceeds 8,192 frames with work outstanding, the
helper requests a FULL checkpoint on the next pass. A startup pipe keeps
it from opening SQLite until the parent has configured WAL.

## Data path

The C adapter uses SQLite's own B-tree API on the same connection as the
prepared write statements. It walks the timestamp index, maps the selected
IDs to their output positions and scans one interval of the likes index.
The position map lasts for one request. A wide ID range, a non-local record
or an unsuccessful seek falls back to prepared SQL. The adapter depends on
the pinned SQLite internals and the column order in schema.sql.

The adapter decodes only the needed integer and text fields. For keep-alive
feed and single-post reads, C++ serializes directly into reusable output
storage and fills in Content-Length after the last row. OpenSSL retains
the HMAC key setup and verifies the entire signed message on every write.
Stream buffers are recycled only after transmission.
No result, row or token verification is reused across requests.
