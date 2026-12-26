# Java: Millrace, io_uring and SQLite's B-tree cursors

The feed API on Millrace, my HTTP/1.1 server for Java on io_uring. Millrace does the networking and HTTP. The SQLite layer comes from [java-iouring-davidhsv](../java-iouring-davidhsv) (#393).

| | |
|---|---|
| Language | Java 27 (OpenJDK 27.0.1, fetched and checksum-checked by `install.sh`) |
| Framework | Millrace, source in `millrace/`, called through `java.lang.foreign` with no C |
| SQLite | 3.54.1 amalgamation, unmodified, compiled into `libfeed.so` with `db.c` |
| JVM | HotSpot, Serial GC, 64 MB heap |
| **Nginx or direct** | **Direct** |
| Needs | Linux 6.6 or newer with io_uring allowed |

## How it works

- One Millrace shard (one thread) serves every connection.
- A pass waits for 1,024 completions or 4 ms, whichever comes first, and is one SQLite transaction. Millrace calls `beforeEachSend` before any response of the pass reaches the kernel, and the commit happens there. If it fails, the connections answered in that pass are closed.
- `GET /feed` and `GET /posts/:id` move SQLite's own B-tree cursors. Nothing read is kept between requests.
- A `POST` is validated on arrival, deferred, and run up to 5 ms later with the other waiting writes in one commit. Its response waits for that commit.
- WAL with `synchronous=NORMAL`. A second thread checkpoints.

## What was added to Millrace for this entry

`millrace/` is a Linux-only copy of the framework with these additions:

- one path parameter per route, and a not-found handler
- `Response.defer()` and `Pass.answer()`, for responses that wait
- `beforeEachSend`, a hook between handling a pass and sending it
- direct descriptors in several rings per shard, so `LimitNOFILE` does not cap the connections
- send buffers that grow on demand, and pooled buffers for partial requests

## Tuning, measured

Variants ran at the same moment on separate CPUs of an arm64 Docker VM, rotating CPUs, 8 rounds each. CPU per request against the version before:

| Change | 24,000 req/s | Full load | Kept |
|---|---|---|---|
| Passes of up to 4 ms instead of 1 ms | -6.6 % (all 8 rounds) | no change | yes |
| Request parser reads 8 bytes at a time | no change | -1.6 % | yes |
| Huge pages for malloc | +1.0 % | -1.9 %, mixed | no |
| Writes grouped for 20 ms instead of 5 ms | mixed | -3.1 %, mixed | no |

The 4 ms wait adds about 3 ms to the median response at moderate load.

## Tests

On arm64, in an Ubuntu 24.04 container: `test/test.sh` 42/42, and the same answers as java-iouring-davidhsv in 26 edge cases (pipelining behind writes, split requests, half-closed connections). Five `kill -9` rounds with 16 writers lost none of 17,120 acknowledged posts. The faster parser gave the same answers as the old one on 6,000 fuzzed requests. Not run on x86-64 yet.

## Credit

From java-iouring-davidhsv (#393, MIT): `db.c`, `feed.h`, `train/train.py`, the build scripts, `Json`, `Jwt`, `Out`, `Buf`, `Vec`, most of `Api` and `N`, and the checkpoint policy. The ring settings follow its `net.c`, which follows rust-iouring-kensac (#264).
