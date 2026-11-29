# Independent held-write recovery, and an opt-in FIFO ready queue

Baseline: `7ef4ee1`. This is an experimental scheduling change, not an established throughput improvement. Local runs cannot establish the official score.

## Why the defaults are asymmetric
- delneg (310,000) keeps a LIFO ready queue with 8 s aging and adds a **separate Held FIFO** that answers up to 4,096 writes oldest-first in one commit. Its note: releasing only one pass's 64 answers per write window let the held set outgrow the release rate. Our baseline already has delneg's LIFO + aging, so that part is unchanged.
- kensac (310,000) and jowinjestine (300,000) instead use oldest-first ready queues. FIFO therefore ships **off by default** (`READY_FIFO=1` enables it) and is kept as a comparison switch; both 310k entries disagree about ready order, so it is not the differentiator.
- `HELD_RECOVERY` defaults on: a held write draws on its own 4,096-execution budget, so it cannot be crowded out by the ordinary per-pass quota.

## Mechanics
- Normal quota stays 256; the commit window stays 20 ms; checkpoint and accept parameters are untouched.
- Recovery runs a separate budget, at most 4,096 visited references, and a 1 ms inter-request wall-clock deadline. One SQLite request can overrun that deadline.
- Quotas charge only actual complete-request execution. Stale references cost scan budget, not execution.
- Each recovered connection executes one request; its pipelined successor rejoins Ready and consumes normal quota.
- FIFO means user-space enqueue order per ring, not global network arrival order.

## Measured result (local Docker, 8 CPUs, k6 on CPUs 1-7, server pinned to CPU 0)
One 60 s run per configuration at 2,048 VUs, mixed no-think load, fresh seed DB each time:

| config | req/s | p95 ms | p99 ms | µs/req |
|---|---|---|---|---|
| legacy | 9,623 | 293.7 | 482.4 | 42.65 |
| FIFO only | 9,242 | 362.8 | 628.1 | 47.10 |
| recovery only | 9,599 | 313.2 | 600.7 | 43.34 |
| both | 10,224 | 289.9 | 743.9 | 40.04 |

That ranking does not survive repetition: the legacy configuration rerun twice on the same binary gave 9,068 and 11,065 req/s (p99 652 and 477 ms). Spread within one configuration is larger than any between-configuration difference, and one legacy run produced 6.94 % failed requests that did not reproduce. **No throughput or latency claim is made.** The table is kept to document the noise floor.

## Limitations
- 4,096 and 1 ms are candidate values, not a measured optimum.
- The legacy switch is not byte-identical to the baseline binary: the 4,096 visited-reference cap also applies to it. Use a saved baseline binary for exact baseline measurements.
- Existing STATS expose queue size/oldest-ready, but per-window arrival/drain metrics remain a follow-up gap.
- Local Docker tests cannot establish the official 310,000 score.
