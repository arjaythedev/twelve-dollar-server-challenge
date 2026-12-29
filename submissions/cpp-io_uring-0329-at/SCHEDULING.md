# Request scheduling

## Pass structure

One pass runs these phases in order (single event-loop thread):

1. **Phase 0 — deferred task_work flush.** For every ring, if `IORING_SQ_TASKRUN` or `IORING_SQ_CQ_OVERFLOW` is set, issue one `io_uring_enter` with `IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG`, zero timeout and `min_complete = cq_ready + 256` (capped at half CQ). No syscall when no flag is set. This avoids the kernel's ~20 task-work-per-enter limit while keeping secondary rings asleep. Idle `DEFER_TASKRUN` rings never wake the thread on their own.
2. **Phase 1 — reads.** Reset the pass answer budget (`ANSWERS`, default 192) and write-validation counter. Pre-reap head salvage from the ready queue, then reap rings in a rotating order; when more than one ring has CQEs and total CQEs exceed the answer budget, each ring gets a proportional slice (min 32). Recv completions either execute a read inline (if budget remains), validate a write into the held FIFO, or push a 24-byte `ReadyReq` onto the ready queue when the budget is exhausted (no raw request copy for reads). Then bounded `ENOBUFS` recovery reads (`read_rounds`: up to 8 rounds, 16384 reads total, ≤1024 per ring per round), then post-reap ready draining.
3. **Phase 2 — writes.** If not inside a checkpoint hold and held writes exist, a write batch opens when `held_len >= WWIN_BATCH` (96), when `now - last_commit >= WWIN` (12 ms), or when the oldest held write has waited `WWIN`. All open B-tree cursors are closed in LIFO order, then up to 896 held writes (4 ms cap) execute in one SQLite transaction. Their responses are staged, not sent.
4. **Phase 3 — commit barrier.** `COMMIT` (or carry the read-only transaction over when nothing was written). Staged write responses are released only after a successful `COMMIT`; on failure every staged write response becomes `500` and its connection closes. Then the checkpoint state machine ticks, accept rollover and housekeeping run, queued sends are submitted (secondary rings submit-only, ring 0 submit+flush or batched wait).

## Ready queue: LIFO with `slo_salvage` head quotas

`ReadyReq` entries are pushed at the tail and normally popped from the tail (newest first). This keeps fresh requests from waiting behind an overload backlog (a delayed reply also causes an extra bare ACK on the next client iteration). Head quota per pass (computed from the oldest live entry):

| oldest age | condition | head (FIFO) share |
|---|---|---|
| < 35 ms and len ≤ 1024 | shallow spill | 50% (pre-reap) |
| ≥ 400 ms | SLO salvage | 25% |
| > 950 ms | uncork trickle | min(8, max(1, budget/16)) |
| ≥ 8 s | deep aging | 50% |
| ≥ 24 s | failsafe | 100% |
| otherwise | pure LIFO | 0 |

`drain_ready_post` first serves fresh entries from the tail while age < 35 ms (DelACK shield), then applies the head quota, then drains the remainder LIFO from the tail. `READY_FIFO=1` switches to strict oldest-first for A/B. Stale entries (closed/generation mismatch) are skipped without consuming budget; PART_FALLBACK entries that hit the per-pass write-validation cap (512) are re-queued and bounded by a spin guard.

## Held writes

Every write request is fully validated in Phase 1 (JWT signature/claims first, then id/JSON/body rules and post existence). Valid writes enter the global FIFO as `HeldWrite`: likes are just (uid, post_id), creates copy the trimmed body and token username bytes into a 16 MiB bump arena (reset when the queue empties), so the raw HTTP bytes can be discarded immediately and no request is parsed or authenticated twice. A connection with a held write answers later requests only after that write's response is sent, preserving per-connection order.

## Scheduling tuning

Defaults: `ANSWERS=192`, `WAIT_US=2000`, `WAIT_MIN=128`, `MR_WAIT=128`, `WWIN=12`, `WWIN_BATCH=96`. Active load uses scaled batched waits (`min_complete = cq_ready + max(24, WAIT_MIN/active_rings)`, capped at CQ/4); two consecutive quiet passes drop to a 1-completion/1 ms wait. A busy pass with more work pending (ready queue, held writes due, recovery reads, CQ cap hit, or accumulated pending CQEs) skips waiting and immediately enters the kernel to submit and collect. When writes are held more than 15 ms during a checkpoint tail pass, the loop sleeps 200 µs after entering so the nice-19 checkpoint thread gets CPU.

## Checkpoint interaction

While `dbx_writes_held()` is true (only near the soft/hard WAL bound), Phase 2 is skipped and new valid writes accumulate in the held FIFO; reads and ready processing continue. When the tail checkpoint finishes, the loop ends the carried read transaction, sets rewind-pending, and the next commit rewrites the WAL from frame 1 (journal_size_limit=-1 reuses the allocated file). Checkpoint frames and `min(8 GiB, free disk / 2)` soft bound are configurable via `CKPASS`, `HOLDRIDE`, `HOLDMAX`, `WALKICK_MB`, `DBDROP_MS`.
