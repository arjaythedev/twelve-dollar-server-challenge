//! The event loop (ADR 0003): one thread, uring-kit transport, pass-based
//! group commit. Reads run at one snapshot; writes batch through rusqlite;
//! COMMIT lands before the pass's responses flush; reader.refresh() at the
//! start of the next pass advances the snapshot.
//!
//! Transport (exact uring-kit semantics):
//! - `add_listener` arms a single-shot Accept SQE; the engine re-arms it on
//!   every completion (drain path). The Accept CQE's result IS the new fd.
//! - reads: UNREGISTERED vectored reads into each connection's own
//!   stable heap buffer (no RLIMIT_MEMLOCK dependency); CQE result =
//!   bytes, 0 = peer close. Partial reads cannot occur on a stream
//!   socket read; short reads cannot occur either (read returns what
//!   the kernel has, up to the buffer size).
//! - sends: `write_vectored` from per-connection outbox buffers (stable
//!   until the write CQE; popped after). One write in flight per connection;
//!   on its completion: pop outbox front, send next, else re-arm read.
//!
//! Pass order: drain CQEs -> parse -> reads at the current snapshot ->
//! write batch (BEGIN; inserts; COMMIT) -> responses built from post-commit
//! data -> send -> (next pass) reader.refresh() advances the snapshot.

use std::collections::{HashMap, VecDeque};
use std::io;
use std::net::SocketAddr;
use std::os::fd::{AsRawFd, RawFd};
use std::time::Duration;

use uring_http::http::{parse, ParseError};
use uring_http::json;
use uring_kit::engine::{Engine, Cqe};use uring_kit::net;
use uring_kit::token::{Op, Token};

use crate::config::Config;
use crate::handlers;
use crate::router::{self, errors, Dispatch, Route};
use crate::store::Store;

const RECV_BUF_SIZE: usize = 2048;
/// Direct-descriptor slot table size (URING_SLOTS): connections live in
/// the kernel's registered-files table without consuming RLIMIT_NOFILE.
/// 400k slots ≈ 3MB of kernel memory; the token's 20-bit slot field
/// addresses up to 1M.
const SLOT_COUNT: u32 = 400_000;
/// The SO_REUSEPORT listeners: each owns one registered-table slot
/// (slots 0..LISTENER_COUNT are the listeners; connections start after)
const LISTENER_COUNT: usize = 4;
/// Ring: 32k SQ (kernel max for a plain ring; SQPOLL clamps lower).
/// The SQ only holds queued-but-unsubmitted SQEs — a burst drain of a
/// 16k-connection pass re-arms that many recvs in ONE batch, which a
/// 4096 ring cannot hold (push degrades to mid-batch submits). CQ is
/// auto-sized 2x. The PR #547 benchmark (16,000 users, arjay
/// 2026-12-02) reset connections past ~16.5k with CPU at 30% —
/// headroom everywhere except the queue depth.
const RING_ENTRIES: u32 = 32_768;
/// Max concurrent connections. PR #547's 16,384 hard cap was the
/// benchmark wall: admit() closed beyond it and k6 reconnects surfaced
/// as resets/EOFs from 16,500 users. The real budget is RAM: ~4KB of
/// userspace per connection (recv buf + state + graveyard overlap) is
/// ~260MB at 65k, plus SQLite caches and transient outboxes — fits the
/// 2 GB box with the LimitNOFILE=65535 systemd ceiling (leave a few
/// fds for listener/db/ring).
const POOL_CAPACITY: usize = 65_000;
/// hard cap on request head+body bytes (SPEC bodies <= 500 chars)
const MAX_REQUEST: usize = 64 * 1024;
/// pipelined requests drained per read burst
const MAX_PIPELINED: usize = 8;
/// The pass-batching window: after the first completion of a burst,
/// keep draining (non-blocking polls, ≤5ms slices) until this many
/// microseconds have passed, then run ONE pass for the whole batch.
/// The pass boundary (BEGIN/COMMIT + the shim's read-mark cycle +
/// the cursor churn) costs ~400µs; at 2.2 requests per pass that was
/// ~175µs/req — the dominant term in arjay's 145µs/req measurement.
/// Batching to ~64 requests/pass amortizes it to ~6µs/req. The added
/// latency per request is bounded by the window (~20ms, vs the 500ms
/// gate). LOOP_STATS logs the resulting batch sizes.
const BATCH_WINDOW_US: u64 = 20_000;
/// A connection idle at least this long gets `Connection: close` on
/// its next response and the server closes it after the write — the
/// graceful churn that multiplexes the fd budget past the NOFILE
/// wall at high VU counts (the VU model idles 5-15s between cycles:
/// ~18% of the VUs hold a connection at any instant -> ~55k conns at
/// 300k users, under NOFILE=65535).

/// One queued response: header block + body as two owned pieces, plus
/// partial-write progress (a writev may flush less than the frame; the
/// rest resends on the next Op::Write — truncation bug fixed in passing).
struct OutFrame {
    head: Vec<u8>,
    body: Vec<u8>,
    head_off: usize,
    body_off: usize,
}

/// A conn moved off the live table at close: its buffers stay valid
/// until the close CQE AND every op that was in flight at close time
/// has completed (see the `graveyard` field comment).
struct GraveEntry {
    token: Token,
    conn: Conn,
    pending_ops: u8,
    /// Direct-descriptor mode: the Fixed-close op is submitted only
    /// after `pending_ops` drains (the kernel returns EBUSY for closing
    /// a registered file with ops in flight); normal-fd mode closes
    /// immediately (close(2) semantics tolerate in-flight ops — the
    /// buffers outlive them via this entry).
    close_submitted: bool,
}

impl OutFrame {
    fn remaining(&self) -> usize {
        self.head.len() - self.head_off + (self.body.len() - self.body_off)
    }
}

struct Conn {
    fd: RawFd,
    generation: u32,
    /// fixed per-connection receive buffer (unregistered; stable address)
    recv_buf: Vec<u8>,
    /// request-stream accumulation
    buf: Vec<u8>,
    /// consumed prefix of `buf`
    consumed: usize,
    /// responses awaiting send (front is in flight). E06: head and body
    /// sent as separate iovecs — no body memcpy into the frame buffer.
    outbox: VecDeque<OutFrame>,
    last_active: u64,
    /// a recv or write SQE is in flight on this fd (the ping-pong keeps
    /// at most one). Counted by the graveyard: the kernel writes into
    /// the recv buffer until the op's CQE lands even after close(2).
    op_in_flight: bool,
}

struct Queued {
    fd: RawFd,
    generation: u32,
    kind: QueuedKind,
}

enum QueuedKind {
    Health,
    Feed,
    PostGet(i64),
    /// Owned bytes: username + body concatenated (split at
    /// username_len). The pass cap (MAX_PASS_BATCH) can leave items
    /// queued across the scratch arena's per-pass clear — ranges into
    /// that arena were the 109k ladder's 1-in-9 create failures
    /// (SCRATCH RACE 500s + per-fire stderr stalls).
    PostCreate { user: i64, username_body: Vec<u8>, username_len: usize },
    PostLike { user: i64, post: i64 },
    Error((u16, &'static str)),
}

pub struct Server {
    cfg: Config,
    store: Store,
    engine: uring_kit::uring::UringEngine,
    /// SO_REUSEPORT listeners: the kernel load-balances SYNs across them
    /// (each keeps its own accept backlog); fds stay alive here
    listeners: Vec<std::net::TcpListener>,
    conns: HashMap<RawFd, Conn>,
    /// generation -> fd; generations are monotonic per admitted conn
    next_generation: u32,
    /// closed conns awaiting their close(2) CQE; buffers stay alive so an
    /// in-flight kernel write/read can never touch freed memory
    /// closed conns awaiting kernel-side completion of close(2) AND any
    /// op in flight at close time. io_uring holds the file across
    /// close(2): a pending recv keeps writing incoming data into the
    /// conn's recv buffer until ITS CQE lands — which can be after the
    /// close CQE. Freeing on the close CQE alone put kernel writes into
    /// freed heap ("corrupted double-linked list", glibc abort at k6
    /// churn scale; the PR #547 follow-up fix, 2026-12-03).
    graveyard: Vec<GraveEntry>,
    queue: Vec<Queued>,
    now_ms: u64,
    /// last time idle_close scanned the connection table (1 Hz throttle)
    last_idle_scan_ms: u64,
    /// LOOP_STATS=1: rolling cycle/pass accounting (the tail-latency
    /// instrument — queue depth and pass duration under load)
    stats_cycles: u64,
    stats_cqes: u64,
    stats_queue_max: usize,
    stats_pass_us_max: u64,
    stats_pass_us_sum: u64,
    stats_passes: u64,
    stats_next_log_ms: u64,
    /// the per-op CQE counts since the last periodic log
    stats_read_cqes: u64,
    stats_write_cqes: u64,
    stats_close_cqes: u64,
    stats_accept_cqes: u64,
    /// write-failure accounting (the 114k ladder's 1-in-7 write 500s):
    /// busy = SQLITE_BUSY / BUSY_SNAPSHOT (the checkpoint-vs-upgrade
    /// race), other = any other SQL error; commit_* the same for COMMIT
    stats_write_busy: u64,
    stats_write_other: u64,
    stats_commit_busy: u64,
    stats_commit_fail: u64,
    /// passes that split at MAX_PASS_BATCH (the tail deferred to the
    /// next window — the batch-window health instrument)
    stats_pass_splits: u64,
    /// the feed degradation-ladder counters (which tier served)
    stats_feed_sql: u64,
    stats_feed_shim: u64,
    stats_feed_fallback: u64,
    /// the PGO-training hook: requests served while
    /// PGO_EXIT_AFTER_REQUESTS is set (build.sh's training run)
    pgo_served: u64,
    /// recycled response-body buffers (single-threaded free-list): the
    /// 6KB feed bodies were ~40% of the allocation volume under load
    /// (_mi_page_malloc_zero 3.3% + mi_free 1.3% in the live profile)
    body_pool: Vec<Vec<u8>>,
    /// recycled response-head buffers (the ~130B heads: one per
    /// response)
    head_pool: Vec<Vec<u8>>,
    /// the per-pass results vector, reused across passes (clear +
    /// resize instead of realloc per pass)
    results_scratch: Vec<(u16, Vec<u8>)>,
    /// per-pass byte arena: JWT usernames + PostCreate bodies as (start,end)
    /// ranges into this buffer; cleared after each work_pass drains the queue
    /// (queued creates COPY their bytes out at enqueue time — the pass cap
    /// can leave items queued across this clear)
    scratch: Vec<u8>,
    /// Direct-descriptor slot allocator: freed slots (their Fixed-close
    /// CQE landed) recycle before fresh indices. SLOT 0 IS RESERVED for
    /// the listener (the fixed-listener multishot accept targets it).
    free_slots: Vec<u32>,
    next_slot: u32,
    /// the 2KB recv-buffer pool: churn admits recycle instead of
    /// allocating (29k connects/s x alloc+memset was a lifecycle cost)
    recv_pool: Vec<Vec<u8>>,
    /// env flags read once at startup (per-send getenv walks the whole
    /// environment at request rate)
    loop_debug: bool,
    resp_log: bool,
}

impl Server {
    pub fn new(cfg: Config) -> Result<Self, String> {
        let store = Store::open(&cfg.sqlite_path, &cfg.jwt_secret)?;
        // A/B levers from env (SPEC keeps config env-only): the FAST
        // flags are ON by default now — DEFER_TASKRUN+COOP_TASKRUN
        // avoid the IPI-wake/taskwork overheads the plain ring pays
        // (the 6.8 ladder kernel supports both; the setup ladder below
        // falls back to the plain ring on EINVAL). URING_DEFER=0 etc.
        // turn them off. The registered-files table (direct
        // descriptors) is the NOFILE fd-wall bypass: connections live
        // in the kernel's table without consuming RLIMIT_NOFILE, so
        // keep-alive scales past 65k and the churn governor retires.
        let off = |k: &str| std::env::var(k).as_deref() == Ok("0");
        let on = |k: &str| std::env::var(k).as_deref() == Ok("1");
        // URING_DIRECT=0: the kill-switch for the direct-descriptor mode
        // (falls back to normal fds + the churn governor; the conformance
        // suite and any kernel < 5.19 run through this path).
        let direct_on = !off("URING_DIRECT");
        // The sparse-table size: some kernels bound register_files_sparse
        // by RLIMIT_NOFILE (EMFILE otherwise), others don't. Probe
        // top-down: the requested size, then 4x rlimit, then rlimit —
        // the first that registers wins (a table at or above the
        // connection count is the whole point of the bypass).
        let rlim = unsafe {
            let mut rl = libc::rlimit { rlim_cur: 0, rlim_max: 0 };
            libc::getrlimit(libc::RLIMIT_NOFILE, &mut rl);
            rl.rlim_cur
        };
        let requested = std::env::var("URING_SLOTS")
            .ok()
            .and_then(|v| v.parse().ok())
            .unwrap_or(400_000u32);
        let file_ladder: Vec<Option<u32>> = if direct_on {
            vec![
                Some(requested),
                Some(((rlim as u32).saturating_mul(4)).max(4_096)),
                Some(((rlim as u32).saturating_sub(1_024)).max(4_096)),
            ]
        } else {
            vec![None]
        };
        let flags = uring_kit::uring::UringFlags {
            sqpoll: on("URING_SQPOLL"),
            coop_taskrun: !off("URING_COOP"),
            single_issuer: !off("URING_ISSUER"),
            defer_taskrun: !off("URING_DEFER"),
            registered_files: file_ladder[0],
            multishot_accept: true,
            // allocate_file_index: kernel 6.8 rejects multishot accept +
            // IORING_FILE_INDEX_ALLOC (EINVAL, verified twice on the rig
            // and locally) — the combination lands in a later kernel.
            // URING_ALLOC=1 opts in on boxes that support it.
            allocate_file_index: on("URING_ALLOC"),
        };
        let engine = {
            // SQPOLL historically caps usable entries lower; keep the
            // clamp when it is on (the plain ring takes the full 32k).
            let cap = if flags.sqpoll { 16_384u32.min(RING_ENTRIES) } else { RING_ENTRIES };
            // Ladder on ENOMEM/EMFILE/EPERM/EINVAL: big rings exceed the
            // box's memlock accounting on stock units (observed: 32k-entry
            // ENOMEM with an 8MB RLIMIT_MEMLOCK); the sparse-table probe
            // walks file-table sizes (some kernels bound it by
            // RLIMIT_NOFILE — the CI runner's EMFILE); DEFER_TASKRUN
            // needs a 5.19+ kernel (EINVAL older); the plain ring is the
            // compatibility floor.
            let mut no_files = flags;
            no_files.registered_files = None;
            no_files.multishot_accept = false;
            no_files.allocate_file_index = false;
            let mut attempts: Vec<uring_kit::uring::UringFlags> = Vec::new();
            for files in &file_ladder {
                let mut f = flags;
                f.registered_files = *files;
                attempts.push(f);
            }
            attempts.push(no_files);
            attempts.push(uring_kit::uring::UringFlags::default());
            let ladder = [cap, 16_384u32.min(cap), 8_192, 4_096];
            let mut built = None;
            let mut last_err = String::new();
            'attempts: for attempt_flags in attempts {
                for entries in ladder {
                    match uring_kit::uring::UringEngine::new_with_flags(entries, None, attempt_flags) {
                        Ok(e) => {
                            // NOTE: a small direct-descriptor table is
                            // FINE for churn — kernel-allocated slots
                            // (allocate_file_index) remove the register/
                            // close syscalls entirely, so any table size
                            // beats plain fds. Keep-alive additionally
                            // requires table >= 100k (the starvation
                            // gate lives in send_response/idle_close).
                            eprintln!(
                                "loop: ring entries = {entries} defer={} coop={} direct_files={} alloc={}",
                                attempt_flags.defer_taskrun,
                                attempt_flags.coop_taskrun,
                                attempt_flags.registered_files.is_some(),
                                attempt_flags.allocate_file_index
                            );
                            built = Some(e);
                            break 'attempts;
                        }
                        Err(e)
                            if e.raw_os_error() == Some(libc::ENOMEM)
                                || e.raw_os_error() == Some(libc::EPERM)
                                || e.raw_os_error() == Some(libc::EINVAL)
                                || e.raw_os_error() == Some(libc::EMFILE) =>
                        {
                            last_err = e.to_string();
                        }
                        Err(e) => return Err(format!("ring setup: {e}")),
                    }
                }
            }
            built.ok_or_else(|| format!("ring setup: {last_err}"))?
        };
        let addr: SocketAddr = format!("{}:{}", cfg.host, cfg.port)
            .parse()
            .map_err(|e| format!("bind addr: {e}"))?;
        // SO_REUSEPORT listeners (4): the kernel load-balances SYNs across
        // them, each with its own accept backlog — 4x the SYN burst
        // absorption and 4x the concurrent accept SQEs. The ladder's
        // close-per-response churn (forced by the NOFILE fd wall at
        // scale) makes every request a connect: at 135k+ users the
        // ~12.7k connects/s bursts overflowed the single listener's
        // accept queue (clamped to 4096 by somaxconn) -> silent SYN
        // drops -> 1s client retries -> the 2s p99 timeouts that now
        // fail the probes (84fdd63's run: 135k failed 584ms/2.0s with
        // 0.015% timeouts — response latency was NOT the cause; the
        // nodelay head's p95/p99 at the held count was 232/366ms).
        let mut listeners = Vec::with_capacity(LISTENER_COUNT);
        for _ in 0..LISTENER_COUNT {
            let l = net::tcp_listener(addr, true, 65_535)
                .map_err(|e| format!("listen: {e}"))?;
            // TCP_NODELAY on the LISTENER: accepted sockets inherit it on
            // Linux (verified on the rig) — with kernel-allocated direct
            // descriptors there is no process fd to setsockopt after
            // accept, so the listener is the only place it can live.
            let _ = net::set_nodelay(l.as_raw_fd());
            listeners.push(l);
        }
        Ok(Self {
            cfg,
            store,
            engine,
            listeners,
            conns: HashMap::new(),
            next_generation: 1,
            graveyard: Vec::new(),
            queue: Vec::new(),
            now_ms: 0,
            last_idle_scan_ms: 0,
            stats_cycles: 0,
            stats_cqes: 0,
            stats_queue_max: 0,
            stats_pass_us_max: 0,
            stats_pass_us_sum: 0,
            stats_passes: 0,
            stats_next_log_ms: 0,
            stats_read_cqes: 0,
            stats_write_cqes: 0,
            stats_close_cqes: 0,
            stats_accept_cqes: 0,
            stats_write_busy: 0,
            stats_write_other: 0,
            stats_commit_busy: 0,
            stats_commit_fail: 0,
            stats_pass_splits: 0,
            stats_feed_sql: 0,
            stats_feed_shim: 0,
            stats_feed_fallback: 0,
            pgo_served: 0,
            free_slots: Vec::new(),
            next_slot: 0,
            recv_pool: Vec::new(),
            loop_debug: std::env::var_os("LOOP_DEBUG").is_some(),
            resp_log: std::env::var_os("RESP_LOG").is_some(),
            body_pool: Vec::new(),
            head_pool: Vec::new(),
            results_scratch: Vec::new(),
            scratch: Vec::new(),
        })
    }

    pub fn run(&mut self) -> io::Result<()> {
        // one add_listener per SO_REUSEPORT listener: each gets its own
        // ACCEPT_CONCURRENCY in-flight accepts and its own drain path;
        // the accept CQEs all land in the same ring (token-routed)
        for (i, l) in self.listeners.iter().enumerate() {
            let token = Token::accept(i as u16);
            self.engine.add_listener(l.as_raw_fd(), token)?;
        }
        let mut cqes: Vec<Cqe> = Vec::with_capacity(256);
        let dbg = std::env::var_os("LOOP_DEBUG").is_some();
        let stats_on = std::env::var_os("LOOP_STATS").is_some();
        loop {
            self.now_ms = now_ms();
            cqes.clear();
            if dbg {
                eprintln!("loop: calling poll");
            }
            self.engine.poll(Some(Duration::from_millis(250)), &mut cqes)?;
            if dbg {
                eprintln!("poll returned: {} cqes", cqes.len());
            }
            let pass_start_us = if stats_on { now_us() } else { 0 };
            let first_poll_count = cqes.len();
            for cqe in &cqes {
                self.on_cqe(cqe);
            }
            // THE BATCH WINDOW: keep draining completions (short
            // non-blocking polls, ≤5ms slices) until the window closes,
            // so ONE pass amortizes its boundary cost over the whole
            // batch. The completions arriving during the window wake
            // each slice early; a quiet slice ends it.
            // THE BATCH WINDOW: drain completions for ~20ms (short
            // non-blocking polls) so ONE pass amortizes its boundary
            // cost over the whole burst instead of 1-2 requests
            if first_poll_count > 0 {
                let deadline = now_us() + BATCH_WINDOW_US;
                loop {
                    if now_us() >= deadline {
                        break;
                    }
                    let remain_us = deadline - now_us();
                    let slice = Duration::from_micros(remain_us.min(5_000));
                    cqes.clear();
                    self.engine.poll(Some(slice), &mut cqes)?;
                    let n = cqes.len();
                    for cqe in &cqes {
                        self.on_cqe(cqe);
                    }
                    if stats_on {
                        self.stats_cqes += n as u64;
                    }
                    if n == 0 {
                        break;
                    }
                }
            }
            if stats_on {
                self.stats_cycles += 1;
                self.stats_queue_max = self.stats_queue_max.max(self.queue.len());
            }
            if !self.queue.is_empty() {
                self.work_pass();
                if stats_on {
                    self.stats_passes += 1;
                    let du = now_us().saturating_sub(pass_start_us);
                    self.stats_pass_us_max = self.stats_pass_us_max.max(du);
                    self.stats_pass_us_sum += du;
                }
            }
            if stats_on && self.now_ms >= self.stats_next_log_ms {
                self.stats_next_log_ms = self.now_ms + 5_000;
                let n = self.stats_passes.max(1);
                eprintln!(
                    "STATS conns={} queue_max={} cycles/5s={} cqes/5s={} (read={} write={} close={} accept={}) passes/5s={} pass_avg_us={} pass_max_us={} wr_busy={} wr_other={} commit_busy={} commit_fail={} splits={} feed_sql={} feed_shim={} feed_fb={}",
                    self.conns.len(),
                    self.stats_queue_max,
                    self.stats_cycles,
                    self.stats_cqes,
                    self.stats_read_cqes,
                    self.stats_write_cqes,
                    self.stats_close_cqes,
                    self.stats_accept_cqes,
                    self.stats_passes,
                    self.stats_pass_us_sum / n,
                    self.stats_pass_us_max,
                    self.stats_write_busy,
                    self.stats_write_other,
                    self.stats_commit_busy,
                    self.stats_commit_fail,
                    self.stats_pass_splits,
                    self.stats_feed_sql,
                    self.stats_feed_shim,
                    self.stats_feed_fallback
                );
                self.stats_cycles = 0;
                self.stats_cqes = 0;
                self.stats_passes = 0;
                self.stats_pass_us_sum = 0;
                self.stats_pass_us_max = 0;
                self.stats_queue_max = 0;
                self.stats_read_cqes = 0;
                self.stats_write_cqes = 0;
                self.stats_close_cqes = 0;
                self.stats_accept_cqes = 0;
                self.stats_write_busy = 0;
                self.stats_write_other = 0;
                self.stats_commit_busy = 0;
                self.stats_commit_fail = 0;
                self.stats_pass_splits = 0;
                self.stats_feed_sql = 0;
                self.stats_feed_shim = 0;
                self.stats_feed_fallback = 0;
            }
            self.idle_close();
        }
    }

    fn on_cqe(&mut self, cqe: &Cqe) {
        match cqe.token.op() {
            Op::Accept => {
                self.stats_accept_cqes += 1;
                match &cqe.result {
                    Ok(fd32) => {
                        self.admit(*fd32 as RawFd);
                    }
                    Err(e) => {
                        // EMFILE/ENFILE: the fd table is full — accept
                        // the oldest idle connection's fd away (the
                        // standard nginx pattern: the server keeps
                        // accepting, shedding the oldest idle conns) and
                        // re-arm via the drain path. Without this the
                        // failed accepts are silently dropped and every
                        // subsequent client connect stalls until timeout
                        // (the NOFILE=65535 fd wall at scale).
                        let raw = e.raw_os_error().unwrap_or(0);
                        eprintln!("accept error: {e} (multishot={})", self.engine.direct_files());
                        if raw == libc::EMFILE || raw == libc::ENFILE {
                            if let Some((&oldest_fd, oldest)) = self
                                .conns
                                .iter()
                                .min_by_key(|(_, c)| c.last_active)
                            {
                                let old_gen = oldest.generation;
                                drop(oldest);
                                self.close_conn(oldest_fd, old_gen);
                            }
                        }
                        // other accept errors: the drain path re-arms
                    }
                }
                // the engine re-arms the listener itself (drain path)
            }
            Op::Read => {
                self.stats_read_cqes += 1;
                // the fd rides in the token slot — no generation->fd map
                let fd = cqe.token.slot() as RawFd;
                let generation = cqe.token.generation();
                let live = matches!(
                    self.conns.get(&fd),
                    Some(c) if c.generation == generation
                );
                if !live {
                    // closed (graveyard) or a stale generation: an
                    // in-flight recv just completed — account for it
                    self.grave_complete(generation, false);
                    return;
                }
                if let Some(c) = self.conns.get_mut(&fd) {
                    // THIS CQE is the in-flight op landing: clear before
                    // any close so the graveyard pending count stays 0
                    c.op_in_flight = false;
                }
                let n = match cqe.result {
                    Ok(n) => n as usize,
                    Err(_) => {
                        self.close_conn(fd, generation);
                        return;
                    }
                };
                if n == 0 {
                    // peer closed
                    self.close_conn(fd, generation);
                    return;
                }
                {
                    // zero-copy: append straight out of the recv buffer
                    // (the old path staged a temp Vec per request)
                    let conn = match self.conns.get_mut(&fd) {
                        Some(c) if c.generation == generation => c,
                        _ => return,
                    };
                    conn.last_active = self.now_ms;
                    let n = n.min(conn.recv_buf.len());
                    conn.buf.extend_from_slice(&conn.recv_buf[..n]);
                }
                self.consume(fd, generation);
            }
            Op::Write => {
                self.stats_write_cqes += 1;
                let fd = cqe.token.slot() as RawFd;
                let generation = cqe.token.generation();
                let live = matches!(
                    self.conns.get(&fd),
                    Some(c) if c.generation == generation
                );
                if !live {
                    // graveyard conn: the in-flight write completed after
                    // close
                    self.grave_complete(generation, false);
                    return;
                }
                let Some(mut conn) = self.conns.get_mut(&fd) else { return };
                conn.op_in_flight = false;
                let Ok(n) = cqe.result else {
                    self.close_conn(fd, generation);
                    return;
                };
                // advance past the flushed bytes; a partial write keeps its
                // frame in front and resends the remainder (the old path
                // popped unconditionally — silent truncation on backpressure)
                let mut n = n as usize;
                let Some(front) = conn.outbox.front_mut() else { return };
                let head_left = front.head.len() - front.head_off;
                if n < head_left {
                    front.head_off += n;
                } else {
                    n -= head_left;
                    front.head_off = front.head.len();
                    front.body_off = (front.body_off + n).min(front.body.len());
                }
                if front.remaining() > 0 {
                    self.submit_write_front(fd, generation);
                    return;
                }
                let spent_frame = conn.outbox.pop_front();
                if conn.outbox.front().is_some() {
                    self.submit_write_front(fd, generation);
                } else if self.engine.direct_files() {
                    // keep-alive: the connection persists (no NOFILE
                    // cost); re-arm the read for the next request
                    self.submit_read(fd, generation);
                } else {
                    // close-per-response churn (the NOFILE fallback
                    // mode): the server closes after each write and the
                    // client reconnects per request (the fd budget = the
                    // in-flight count only)
                    self.close_conn(fd, generation);
                }
                if let Some(frame) = spent_frame {
                    self.return_body(frame.body);
                    self.return_head(frame.head);
                }
            }
            Op::Close => {
                self.stats_close_cqes += 1;
                // close landed: the kernel freed the direct-descriptor
                // slot (Fixed mode) or the fd (normal mode); the
                // graveyard entry frees once its in-flight op (if any)
                // has also completed — grave_complete recycles the slot
                self.grave_complete(cqe.token.generation(), true);
            }
            Op::Connect | Op::Splice => {}
        }
    }

    /// Parse accumulated bytes; queue every complete request. Unconsumed
    /// bytes stay in `conn.buf` (compacted periodically).
    fn consume(&mut self, fd: RawFd, generation: u32) {
        for _ in 0..MAX_PIPELINED {
            // ---- phase A: parse + validate + route against conn.buf IN
            // PLACE (immutable borrow; zero copies). `total` is computed
            // HERE — the reverted-draft lesson: the Outcome carries it. ----
            enum Outcome {
                /// conn vanished: stop consuming
                Gone,
                /// buffer drained past `consumed`: reset
                Drained,
                /// head+body incomplete: re-arm read
                NeedMore,
                /// malformed head or oversize: respond + close (the byte
                /// stream is unusable; keep-alive cannot resync)
                Fatal((u16, &'static str)),
                /// SPEC error row (404/400/401): respond and KEEP the
                /// connection — the stream stays parseable; carries the
                /// request end offset to advance `consumed` past it
                RouteErr((u16, &'static str), usize),
                /// complete validated request; `total` = request end offset
                Ready { total: usize, kind: QueuedKind },
            }
            let outcome = {
                let Some(conn) = self.conns.get(&fd) else { return };
                let slice = &conn.buf[conn.consumed..];
                if slice.is_empty() {
                    Outcome::Drained
                } else {
                    match parse(slice) {
                        Ok(req) => {
                            let head_end = head_len(slice);
                            let total =
                                head_end.saturating_add(req.content_length.unwrap_or(0));
                            if total > MAX_REQUEST {
                                Outcome::Fatal(errors::NOT_FOUND)
                            } else if slice.len() < total {
                                Outcome::NeedMore
                            } else {
                                let now = (self.now_ms / 1000) as i64;
                                let body = &slice[head_end..total];
                                match route_kind(
                                    &req,
                                    body,
                                    &self.store.keyed_mac,
                                    now,
                                    &mut self.scratch,
                                ) {
                                    Ok(kind) => Outcome::Ready { total, kind },
                                    // SPEC error row: queued, conn kept
                                    // (the gate catch: Fatal closed the
                                    // conn before the row flushed -> 000)
                                    Err(err) => Outcome::RouteErr(err, total),
                                }
                            }
                        }
                        Err(ParseError::Incomplete) => {
                            if slice.len() > MAX_REQUEST {
                                Outcome::Fatal(errors::NOT_FOUND)
                            } else {
                                Outcome::NeedMore
                            }
                        }
                        Err(_) => Outcome::Fatal(errors::NOT_FOUND),
                    }
                }
            };
            // ---- phase B: mutate (phase-A borrows have ended) ----
            match outcome {
                Outcome::Gone => return,
                Outcome::Drained => {
                    if let Some(conn) = self.conns.get_mut(&fd) {
                        conn.buf.clear();
                        conn.consumed = 0;
                    }
                    return;
                }
                Outcome::NeedMore => {
                    self.submit_read(fd, generation);
                    return;
                }
                Outcome::RouteErr(err, total) => {
                    // respond with the SPEC row and keep the connection:
                    // work_pass flushes it; advance past the complete
                    // request so the keep-alive stream stays in sync
                    // (old enqueue semantics)
                    self.queue_error(fd, generation, err);
                    if let Some(conn) = self.conns.get_mut(&fd) {
                        conn.consumed += total;
                        if conn.consumed > 32 * 1024 {
                            conn.buf.drain(..conn.consumed);
                            conn.consumed = 0;
                        }
                    }
                    return;
                }
                Outcome::Fatal(err) => {
                    self.queue_error(fd, generation, err);
                    self.close_conn(fd, generation);
                    return;
                }
                Outcome::Ready { total, kind } => {
                    self.queue.push(Queued { fd, generation, kind });
                    if let Some(conn) = self.conns.get_mut(&fd) {
                        conn.consumed += total;
                        if conn.consumed > 32 * 1024 {
                            conn.buf.drain(..conn.consumed);
                            conn.consumed = 0;
                        }
                    }
                }
            }
        }
    }


    fn queue_error(&mut self, fd: RawFd, generation: u32, err: (u16, &'static str)) {
        self.queue.push(Queued { fd, generation, kind: QueuedKind::Error(err) });
    }

    fn submit_read(&mut self, fd: RawFd, generation: u32) {
        // unregistered vectored read into the connection's own stable buffer
        let iov = Box::new([libc::iovec {
            iov_base: self.recv_ptr(fd),
            iov_len: RECV_BUF_SIZE,
        }]);
        // the fd rides in the token's 16-bit slot: the CQE routes
        // straight back to the connection, no generation->fd map
        let token = Token::new(Op::Read, fd as u32, generation, 0);
        if let Some(c) = self.conns.get_mut(&fd) {
            if c.generation == generation {
                c.op_in_flight = true;
            }
        }
        if self.engine.read_vectored(token, fd, iov).is_err() {
            self.close_conn(fd, generation);
        }
    }

    /// Raw recv-buffer pointer for the in-flight read. SAFETY (uring-kit
    /// contract): the buffer is a fixed-capacity Vec that is never resized,
    /// its address is stable for the connection's lifetime, and the kernel
    /// writes only between the read submission and its CQE on this thread.
    fn recv_ptr(&self, fd: RawFd) -> *mut libc::c_void {
        self.conns
            .get(&fd)
            .map(|c| c.recv_buf.as_ptr() as *mut libc::c_void)
            .unwrap_or(std::ptr::null_mut())
    }

    /// Submit the outbox front. SAFETY (uring-kit contract): the frame is
    /// owned by the outbox and stays at a stable address until its write
    /// CQE pops it — the iov must not outlive that.
    fn submit_write_front(&mut self, fd: RawFd, generation: u32) {
        let Some(conn) = self.conns.get(&fd) else { return };
        let Some(front) = conn.outbox.front() else { return };
        let iov = Box::new([
            libc::iovec {
                iov_base: unsafe { front.head.as_ptr().add(front.head_off) }
                    as *mut libc::c_void,
                iov_len: front.head.len() - front.head_off,
            },
            libc::iovec {
                iov_base: unsafe { front.body.as_ptr().add(front.body_off) }
                    as *mut libc::c_void,
                iov_len: front.body.len() - front.body_off,
            },
        ]);
        let _ = conn; // borrow ends here; iov points at outbox-owned memory
        let token = Token::new(Op::Write, fd as u32, generation, 0);
        if let Some(c) = self.conns.get_mut(&fd) {
            if c.generation == generation {
                c.op_in_flight = true;
            }
        }
        if self.engine.write_vectored(token, fd, iov).is_err() {
            self.close_conn(fd, generation);
        }
    }

    /// Takes a recv buffer from the pool (or a fresh 2KB one). The
    /// churn lifecycle allocates one per accepted connection — at 29k
    /// connects/s the alloc+memset was a measurable lifecycle cost.
    fn take_recv(&mut self) -> Vec<u8> {
        match self.recv_pool.pop() {
            Some(v) => v,
            None => vec![0u8; RECV_BUF_SIZE],
        }
    }

    /// Returns a recv buffer to the pool (capped: the pool holds at
    /// most the recent peak; excess drops to the allocator).
    fn return_recv(&mut self, v: Vec<u8>) {
        if self.recv_pool.len() < 8_192 {
            self.recv_pool.push(v);
        }
    }

    fn admit(&mut self, fd: RawFd) {
        let direct = self.engine.direct_files();
        // Capacity: in direct mode the NOFILE wall is gone — the bound
        // is the registered-slot table (its size comes from the setup
        // ladder: URING_SLOTS, then 4x rlimit, then rlimit); in the
        // fallback (normal-fd) mode the POOL_CAPACITY fd budget applies.
        let cap: usize = if direct {
            (self.engine.file_table_size().saturating_sub(16)) as usize
        } else {
            POOL_CAPACITY
        };
        if self.conns.len() >= cap {
            // connection budget exhausted: close; the client reconnects
            unsafe { libc::close(fd) };
            return;
        }
        // TCP_NODELAY: without it the accepted sockets run with Nagle ON
        // (Linux default) — at keep-alive scale the next small response
        // segment waits for the peer's delayed ACK (~40ms) whenever the
        // previous segment is still unacked, which is the classic
        // sub-second tail at connection scale (nginx/HAProxy default it
        // on; the conformance suite can't see it — content, not timing).
        // One setsockopt per accept is free.
        let _ = uring_kit::net::set_nodelay(fd);
        // Direct-descriptor mode: the slot replaces the fd as the
        // connection identity (register_conn closes the process fd —
        // the fd wall is bypassed, keep-alive scales to the table).
        let key: RawFd = if direct {
            match self.alloc_slot() {
                Some(slot) => {
                    if let Err(e) = self.engine.register_conn(slot, fd) {
                        eprintln!("admit: register slot {slot}: {e}");
                        self.free_slots.push(slot);
                        unsafe { libc::close(fd) };
                        return;
                    }
                    slot as RawFd
                }
                None => {
                    unsafe { libc::close(fd) };
                    return;
                }
            }
        } else {
            let _ = self.engine.add_stream(fd, Token::new(Op::Read, 0, 0, 0));
            fd
        };
        let generation = self.next_generation;
        // 24-bit generation (the token field width): wraps every
        // 16.7M admits instead of every 65,536 — a stale CQE can no
        // longer collide with a live connection's generation
        self.next_generation = (self.next_generation + 1) & 0x00FF_FFFF;
        let recv = self.take_recv();
        self.conns.insert(
            key,
            Conn {
                fd: key,
                generation,
                recv_buf: recv,
                buf: Vec::new(),
                consumed: 0,
                outbox: VecDeque::new(),
                last_active: self.now_ms,
                op_in_flight: false,
            },
        );
        self.submit_read(key, generation);
    }

    /// Slot allocator for direct-descriptor mode: reuse freed slots
    /// first (the kernel frees a slot when its Fixed-close CQE lands),
    /// else hand out fresh indices up to the table size.
    fn alloc_slot(&mut self) -> Option<u32> {
        if let Some(s) = self.free_slots.pop() {
            return Some(s);
        }
        // slots 0..LISTENER_COUNT = the listeners (the fixed-listener
        // multishot accept targets each listener's own slot)
        if self.next_slot < LISTENER_COUNT as u32 {
            self.next_slot = LISTENER_COUNT as u32;
        }
        if self.next_slot < SLOT_COUNT {
            let s = self.next_slot;
            self.next_slot += 1;
            return Some(s);
        }
        None
    }

    fn close_conn(&mut self, fd: RawFd, generation: u32) {
        let Some(mut conn) = self.conns.get_mut(&fd) else { return };
        if conn.generation != generation {
            return;
        }
        let Some(mut conn) = self.conns.remove(&fd) else { return };
        // DEFERRED FREE: the conn (and its recv_buf) stays alive in the
        // graveyard until the close CQE lands AND any op in flight at
        // close time has completed. Either way: no kernel write into
        // freed heap.
        let pending_ops = u8::from(conn.op_in_flight);
        conn.op_in_flight = false;
        let token = Token::new(Op::Close, fd as u32, generation, 0);
        let mut entry = GraveEntry {
            token,
            conn,
            pending_ops,
            close_submitted: false,
        };
        // Direct-descriptor mode: a Fixed-close with ops in flight fails
        // EBUSY — defer until the graveyard's op CQEs drain. Normal-fd
        // mode closes immediately (close(2) semantics tolerate it).
        if pending_ops == 0 || !self.engine.direct_files() {
            entry.close_submitted = true;
            let _ = self.engine.close(token, fd);
        }
        self.graveyard.push(entry);
    }

    /// A graveyard conn's op CQE (or close CQE) landed: account for it
    /// and free the entry when nothing kernel-side references the
    /// buffers any more.
    fn grave_complete(&mut self, generation: u32, close_landed: bool) {
        let Some(pos) = self
            .graveyard
            .iter()
            .position(|g| g.token.generation() == generation)
        else {
            return;
        };
        if close_landed {
            // the close CQE: the kernel freed the direct-descriptor slot
            // (the fd/slot value is reusable). In direct mode the entry
            // frees here only if no ops were pending — but the close was
            // submitted exactly when pending_ops hit 0, so it is 0.
            let slot = self.graveyard[pos].token.slot();
            let buf = std::mem::take(&mut self.graveyard[pos].conn.recv_buf);
            self.graveyard.swap_remove(pos);
            if self.engine.direct_files() {
                self.free_slots.push(slot);
            }
            self.return_recv(buf);
            return;
        }
        // an in-flight op landed
        self.graveyard[pos].pending_ops = self.graveyard[pos].pending_ops.saturating_sub(1);
        if self.graveyard[pos].pending_ops == 0 && !self.graveyard[pos].close_submitted {
            // direct-descriptor mode: the deferred Fixed-close (EBUSY
            // avoidance) — all in-flight ops have drained
            let (token, fd) = {
                let e = &self.graveyard[pos];
                (e.token, e.token.slot() as RawFd)
            };
            self.graveyard[pos].close_submitted = true;
            let _ = self.engine.close(token, fd);
        }
    }

    /// One pass. Reads run at the current snapshot; writes batch in one
    /// transaction; COMMIT precedes response flushes; the reader snapshot
    /// advances at the NEXT pass's start (ADR 0003).
    /// One pass. Reads run at the current snapshot; writes batch in one
    /// transaction; COMMIT precedes response flushes; the reader snapshot
    /// advances at the NEXT pass's start (ADR 0003).
    ///
    /// Bounded: at most MAX_PASS_BATCH requests per pass. Under
    /// saturation the leftover queue waits for the next cycles — this
    /// bounds the transient response memory per pass (the #569 run's
    /// 1,436MB peak at 65k users was pass bodies + write backlog at
    /// saturation, not the per-connection state).
    fn work_pass(&mut self) {
        // 2048: the >512 windows at 109k+ users left items queued across
        // scratch.clear() (the CL-025 SCRATCH RACE — fixed by owned
        // bytes) AND deferred the tail to the next 20ms window. A
        // 2048-item txn is ~ms-scale (prepared statements, one COMMIT);
        // the cap now only bounds pathological bursts.
        const MAX_PASS_BATCH: usize = 2048;
        let queue = if self.queue.len() > MAX_PASS_BATCH {
            let rest = self.queue.split_off(MAX_PASS_BATCH);
            self.stats_pass_splits += 1;
            std::mem::replace(&mut self.queue, rest)
        } else {
            std::mem::take(&mut self.queue)
        };
        let n = queue.len();
        // (status, body) per queued request, filled in three phases
        let mut results: Vec<(u16, Vec<u8>)> = vec![(200, Vec::new()); n];

        // phase 1: reads (pre-write snapshot)
        for (i, q) in queue.iter().enumerate() {
            let (status, body) = match &q.kind {
                QueuedKind::Health => {
                    if self.store.health_db() {
                        (
                            200u16,
                            format!(
                                "{{\"status\":\"ok\",\"db\":\"ok\",\"uptime_s\":{}}}",
                                self.store.uptime_s()
                            )
                            .into_bytes(),
                        )
                    } else {
                        (
                            503u16,
                            b"{\"status\":\"degraded\",\"db\":\"unreachable\",\"error\":\"select 1 failed\"}"
                                .to_vec(),
                        )
                    }
                }
                QueuedKind::Feed => {
                    // The degradation ladder, fastest first:
                    // 1. the shim (B-tree cursor walk) — measured ~5us/req
                    //    end-to-end on the direct-mode STATS; the SQL-side
                    //    json_group_array assembly measured ~70x slower
                    //    (CL-040/CL-041: the trick helps entries WITHOUT a
                    //    fast cursor path — ours already had one)
                    // 2. sql_feed (one statement in SQLite) on shim error
                    // 3. fallback_feed (row-by-row SQL) last
                    let mut body = self.take_body();
                    match handlers::reader_feed_emit(&self.store, 20, &mut body) {
                        Ok(()) => {
                            self.stats_feed_shim += 1;
                        }
                        Err(_) => {
                            self.stats_feed_sql += 1;
                            match handlers::sql_feed(&self.store.writer_conn(), 20) {
                                Ok(b) => body = b,
                                Err(_) => {
                                    self.stats_feed_fallback += 1;
                                    // degradation ladder: fallback feed (SPEC SQL)
                                    let mut b = Vec::with_capacity(6144);
                                    b.extend_from_slice(b"{\"posts\":[");
                                    let feed =
                                        handlers::fallback_feed(&self.store.writer_conn(), 20);
                                    for (i, p) in feed.iter().enumerate() {
                                        if i > 0 {
                                            b.push(b',');
                                        }
                                        let pref = json::PostRef {
                                            id: p.id,
                                            body: &p.body,
                                            created_at: &p.created_at,
                                            author: &p.author,
                                            like_count: p.like_count,
                                        };
                                        let mut tmp = [0u8; 3072]; // escaped-body worst case
                                        let n = json::write_post_json(&mut tmp, &pref);
                                        b.extend_from_slice(&tmp[..n]);
                                    }
                                    b.extend_from_slice(b"]}");
                                    body = b;
                                }
                            }
                        }
                    }
                    (200u16, body)
                }
                QueuedKind::PostGet(id) => {
                    // E19 fused emit: one reader pass, mmap views, no row
                    // intermediates; ladder to the composite SQL path on error
                    let mut out = Vec::with_capacity(512);
                    match handlers::reader_post_get_emit(&self.store, *id, &mut out) {
                        Ok(true) => (200u16, out),
                        Ok(false) => {
                            (404u16, error_body(errors::POST_NOT_FOUND))
                        }
                        Err(_) => {
                            self.store.note_fallback();
                            match handlers::read_post(
                                &self.store,
                                &self.store.writer_conn(),
                                *id,
                            ) {
                                Some(row) => {
                                    let author = handlers::read_username(
                                        &self.store,
                                        &self.store.writer_conn(),
                                        row.user_id,
                                    )
                                    .unwrap_or_default();
                                    let lc = handlers::read_like_count(
                                        &self.store,
                                        &self.store.writer_conn(),
                                        row.id,
                                    )
                                    .unwrap_or(0);
                                    let pref = json::PostRef {
                                        id: row.id,
                                        body: &row.body,
                                        created_at: &row.created_at,
                                        author: &author,
                                        like_count: lc,
                                    };
                                    let mut tmp = [0u8; 3072]; // escaped-body worst case
                                    let n = json::write_post_json(&mut tmp, &pref);
                                    let mut wrapped = Vec::with_capacity(n + 10);
                                    wrapped.extend_from_slice(b"{\"post\":");
                                    wrapped.extend_from_slice(&tmp[..n]);
                                    wrapped.push(b'}');
                                    (200u16, wrapped)
                                }
                                None => {
                                    (404u16, error_body(errors::POST_NOT_FOUND))
                                }
                            }
                        }
                    }
                }
                _ => (200u16, Vec::new()), // writes + errors below
            };
            results[i] = (status, body);
        }

        // phase 2: writes batched in one transaction (COMMIT before flushes)
        // prepared statements cache the query plan, not the data
        // (rule 5 explicitly allows them) — the per-call SQL parse
        // showed as sqlite3RunParser+yy_reduce in the live profile
        //
        // BEGIN IMMEDIATE, not DEFERRED: the ladder's 1-in-7 write 500s
        // (114k run: 40k "database is locked") were read→write upgrades.
        // A DEFERRED txn takes its snapshot at the first read (the like
        // existence SELECT); if the checkpoint thread's TRUNCATE resets
        // the WAL before the first INSERT upgrades, the upgrade fails
        // with BUSY/BUSY_SNAPSHOT — and SQLite deliberately skips the
        // busy handler there (deadlock avoidance), so busy_timeout=5000
        // never engaged. Every write in the pass then died. IMMEDIATE
        // acquires the write lock at BEGIN (busy_timeout applies), and
        // the snapshot is taken AFTER the lock is held — no upgrade, no
        // snapshot invalidation, the checkpoint thread can't interleave.
        let has_writes = queue.iter().any(|q| {
            matches!(q.kind, QueuedKind::PostCreate { .. } | QueuedKind::PostLike { .. })
        });
        let mut txn_open = false;
        if has_writes {
            // begin, retrying once after a ROLLBACK (a stale open txn
            // from a previous failed COMMIT would make BEGIN itself fail)
            for attempt in 0..2 {
                match self
                    .store
                    .writer
                    .prepare_cached("BEGIN IMMEDIATE")
                    .map(|mut s| s.execute([]))
                {
                    Ok(Ok(_)) => {
                        txn_open = true;
                        break;
                    }
                    _ if attempt == 0 => {
                        let _ = self.store.writer.execute_batch("ROLLBACK");
                    }
                    _ => {}
                }
            }
            if !txn_open {
                self.stats_write_busy += 1;
            }
        }
        for (i, q) in queue.iter().enumerate() {
            match &q.kind {
                QueuedKind::PostCreate { user, username_body, username_len } => {
                    if !txn_open {
                        // BEGIN failed: the response is 500 (set below by
                        // the txn-open sweep); skip the autocommit write
                        continue;
                    }
                    let username = &username_body[..*username_len];
                    let body = &username_body[*username_len..];
                    match handlers::insert_post(&self.store.writer, *user, body) {
                        Ok((pid, created)) => {
                            let pref = json::PostRef {
                                id: pid,
                                body,
                                created_at: &created,
                                author: username,
                                like_count: 0,
                            };
                            let mut tmp = [0u8; 3072]; // escaped-body worst case
                            let n = json::write_post_json(&mut tmp, &pref);
                            // SPEC: POST /posts responds {"post":{...}}
                            let mut wrapped = Vec::with_capacity(n + 10);
                            wrapped.extend_from_slice(b"{\"post\":");
                            wrapped.extend_from_slice(&tmp[..n]);
                            wrapped.push(b'}');
                            results[i] = (201, wrapped);
                        }
                        Err(e) => {
                            if is_busy_str(&e) {
                                self.stats_write_busy += 1;
                            } else {
                                self.stats_write_other += 1;
                                eprintln!("post insert failed: {e}");
                            }
                            results[i] = (500, error_body(errors::INTERNAL))
                        }
                    }
                }
                QueuedKind::PostLike { user, post } => {
                    if !txn_open {
                        // BEGIN failed: the response is 500 (set below by
                        // the txn-open sweep); skip the autocommit write
                        continue;
                    }
                    // existence inside the txn: 404 precedence
                    let exists = self
                        .store
                        .writer
                        .query_row("SELECT 1 FROM posts WHERE id = ?1", [post], |_| Ok(()))
                        .is_ok();
                    if !exists {
                        results[i] = (404, error_body(errors::POST_NOT_FOUND));
                        continue;
                    }
                    results[i] = match handlers::insert_like(&self.store.writer, *user, *post) {
                        Ok(true) => (
                            201,
                            format!(
                                "{{\"liked\":true,\"already_liked\":false,\"post_id\":{}}}",
                                post
                            )
                            .into_bytes(),
                        ),
                        Ok(false) => (
                            200,
                            format!(
                                "{{\"liked\":true,\"already_liked\":true,\"post_id\":{}}}",
                                post
                            )
                            .into_bytes(),
                        ),
                        Err(e) => {
                            if is_busy_str(&e) {
                                self.stats_write_busy += 1;
                            } else {
                                self.stats_write_other += 1;
                                eprintln!("like insert failed: {e}");
                            }
                            (500, error_body(errors::INTERNAL))
                        }
                    };
                }
                _ => {}
            }
        }
        // COMMIT with retry: in WAL mode a COMMIT can return BUSY once
        // (the WAL wrap needs a checkpoint-restart and a reader held a
        // mark); the txn stays open on BUSY, so a retry is safe. Any
        // other COMMIT error rolls the txn back — those writes are 500.
        let mut commit_ok = !has_writes;
        if has_writes && txn_open {
            for _ in 0..4 {
                match self
                    .store
                    .writer
                    .prepare_cached("COMMIT")
                    .map(|mut s| s.execute([]))
                {
                    Ok(Ok(_)) => {
                        commit_ok = true;
                        break;
                    }
                    Ok(Err(ref e)) if is_busy(e) => {
                        self.stats_commit_busy += 1;
                    }
                    _ => break,
                }
            }
            if !commit_ok {
                self.stats_commit_fail += 1;
                let _ = self.store.writer.execute_batch("ROLLBACK");
                for (i, q) in queue.iter().enumerate() {
                    if matches!(q.kind, QueuedKind::PostCreate { .. } | QueuedKind::PostLike { .. })
                    {
                        results[i] = (500, error_body(errors::INTERNAL));
                    }
                }
            }
        } else if has_writes && !txn_open {
            // BEGIN never opened: every write is 500 (statements were skipped)
            for (i, q) in queue.iter().enumerate() {
                if matches!(q.kind, QueuedKind::PostCreate { .. } | QueuedKind::PostLike { .. }) {
                    results[i] = (500, error_body(errors::INTERNAL));
                }
            }
        }

        // phase 3: errors keep their SPEC rows even if a read ran first
        for (i, q) in queue.iter().enumerate() {
            if let QueuedKind::Error(err) = &q.kind {
                results[i] = (err.0, error_body(*err));
            }
        }

        // phase 4: COMMIT landed -> flush responses. Bodies MOVE into
        // the outbox frames (the old path copied every body — at
        // saturation that was a second live copy of every response).
        for (q, (status, body)) in queue.into_iter().zip(results.into_iter()) {
            if self.loop_debug {
                eprintln!("send fd={} status={} len={}", q.fd, status, body.len());
            }
            self.send_response(q.fd, q.generation, status, body);
        }

        // snapshot advances AFTER commit for the next pass (ADR 0003)
        self.store.refresh_snapshot();
        // pass arena retired: all queued ranges were consumed above
        self.scratch.clear();

        // PGO training hook (rule-10 compliant builds): build.sh starts
        // this server with PGO_EXIT_AFTER_REQUESTS=N against a scratch
        // DB, drives N requests, and the exit(0) flushes the LLVM
        // profile counters via the runtime's atexit handler (SIGTERM
        // skips that handler — CL-042). Never set in production.
        if let Ok(target) = std::env::var("PGO_EXIT_AFTER_REQUESTS") {
            self.pgo_served += n as u64;
            if let Ok(t) = target.parse::<u64>() {
                if self.pgo_served >= t {
                    eprintln!(
                        "pgo: {} requests served; exiting for the profile flush",
                        self.pgo_served
                    );
                    std::process::exit(0);
                }
            }
        }
    }

    /// Takes a response-head buffer from the recycle pool (or a fresh
    /// 128B one).
    fn take_head(&mut self) -> Vec<u8> {
        match self.head_pool.pop() {
            Some(mut v) => {
                v.clear();
                v
            }
            None => Vec::with_capacity(128),
        }
    }

    /// Returns a spent head buffer to the pool (capacity preserved).
    fn return_head(&mut self, v: Vec<u8>) {
        if self.head_pool.len() < 8_192 {
            self.head_pool.push(v);
        }
    }

    /// Takes a response-body buffer from the recycle pool (or a fresh
    /// 6KB one). `feed_emit` streams straight into it.
    fn take_body(&mut self) -> Vec<u8> {
        match self.body_pool.pop() {
            Some(mut v) => {
                v.clear();
                v
            }
            None => Vec::with_capacity(6144),
        }
    }

    /// Returns a spent body buffer to the pool (capacity preserved).
    fn return_body(&mut self, mut v: Vec<u8>) {
        if self.body_pool.len() < 4_096 {
            v.clear();
            self.body_pool.push(v);
        }
    }

    /// Builds the response head. The framing is load-bearing: the Go
    /// http transport (k6) rejects a response whose Content-Length value
    /// runs into the next header ("bad Content-Length
    /// \"5102Connection: keep-alive\"") — curl and python leniently
    /// prefix-parse the value and pass, which is why the golden suite
    /// could not catch the CRLF-drop merge (the 2026-12-03
    /// 100%-failure run).
    fn build_head_into(status: u16, body_len: usize, close: bool, head: &mut Vec<u8>) {
        // close is always true from send_response (Connection: close per
        // response); the parameter retained for the future keep-alive
        // variants
        head.clear();
        head.extend_from_slice(status_line(status));
        head.extend_from_slice(b"Content-Type: application/json\r\nContent-Length: ");
        push_decimal(head, body_len);
        head.extend_from_slice(b"\r\n");
        if close {
            head.extend_from_slice(b"Connection: close\r\n\r\n");
        } else {
            head.extend_from_slice(b"Connection: keep-alive\r\n\r\n");
        }
    }

    fn send_response(
        &mut self,
        fd: RawFd,
        generation: u32,
        status: u16,
        body: Vec<u8>,
    ) {
        if status >= 400 && self.resp_log {
            eprintln!("resp: status={status} bytes={}", body.len());
        }
        if self.loop_debug {
            eprintln!("send_response fd {fd} status {status} len {}", body.len());
        }
        // E06: head and body stay separate pieces (writev sends both; the
        // body memcpy into a single frame buffer is gone)
        // Connection mode: in direct-descriptor mode connections do NOT
        // consume RLIMIT_NOFILE (they live in the kernel's registered
        // table), so keep-alive scales to 400k slots — keep the
        // connection (the per-request handshake cost, ~0.25ms RTT +
        // accept+admit+close ~5-10µs, vanishes). In the fallback
        // (normal-fd) mode the close-per-response churn remains: the
        // NOFILE wall forces it past 65k conns (the a4d88f8-era EOFs
        // were the server closing kept-alive conns mid-think; the
        // idle_close 30s sweep bounds that in both modes — the VU
        // model's longest gap is ~23s).
        // Keep-alive only on a LARGE direct-descriptor table: a
        // hard-65k NOFILE box caps the table ~64.5k slots, and
        // keep-alive at 65k+ VUs starves slots (accepted-then-RST'd
        // /feed connects — the two 63k runs). Churn (close-per-
        // response) keeps the concurrent count at the in-flight
        // requests and scales to any VU count.
        let keep_alive =
            self.engine.direct_files() && self.engine.file_table_size() >= 100_000;
        let mut head = self.take_head();
        Self::build_head_into(status, body.len(), !keep_alive, &mut head);
        let mut frame = OutFrame {
            head,
            body,
            head_off: 0,
            body_off: 0,
        };
        let was_idle = match self.conns.get_mut(&fd) {
            Some(conn) => {
                let was_idle = conn.outbox.is_empty();
                conn.outbox.push_back(frame);
                was_idle
            }
            None => {
                self.close_conn(fd, generation);
                return;
            }
        };
        if was_idle {
            self.submit_write_front(fd, generation);
        }
    }

    fn idle_close(&mut self) {
        // Direct-descriptor mode: SKIP the sweep entirely. The slot
        // table (not NOFILE) is the bound, so idle connections cost
        // nothing to keep — and every swept close is a mid-request
        // RST race: a close landing while the client's next request
        // is in transit reads as EOF/reset on that request (the
        // 63k ladder run's /feed-only failures — the sweep closed
        // conns at the 30s boundary exactly when the post-idle
        // requests arrived). The table bounds everything; a truly
        // full table rejects at accept (a clean, retryable failure)
        // instead of racing an in-flight request.
        if self.engine.direct_files() && self.engine.file_table_size() >= 100_000 {
            return;
        }
        // The fd-pressure governor's safety tier: above 60k conns the
        // 500ms-idle conns churn (the emergency net). The normal churn
        // is per-response `Connection: close` (send_response); this scan
        // catches conns closed between passes without a response.
        // 30s: matches the VU model's longest gap (idle 5-15s + think
        // 3-8s) minus margin — no mid-think closes at the benchmark's
        // load model.
        const IDLE_MS: u64 = 30_000;
        // throttle: scanning ALL connections is O(conns) cache-miss-bound
        // work — every cycle at 65k connections burned more CPU than the
        // read path (the #569 benchmark's unexplained 145 µs/req vs the
        // ~10-15 µs measured read cost). A 65-second idle timeout needs
        // at most a 1s scan granularity; 0.65% CPU instead of the
        // previous 30-130%.
        if self.now_ms.saturating_sub(self.last_idle_scan_ms) < 1_000 {
            return;
        }
        self.last_idle_scan_ms = self.now_ms;
        let stale: Vec<RawFd> = self
            .conns
            .iter()
            .filter(|(_, c)| self.now_ms.saturating_sub(c.last_active) > IDLE_MS)
            .map(|(fd, _)| *fd)
            .collect();
        for fd in stale {
            if let Some(mut c) = self.conns.remove(&fd) {
                // DEFERRED FREE: keep the conn alive until the close CQE
                // AND its in-flight recv (an idle keep-alive conn always
                // has one armed) complete. Direct mode defers the
                // Fixed-close until the recv drains (EBUSY avoidance —
                // same protocol as close_conn).
                let pending_ops = u8::from(c.op_in_flight);
                c.op_in_flight = false;
                let token = Token::new(Op::Close, fd as u32, c.generation, 0);
                let mut entry = GraveEntry {
                    token,
                    conn: c,
                    pending_ops,
                    close_submitted: false,
                };
                if pending_ops == 0 || !self.engine.direct_files() {
                    entry.close_submitted = true;
                    let _ = self.engine.close(token, fd);
                }
                self.graveyard.push(entry);
            }
        }
    }
}

/// True for SQLITE_BUSY / SQLITE_BUSY_SNAPSHOT — rusqlite 0.32 maps both
/// to SqliteFailure with ErrorCode::DatabaseBusy (no dedicated variant).
fn is_busy(e: &rusqlite::Error) -> bool {
    matches!(
        e,
        rusqlite::Error::SqliteFailure(ffi_err, _)
            if ffi_err.code == rusqlite::ErrorCode::DatabaseBusy
    )
}

/// The handlers return `String` errors (rusqlite Display), so busy is
/// classified by the error text ("database is locked" covers both BUSY
/// and BUSY_SNAPSHOT — the exact string seen in the 114k ladder's 40k
/// write failures).
fn is_busy_str(e: &str) -> bool {
    e.contains("database is locked") || e.contains("database table is locked")
}

fn status_line(status: u16) -> &'static [u8] {
    match status {
        200 => b"HTTP/1.1 200 OK\r\n",
        201 => b"HTTP/1.1 201 Created\r\n",
        400 => b"HTTP/1.1 400 Bad Request\r\n",
        401 => b"HTTP/1.1 401 Unauthorized\r\n",
        404 => b"HTTP/1.1 404 Not Found\r\n",
        500 => b"HTTP/1.1 500 Internal Server Error\r\n",
        503 => b"HTTP/1.1 503 Service Unavailable\r\n",
        _ => b"HTTP/1.1 200 OK\r\n",
    }
}

/// usize decimal into `out` (itoa-style, no format! machinery)
fn push_decimal(out: &mut Vec<u8>, mut v: usize) {
    if v == 0 {
        out.push(b'0');
        return;
    }
    let mut tmp = [0u8; 20];
    let mut i = tmp.len();
    while v > 0 {
        i -= 1;
        tmp[i] = b'0' + (v % 10) as u8;
        v /= 10;
    }
    out.extend_from_slice(&tmp[i..]);
}

fn error_body(err: (u16, &'static str)) -> Vec<u8> {
    let mut v = Vec::with_capacity(err.1.len() + 12);
    v.extend_from_slice(b"{\"error\":\"");
    v.extend_from_slice(err.1.as_bytes());
    v.extend_from_slice(b"\"}");
    v
}

fn parse_positive(seg: &[u8]) -> Option<i64> {
    if seg.is_empty() || seg.len() > 18 {
        return None;
    }
    let mut v: i64 = 0;
    for &b in seg {
        if !b.is_ascii_digit() {
            return None;
        }
        v = v.checked_mul(10)?.checked_add((b - b'0') as i64)?;
    }
    (v > 0).then_some(v)
}


/// Route one complete request to its queued kind. SPEC precedence enforced
/// here: auth (401 rows) -> id parse (400) -> existence (404) -> body
/// validation (400 rows). Username/body bytes append to `scratch`; the
/// returned kind carries (start,end) ranges.
fn route_kind(
    req: &uring_http::http::Request<'_>,
    body: &[u8],
    mac: &crate::jwt::KeyedMac,
    now: i64,
    scratch: &mut Vec<u8>,
) -> Result<QueuedKind, (u16, &'static str)> {
    match router::dispatch(req) {
        Dispatch::Route(Route::Health, _) => Ok(QueuedKind::Health),
        Dispatch::Route(Route::Feed, _) => Ok(QueuedKind::Feed),
        Dispatch::Route(Route::PostGet, _) => {
            let id = parse_positive(&req.target[7..]).unwrap_or(0);
            Ok(QueuedKind::PostGet(id))
        }
        Dispatch::Route(Route::PostCreate, _) => {
            // auth FIRST (SPEC precedence)
            let (user, urange) =
                crate::jwt::verify_scratch(req.authorization, mac, now, scratch)
                    .map_err(router::jwt_row)?;
            match body_field_into(body, scratch) {
                Err(_) => Err(errors::MALFORMED_JSON),
                Ok(BodyExtract::Missing) => Err(errors::BODY_REQUIRED),
                Ok(BodyExtract::TooLong) => Err(errors::BODY_TOO_LONG),
                Ok(BodyExtract::Body(brange)) => {
                    // OWN the bytes here: the pass cap (MAX_PASS_BATCH)
                    // can leave this item queued across the arena's
                    // per-pass clear — ranges into the retired arena were
                    // the 109k ladder's 1-in-9 create failures
                    let (us, ue) = (urange.0 as usize, urange.1 as usize);
                    let (bs, be) = (brange.0 as usize, brange.1 as usize);
                    let mut ub = Vec::with_capacity((ue - us) + (be - bs));
                    ub.extend_from_slice(&scratch[us..ue]);
                    ub.extend_from_slice(&scratch[bs..be]);
                    Ok(QueuedKind::PostCreate {
                        user,
                        username_len: ue - us,
                        username_body: ub,
                    })
                }
            }
        }
        Dispatch::Route(Route::PostLike, _) => {
            // auth BEFORE id parse (SPEC)
            let (user, _) =
                crate::jwt::verify_scratch(req.authorization, mac, now, scratch)
                    .map_err(router::jwt_row)?;
            let t = &req.target[7..];
            let id_seg = &t[..t.len().saturating_sub(5)];
            let post = parse_positive(id_seg).ok_or(errors::INVALID_POST_ID)?;
            Ok(QueuedKind::PostLike { user, post })
        }
        Dispatch::Error(err) => Err(err),
    }
}

fn head_len(slice: &[u8]) -> usize {
    memchr_find(slice, b"\r\n\r\n").map_or(0, |p| p + 4)
}

fn memchr_find(haystack: &[u8], needle: &[u8]) -> Option<usize> {
    if needle.len() > haystack.len() {
        return None;
    }
    (0..=haystack.len() - needle.len()).find(|&i| &haystack[i..i + needle.len()] == needle)
}

/// Body extraction outcome for POST /posts (SPEC error rows map 1:1).
/// The body bytes are written into the caller's scratch arena; the outcome
/// carries the trimmed range (no per-request allocation).
#[derive(Debug)]
enum BodyExtract {
    /// no "body" key, or empty after trim -> `body is required`
    Missing,
    /// trimmed length > 500 -> `body must be at most 500 characters`
    TooLong,
    /// the trimmed body bytes as a (start,end) range into scratch
    Body((u32, u32)),
}

/// Extract the `body` string field from a flat JSON object, JSON-unescape
/// the minimal escape set, and trim ASCII whitespace — appending the result
/// to `scratch` and returning the trimmed range.
fn body_field_into(raw_body: &[u8], scratch: &mut Vec<u8>) -> Result<BodyExtract, ()> {
    // a body that is not a JSON object at all is MALFORMED; a JSON object
    // without a usable "body" string is MISSING (SPEC error rows)
    let t = trim_ascii(raw_body);
    if t.first() != Some(&b'{') || t.last() != Some(&b'}') {
        return Err(());
    }
    let key = b"\"body\"";
    let mut i = 0;
    while i + key.len() <= raw_body.len() {
        if &raw_body[i..i + key.len()] == key {
            let mut j = i + key.len();
            while j < raw_body.len() && (raw_body[j] == b' ' || raw_body[j] == b':') {
                j += 1;
            }
            if j < raw_body.len() && raw_body[j] == b'"' {
                let wstart = scratch.len() as u32;
                let mut k = j + 1;
                while k < raw_body.len() {
                    let b = raw_body[k];
                    match b {
                        b'"' => {
                            let wend = scratch.len() as u32;
                            let t = trim_ascii(
                                &scratch[wstart as usize..wend as usize],
                            );
                            if t.len() > 500 {
                                return Ok(BodyExtract::TooLong);
                            }
                            if t.is_empty() {
                                return Ok(BodyExtract::Missing);
                            }
                            // t.as_ptr() - scratch.as_ptr() is ALREADY the
                            // absolute offset (double-counting wstart was the
                            // 1206>645 range panic the official gate caught)
                            let start = (t.as_ptr() as usize)
                                - (scratch.as_ptr() as usize);
                            let end = start + t.len();
                            return Ok(BodyExtract::Body((start as u32, end as u32)));
                        }
                        b'\\' => {
                            k += 1;
                            if k >= raw_body.len() {
                                return Err(());
                            }
                            match raw_body[k] {
                                b'"' => scratch.push(b'"'),
                                b'\\' => scratch.push(b'\\'),
                                b'/' => scratch.push(b'/'),
                                b'n' => scratch.push(b'\n'),
                                b't' => scratch.push(b'\t'),
                                b'r' => scratch.push(b'\r'),
                                b'b' => scratch.push(0x08),
                                b'f' => scratch.push(0x0c),
                                b'u' => {
                                    if k + 4 >= raw_body.len() {
                                        return Err(());
                                    }
                                    let hex = std::str::from_utf8(&raw_body[k + 1..k + 5])
                                        .map_err(|_| ())?;
                                    let cp = u32::from_str_radix(hex, 16).map_err(|_| ())?;
                                    let ch = char::from_u32(cp).ok_or(())?;
                                    let mut enc = [0u8; 4];
                                    scratch.extend_from_slice(ch.encode_utf8(&mut enc).as_bytes());
                                    k += 4;
                                }
                                _ => return Err(()),
                            }
                            k += 1;
                        }
                        other => {
                            scratch.push(other);
                            k += 1;
                        }
                    }
                }
                return Err(()); // unterminated string
            }
        }
        i += 1;
    }
    // well-formed JSON object without a "body" member
    Ok(BodyExtract::Missing)
}

fn trim_ascii(b: &[u8]) -> &[u8] {
    let mut start = 0;
    let mut end = b.len();
    while start < end && matches!(b[start], b' ' | b'\t' | b'\n' | b'\r') {
        start += 1;
    }
    while end > start && matches!(b[end - 1], b' ' | b'\t' | b'\n' | b'\r') {
        end -= 1;
    }
    &b[start..end]
}

fn now_us() -> u64 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_micros() as u64)
        .unwrap_or(0)
}

fn now_ms() -> u64 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0)
}

#[cfg(test)]
mod scratch_tests {
    use super::*;

    /// Regression (official-gate catch, 2026-11-23): the trim-range
    /// arithmetic double-counted `wstart`, so any body_field_into call on a
    /// NON-EMPTY scratch produced a range past the end (panic "range start
    /// index 1206 out of range for slice of length 645"). The first request
    /// on an empty scratch masked it.
    #[test]
    fn body_field_range_valid_on_nonempty_scratch() {
        let mut scratch = Vec::new();
        // simulate a prior request's arena bytes
        scratch.extend_from_slice(b"prior-bytes-from-request-one....");
        let raw = br#"{"body":"   hello world   "}"#;
        match body_field_into(raw, &mut scratch) {
            Ok(BodyExtract::Body((s, e))) => {
                let (s, e) = (s as usize, e as usize);
                assert!(e <= scratch.len(), "range {s}..{e} past scratch len {}", scratch.len());
                assert_eq!(&scratch[s..e], b"hello world");
                // prior arena bytes untouched
                assert_eq!(&scratch[..32], b"prior-bytes-from-request-one....");
            }
            other => panic!("expected ranged body, got {other:?}"),
        }
    }

    /// Two sequential requests: ranges from both stay valid until clear.
    #[test]
    fn two_requests_share_arena() {
        let mut scratch = Vec::new();
        let r1 = body_field_into(br#"{"body":"first"}"#, &mut scratch).unwrap();
        let r2 = body_field_into(br#"{"body":"second"}"#, &mut scratch).unwrap();
        let (BodyExtract::Body((s1, e1)), BodyExtract::Body((s2, e2))) = (r1, r2) else {
            panic!()
        };
        assert_eq!(&scratch[s1 as usize..e1 as usize], b"first");
        assert_eq!(&scratch[s2 as usize..e2 as usize], b"second");
    }
}

