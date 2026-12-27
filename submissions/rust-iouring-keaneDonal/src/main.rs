// Fixed submission configuration. The benchmark cannot change the policy.
const OPTIONS: &str = "paced-async-multi-cursor-group-buffer-large-wide-integrated-burst-fresh-direct-ready-ring";
mod api;
mod admission;
mod stamp;
mod netmeter;
mod policy;
mod store;
mod transport;

use policy::{Mode, Order, Writes, LANES};
use std::io;
use std::time::Instant;
use store::{Reply, Store};
use transport::Lane;

fn flush_batch(db: &mut Store, pending: &mut Writes, lanes: &mut [Lane]) -> io::Result<()> {
    match db.commit(pending.jobs.iter().map(|w| (&w.job, w.key.close))) {
        Ok(replies) => {
            for (w, reply) in pending.take().zip(replies) {
                lanes[w.key.lane].respond(w.key, reply)?;
            }
        }
        Err(e) => {
            eprintln!("commit failed {e}");
            for w in pending.take() {
                lanes[w.key.lane].respond(w.key, Reply::failure(w.key.close))?;
            }
        }
    }
    Ok(())
}

fn wait(fds: &mut [libc::pollfd], deadline: Option<u64>) -> io::Result<()> {
    let micros = deadline.unwrap_or(0);
    let time = libc::timespec {
        tv_sec: 0,
        tv_nsec: micros as libc::c_long * 1000,
    };
    // An idle writer must wake at its deadline even when the network is quiet.
    let timeout = if deadline.is_some() {
        &time as *const _
    } else {
        std::ptr::null()
    };
    let rc = unsafe { libc::ppoll(fds.as_mut_ptr(), fds.len() as _, timeout, std::ptr::null()) };
    if rc < 0 {
        let error = io::Error::last_os_error();
        if error.kind() != io::ErrorKind::Interrupted {
            return Err(error);
        }
    }
    Ok(())
}

const ANSWERS:usize=192;

// Short admission bursts often generate several CQEs for a single request.
// Coalesce even accept-only turns while new connections are arriving.
// Never wait on a decoded backlog, or move a pending write deadline.
#[derive(Default)]
struct Arrivals {
    start:u64,
    count:usize,
    until:u64,
}

impl Arrivals {
    fn add(&mut self, now:u64, added:usize) {
        if added==0 { return; }
        if now.saturating_sub(self.start)>=4000 {
            self.start=now;
            self.count=0;
        }
        self.count+=added;
        if self.count>=4 { self.until=now+8000; }
    }

    fn wait(&self, now:u64, budget:Option<u64>, can_wait:bool, normal:Option<u64>) -> Option<u64> {
        if !can_wait { return None; }
        if now>=self.until { return normal; }
        let us=budget.unwrap_or(u64::MAX).saturating_sub(100).min(2000);
        (us>=60).then_some(us)
    }
}

#[test]
fn admission_is_bounded_and_yields_to_writes_and_backlog() {
    let mut a=Arrivals::default();
    a.add(10,3);
    assert_eq!(a.wait(11,None,true,None),None);
    a.add(4001,1);
    assert_eq!(a.wait(4002,None,true,None),None);
    a.add(4400,3);
    assert_eq!(a.wait(4500,None,true,None),Some(2000));
    assert_eq!(a.wait(4500,Some(500),true,None),Some(400));
    assert_eq!(a.wait(4500,Some(100),true,Some(500)),None);
    assert_eq!(a.wait(4500,None,false,Some(500)),None);
    assert_eq!(a.wait(12400,None,true,Some(480)),Some(480));
}

#[derive(Default)]
struct Burst {
    arrivals:Arrivals,
    passes:u64,
    snapshots:u64,
    waits:u64,
    accept:usize,
    inline:usize,
    carried:usize,
    reused:usize,
    first:usize,
    ramp_waits:u64,
    last_commit_us: Option<u64>,
    joined: u64,
    joined_replies: u64,
    primary_batches: u64,
    primary_sqes: u64,
    extra_drains: u64,
    extra_events: u64,
    large_commits: u64,
    large_writes: u64,
}

impl Burst {
    // Rotation changes the first lane each round. Keep a small useful
    // minimum for a loaded lane without borrowing from protected arrivals.
    fn share(available:usize, active:usize) -> usize {
        available.div_ceil(active).max(32).min(available)
    }

    // Only borrow an already due transaction. No timer, additional round
    // or queue of responses. A slow commit disables joining the next one.
    fn join_commit(&self, ramp: bool, backlog: usize, writes: usize, ready: usize) -> bool {
        !ramp && backlog >= ANSWERS && (1..=48).contains(&writes)
            && (1..=ANSWERS).contains(&ready)
            && self.last_commit_us.is_some_and(|us| us <= 2_000)
    }

    fn ready(lanes:&mut [Lane]) -> io::Result<usize> {
        let mut active=0;
        for lane in lanes {
            lane.enter_burst(true)?;
            active+=usize::from(lane.ready_count()!=0);
        }
        Ok(active)
    }

    fn transmit(lanes:&mut [Lane]) -> io::Result<()> {
        for lane in lanes.iter_mut() {lane.publish()?;}
        for lane in lanes {lane.enter_burst(false)?;}
        Ok(())
    }

    fn finish(&mut self, lanes:&mut [Lane], delay:Option<u64>, active:bool, ramp:bool) -> io::Result<()> {
        // Check for work left by the bounded harvest BEFORE submitting
        // sends. Checking afterwards mistakes routine TX completions for
        // new traffic and spins on tiny snapshots at steady load.
        if let Some(us)=delay {
            if !lanes.iter_mut().any(|l| l.needs_service(ramp)) {
                let begin=Instant::now();
                let primary=lanes.iter().position(|l|l.live!=0).unwrap_or(self.accept);
                for (i,lane) in lanes.iter_mut().enumerate() {
                    if i!=primary {lane.enter_burst(false)?;}
                }
                let goal=if ramp {
                    let n=lanes.iter().filter(|l| l.live!=0).count().max(1);
                    (128/n).max(24)
                } else if active {24} else {1};
                // Secondary submissions share the original time budget.
                let left=us.saturating_sub(begin.elapsed().as_micros() as u64);
                if left==0 { return lanes[primary].enter_burst(false); }
                self.waits+=1;
                self.ramp_waits+=u64::from(ramp);
                return lanes[primary].wait_burst(left,goal);
            }
        }
        // The next pass is immediate. Submit secondaries without draining
        // their RX queues. On the primary, fold *existing* deferred work
        // into a send only when both are pending. Keep the next ready()
        // check for partial submissions, overflow and new arrivals.
        if active && !ramp && delay.is_none() && lanes[0].live != 0 {
            let (primary, rest) = lanes.split_first_mut().unwrap();
            for lane in rest { lane.enter_burst(false)?; }
            let n = primary.mergeable_sqes();
            self.primary_batches += u64::from(n != 0);
            self.primary_sqes += n as u64;
            return primary.enter_burst(n != 0);
        }
        for lane in lanes {lane.enter_burst(false)?;}
        Ok(())
    }

    fn queued<const SPARE: bool>(pass:&mut store::ReadPass<'_>, queues:&mut Order, lanes:&mut [Lane],
              now:&impl Fn()->u64, max_wait:&mut u64, limit:usize, end:Instant) -> io::Result<usize> {
        let mut t=now();
        for i in 0..limit {
            if i>0 && i%8==0 {
                if Instant::now()>=end {return Ok(i);}
                t=now();
            }
            let w = if SPARE { queues.take_spare_read(t) } else { queues.take_oldest_read() };
            let waited=t.saturating_sub(w.seen);
            *max_wait=(*max_wait).max(waited);
            if waited>=40_000 { lanes[w.key.lane].late_read(w.key.slot); }
            let reply=pass.read(&w.job,w.key.close).unwrap_or_else(|e|{
                eprintln!("read failed {e}");
                Reply::failure(w.key.close)
            });
            lanes[w.key.lane].respond(w.key,reply)?;
        }
        Ok(limit)
    }

    fn run(&mut self, store: &mut Store, lanes: &mut [Lane], queues: &mut Order,
           writes: &mut Writes, secret: &[u8], events: &mut Vec<io_uring::cqueue::Entry>,
           now: &impl Fn()->u64, max_wait: &mut u64, max_queue: &mut usize,
           network: &mut policy::NetworkBatch, stamp: &mut u64, held: bool,
           served: &mut usize) -> Result<(usize, usize, u64), Box<dyn std::error::Error>> {
        let mut active = Self::ready(lanes)?;
        if active == 0 && queues.ready_reads() == 0 { return Ok((0, 0, 0)); }
        // Only this thread writes. Share one read transaction through a few
        // bounded network waits, never across a commit or checkpoint handoff.
        // On a pending copy return to the WAL controller every turn.
        let reuse = !held && store.can_reuse_snapshot();
        let growing=*stamp<self.arrivals.until;
        let end = *stamp + if growing {12_000} else {10_000};
        let round_limit=if growing {10} else {5};
        let mut pass = store.read_pass(true)?;
        pass.defer_snapshot();
        let mut rounds = 0;
        let result = loop {
            let (received, exits, reads) = self.turn(&mut pass, active, lanes, queues,
                writes, secret, events, now, max_wait, max_queue)?;
            writes.admitting=now()<self.arrivals.until;
            if !reuse || exits != 0 || (reads < 4 && !writes.admitting) || rounds == round_limit || now() >= end {
                break (received, exits, reads);
            }
            // Admit before estimating the next wake. Sending and sleeping
            // cannot move the write deadline, even when the FIFO is busy.
            let admitted = queues.admit(writes, now());
            *served += admitted;
            let t = now();
            let remaining = writes.wait_us(t);
            if queues.parked() != 0 || remaining.is_some_and(|us| us <= 500) || t >= end {
                break (received, exits, reads);
            }
            let jobs = reads + admitted as u64;
            let normal = network.delay(t, t - *stamp, jobs, queues.queued == 0, remaining);
            for lane in lanes.iter_mut() { lane.publish()?; }
            let wall=now();
            let delay=self.arrivals.wait(wall,writes.wait_us(wall),queues.queued==0,normal)
                .map(|us| us.min(end.saturating_sub(wall))).filter(|us| *us>0);
            self.finish(lanes, delay, true, wall<self.arrivals.until)?;
            *served += reads as usize;
            *stamp = now();
            // A timeout is a soft bound. Skip further read work if a write
            // has become due or the snapshot reached its time budget.
            if writes.wait_us(*stamp) == Some(0) || *stamp >= end {
                break (received, 0, 0);
            }
            active = Self::ready(lanes)?;
            if active == 0 && queues.ready_reads() == 0 { break (0, 0, 0); }
            rounds += 1;
            self.reused += 1;
        };
        let opened=pass.opened_snapshot();
        drop(pass);
        if opened { store.snapshot(false)?; self.snapshots+=1; }
        Ok(result)
    }

    fn turn(&mut self, pass: &mut store::ReadPass<'_>, mut active: usize,
           lanes: &mut [Lane], queues: &mut Order, writes: &Writes, secret: &[u8],
           events: &mut Vec<io_uring::cqueue::Entry>, now: &impl Fn()->u64,
           max_wait: &mut u64, max_queue: &mut usize) -> io::Result<(usize, usize, u64)> {
        let mut received=0;
        let mut exits=0;
        let mut dispatched=0;
        let deadline=Instant::now()+std::time::Duration::from_micros(1100);
        for round in 0..2 {
            let start=now();
            self.passes+=1;
            let reserve=queues.reserve_head(start,ANSWERS);
            let mut used=Self::queued::<false>(pass,queues,lanes,now,max_wait,reserve,deadline)?;
            // Only the lane taking new connections needs a protected share.
            // The oldest reservation has already been paid. Return unused
            // first-read slots to the remaining lanes and queued requests.
            let mut first_budget=if start<self.arrivals.until && lanes[self.accept].ready_count()!=0 {
                (ANSWERS-used)/5
            } else {0};
            for offset in 0..LANES {
                if active==0 || !queues.can_buffer() {break;}
                let index=(self.first+offset)%LANES;
                let lane=&mut lanes[index];
                if lane.ready_count()==0 {continue;}
                let limit=Self::share(ANSWERS-used-first_budget,active);
                let protected=if index==self.accept {std::mem::take(&mut first_budget)} else {0};
                active-=1;
                let mut turn=transport::Inline{pass,limit,served:0,protected,deadline};
                let before=lane.live;
                let count=lane.collect(now(),secret,queues,events,Some(&mut turn))?;
                received+=count;
                // One additional slice of already visible CQEs after a
                // full slice. No extra enter, answer budget or snapshot.
                if count==256 && queues.can_buffer() && lane.ready_count()!=0
                    && !writes.wait_us(now()).is_some_and(|us|us<500)
                    && !queues.oldest_write().is_some_and(|t|now().saturating_sub(t)>=11_500) {
                    let extra=lane.collect(now(),secret,queues,events,Some(&mut turn))?;
                    self.extra_drains+=1;
                    self.extra_events+=extra as u64;
                    received+=extra;
                }
                self.arrivals.add(start,lane.live.saturating_sub(before));
                used+=turn.served;
                self.inline+=turn.served;
                exits+=std::mem::take(&mut lane.peer_exits);
            }
            self.first=(self.first+1)%LANES;
            *max_queue=(*max_queue).max(queues.queued);
            let left=queues.ready_reads().min(ANSWERS-used);
            if left>0 && Instant::now()<deadline {
                used+=Self::queued::<true>(pass,queues,lanes,now,max_wait,left,deadline)?;
            }
            dispatched+=used;
            Lane::replenish(lanes,&mut self.accept)?;
            if round!=0 || used<32 || queues.parked()>=16 || writes.wait_us(now()).is_some_and(|us|us<500)
                || Instant::now()>=deadline {break;}
            let growing=start<self.arrivals.until;
            if queues.ready_reads()==0 && used<88 && !lanes.iter_mut().any(|l|l.needs_service(growing)) {
                break;
            }
            // Return the previous responses before harvesting another batch.
            Self::transmit(lanes)?;
            active=Self::ready(lanes)?;
            if (active==0 && queues.ready_reads()==0) || Instant::now()>=deadline {break;}
            self.carried+=1;
        }
        Ok((received,exits,dispatched as u64))
    }
}

#[test]
fn shares_never_use_the_protected_budget() {
    for available in 0..=ANSWERS {
        for lanes in 1..=LANES {
            let n=Burst::share(available,lanes);
            assert!(n<=available && n>=available.min(32));
            if lanes==1 {assert_eq!(n,available);}
        }
    }
}

#[test]
fn joining_requires_recent_fast_commit_and_bounded_backlog_work() {
    let mut b=Burst::default();
    assert!(!b.join_commit(false,ANSWERS,24,128));
    b.last_commit_us=Some(2_000);
    assert!(b.join_commit(false,ANSWERS,48,ANSWERS));
    assert!(!b.join_commit(true,ANSWERS,24,128));
    assert!(!b.join_commit(false,ANSWERS-1,24,128));
    for (n,r) in [(0,1),(49,1),(1,0),(1,ANSWERS+1)] {
        assert!(!b.join_commit(false,ANSWERS,n,r));
    }
    b.last_commit_us=Some(2_001);
    assert!(!b.join_commit(false,ANSWERS,24,128));
}

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let addr = std::net::SocketAddr::new(
        std::env::var("HOST")?.parse()?,
        std::env::var("PORT")?.parse()?,
    );
    let secret = std::env::var("JWT_SECRET")?;
    let options = OPTIONS;
    let enabled = |key| options.split('-').any(|flag| flag == key);
    let (deferred, buffer, integrated, readiness, direct, packed) = (true,true,true,true,true,true);
    let (metered, split, nowait, variable_interval) = (false,false,false,false);
    let dispatch = policy::Dispatch::Large;
    let mut meter = netmeter::Meter::default();
    let timer = || if metered { netmeter::cpu() } else { Ok(0) };
    let batch_network = enabled("net") || deferred;
    let mut network = policy::NetworkBatch::default();
    network.wide = enabled("wide");
    if network.wide && !deferred {
        return Err("wide batches require deferred ring processing".into());
    }
    let mut store = Store::configured(std::env::var("SQLITE_PATH")?, enabled("idle"), enabled("async"))?;
    eprintln!("LOOP {options}");
    let mode = Mode::Predict;
    let mut queues = Order::new(mode);
    let mut writes = Writes::new(mode);
    writes.surge = enabled("surge");
    writes.integrated=integrated;
    let burst=enabled("burst");
    network.burst=burst;
    if burst { writes.last_flush = Some(0); }
    if burst && !(direct && enabled("fresh") && enabled("group") && !split && !metered) {
        return Err("burst requires grouped fresh direct reads without diagnostic metering".into());
    }
    let mut turns=Burst::default();
    let mut lanes = (0..LANES)
        .map(|i| Lane::bind(i, addr, enabled("multi"), deferred, packed, readiness, direct,burst))
        .collect::<io::Result<Vec<_>>>()?;
    if burst { Lane::replenish(&mut lanes,&mut turns.accept)?; }
    let mut fds: Vec<_> = lanes.iter().map(Lane::poll_fd).collect();
    let mut events = Vec::with_capacity(256);
    let boot = Instant::now();
    let now = || boot.elapsed().as_micros() as u64;
    let mut first = 0;
    let mut report_at = 0;
    let mut served = 0usize;
    let mut max_wait = 0;
    let mut max_queue = 0;
    eprintln!("queue-feed {mode:?} on {addr}");
    queues.separate = store.separate;
    queues.fresh=enabled("fresh");
    if queues.fresh && !(direct && queues.separate && mode==Mode::Predict) {
        return Err("fresh dispatch requires direct, separate reads and prediction".into());
    }
    let mut gate = policy::Holds::default();
    let mut pressure = policy::PeerPressure::default();
    loop {
        let mut received = 0;
        let mut exits = 0;
        let mut stamp = now();
        let held = store.poll_checkpoint(burst && queues.ready_reads() >= ANSWERS)?;
        let (mut dispatched,max_jobs,backed_up)=if burst {
            let n;
            (received,exits,n)=turns.run(&mut store,&mut lanes,&mut queues,&mut writes,
                secret.as_bytes(),&mut events,&now,&mut max_wait,&mut max_queue,
                &mut network,&mut stamp,held,&mut served)?;
            served+=n as usize;
            if held {gate.reads+=n;}
            gate.tick(stamp,held,false,&queues,&writes);
            (n,ANSWERS as u64,held && queues.parked()>0 && queues.ready_reads()==0)
        } else {
            let backed_up = held && !queues.separate && writes.jobs.len() >= 256;
            // Reserve the first part of the existing dispatch budget for old
            // reads. Close this snapshot before accepting any new requests.
            let quota = if readiness { queues.early_reads(stamp, writes.wait_us(stamp)) } else { 0 };
            let mut early = 0u64;
            let mut early_us = 0;
            if quota != 0 {
                let begin = now();
                store.snapshot(true)?;
                {
                    let mut pass = store.read_pass(true)?;
                    for i in 0..quota {
                        if i != 0 && i % 8 == 0 && now() - begin >= 250 { break; }
                        let w = queues.take_oldest_read();
                        max_wait = max_wait.max(begin.saturating_sub(w.seen));
                        let answer = pass.read(&w.job,w.key.close).unwrap_or_else(|e| {
                            eprintln!("read failed {e}");
                            Reply::failure(w.key.close)
                        });
                        lanes[w.key.lane].respond(w.key,answer)?;
                        early += 1;
                    }
                }
                store.snapshot(false)?;
                served += early as usize;
                if held { gate.reads += early; }
                early_us = now() - begin;
                queues.observe(early_us,early);
            }
            let intake = timer()?;
            let arrival = if early == 0 { stamp } else { now() };
            // Even while waiting for a checkpoint, recycle receive buffers.
            // A decoded job is much smaller than a queued TCP packet.
            if buffer || (!backed_up && queues.queued < 8192) {
                for j in 0..LANES {
                    if buffer && !queues.can_buffer() {
                        break;
                    }
                    let lane = &mut lanes[(first + j) % LANES];
                    received += lane.collect(arrival, secret.as_bytes(), &mut queues, &mut events,None)?;
                    exits += std::mem::take(&mut lane.peer_exits);
                }
                first = (first + 1) % LANES;
            }
            if metered {
                meter.collect += timer()? - intake;
                meter.cqes += received as u64;
            }
            max_queue = max_queue.max(queues.queued);
            gate.tick(stamp, held, backed_up, &queues, &writes);
            // Yield only when the separate FIFO is the only remaining work.
            let backed_up = backed_up || (held && queues.separate && queues.parked() > 0 && queues.ready_reads() == 0);
            let start = now();
            let share_snapshot = if integrated { queues.ready_reads()>=4 } else { queues.queued>=4 };
            if share_snapshot {
                store.snapshot(true)?;
            }
            let mut reads = store.read_pass(share_snapshot)?;
            let mut dispatched = early;
            let (mut max_jobs, mut pass_us) = dispatch.budget(queues.queued);
            if integrated && max_jobs>256 {
                // Return to the rings frequently under pressure to release
                // response storage and drain connection/completion queues.
                max_jobs=384;
                pass_us=950;
            }
            pass_us = pass_us.saturating_sub(early_us);
            let mut time=start;
            while dispatched < max_jobs && (!held || queues.separate || writes.jobs.len() < 256) {
                if !integrated || dispatched%8==0 { time=now(); }
                if dispatched != 0 && time - start >= pass_us {
                    break;
                }
                let Some(work) = queues.eligible(time, held || integrated) else {
                    break;
                };
                max_wait = max_wait.max(time.saturating_sub(work.seen));
                dispatched += 1;
                served += 1;
                if work.job.write_cost().is_some() {
                    writes.push(work, time);
                    if !held && writes.full() {
                        break;
                    }
                } else {
                    gate.reads += u64::from(held);
                    let answer = reads.read(&work.job, work.key.close).unwrap_or_else(|e| {
                        eprintln!("read failed {e}");
                        Reply::failure(work.key.close)
                    });
                    lanes[work.key.lane].respond(work.key, answer)?;
                }
            }
            drop(reads);
            if share_snapshot {
                store.snapshot(false)?;
            }
            queues.observe(now() - start, dispatched - early);
            (dispatched,max_jobs,backed_up)
        };
        if integrated && !held {
            writes.admitting=burst && now()<turns.arrivals.until;
            let admitted=queues.admit(&mut writes,now());
            served+=admitted;
            dispatched+=admitted as u64;
        }
        if !held && writes.wait_us(now()) == Some(0) {
            if burst && dispatched!=0 {
                let ready = lanes.iter().map(Lane::staged).sum();
                if turns.join_commit(writes.admitting, queues.ready_reads(), writes.jobs.len(), ready) {
                    // Replies already own immutable buffers. Keep their slots
                    // busy through this commit. Write results still originate
                    // exclusively in flush_batch after the commit decision.
                    turns.joined += 1;
                    turns.joined_replies += ready as u64;
                } else {
                    Burst::transmit(&mut lanes)?;
                }
            }
            let before = timer()?;
            if variable_interval {
                store.adjust_interval(queues.queued);
            }
            let t = now();
            if burst && writes.jobs.len()>96 {
                turns.large_commits+=1;
                turns.large_writes+=writes.jobs.len() as u64;
            }
            flush_batch(&mut store, &mut writes, &mut lanes)?;
            if burst { writes.last_flush = Some(now()); }
            let elapsed=now()-t;
            if burst { turns.last_commit_us = Some(elapsed); }
            gate.commit = gate.commit.max(elapsed);
            meter.commits += timer()? - before;
        }
        if exits > 0 && pressure.observe(stamp,exits,lanes.iter().map(|l| l.live).sum()) {
            store.release_idle_pages();
            eprintln!("Released idle SQLite pages during peer disconnect burst");
        }
        if !deferred {
            for lane in &mut lanes {
                lane.flush()?;
            }
        }
        if packed {
            let before = timer()?;
            for lane in &mut lanes {
                lane.publish()?;
            }
            meter.publish += timer()? - before;
        }
        if now() >= report_at {
            #[cfg(feature = "cursor")]
            let counts = {
                use std::sync::atomic::Ordering::Relaxed;
                (store::CURSOR_OK.load(Relaxed), store::CURSOR_FALLBACK.load(Relaxed),
                 store::GROUP_OK.load(Relaxed))
            };
            #[cfg(not(feature = "cursor"))]
            let counts = (0, 0, 0);
            if batch_network || enabled("cursor") {
                eprintln!("PATH {{\"direct\":{},\"fallback\":{},\"grouped\":{},\"sleeps\":{},\"requested_us\":{}}}",
                          counts.0, counts.1, counts.2, network.sleeps, network.requested_us);
            }
            let live = lanes.iter().map(|l| l.live).sum::<usize>();
            if burst {
                transport::report_admission(&lanes);
                transport::report_polling(&lanes);
                eprintln!("RECOVERY {} {} {} {}",turns.extra_drains,turns.extra_events,
                    turns.large_commits,turns.large_writes);
                eprintln!("RESPONSE {} {} {} {}",turns.joined,turns.joined_replies,
                    turns.primary_batches,turns.primary_sqes);
                eprintln!("RAMP_WAITS {}", turns.ramp_waits);
                eprintln!("REUSED {}", turns.reused);
                eprintln!("RAMP {} {} {}",turns.passes,turns.snapshots,turns.waits);
                eprintln!("BURST_STATS {} {} {} {} {}",turns.inline,turns.carried,
                    lanes.iter().map(|l|l.enters).sum::<u64>(),
                    lanes.iter().filter(|l|l.live>0).count(),turns.accept);
                eprintln!("HARVEST {} {}",lanes.iter().map(|l|l.harvests).sum::<u64>(),
                    lanes.iter().map(|l|l.busy_harvests).sum::<u64>());
            }
            if packed {
                let (sends, groups, retries) = lanes.iter().map(Lane::send_stats)
                    .fold((0, 0, 0), |(n, g, r), (a, b, c)| (n+a, g+b, r+c));
                eprintln!("PACK {sends} {groups} {retries} {}", meter.publish);
            }
            let starved = lanes.iter().map(|l| l.starved).sum::<usize>();
            let min = if writes.batches > 0 {
                writes.min_window
            } else {
                0
            };
            let surge = writes.surge_batches;
            if metered {
                meter.report(served, split)?;
            }
            eprintln!("QUEUE {{\"elapsed_us\":{},\"live\":{live},\"served\":{served},\"batches\":{},\"surge_batches\":{surge},\"writes\":{},\"min_us\":{min},\"max_us\":{},\"reordered\":{},\"recv_retries\":{starved},\"max_queue\":{max_queue},\"max_wait_us\":{max_wait}}}",
                now(),writes.batches,writes.rows,writes.max_window,queues.forecast_changes);
            report_at = now() + 1_000_000;
            max_wait = 0;
            max_queue = 0;
        }
        if deferred {
            let end = now();
            let deadline = writes.wait_us(end);
            let mut delay = network.delay(end, end - stamp, dispatched,
                    !held && queues.queued == 0, deadline);
            if received == 0 && queues.queued == 0 && !backed_up {
                let us = if held { 250 } else { deadline.unwrap_or(500).min(500) };
                delay = (us > 0).then_some(us);
            }
            if burst {
                if end<turns.arrivals.until {
                    delay=turns.arrivals.wait(end,deadline,!held && queues.queued==0 && !backed_up,delay);
                }
                turns.finish(&mut lanes,delay,dispatched>=4,end<turns.arrivals.until)?;
                if backed_up {
                    std::thread::sleep(std::time::Duration::from_micros(250));
                }
                continue;
            }
            if metered {
                meter.passes += 1;
                for lane in &mut lanes {
                    let n = lane.pending() as u64;
                    meter.sqes += n;
                    meter.nonempty += u64::from(n != 0);
                }
            }
            // Diagnostic split. Submit ready operations separately, then
            // enter all lanes for deferred completions as usual.
            if split {
                let before = timer()?;
                for j in 1..=LANES {
                    lanes[(first + j) % LANES].flush()?;
                }
                meter.submit += timer()? - before;
            }
            let before = timer()?;
            // In the nowait experiment, use GETEVENTS with min_complete=0
            // during overload. Keep the rotating idle deadline unchanged.
            let large = max_jobs > 256 && !nowait && !integrated;
            for j in 1..LANES {
                lanes[(first + j) % LANES].drive(None, large)?;
            }
            lanes[first].drive(delay, large)?;
            meter.drive += timer()? - before;
            if backed_up {
                std::thread::sleep(std::time::Duration::from_micros(250));
            }
            continue;
        }
        if batch_network {
            let end = now();
            if let Some(us) = network.delay(end, end - stamp, dispatched,
                    !held && queues.queued == 0, writes.wait_us(end)) {
                std::thread::sleep(std::time::Duration::from_micros(us));
            }
        }
        if backed_up {
            // A full pending batch must yield the core to the idle worker.
            std::thread::sleep(std::time::Duration::from_micros(250));
        } else if held && received == 0 && queues.queued == 0 {
            wait(&mut fds, Some(250))?;
        } else if received == 0 && queues.queued == 0 {
            wait(&mut fds, writes.wait_us(now()))?;
        }
    }
}
