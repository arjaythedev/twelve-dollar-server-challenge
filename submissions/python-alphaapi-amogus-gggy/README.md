# Python with AlphaAPI

Uses Ubuntu 24.04's CPython 3.12, AlphaAPI `0.3.1b0`, and rsloop `0.1.70`.
The build compiles the pinned SQLite 3.54.1 amalgamation into a Python extension
and rebuilds AlphaAPI's native module with the included patches. The pinned pyaio
bridge uses its overflow queue when the bounded request queue is full.

Serves HTTP directly on `0.0.0.0:80`.
`start.sh` reads `SQLITE_PATH`, `JWT_SECRET`, `HOST`, and `PORT`.
AlphaAPI serves HTTP/1.1 with keep-alive and uses one runtime worker for the
single-vCPU VM. The Linux transport uses io_uring registered descriptors to
serve more connections than the process descriptor limit allows. AlphaAPI's
native JWT policy verifies write requests and emits the challenge's 401 bodies.

Reads enter a transient batch, capped at 256 requests or 50 ms. Identical
feed/post IDs in that batch share one B-tree lookup and response object; all
unique IDs use one SQLite read transaction and one cursor setup. The batch is
discarded after responses are built. The feed reads the 20 newest IDs from the
ordering index and counts likes in one range scan when the IDs are close
together. When a post from that feed is also requested in the same batch, both
responses use the row already serialized from that snapshot. The extension
serializes directly into compact JSON. Unsupported records and wide ID ranges
fall back to prepared SQL on the same connection.

Writes also batch up to 256 requests or 50 ms and commit together. Each write
response waits for that batch's SQLite commit. The single HTTP worker reuses
one SQLite connection and its prepared statements. SQLite uses a 16 MiB page
cache per connection and can memory-map up to 256 MiB of the database. Each
authenticated request verifies its HS256 signature and expiration.

The B-tree strategy follows
[kiwamizamurai's PyPy submission](https://github.com/arjaythedev/twelve-dollar-server-challenge/pull/284).

From the challenge repository root, generate the seed with
`bash seed/make-seed.sh`, then run
`bash test/run.sh submissions/python-alphaapi-amogus-gggy` after installing
the runtime with `install.sh`.
