# Request scheduling

## Current policy

Ready requests are served **LIFO with aging**. New ready entries are pushed at the
front; `pop_ready` takes the front entry (newest) unless the queue's oldest entry
(back) has waited at least 8 s, in which case alternating eligible pops within each pass take the oldest
instead, and once the oldest has waited 16 s it is taken unconditionally.
`READY_FIFO=1` selects strict oldest-first instead: the queue is then drained from
the back and newly received bytes are appended rather than executed immediately.

The rationale is the 290,000 run (`89861f2`) and fsharp-uring-delneg #437. A strict
FIFO makes a delayed VU's request wait behind the whole backlog, and a late reply
also produces a bare ACK on that VU's next iteration (delneg measured about +20 %
CPU per request); the 230,000 run with whole-queue FIFO produced a p99 of 3.08 s.
Aging gives old work a share of successful pops; it is not an end-to-end
latency bound. The alternating-pop counter resets at each pass.

Each pass has an execution budget (default **256**; `ANSWERS` overrides it).
`89861f2`, which held 290,000 officially, used 256: at about 27 µs per request a
pass is about 6.9 ms and COMMIT runs about 98 times per second. 2,048 makes a pass
about 55 ms and queueing amplifies p99; `8392fe2` combined 2,048 with FIFO and
scored 250,000.

The event loop executes queued work before harvesting fresh completions, then keeps
draining and reaping every ring even after the budget is exhausted.

Writes: admission opens every pass by default (`COMMIT_WINDOW_MS=0`), the pass's
writes commit at its end, and a dirty transaction never survives into the next pass.
A positive window instead holds new write requests in the global Held FIFO until
that many milliseconds have passed since the last commit. Held has an independent
recovery budget (up to 4,096 executions and a 1 ms recovery slice), with at most
4,096 visited references. Executed recovery requests consume only
the recovery budget, not the normal 256 answers. The 1 ms slice is checked between
requests and cannot interrupt a single SQLite call. Pipeline suffixes return to
Ready and later consume the normal budget. `HELD_RECOVERY=0` selects shared-budget
recovery instead. The write gate and commit
barrier remain authoritative: write responses are published only after the commit
succeeds.

Recovered responses keep the current pass on a zero-timeout ring entry until
commit/publication, without making the following empty pass busy. Checkpoint
boundary requests are checked before recovery and again at the end of the pass;
this releases an old read snapshot sooner but does not bound background I/O time.

## Competitive context

- delneg #437 uses LIFO plus aging for ready requests and a separate Held FIFO,
  with up to 4,096 writes released in a pass. This implementation follows that
  shape; held recovery is independent of the normal budget.
- kensac #264 and jowinjestine #486 use oldest-first ready scheduling and 2,048
  answers per pass. kensac scored 310,000 with that setting, but their pass cost
  differs. On this implementation the 290,000 README records 2,048 as harmful, and
  the official `8392fe2` result moved backwards with it.
- The current official baseline is `343346c`: 295,000 held for five minutes,
  p99 178.9 ms and no errors; 310,000 passed two minutes but failed the five-minute
  hold at p99 3.68 s. It retains 256 answers, LIFO + aging and per-pass commit.
  The current algorithm candidate has no official capacity result yet.

## Historical local comparison

The following 60-second, 2,048-VU mixed-load runs used older scheduler variants
(opt-in FIFO, shared versus independent recovery) and are retained only as
historical noise-floor data. They do not measure the current defaults:

| config | req/s | p95 ms | p99 ms | µs/req |
|---|---:|---:|---:|---:|
| legacy | 9,623 | 293.7 | 482.4 | 42.65 |
| FIFO only | 9,242 | 362.8 | 628.1 | 47.10 |
| recovery only | 9,599 | 313.2 | 600.7 | 43.34 |
| both | 10,224 | 289.9 | 743.9 | 40.04 |

The legacy rerun gave 9,068 and 11,065 req/s (p99 652 and 477 ms); within-configuration
variation exceeded the between-configuration differences. One legacy run had 6.94 %
failed requests, which did not reproduce. No throughput or latency claim is
supported by these runs.
