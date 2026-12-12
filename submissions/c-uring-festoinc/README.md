# C++20 and C with io_uring

Direct HTTP/1.1 on HOST and PORT. No Nginx or web framework. The build targets
Ubuntu 24.04 x86-64 with GCC 13, liburing 2.5, Jansson 2.14 and OpenSSL 3.0.13.
The SQLite 3.54.1 amalgamation is SHA-256 checked before compilation.
Linux must permit io_uring with direct accept, provided buffers and deferred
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

One thread visits all six rings per round. The ring that waits for work
rotates each round. Each socket alternates one receive with one or more
sends. This lets slow readers apply backpressure without an unbounded
response queue. Idle sockets have no request buffer. Receives borrow 2 KiB
blocks from their ring, and fragmented input survives in a stream object.

The first positive receive opens a transaction. All later requests in that
round see writes in processing order. Each ring queues sends after its own
submission step, so none of those sends can reach the kernel until the next
round, after COMMIT. WAL runs with synchronous=NORMAL. A separate process
performs passive checkpoints every 300 ms. A startup pipe keeps it from
opening SQLite until the parent has configured WAL.

## Data path

The C adapter uses SQLite's own B-tree API on the same connection as the
prepared write statements. It walks the timestamp index, maps the selected
IDs to their output positions and scans one interval of the likes index.
The position map lasts for one request. A wide ID range, a non-local record
or an unsuccessful seek falls back to prepared SQL. The adapter depends on
the pinned SQLite internals and the column order in schema.sql.

The C++ layer escapes strings in 16-byte blocks and verifies each HS256
signature with OpenSSL. Stream buffers are recycled only after transmission.
No result, row or token verification is reused across requests.
