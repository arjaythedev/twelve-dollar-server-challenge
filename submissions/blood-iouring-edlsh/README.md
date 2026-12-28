# Blood feed server

Direct HTTP/1.1 on the supplied IPv4 `HOST` and `PORT`. The challenge host
uses `0.0.0.0:80`. This entry does not need Nginx.

| Component | Version |
| --- | --- |
| Language | [Blood](https://github.com/anomalyco/blood) 0.0.25 with `--opt 3` |
| Framework | None |
| Transport | liburing 2.15 and Linux io_uring |
| Storage | SQLite 3.54.1, the unmodified amalgamation |

The build pins the compiler and both source archives by SHA-256. The
target is Ubuntu 24.04 on x86-64. Linux arm64 is also supported for local
testing. The kernel must allow io_uring with deferred task work, fixed
files and multishot receive.

## Run the checks

Start at the repository root with the standard seed in place.

```sh
sudo bash submissions/blood-iouring-edlsh/install.sh
bash test/run.sh submissions/blood-iouring-edlsh
python3 submissions/blood-iouring-edlsh/integration.py
```

The second command builds the executable and runs the challenge suite on
a private database copy. The third starts its own instance under a small
descriptor limit. It exercises multiple rings, request fragmentation,
HTTP pipelining and write ordering. It kills the server after acknowledged
writes, reopens the database and checks the data and SQLite integrity.

For a standalone run, set `SQLITE_PATH` to a fresh copy of the seed, supply
`JWT_SECRET`, `HOST` and `PORT`, and run `bash start.sh` from this directory.
The process stays in the foreground.

## Design

Blood owns the event loop, connection state, HTTP framing, routing, JWT
verification, read plans, SQLite record decoding, transaction order and
JSON serialization. The C bindings expose liburing's inline functions,
SQLite's file-local cursor API and a passive checkpoint worker.

### Connections

Eight reuse-port listeners absorb connection bursts. Bounded direct accepts
fill fixed-file tables. The server sizes each table from the current descriptor
limit and opens additional rings on demand, up to eight. It never raises that
limit. A generation number keeps late completions from reaching a reused slot.

An idle client costs two 32-bit words in application memory. Active requests
share a pool of exchange buffers. A waiting read normally retains only its slot,
requested ID and arrival time. Partial requests, pipelines and pending sends keep their
buffers until the operation finishes. The receive path returns storage in
batches, including on kernels that require legacy provided buffers.

After replies are submitted, a pass that saw a small burst waits up to
1.6 ms on one ring so nearby requests share the next receive pass. It never
waits while reads are queued.

Each pass services a bounded number of reads. Recent reads and reads that
have already waited 20 ms use separate first-in, first-out queues. This
gives new replies a chance to carry the acknowledgement for the request
while older requests still make progress. The older queue gets a guaranteed
share that grows with the age of its first entry and all spare capacity.

One response is allowed in flight per connection. The server handles short
sends and reads the next pipelined request only after finishing the previous
reply. It accepts Content-Length framing and closes on unsupported transfer
encodings. It does not use HTTP compression.

### Live reads

Each feed request walks SQLite's chronological index for up to 20 real row
IDs, then seeks posts, authors and matching likes through SQLite. Sparse IDs,
timestamp ties and out-of-order inserts keep the SQL ordering. The last
key of the likes index gives a fresh upper bound on which posts can have
likes. The server reads that key for each feed. If the largest indexed
post ID is less than the one being read, that post has no likes.

A batch of reads shares one SQLite snapshot. Each request does its own
index walk or lookup. Cursors live only for that transaction. The application
calls SQLite to seek and fetch each payload, including overflow pages. It decodes
the fixed schema in Blood and falls back to prepared SQL if a record,
schema cookie or lookup is unsuitable. It keeps no rows, counts, serialized
responses or signature results for later requests. All cursors close before
a write transaction.

The JSON encoder checks 16 bytes at a time for control characters, quotes
and backslashes. It writes ordinary spans in one copy and escapes individual
special characters. Even the final overlapping vector stays inside the slice.

### Writes

Blood verifies every bearer signature and validates the claims on every
authenticated request. Valid writes share a short SQLite transaction in WAL
mode with `synchronous=NORMAL`. Responses stay out of the send queues until
the transaction commits. A failed commit turns the batch into errors. A
second SQLite connection, owned by a worker thread, runs a passive
checkpoint once the log reaches 1,024 frames (about 4 MiB). While it runs,
the event loop keeps serving reads and holds back the next write batch for
at most about 80 ms or 256 queued writes. That gap lets the checkpoint catch
up so SQLite can reuse the log. An external reader holding an old snapshot
can still delay reuse. After every 32 complete checkpoints the worker tells
Linux it may drop clean pages of the database file, because SQLite's own
page cache already holds the working set.

## Credits

The challenge entries by [kensac](../rust-iouring-kensac),
[32bitx64bit](../ficshscript-iouring-32bitx64bit) and
[oh-meh](../blood-iouring-oh-meh) informed the index walk, cursor pools,
multi-ring scheduling and Blood bindings. The token verifier draws on our
Blood multicore server. Blood is pre-alpha and this entry targets the
challenge's fixed schema and workload.
