# Blood feed server

Direct HTTP/1.1 on the supplied IPv4 `HOST` and `PORT`. The challenge host
uses `0.0.0.0:80`. This entry does not need Nginx.

| Component | Version |
| --- | --- |
| Language | [Blood](https://github.com/anomalyco/blood) 0.0.25 with `--opt 3`, full link-time optimization and a profile recorded during the build |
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
SQLite's file-local cursor API, two thin file layers, a page-cache allocator
and a passive, low-priority checkpoint worker.

`build.sh` compiles C and Blood with the same LLVM so that small calls between
them can be inlined. It first builds an instrumented server, runs it on
loopback against a scratch database with made-up traffic
([src/train.blood](src/train.blood)), and optimizes for the branches it
took. Nothing but the branch counts is kept. If that run fails, the build
falls back to the system C compiler, without a profile or link-time
optimization.

### Connections

Eight reuse-port listeners absorb connection bursts. Bounded direct accepts
fill fixed-file tables. The server sizes each table from the current descriptor
limit. Six rings are opened at startup, because their kernel memory is hard to
find once the machine is full of sockets. Two more can follow. It never raises
the descriptor limit. A generation number keeps late completions from reaching a reused slot.

An idle client costs two 32-bit words in application memory. Active requests
share a pool of exchange buffers. A waiting read normally retains only its slot,
requested ID and arrival time. Partial requests, pipelines and pending sends keep their
buffers until the operation finishes. The receive path returns storage in
batches, including on kernels that require legacy provided buffers.

After replies are submitted, a pass that saw a small burst waits up to
1.6 ms on one ring so nearby requests share the next receive pass. It never
waits while reads are queued.

Each pass first takes the completions that have arrived (up to about 8,192 per
ring), so receive buffers
go straight back to the kernel and waiting requests cost a few bytes each. It
then answers up to 192 reads. Normally that is all of them, in arrival order.
Behind that, it starts with the newest, which can still carry the
acknowledgement for their request, and takes a share from the oldest end of
the queue. That share grows with the queue, up to a quarter of the pass, so
every request gets its turn. A queue that formed less than 32 ms ago is cleared
half from each end.

One response is allowed in flight per connection. The server handles short
sends and reads the next pipelined request only after finishing the previous
reply. It accepts Content-Length framing and closes on unsupported transfer
encodings. It does not use HTTP compression.

### Live reads

Each feed request walks SQLite's chronological index for up to 20 real row
IDs, then seeks posts, authors and matching likes through SQLite. Sparse IDs,
timestamp ties and out-of-order inserts keep the SQL ordering. The last
key of the likes index gives a fresh upper bound on which posts can have
likes. The server reads that key for each feed and each single post. If the largest indexed
post ID is less than the one being read, that post has no likes.

A batch of reads shares one SQLite snapshot. The snapshot and its cursors stay
open for the next batch only if the header of SQLite's log index is unchanged,
which is checked before every batch. Every commit by any process changes that
header, and SQLite compares the same bytes when it opens a snapshot, so no read
sees older data than a new snapshot would show. A pass without events closes
them, and so does every write. Keeping them is an idea from 32bitx64bit's entry;
the check is ours.

Each request does its own index walk or lookup. The application calls SQLite to
seek and fetch each payload, including overflow pages. It decodes the fixed
schema in Blood and falls back to prepared SQL if a record, schema cookie or
lookup is unsuitable. It keeps no rows, counts, serialized responses or
signature results for later requests.

The JSON encoder copies text and checks it for control characters, quotes and
backslashes in the same pass, 16 bytes at a time. A row that needs escapes, or
is unusually long, takes a slower path. A feed is assembled in one reused
buffer and copied out once.

SQLite's 50 MiB page cache sits in memory backed by 2 MiB pages where Linux
offers them, reserved at startup. A wrapper around SQLite's page cache
interface keeps one scratch page number from making later commits scan the
whole cache. Both use SQLite's public configuration interface.

### Writes

Blood verifies every bearer signature and validates the claims on every
authenticated request. Valid writes that arrive within 12 ms, up to 96 of
them, share one SQLite transaction in WAL mode with `synchronous=NORMAL`.
Responses stay out of the send queues until the transaction commits. A failed
commit turns the batch into errors.

SQLite writes each log frame as a header and a page. A thin VFS over the
system one holds the frames of a commit and writes them together, before SQLite
publishes the transaction, so a write error still fails the commit. It fills
the last 4 KiB page with zeros, which SQLite never reads as a frame.

A second SQLite connection, owned by a low-priority worker thread, runs a
passive checkpoint every 16,384 new frames (about 64 MiB of log). Its VFS and
the worker ask Linux to start writing dirty pages early, in small steps, so
that they don't pile up and stall the event loop. These are hints. All of
SQLite's own syncs still run. After each checkpoint the worker tells Linux it
may drop the copied part of the log and clean pages of the database from
memory. It only does this for the database file and its log.

The log starts over once it holds about 2 GiB, or a quarter of the free disk
space at startup if that is less. For that moment the event loop holds back the
next write batch, for at most about 80 ms or 256 queued writes, while reads
go on. An external reader with an old snapshot delays the restart, as in stock SQLite.
So does a disk that cannot copy pages back as fast as they are logged: the log
then keeps growing until the load drops. When the load drops the log restarts
sooner by itself.

## Credits

The challenge entries by [kensac](../rust-iouring-kensac),
[32bitx64bit](../ficshscript-iouring-32bitx64bit) and
[oh-meh](../blood-iouring-oh-meh) informed the index walk, cursor pools,
multi-ring scheduling and Blood bindings. These ideas also come from
32bitx64bit's entry (#621), with our own code: the buffer ring retry on Ubuntu
6.8, joined log writes, the page renumbering, huge pages for the page cache and
answering the newest reads first under pressure. It credits delneg's
[fsharp-uring](../fsharp-uring-delneg) for several of them. The token verifier draws on our
Blood multicore server. Blood is pre-alpha and this entry targets the
challenge's fixed schema and workload.
