# Blood, io_uring and SQLite, with reads that never wait for the disk

A server for [The $12 Server Challenge](https://github.com/arjaythedev/twelve-dollar-server-challenge) written in
[Blood](https://github.com/anomalyco/blood), with a small C file for system calls and SQLite.

| | |
|---|---|
| Language | Blood 0.0.26 (official release, pinned by SHA-256 in `install.sh`) and C (`csrc/shim.c`) |
| Framework | none: raw `io_uring` |
| Database | SQLite 3.54.1, the unmodified amalgamation, pinned by SHA-256 in `build.sh` |
| Nginx or direct | **Direct**, on `HOST:PORT` |
| Needs | Linux 6.1 or later, AVX2 |

## The idea

A server that commits on the thread that serves reads stops serving reads whenever a commit
waits for the disk. On a small cloud machine that can last seconds, and one such pause can fail a
run (p99 over 1 s) that has CPU to spare. So the work is split by what can block:

- **The loop** (Blood, one thread) does the network, HTTP, JSON, tokens and every read. It
  never writes to the disk.
- **The writer** (one thread, its own connection) runs each batch of inserts as one
  transaction. A 201 leaves only after `COMMIT` has returned.
- **The checkpointer** (one low-priority thread) copies the log back into the database.

WAL mode lets the loop read while the writer commits. When a batch has committed, the loop
drops its snapshot before it sends the first confirmation, so a read that follows a confirmed
write always sees it.

## Reads

`GET /feed` and `GET /posts/:id` walk SQLite's own B-tree cursors (`sqlite3Btree*`) and write
the records straight into the response. Every request does its own walk; no result, body or
like count is kept from one request to the next. What is kept is what SQLite keeps: its page
cache and open cursors.

The feed takes the last 20 rows of `posts`. That is the order `created_at DESC, id DESC` only
while ids follow times, so each new snapshot is checked against `posts_created_at_id_idx`; if they
differ, the feed walks the index. Likes of those 20 posts are neighbours in `likes_post_id_idx`,
and one range scan counts them.

## Writes

- Token and body are checked before a write is queued. A batch starts when the writer is idle
  and 40 ms have passed since the last one began, or at once if the server is quiet.
- `synchronous=NORMAL`, foreign keys on. A pass-through VFS over `unix-excl` joins the log
  frames of a commit into large writes, all of them made before the commit returns.
- SQLite restarts its log only if a transaction begins when everything has been checkpointed.
  Once the log passes 128 MB, one batch is held for the few milliseconds that takes. Reads go on.
- Pages that only the checkpointer touched are dropped from the page cache, as is the
  checkpointed part of the log. Only this server's own files are touched.

## Connections

- Sockets live in the rings' own file tables, 65,535 per ring, so the number of connections is
  not bounded by `LimitNOFILE`. Six rings are opened at the start and up to 16 as needed.
- The server's own state is 16 bytes per connection.
- A place in a table is given up only when every operation on it has ended. The kernel runs
  `shutdown` on a worker thread that looks the place up late, so it could hit the next connection.
- Since Linux 6.13 one `io_uring_enter` runs only about 20 pieces of deferred work. The loop
  repeats it while the ring says there is more; otherwise a backlog waits unseen.
- Buffer rings fall back to `PROVIDE_BUFFERS` where the kernel refuses them.

## When there is more to do than time

If requests are served in order of arrival, a delay passes from each one to the next until all are
late. Here they are taken in this order (`src/queue.blood`):

1. those younger than 0.45 s, oldest first;
2. those up to 0.9 s old, newest first, with the capacity that is left;
3. the others, oldest first, with one pick in eight once they are 5 s old.

Nothing is dropped, and every request gets its own answer. Arrival times are estimated from the order
of completions. The two limits were chosen with the challenge's own limits in mind (p95 under
500 ms, p99 under 1 s); the order depends only on a request's age.

## Measured

On a 4-vCPU cloud VM (Xeon with AVX-512, Linux 6.18), not on the benchmark's machine. The server had
CPU 0 to itself and `tests/load.c`, not k6, used the other three, over loopback, with the challenge's
official seed. The official `test/test.sh` passes 42 of 42.

318,000 users, 60 s ramp, 5 minute hold: 33,623 requests/s, p95 30 ms, p99 51 ms, max 475 ms, no
errors, 72 % of one core, 116 MB of memory used by the server itself.

Side by side with `ficshscript-iouring-32bitx64bit` (320,000 on the board), built here from its own
scripts. Runs have 200,000 connections, a 12 s ramp and a 40 s hold (12 s at half load), in mixed order.

| Test | This server | ficshscript-iouring-32bitx64bit |
|---|---|---|
| Half load, 19,500 requests/s: p95 / p99 (2 short runs each, earlier build) | 33 / 46 ms | 10 / 13 ms |
| Near the limit of the core, pauses cut to 43-45 %: runs within p95 < 500 ms and p99 < 1 s | 8 of 9 | 4 of 9 |
| Log writes and syncs frozen 2 s in every 20 s: p95 / p99 (2 runs each) | 26 / 46 and 29 / 451 ms | 934 / 2,359 and 1,786 / 2,654 ms |
| The same: p99 of `GET /feed` | 12 ms | 2,458 and 2,818 ms |

What this says and does not say:

- The CPU time per request is about the same (22 us each at half load). This server is not cheaper;
  it is less sensitive to a slow disk and to short overload.
- Its confirmations of writes are slower in normal operation, because of the 40 ms window.
- The VM's own speed varied by up to a fifth between runs, which decides many of the runs near the
  limit. Beyond the limit both fail.
- With the whole process frozen for 1.5 s the two are about equal.
- 7 of the 9 runs near the limit were made before the last fix to how connections are closed, which
  is not on the path of these requests. The first run with a slow disk and those at half load
  also came before the present order of requests.
- Above about 240,000 connections the two could not be compared: this VM allows 20,000 files per
  process, and the other entry sizes its tables by that.

None of this predicts a score. The benchmark's machine has a different processor, kernel, disk and
network, and 2 GB of memory; the kernel needs about 4.4 KB per connection (estimated here).

## Tests

- `blood test`: tokens, HTTP, JSON and the queue. `build.sh` runs it.
- `tests/conformance.py bin/server some.db`: about 5,000 checks against a running server, with
  SQLite as the oracle: exact bytes, every error in SPEC.md, requests split at any byte, pipelines,
  half-closed and abandoned connections, places used again at once, more connections than a ring holds, 64 clients writing at
  once, and `SIGKILL` in the middle of that followed by an integrity check and a search for
  every confirmed write.
- `tests/load.c`: the user loop of `bench/load.js` as a small epoll client.
- `tests/stall.c`: a preloaded library that acts as a disk that stalls.

The `FEED_*` and `TDS_NO_PBUF_RING` variables in the source are for these tests. `start.sh` sets
none of them.

## Credits

Entries this one learned from: `ficshscript-iouring-32bitx64bit` (several rings with direct
descriptors, bounded accepts, the Ubuntu buffer-ring workaround), `blood-iouring-oh-meh` (Blood with
a C shim, the tail plan for the feed), and the entries by kensac and pavlyhalim (reads through
SQLite's B-tree API, `unix-excl`, joined log writes). The code here is written from scratch.
