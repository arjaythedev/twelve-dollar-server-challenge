# Request scheduling

## Current policy

The scheduler uses a strict FIFO ready queue: requests enqueue at the front and execute from the back. Newly received requests append behind work already queued for that connection instead of bypassing it. The event loop executes queued requests before fresh completions, then continues draining and reaping every ring even when the execution budget is exhausted.

Each pass has a normal execution budget (default 2,048; `ANSWERS` overrides it). Held writes use an independent recovery budget, enabled by default, of up to 4,096 executions with a 1 ms inter-request deadline. Actual held request executions still consume the normal answer budget. The write gate and commit barrier remain authoritative; write responses are published only after successful commit.

FIFO is intended to stop fresh arrivals repeatedly overtaking old ready work during overload. The 2,048 default matches rust-iouring-kensac #264's 310k configuration. Neither change has been validated by an official five-minute hold on this implementation; treat them as candidates, not proven score improvements.

## Competitive context

- delneg #437 uses LIFO plus aging for ready requests and a separate Held FIFO, with up to 4,096 writes released in a pass. This implementation retains independent held recovery but uses FIFO for ready work.
- kensac #264 and jowinjestine #486 use oldest-first ready scheduling. Their scores do not prove FIFO alone explains capacity; ring layout, read recovery, batching, and checkpoint policy also differ.
## Historical local comparison

The following 60-second, 2,048-VU mixed-load runs used the older scheduler and are retained only as historical noise-floor data. They do not measure the current FIFO/2,048 configuration:

| config | req/s | p95 ms | p99 ms | µs/req |
|---|---:|---:|---:|---:|
| legacy | 9,623 | 293.7 | 482.4 | 42.65 |
| FIFO only | 9,242 | 362.8 | 628.1 | 47.10 |
| recovery only | 9,599 | 313.2 | 600.7 | 43.34 |
| both | 10,224 | 289.9 | 743.9 | 40.04 |

The legacy rerun gave 9,068 and 11,065 req/s (p99 652 and 477 ms); within-configuration variation exceeded the between-configuration differences. One legacy run had 6.94% failed requests, which did not reproduce. No throughput or latency claim is supported by these runs.
