# Python with AlphaAPI

Uses Ubuntu 24.04's CPython 3.12, AlphaAPI `0.3.0b0`, and rsloop `0.1.70`.
The build compiles the pinned SQLite 3.54.1 amalgamation into a Python extension
and rebuilds AlphaAPI's native module from the PyPI source archive with the
included patches. The pinned pyaio bridge uses its overflow queue when the
bounded request queue is full.

Serves HTTP directly on `0.0.0.0:80`, without Nginx. `start.sh` reads
`SQLITE_PATH`, `JWT_SECRET`, `HOST`, and `PORT`. AlphaAPI serves HTTP/1.1 with
keep-alive and uses one runtime worker for the single-vCPU VM. The Linux
transport uses io_uring registered descriptors to serve more connections than
the process descriptor limit allows. AlphaAPI's native JWT policy verifies
write requests and emits the challenge's 401 bodies.

Each feed or post request reads SQLite and builds its own response. The B-tree
fast path uses a read transaction per request. Each feed lookup reads the 20
newest IDs from the ordering index and counts their likes in one range scan
when the IDs are close together. Unsupported records and wide ID ranges fall
back to prepared SQL.

Writes run on one dedicated thread and SQLite connection. Each write response
waits for its SQLite statement to finish. SQLite uses WAL, an 8 MiB page cache
per connection, and up to 32 MiB of database mapping. Each authenticated request
verifies its HS256 signature and expiration.

The AlphaAPI source is patched for the challenge's 23-byte JWT secret, exact
401 messages, and the registered-descriptor transport. The build uses
`target-cpu=native` so the Rust core and SQLite extension match the benchmark
box. The B-tree strategy follows
[kiwamizamurai's PyPy submission](https://github.com/arjaythedev/twelve-dollar-server-challenge/pull/284).

Earlier validation of the batched implementation on one pinned logical CPU with a 2 GB memory cap:

| Users held 5 min | req/s | p95 | p99 | errors | peak RAM |
|---:|---:|---:|---:|---:|---:|
| 150,000 | 15,598 | 410 ms | 565 ms | 0 | 790 MB |

From the challenge repository root, generate the seed with
`bash seed/make-seed.sh`, then run
`bash test/run.sh submissions/python-alphaapi-amogus-gggy` after installing
the runtime with `install.sh`.
