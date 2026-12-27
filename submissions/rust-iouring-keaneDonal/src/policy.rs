//! Request ordering within a connection is enforced by transport backpressure.
//! Fresh mode reorders independent reads. In split mode writes share a FIFO.
use crate::api::Job;
use std::collections::VecDeque;

pub const LANES: usize = 8;

#[derive(Clone, Copy, PartialEq)]
pub enum Dispatch {
    Normal,
    Small,
    Large,
}

impl Dispatch {
    // Change the amount of work between ring entries only during sustained
    // overload. Never stop issuing completions while writes are held.
    pub fn budget(self, queued: usize) -> (u64, u64) {
        match (self, queued >= 8192) {
            (Self::Small, true) => (64, 500),
            (Self::Large, true) => (640, 1400),
            _ => (256, 500),
        }
    }
}

#[test]
fn pressure_budgets_restore_normal_dispatch_on_recovery() {
    for mode in [Dispatch::Normal, Dispatch::Small, Dispatch::Large] {
        assert_eq!(mode.budget(8191), (256, 500));
    }
    assert_eq!(Dispatch::Small.budget(8192), (64, 500));
    assert_eq!(Dispatch::Large.budget(8192), (640, 1400));
    assert_eq!(Dispatch::Normal.budget(8192), (256, 500));
}

/// Estimate arrivals across all lanes, using completed dispatches only after
/// the queue drains. Target sixteen requests per wake at steady high load.
/// A slow batch, a quiet stream or an imminent commit cancels the delay.
#[derive(Default)]
pub struct NetworkBatch {
    pub wide: bool,
    pub burst: bool,
    epoch: u64,
    count: u64,
    rate: u64,
    pub sleeps: u64,
    pub requested_us: u64,
}

impl NetworkBatch {
    pub fn delay(&mut self, now: u64, pass_us: u64, dispatched: u64,
                 can_wait: bool, commit: Option<u64>) -> Option<u64> {
        self.count += dispatched;
        let window = now - self.epoch;
        if window >= 4000 {
            let rate = self.count * 1_000_000 / window;
            self.rate = if window > 20000 { 0 } else { (3 * self.rate + rate) / 4 };
            self.epoch = now;
            self.count = 0;
        }
        // Adapt the interval to the measured arrival rate. The wider mode
        // amortizes the eight kernel entries across more jobs. Still yield
        // immediately under backlog and when the commit timer is close.
        // During connection growth a trickle of requests can otherwise
        // trigger a separate ring entry per accept, receive and send.
        let (target, cap) = if self.burst && self.rate < 8000 { (12, 1250) }
            else if self.burst { (64, 1900) }
            else if self.wide { (40, 1200) } else { (16, 600) };
        let minimum = if self.burst { 1200 } else { 8000 };
        if !can_wait || dispatched == 0 || dispatched >= target * 3 / 2 || self.rate < minimum {
            return None;
        }
        let period = (target * 1_000_000 / self.rate).min(cap);
        // Include estimated sleep overhead in the period and leave a margin
        // at the write deadline. The kernel can still preempt this thread.
        // After clearing a busy queue, allow one full network coalescing
        // interval. The backlog and impending-commit vetoes still apply.
        let pause=if self.burst && self.rate>=16_000 { 2_000 }
            else { period.saturating_sub(pass_us + 50) };
        let us = pause
            .min(commit.unwrap_or(u64::MAX).saturating_sub(100));
        if us < 60 { return None; }
        self.sleeps += 1;
        self.requested_us += us;
        Some(us)
    }
}

#[test]
fn moderate_arrivals_coalesce_only_without_a_backlog() {
    let mut b=NetworkBatch { burst:true, ..Default::default() };
    for i in 1..=64 { b.delay(i*1000,150,4,true,None); }
    assert_eq!(b.delay(65000,150,4,true,None),Some(1050));
    assert_eq!(b.delay(66000,150,4,false,None),None);
    assert_eq!(b.delay(67000,150,4,true,Some(300)),Some(200));
    assert_eq!(b.delay(100000,150,1,true,None),None);
}

#[test]
fn burst_wait_respects_a_pending_commit_and_cancels_under_pressure() {
    let mut b=NetworkBatch { burst:true, ..Default::default() };
    for i in 1..=64 { b.delay(i*1000,250,32,true,None); }
    assert_eq!(b.delay(65000,250,32,true,None),Some(2000));
    assert_eq!(b.delay(66000,250,32,true,Some(300)),Some(200));
    assert_eq!(b.delay(67000,250,32,false,None),None);
    assert_eq!(b.delay(68000,250,96,true,None),None);
    assert_eq!(b.delay(69000,250,32,true,Some(150)),None);
}

#[test]
fn wider_batches_respect_timer_and_backlog() {
    let mut b = NetworkBatch { wide: true, ..Default::default() };
    for i in 1..=64 {
        b.delay(i * 1000, 200, 32, true, None);
    }
    assert_eq!(b.delay(65000, 200, 32, true, None), Some(950));
    assert_eq!(b.delay(66000, 200, 32, true, Some(445)), Some(345));
    assert_eq!(b.delay(67000, 200, 32, false, None), None);
    assert_eq!(b.delay(68000, 200, 60, true, None), None);
    assert_eq!(b.delay(69000, 1200, 40, true, None), None);
}

#[test]
fn network_delay_responds_to_rate_backlog_and_write_deadline() {
    let mut b = NetworkBatch::default();
    assert_eq!(b.delay(4000, 0, 1, true, None), None);
    for i in 1..=64 {
        b.delay(4000 + i * 500, 140, 16, true, None);
    }
    let d = b.delay(36500, 140, 16, true, None).unwrap();
    assert!((250..=380).contains(&d));
    assert_eq!(b.delay(37000, 50, 12, true, Some(185)), Some(85));
    assert_eq!(b.delay(37500, 50, 12, true, Some(130)), None);
    assert_eq!(b.delay(38000, 50, 12, false, None), None);
    assert_eq!(b.delay(38500, 700, 12, true, None), None);
    assert_eq!(b.delay(39000, 50, 25, true, None), None);
    assert_eq!(b.delay(80000, 50, 1, true, None), None);
}

#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Mode {
    Fifo,
    Batch,
    Predict,
}

#[derive(Clone, Copy, Debug)]
pub struct Ticket {
    pub lane: usize,
    pub slot: u32,
    pub close: bool,
}

pub struct Work {
    pub key: Ticket,
    pub job: Job,
    pub seen: u64,
    seq: u64,
}

// Keep the large Create payload and its String headers out of the hot
// lane queues. Neither a feed request nor a point read needs an allocation.
enum Request {
    Feed,
    Item(i64),
    Health,
    Other(Box<Job>),
}

struct Entry {
    request: Request,
    seq: u64,
    seen: u64,
    slot: u32,
    close: bool,
    lane: u8,
}

impl Entry {
    fn work(self, lane: usize) -> Work {
        let job=match self.request {
            Request::Feed => Job::Feed,
            Request::Item(id) => Job::Item(id),
            Request::Health => Job::Health,
            Request::Other(job) => *job,
        };
        Work { key:Ticket{lane,slot:self.slot,close:self.close}, seen:self.seen,seq:self.seq,job }
    }
}

pub struct Order {
    mode: Mode,
    pub separate: bool,
    pub fresh: bool,
    bypassed: u8,
    mutations: VecDeque<Work>,
    reads: usize,
    queues: [VecDeque<Entry>; LANES],
    payload: usize,
    serial: u64,
    pub queued: usize,
    cost_ns: u64,
    pub forecast_changes: usize,
}

impl Order {
    pub fn new(mode: Mode) -> Self {
        Self {
            mode,
            queues: Default::default(),
            separate: false,
            fresh: false,
            bypassed: 0,
            mutations: VecDeque::new(),
            reads: 0,
            payload: 0,
            serial: 0,
            queued: 0,
            cost_ns: 8000,
            forecast_changes: 0,
        }
    }

    // Only creates own heap data. Keep separate bounds for the fixed-size
    // jobs and their strings. Recheck before each lane (up to 256 CQEs).
    fn heap_bytes(job: &Job) -> usize {
        match job {
            Job::Create(_, author, text) => author.capacity() + text.capacity(),
            _ => 0,
        }
    }

    pub fn can_buffer(&self) -> bool {
        self.queued < 196_608 && self.payload < 16 * 1024 * 1024
    }

    pub fn enqueue(&mut self, key: Ticket, job: Job, seen: u64) {
        self.payload += Self::heap_bytes(&job);
        self.serial += 1;
        let write=job.write_cost().is_some();
        if write && self.separate {
            self.mutations.push_back(Work {key,job,seen,seq:self.serial});
        } else {
            if !write { self.reads+=1; }
            let request=match job {
                Job::Feed => Request::Feed,
                Job::Item(id) => Request::Item(id),
                Job::Health => Request::Health,
                other => Request::Other(Box::new(other)),
            };
            // In fresh mode only independent reads share the deque. The
            // transport admits at most one active request per connection.
            let lane=&mut self.queues[if self.fresh { 0 } else { key.lane }];
            if lane.len()>=4096 && lane.len()==lane.capacity() {
                lane.reserve_exact(4096);
            }
            lane.push_back(Entry {request,seen,slot:key.slot,close:key.close,
                                  lane:key.lane as u8,seq:self.serial});
        }
        self.queued += 1;
    }

    // EWMA of dispatch time excludes sleeping and checkpoint wait outliers.
    pub fn observe(&mut self, micros: u64, served: u64) {
        if served > 0 {
            self.cost_ns = (7 * self.cost_ns + (1000 * micros / served).clamp(500, 50000)) / 8;
        }
    }

    pub fn ready_reads(&self) -> usize { self.reads }
    // Independent single-frame reads use packet arrival when known. Leave
    // some time for SQLite, sending and the kernel before a separate ACK.
    pub(crate) const RECENT_US: u64 = 34_000;
    // The TCP hint and scheduling horizon measure different things.
    // Reserve room for a recent read that crossed a scheduling gap.
    const SPARE_US: u64 = 100_000;
    // Reserve room for the response and for a possible scheduling gap.
    // These are queue ages, not bounds on client-visible latency.
    const RESCUE_US: u64 = 925_000;
    const FIFO_US: u64 = 8_000_000;

    // Reserve head work before harvesting new arrivals. Do not convert a
    // prolonged surge straight into a fully FIFO backlog. Every nonempty
    // turn advances the oldest read, even when the fresh stream is endless.
    pub fn reserve_head(&self, now:u64, budget:usize) -> usize {
        debug_assert!(self.fresh && self.separate);
        let Some(old)=self.queues[0].front() else { return 0; };
        let age=now.saturating_sub(old.seen);
        let quota = match age {
            Self::FIFO_US.. => budget,
            // Increase oldest-first service in stages. An expired head
            // should not turn an entire pass into already-late replies.
            6_500_000.. => budget.div_ceil(2),
            6_000_000.. => budget.div_ceil(4),
            5_500_000.. => budget.div_ceil(8),
            Self::RESCUE_US.. => budget.div_ceil(24),
            // Advance aging reads while they can still finish promptly.
            360_000.. => budget.div_ceil(4),
            _ if age < Self::RECENT_US && self.reads <= 1024 => budget.div_ceil(2),
            _ => budget.div_ceil(96),
        };
        self.reads.min(quota)
    }
    pub fn parked(&self) -> usize { self.mutations.len() }
    pub fn payload(&self) -> usize { self.payload }
    pub fn oldest_write(&self) -> Option<u64> { self.mutations.front().map(|w| w.seen) }

    // A small, bounded slice before the next round of completion handling.
    // Never open a second snapshot just to serve a trickle of new requests.
    pub fn early_reads(&self, now: u64, commit_in: Option<u64>) -> usize {
        if self.fresh || !self.separate || self.reads < 8 || commit_in.is_some_and(|us| us <= 300) {
            return 0;
        }
        let age = self.queues.iter().filter_map(|q| q.front())
            .map(|w| now.saturating_sub(w.seen)).max().unwrap_or(0);
        if age >= 4000 || self.reads >= 1024 {
            self.reads.min(64)
        } else if age >= 1000 {
            self.reads.min(24)
        } else {
            0
        }
    }

    // Strict arrival order across lanes for the reserved portion. In this
    // mode a queue contains reads only, so no heap payload is transferred.
    pub fn take_oldest_read(&mut self) -> Work {
        assert!(self.separate && self.reads > 0);
        let i = if self.fresh { 0 } else {
            self.queues.iter().enumerate()
                .filter_map(|(i, q)| q.front().map(|h| (h.seq, i))).min().unwrap().1
        };
        self.queued -= 1;
        self.reads -= 1;
        let e=self.queues[i].pop_front().unwrap();
        let lane=e.lane as usize;
        e.work(lane)
    }

    // Called only after the age-based head reservation and inline reads.
    // Clear recent arrivals while they can still be answered promptly.
    // When the head itself is inside the ACK window prefer FIFO.
    pub fn take_spare_read(&mut self, now: u64) -> Work {
        debug_assert!(self.fresh && self.separate && self.reads != 0);
        let lane = &mut self.queues[0];
        let age = now.saturating_sub(lane.front().unwrap().seen);
        // Keep the ordinary policy while the head is still salvageable.
        // Once it is late, rescue a younger read even across a longer
        // scheduling pause. With no timely tail left, drain oldest first.
        let recent=match age {
            Self::RESCUE_US.. => Self::RESCUE_US,
            Self::SPARE_US.. => Self::SPARE_US,
            _ => Self::RECENT_US,
        };
        if (Self::RECENT_US..Self::FIFO_US).contains(&age)
            && now.saturating_sub(lane.back().unwrap().seen) < recent {
            let e = lane.pop_back().unwrap();
            self.queued -= 1;
            self.reads -= 1;
            self.forecast_changes += 1;
            let lane = e.lane as usize;
            return e.work(lane);
        }
        self.take_oldest_read()
    }

    // Admission moves owned jobs only. SQLite writes still begin after
    // the active snapshot has closed.
    // Service both classes even with a continuous backlog of older reads.
    pub fn admit(&mut self, writes: &mut Writes, now:u64) -> usize {
        let mut count=0;
        // A full 96-row batch is an immediate commit trigger. Only drain
        // additional *already queued* FIFO work, never wait to fill it.
        // The byte guard still takes precedence over the extended cap.
        while !writes.full() || (writes.integrated && writes.last_flush.is_some()
            && writes.limit == 96 && writes.jobs.len()<192 && writes.bytes<16_384) {
            let Some(work)=self.mutations.pop_front() else { break; };
            self.queued-=1;
            self.payload-=Self::heap_bytes(&work.job);
            writes.push(work,now);
            count+=1;
        }
        count
    }

    #[cfg(test)]
    pub fn next(&mut self, now: u64) -> Option<Work> { self.eligible(now, false) }

    pub fn eligible(&mut self, now: u64, held: bool) -> Option<Work> {
        if self.queued == 0 || (held && self.separate && self.reads == 0) {
            return None;
        }
        if self.fresh {
            debug_assert!(self.separate && held);
            let q=&mut self.queues[0];
            let age=now.saturating_sub(q.front()?.seen);
            // FIFO normally. During a burst, get recent reads back to TCP
            // before a separate ACK is necessary when possible. A rolling
            // credit, never reset on a new pass, guarantees the oldest read
            // at least one slot in eight. Double its share on prolonged lag.
            let limit=if age>=2_000_000 {3} else {7};
            let fresh=age>=12_000 && self.bypassed<limit &&
                now.saturating_sub(q.back()?.seen)<12_000;
            let e=if fresh {
                self.bypassed+=1;
                self.forecast_changes+=1;
                q.pop_back()?
            } else {
                self.bypassed=0;
                q.pop_front()?
            };
            self.queued-=1;
            self.reads-=1;
            let lane=e.lane as usize;
            return Some(e.work(lane));
        }
        let mut winner = 0;
        let mut best = (0, 0);
        let mut first = u64::MAX;
        for (i, q) in self.queues.iter().enumerate() {
            if let Some(head) = q.front() {
                first = first.min(head.seq);
                // Bias towards lanes that will wait longest to empty. Limiting the
                // credit to 400 us ensures older work cannot be starved by bursts.
                let priority = if self.mode == Mode::Predict {
                    now.saturating_sub(head.seen) + (q.len() as u64 * self.cost_ns / 1000).min(400)
                } else {
                    0
                };
                let rank = (priority, u64::MAX - head.seq);
                if rank > best {
                    winner = i;
                    best = rank;
                }
            }
        }
        // Compare FIFO sequence with the oldest read before the lane forecast.
        // This puts a finite bound on the number of reads that can bypass
        // a write after the hold ends. The transport serializes each stream.
        let work = if !held && self.mutations.front().is_some_and(|w| w.seq < first) {
            self.mutations.pop_front().unwrap()
        } else {
            self.queues[winner].pop_front().unwrap().work(winner)
        };
        if work.job.write_cost().is_none() { self.reads -= 1; }
        self.payload -= Self::heap_bytes(&work.job);
        self.forecast_changes += usize::from(work.seq != first);
        self.queued -= 1;
        Some(work)
    }
}

/// A burst of peer shutdowns can require substantial temporary kernel
/// memory before the sockets leave the fixed file table. Rate-limit cache
/// release so normal churn cannot repeatedly discard a working set.
#[derive(Default)]
pub struct PeerPressure {
    start: u64,
    count: usize,
    next: u64,
}

impl PeerPressure {
    pub fn observe(&mut self, now: u64, closed: usize, live: usize) -> bool {
        if now < self.next || closed == 0 { return false; }
        if now.saturating_sub(self.start) >= 100_000 {
            self.start = now;
            self.count = 0;
        }
        self.count += closed;
        if self.count < (live / 512).max(512) { return false; }
        self.next = now.saturating_add(30_000_000);
        self.count = 0;
        true
    }
}

#[derive(Default)]
pub struct Holds {
    last: u64,
    report: u64,
    state: (bool, bool, bool),
    held: u64,
    capped: u64,
    skipped: u64,
    age: u64,
    parked: usize,
    payload: usize,
    pub reads: u64,
    pub commit: u64,
}

impl Holds {
    pub fn tick(&mut self, now: u64, held: bool, capped: bool, q: &Order, w: &Writes) {
        let dt = now - self.last;
        if self.state.0 { self.held += dt; }
        if self.state.1 { self.capped += dt; }
        if self.state.2 { self.skipped += dt; }
        self.payload = self.payload.max(q.payload());
        if held {
            self.parked = self.parked.max(q.parked() + w.jobs.len());
            if let Some(t) = w.jobs.first().map(|j| j.seen).or_else(|| q.oldest_write()) {
                self.age = self.age.max(now.saturating_sub(t));
            }
        }
        if now - self.report >= 1_000_000 {
            eprintln!("GATE {} {} {} {} {} {} {} {}", self.held, self.capped, self.skipped,
                      self.reads, self.parked, self.age, self.payload, self.commit);
            *self = Self { report: now, ..Default::default() };
        }
        self.last = now;
        self.state = (held, capped, capped && q.ready_reads() != 0);
    }
}

pub struct Writes {
    mode: Mode,
    pub admitting:bool,
    pub integrated: bool,
    pub last_flush: Option<u64>,
    pub surge: bool,
    pub surge_batches: usize,
    pub jobs: Vec<Work>,
    bytes: usize,
    last: Option<u64>,
    gap_us: u64,
    limit: usize,
    until: u64,
    pub min_window: u64,
    pub max_window: u64,
    pub batches: usize,
    pub rows: usize,
}

impl Writes {
    pub fn new(mode: Mode) -> Self {
        Self {
            mode,
            integrated: false,
            last_flush: None,
            admitting:false,
            surge: false,
            surge_batches: 0,
            jobs: Vec::with_capacity(64),
            bytes: 0,
            last: None,
            gap_us: 500,
            limit: 1,
            until: 0,
            min_window: u64::MAX,
            max_window: 0,
            batches: 0,
            rows: 0,
        }
    }
    pub fn push(&mut self, work: Work, admitted: u64) {
        let t = work.seen;
        if let Some(last) = self.last {
            let delta = t.saturating_sub(last).min(10_000);
            self.gap_us = (15 * self.gap_us + delta) / 16;
        }
        self.last = Some(self.last.unwrap_or(t).max(t));
        if self.jobs.is_empty() {
            // At high arrival rates fill larger batches, with a shorter time
            // ceiling. A quiet stream coalesces for at most 8 ms.
            let age = admitted.saturating_sub(t);
            let (limit, delay, until) = if self.mode == Mode::Fifo {
                (64, 0, admitted)
            } else if let Some(previous) = self.last_flush {
                // Start at commit completion or the oldest write, whichever
                // came first. Neither an old FIFO head nor an idle stream waits
                // for a fresh window after a long pause.
                // Only change the budget when starting a batch. Arrivals
                // never extend a deadline that has already been promised.
                let window = if !self.admitting && self.gap_us > 2000 {4000} else {12_000};
                (96, window, previous.min(t).saturating_add(window))
            } else if self.integrated {
                // A fixed age bound prevents the deadline sliding with new
                // arrivals. At 2,600 writes/s this typically groups ~30 jobs.
                let window=if self.gap_us>2000 { 4000 } else { 12000 };
                (96,window,t+window)
            } else if self.surge && self.mode == Mode::Predict && age >= 64_000 {
                // Only spend a fraction of the delay already observed. The
                // first admitted job sets a deadline that cannot slide.
                let window = (age / 8).min(16_000);
                self.surge_batches += 1;
                (96, window, admitted + window)
            } else {
                let predicted = (6000 / self.gap_us.max(50)).clamp(4, 32);
                let window = (self.gap_us * 12).clamp(2000, 8000);
                // During short bursts even a stale arrival gets at least
                // 2 ms on its timer to avoid a commit per row.
                (predicted as usize, window, (t + window).max(admitted + 2000))
            };
            self.limit = limit;
            self.until = until;
            self.min_window = self.min_window.min(delay);
            self.max_window = self.max_window.max(delay);
        }
        self.bytes += work.job.write_cost().unwrap();
        self.jobs.push(work);
    }
    pub fn full(&self) -> bool {
        self.jobs.len() >= self.limit || self.bytes >= 16384
    }
    pub fn wait_us(&self, now: u64) -> Option<u64> {
        if self.jobs.is_empty() {
            None
        } else if self.full() {
            Some(0)
        } else {
            Some(self.until.saturating_sub(now))
        }
    }
    pub fn take(&mut self) -> std::vec::Drain<'_, Work> {
        self.bytes = 0;
        self.batches += 1;
        self.rows += self.jobs.len();
        self.jobs.drain(..)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn ticket(lane: usize) -> Ticket {
        Ticket {
            lane,
            slot: 0,
            close: false,
        }
    }
    #[test]
    fn spare_slots_only_bypass_with_fresh_work_after_head_reservation() {
        let mut q = Order::new(Mode::Predict);
        q.separate = true;
        q.fresh = true;
        for id in 0..4 {
            q.enqueue(ticket(id), Job::Item(id as i64), 100);
        }
        q.enqueue(ticket(1), Job::Like(4, 5), 110);
        q.enqueue(ticket(4), Job::Item(4), 35_000);
        assert_eq!(q.reserve_head(35_001, 8), 1);
        assert_eq!(q.take_oldest_read().key.lane, 0);
        assert_eq!(q.take_spare_read(35_001).key.lane, 4);
        assert_eq!(q.take_spare_read(35_001).key.lane, 1);
        q.enqueue(ticket(5), Job::Item(5), 8_000_100);
        assert_eq!(q.take_spare_read(8_000_100).key.lane, 2);
        assert_eq!((q.ready_reads(), q.parked(), q.queued), (2, 1, 3));
    }

    #[test]
    fn recent_reads_survive_a_pause_but_old_reads_keep_making_progress() {
        let mut q=Order::new(Mode::Predict);
        q.separate=true;
        q.fresh=true;
        for (i,t) in [0,1,2,100_000,145_000].into_iter().enumerate() {
            q.enqueue(ticket(i),Job::Item(i as i64),t);
        }
        assert_eq!(q.take_oldest_read().key.lane,0);
        assert_eq!(q.take_spare_read(200_000).key.lane,4);
        assert_eq!(q.take_spare_read(200_000).key.lane,1);
        q.enqueue(ticket(5),Job::Item(5),2_400_010);
        assert_eq!(q.take_spare_read(2_400_011).key.lane,5);
        assert_eq!(q.take_spare_read(2_400_012).key.lane,2);
    }

    #[test]
    fn drain_is_bounded_even_when_old_writes_keep_arriving() {
        let mut q=Order::new(Mode::Predict);
        q.separate=true;
        let mut w=Writes::new(Mode::Predict);
        w.integrated=true;
        w.last_flush=Some(0);
        for i in 0..250 {q.enqueue(ticket(1),Job::Like(i,1),10);}
        assert_eq!(q.admit(&mut w,20),192);
        assert_eq!(w.wait_us(20),Some(0));
        assert_eq!(q.parked(),58);
        for (i,x) in w.take().enumerate() {assert!(matches!(x.job,Job::Like(n,1) if n==i as i64));}
        assert_eq!(q.admit(&mut w,21),58);
        assert!(matches!(w.jobs[0].job,Job::Like(192,1)));
        assert_eq!(w.wait_us(21),Some(11_979));
    }

    #[test]
    fn burst_protects_the_oldest_read_and_preserves_writes() {
        let mut q=Order::new(Mode::Predict);
        q.separate=true;
        q.fresh=true;
        for id in 0..200 { q.enqueue(ticket(id%LANES),Job::Item(id as i64),100); }
        q.enqueue(ticket(3),Job::Like(4,5),200);
        for (age,n) in [(0,96),(33_999,96),(34_000,2),(359_999,2),(360_000,48),
                        (924_999,48),(925_000,8),(1_800_000,8),(2_400_000,8),
                        (5_499_999,8),(5_500_000,24),(5_999_999,24),(6_000_000,48),
                        (6_499_999,48),(6_500_000,96),(7_999_999,96),(8_000_000,192)] {
            assert_eq!(q.reserve_head(age+100,192),n);
            assert_eq!(q.reserve_head(age+100,1),1);
            assert_eq!(q.reserve_head(age+100,0),0);
        }
        for id in 0..200 {
            let w=q.take_oldest_read();
            assert_eq!(w.key.lane,id%LANES);
            assert!(matches!(w.job,Job::Item(i) if i==id as i64));
        }
        assert_eq!(q.reserve_head(1_000_000,192),0);
        assert_eq!((q.queued,q.parked()),(1,1));
    }

    #[test]
    fn old_reads_progress_while_only_recent_tails_may_bypass() {
        let mut q = Order::new(Mode::Predict);
        q.separate = true;
        q.fresh = true;
        for i in 0..1100 { q.enqueue(ticket(0), Job::Item(i), 0); }
        assert_eq!(q.reserve_head(10, 192), 2);
        assert_eq!(q.reserve_head(10, 1), 1);
        assert_eq!(q.reserve_head(10, 0), 0);
        for i in 0..96 {
            assert!(matches!(q.take_oldest_read().job, Job::Item(n) if n==i));
        }
        q.enqueue(ticket(3), Job::Feed, 810_000);
        assert_eq!(q.take_spare_read(843_999).key.lane, 3);
        q.enqueue(ticket(4), Job::Feed, 850_000);
        // A 34 ms tail is outside the ACK hint but can still bypass an
        // old backlog. The ordinary horizon stops at exactly 100 ms.
        assert_eq!(q.take_spare_read(884_000).key.lane,4);
        q.enqueue(ticket(4), Job::Feed, 810_000);
        assert!(matches!(q.take_spare_read(910_000).job, Job::Item(96)));
        q.enqueue(ticket(5), Job::Feed, 890_000);
        assert_eq!(q.take_spare_read(989_999).key.lane,5);
        q.enqueue(ticket(6), Job::Feed, 900_000);
        assert_eq!(q.take_spare_read(1_000_000).key.lane,6);
        assert_eq!(q.take_spare_read(1_734_999).key.lane,4);
        q.enqueue(ticket(7), Job::Feed, 1_735_000);
        assert!(matches!(q.take_spare_read(2_660_000).job, Job::Item(97)));
        assert_eq!(q.ready_reads(), 1003);
    }

    #[test]
    fn a_continuous_fresh_stream_cannot_starve_the_original_queue() {
        let mut q=Order::new(Mode::Predict);
        q.separate=true;
        q.fresh=true;
        for i in 0..1024 {q.enqueue(ticket(0), Job::Item(i), 0);}
        q.enqueue(ticket(3),Job::Like(4,5),1);
        for turn in 0..128 {
            let now=1_000_000+turn*10_000;
            let head=q.reserve_head(now,192);
            assert_eq!(head,8);
            for i in 0..head {
                let expected=(turn*8+i as u64) as i64;
                assert!(matches!(q.take_oldest_read().job,Job::Item(n) if n==expected));
            }
            for _ in head..192 {q.enqueue(ticket(1),Job::Feed,now);}
            for _ in head..192 {assert!(matches!(q.take_spare_read(now).job, Job::Feed));}
        }
        assert_eq!((q.ready_reads(),q.parked(),q.queued),(0,1,1));
        assert_eq!(q.oldest_write(),Some(1));
    }

    #[test]
    fn bounded_fresh_dispatch_preserves_lanes_and_oldest_progress() {
        let mut q=Order::new(Mode::Predict);
        q.separate=true;
        q.fresh=true;
        for i in 0..8 {q.enqueue(ticket(i),Job::Item(i as i64),0);}
        q.enqueue(ticket(2),Job::Like(1,2),1);
        q.enqueue(ticket(3),Job::Like(2,3),2);
        assert_eq!(q.early_reads(30000,None),0);
        for t in 0..32 {
            let now=30000+t;
            q.enqueue(ticket(7),Job::Feed,now);
            let w=q.eligible(now,true).unwrap();
            if t%8==7 {
                assert_eq!(w.key.lane,(t/8) as usize);
                assert!(matches!(w.job,Job::Item(id) if id==(t/8) as i64));
            } else {
                assert_eq!(w.key.lane,7);
                assert!(matches!(w.job,Job::Feed));
            }
        }
        for i in 0..4 {
            q.enqueue(ticket(6),Job::Feed,2_100_000);
            let w=q.eligible(2_100_001,true).unwrap();
            if i==3 {assert!(matches!(w.job,Job::Item(4)));}
        }
        while q.eligible(3_000_000,true).is_some() {}
        assert_eq!((q.queued,q.ready_reads(),q.parked()),(2,0,2));
        let mut writes=Writes::new(Mode::Predict);
        assert_eq!(q.admit(&mut writes,3_000_000),2);
        assert!(matches!(writes.jobs[0].job,Job::Like(1,2)));
        assert!(matches!(writes.jobs[1].job,Job::Like(2,3)));
        assert_eq!(q.queued,0);
        for i in 0..4 { q.enqueue(ticket(i),Job::Item(i as i64),3_000_000); }
        for i in 0..4 { assert_eq!(q.eligible(3_000_100,true).unwrap().key.lane,i); }
    }

    #[test]
    fn urgent_slice_is_bounded_and_respects_commit_deadline_and_fifo() {
        let mut q = Order::new(Mode::Predict);
        q.separate = true;
        q.enqueue(ticket(1), Job::Like(1,2), 0);
        for i in 0..100 { q.enqueue(ticket(i%LANES), Job::Item(i as i64), 100); }
        assert_eq!(q.early_reads(999,None), 0);
        assert_eq!(q.early_reads(1200,None), 24);
        assert_eq!(q.early_reads(6000,Some(300)), 0);
        assert_eq!(q.early_reads(6000,None), 64);
        for i in 0..64 {
            assert!(matches!(q.take_oldest_read().job, Job::Item(k) if k == i));
        }
        assert_eq!((q.ready_reads(), q.parked(), q.queued), (36, 1, 37));
        let mut writes = Writes::new(Mode::Predict);
        assert_eq!(q.admit(&mut writes,6000),1);
        assert_eq!(q.queued,36);
    }

    #[test]
    fn isolated_peer_exits_do_not_evict_the_cache() {
        let mut p = PeerPressure::default();
        assert!(!p.observe(0,511,128000));
        assert!(!p.observe(100000,1,128000));
        assert!(p.observe(100001,511,128000));
        assert!(!p.observe(100002,10000,128000));
        assert!(!p.observe(30100001,511,400000));
        assert!(p.observe(30100002,300,400000));
    }

    #[test]
    fn compact_reads_and_writes_both_progress() {
        assert!(std::mem::size_of::<Entry>()<=40);
        let mut order=Order::new(Mode::Predict);
        order.separate=true;
        let mut w=Writes::new(Mode::Predict);
        w.integrated=true;
        for i in 0..2000 {
            order.enqueue(ticket(i%LANES), Job::Item(i as i64), 100);
        }
        for i in 0..240 { order.enqueue(ticket(1),Job::Like(i,42),101); }
        for i in 0..3 {
            assert!(matches!(order.eligible(500,true).unwrap().job,Job::Item(_)));
            assert_eq!(order.admit(&mut w,20000),[96,96,48][i]);
            assert_eq!(w.wait_us(20000),Some(0));
            for (j,work) in w.take().enumerate() {
                assert!(matches!(work.job,Job::Like(uid,42) if uid==(i*96+j) as i64));
            }
        }
        assert_eq!((order.queued,order.parked(),order.ready_reads()),(1997,0,1997));
    }
    #[test]
    fn admission_write_deadline_cannot_slide_or_outlive_the_oldest_job() {
        let mut batch=Writes::new(Mode::Predict);
        batch.last_flush=Some(15_000);
        batch.admitting=true;
        let mut order=Order::new(Mode::Predict);
        order.separate=true;
        order.enqueue(ticket(0),Job::Like(1,1),12_500);
        order.admit(&mut batch,17_000);
        assert_eq!(batch.wait_us(17_000),Some(7500));
        batch.admitting=false;
        order.enqueue(ticket(1),Job::Like(2,1),23_000);
        order.admit(&mut batch,24_000);
        assert_eq!(batch.wait_us(24_499),Some(1));
        assert_eq!(batch.wait_us(24_500),Some(0));
    }

    #[test]
    fn flush_budget_includes_previous_commit_and_oldest_request() {
        let mut batch = Writes::new(Mode::Predict);
        batch.last_flush = Some(10_000);
        let mut order = Order::new(Mode::Predict);
        order.separate = true;
        order.enqueue(ticket(0), Job::Like(1, 1), 12_500);
        order.enqueue(ticket(1), Job::Like(2, 1), 16_000);
        assert_eq!(order.admit(&mut batch, 17_000), 2);
        assert_eq!(batch.wait_us(17_000), Some(5000));
        drop(batch.take());
        batch.last_flush = Some(20_000);
        order.enqueue(ticket(0), Job::Like(3, 1), 17_000);
        order.admit(&mut batch, 27_750);
        assert_eq!(batch.wait_us(27_750), Some(1250));
        assert_eq!(batch.wait_us(29_000), Some(0));
        drop(batch.take());
        order.enqueue(ticket(0), Job::Like(4, 1), 100_000);
        order.admit(&mut batch, 100_001);
        assert_eq!(batch.wait_us(100_001), Some(0));
    }

    #[test]
    fn held_writes_share_limits_and_cannot_block_unrelated_reads() {
        let mut q = Order::new(Mode::Predict);
        q.separate = true;
        for i in 0..1024 {
            q.enqueue(ticket(i % LANES), Job::Create(i as i64, String::new(), String::with_capacity(16384)), 0);
        }
        q.enqueue(ticket(2), Job::Feed, 1);
        assert!(matches!(q.eligible(2,true).unwrap().job, Job::Feed));
        assert!(q.eligible(3,true).is_none());
        assert!(!q.can_buffer());
        assert_eq!(q.parked(), 1024);
        assert_eq!(q.oldest_write(), Some(0));
        for i in 0..1024 {
            assert!(matches!(q.eligible(4,false).unwrap().job, Job::Create(id, ..) if id==i));
        }
        assert!(q.can_buffer());
        assert_eq!((q.payload(), q.queued, q.ready_reads()), (0,0,0));
    }
    #[test]
    fn buffered_intake_resumes_when_space_returns() {
        let mut q = Order::new(Mode::Predict);
        for i in 0..196_608 {
            assert!(q.can_buffer());
            q.enqueue(ticket(i % LANES), Job::Feed, 0);
        }
        assert!(!q.can_buffer());
        q.next(1).unwrap();
        assert!(q.can_buffer());

        let mut q = Order::new(Mode::Predict);
        for _ in 0..1024 {
            q.enqueue(ticket(1), Job::Create(1, String::new(), String::with_capacity(16384)), 0);
        }
        assert!(!q.can_buffer());
        while q.next(1).is_some() {}
        assert_eq!(q.payload, 0);
        assert!(q.can_buffer());
    }
    #[test]
    fn bounded_prediction() {
        for mode in [Mode::Fifo, Mode::Predict] {
            let mut queue = Order::new(mode);
            queue.enqueue(ticket(1), Job::Feed, 0);
            for _ in 0..200 {
                queue.enqueue(ticket(0), Job::Feed, 10);
            }
            assert_eq!(
                queue.next(100).unwrap().key.lane,
                usize::from(mode == Mode::Fifo)
            );
            queue.enqueue(ticket(3), Job::Feed, 150);
            for _ in 0..500 {
                queue.enqueue(ticket(4), Job::Feed, 900);
            }
            for _ in 0..201 {
                assert_ne!(queue.next(900).unwrap().key.lane, 4);
            }
        }
    }
    #[test]
    fn clock_and_batch_limits() {
        let mut b = Writes::new(Mode::Batch);
        for n in 0..36 {
            b.push(
                Work {
                    key: ticket(0),
                    job: Job::Like(1, 2),
                    seen: n * 5,
                    seq: n,
                },
                n * 5,
            );
            if n == 0 {
                assert_eq!(b.wait_us(6000), Some(0));
                assert_eq!(b.wait_us(3000), Some(3000));
            }
            if b.full() {
                assert!(b.jobs.len() <= 32);
                drop(b.take());
            }
        }
        assert!(b.min_window < b.max_window && b.batches > 0);
    }

    #[test]
    fn surge_uses_first_arrival_and_resets_on_recovery() {
        let mut b = Writes::new(Mode::Predict);
        b.surge = true;
        let like = |seen| Work { key: ticket(0), job: Job::Like(1, 2), seen, seq: seen };
        b.push(like(0), 64_000);
        b.push(like(1), 71_999);
        assert_eq!(b.wait_us(71_999), Some(1));
        assert_eq!(b.wait_us(72_000), Some(0));
        drop(b.take());
        b.push(like(2), 500_000);
        assert_eq!(b.wait_us(500_000), Some(16_000));
        for i in 1..96 {
            assert!(!b.full());
            b.push(like(i + 2), 500_000 + i);
        }
        assert_eq!(b.wait_us(500_095), Some(0));
        drop(b.take());
        b.push(like(490_000), 510_000);
        assert_eq!(b.wait_us(510_000), Some(2000));
        assert_eq!(b.surge_batches, 2);
    }

    #[test]
    fn late_writes_share_one_deadline() {
        let mut b = Writes::new(Mode::Predict);
        for n in 0..3 {
            b.push(
                Work {
                    key: ticket(0),
                    job: Job::Like(1, 2),
                    seen: n,
                    seq: n,
                },
                100_000 + n,
            );
        }
        assert_eq!(b.wait_us(100_001), Some(1999));
        assert_eq!(b.wait_us(102_000), Some(0));
        assert_eq!(b.take().count(), 3);
    }
}
