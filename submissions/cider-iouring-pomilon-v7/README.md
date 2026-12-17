# Cider io_uring v7

v7 is a Cider io_uring HTTP server backed by SQLite. One event loop drives several
rings. Idle connections wait on a multishot poll, readable connections are served
with one-shot provided-buffer receives, and SQLite work is grouped into one
transaction per completion round.

Front: direct. The server binds eight `SO_REUSEPORT` sockets on `0.0.0.0:$PORT`
and does not use Nginx.

## What is new in v7

Built on the merged v6 submission with the same pinned Cider v4 compiler
(`e54015ec83aa2b5fb814ed0e8ecac0c942688fb5`) and `--codegen=fast`.

- **Accepted-socket buffer enforcement.** `IORING_OP_FIXED_FD_INSTALL` is now
  submitted with `IOSQE_FIXED_FILE`, as required by the Linux 6.8 kernel ABI.
  The completion handler applies `SO_RCVBUF=8192` and `SO_SNDBUF=16384` to
  every accepted socket. Previously the install failed with `EBADF`, sockets
  kept ~212 KiB default buffers, and kernel socket memory caused whole-system
  OOM kills late in high-load runs. Server RSS during the final run was 66 MiB.
- **Bounded provided-buffer receive.** Each worker has a `pbuf_credit` paired
  with the 1024 x 2048 byte buffer ring. Credit is now also returned on
  completions that carry no `IORING_CQE_F_BUFFER` (EOF/error/ENOBUFS), so the
  receive path cannot slowly run out of buffers and stall connections.
- **No silently stranded re-arms.** If the re-arm ring overflows, the fd is
  deferred for close instead of being left with a sticky `CONN_REARM` flag.
- **`run_ready` state cleanup.** A buffered request that must be dropped is
  stripped of `CONN_READY`, so a later send or flush completion can re-queue it.
- **Working WAL checkpoint valve.** `wal_bound_check()` no longer skips the
  inline passive checkpoint just because the off-loop checkpoint thread has a
  pending request (`g_ckpt_wanted`). That flag is set on nearly every batch,
  so the 64 MiB high-water checkpoint effectively never ran and the WAL could
  grow past 400 MB, pushing page cache plus socket slab past the 2 GB limit.
  The inline checkpoint now runs at the high-water mark and keeps the WAL
  bounded (~75 MB in the final run).
- **Larger 65,536-entry dirty/held queues** eliminate held/dirty drops at
  320k, plus numeric `STAT` counters for error diagnosis.
- SQLite remains WAL with `synchronous=NORMAL`, one group commit per batch,
  and an off-loop passive checkpoint thread.

## Architecture

- Eight `SO_REUSEPORT` listening sockets and lazy rings with 65,535 fixed-file
  slots and 65,536 completion entries each.
- Each idle connection holds a 48-byte record and a multishot poll for
  `POLLIN | POLLRDHUP`. No receive buffer is held while idle.
- A readable connection uses a one-shot receive from the provided-buffer ring.
  A full read is drained with another receive.
- After a busy pass, the primary ring waits briefly for more completions to
  form a batch. Other rings are collected without waiting.
- Reads run from one SQLite snapshot, writes run after them, and the batch
  commits once. Responses are built in shared per-batch arenas.

## Validation

Conformance passed **42/42 locally and on the benchmark server** (Ubuntu 24.04,
kernel `6.8.0-117-generic`, 1 vCPU, 2 GB, pinned Cider v4 `--codegen=fast`).

Full 320k official-rate hold, `THINK_SCALE=1.0`, six source IPs, 60s ramp and
300s hold:

```text
TOTAL n=11,195,338 fail=5,929 (0.053%) connfail=11,439,844
      p50=1ms p95=158ms p99=265ms max=1002ms
HOLD  n=10,016,750 fail=2,544 (0.025%) p95=161ms p99=269ms
```

The run held ~33.4k rps for the full 360s with no collapse. Server-side `STAT`:
`s500=0 s503=0 s5xx=0 s4xx=0 dirty=0 held=0 enobufs=0 sendsmall=0 commitfail=0`,
`ckptinline=5854`, `rdhup=5231`, `credit=1020-1024`. Peak service memory
697 MiB, WAL 75 MB, no OOM, `soerror=0`. All observed HTTP failures are
generator-side connection/timeout events, not server error responses.

The scoring limit is under 1% errors with p95 < 500 ms and p99 < 1 s, which
this run meets with wide margin.

## Build and run

```sh
CIDER_BIN=/opt/cider-v4/build/cider CIDER_LIB=/opt/cider-v4/modules bash build.sh
PORT=80 SQLITE_PATH=/opt/challenge/run/feed.db \
  JWT_SECRET=twelve-dollar-challenge ./bin/server
```

`install.sh` builds the pinned Cider toolchain under `/opt/cider-v4`. The
submission is source only; build output is ignored by `.gitignore`.
