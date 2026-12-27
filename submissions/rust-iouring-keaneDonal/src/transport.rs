//! Fixed descriptors keep idle connections out of the process FD table.
//! Each slot has at most one active request/response. In multishot mode a
//! receive can stay armed through that response. Do not reuse the descriptor
//! until its terminal receive and any pending shutdown have both completed.
use crate::{
    admission::{Admission, Accepted, Read},
    api::{self, Frame},
    policy::{Order, Ticket},
    stamp,
    store::Reply,
};
use io_uring::{cqueue, opcode, squeue, types::Fixed, IoUring};
use socket2::{Domain, Socket, Type};
use std::collections::{HashMap, VecDeque};
use std::io;
use std::net::SocketAddr;
use std::os::fd::AsRawFd;
use std::ptr::{self, NonNull};
use std::sync::atomic::{AtomicU16, Ordering};

// Four 256-CQE drains per lane. Recycle immediately after frame decoding.
const COUNT: usize = 1024;
const WIDTH: usize = 1024;
const ACCEPT: u64 = 1 << 32;
const READ: u64 = 2 << 32;
const SEND: u64 = 3 << 32;
const CLOSE: u64 = 4 << 32;
const SHUTDOWN: u64 = 5 << 32;
const PACKED_SEND: u64 = 6 << 32;
const READY: u64 = 7 << 32;
const FETCH: u64 = 8 << 32;
const CANCEL: u64 = 9 << 32;
const STAMPED: u64 = 10 << 32;
const SLOTS: usize = 65_535;
const DEPTH:usize=32;
const RESERVE:usize=128;
// Partition two MiB across eight lanes. Only ready sockets borrow a buffer.
const LEASES: usize = 256;
const _: () = assert!(SLOTS <= 65536 && LEASES <= 65536);

#[derive(Default, Clone, Copy)]
struct Stream(u8);

impl Stream {
    const ARMED:u8=1;
    const BUSY:u8=2;
    const EOF:u8=4;
    const OVERFLOW:u8=8;
    const CLOSING:u8=16;
    const SHUTDOWN:u8=32;
    const WANT:u8=64;
    const FETCHING:u8=128;

    fn has(self, bits:u8) -> bool { self.0 & bits != 0 }
    fn set(&mut self, bit:u8, value:bool) {
        if value { self.0 |= bit; } else { self.0 &= !bit; }
    }
    fn can_release(self) -> bool {
        self.has(Self::CLOSING) && !self.has(Self::ARMED|Self::SHUTDOWN|Self::BUSY|Self::FETCHING)
    }
    // Fold any edges arriving during a receive or response into one retry.
    // FETCHING covers both the waiting FIFO and a submitted receive.
    fn claim(&mut self) -> bool {
        if self.has(Self::CLOSING|Self::BUSY|Self::FETCHING) || !self.has(Self::WANT|Self::EOF) {
            return false;
        }
        self.set(Self::WANT, false);
        self.set(Self::FETCHING, true);
        true
    }
}

struct ReadyReads {
    pending: VecDeque<u32>,
    free: Vec<u16>,
    owner: [Option<u32>; LEASES],
}

impl ReadyReads {
    fn new() -> Self {
        Self { pending:VecDeque::new(), free:(0..LEASES as u16).rev().collect(),
               owner:[None; LEASES] }
    }

    fn next(&mut self) -> Option<(u32,u16)> {
        if self.free.is_empty() { return None; }
        let slot=self.pending.pop_front()?;
        let id=self.free.pop().unwrap();
        assert!(self.owner[id as usize].replace(slot).is_none());
        Some((slot,id))
    }

    fn release(&mut self, slot:u32, id:u16) -> io::Result<()> {
        let owner=self.owner.get_mut(id as usize)
            .filter(|o| **o==Some(slot)).ok_or_else(|| io::Error::other("unexpected receive CQE"))?;
        *owner=None;
        self.free.push(id);
        Ok(())
    }
}

// Linux struct io_uring_buf. The first entry's reserved field doubles as tail.
#[repr(C)]
struct Descriptor {
    addr: u64,
    len: u32,
    id: u16,
    tail: AtomicU16,
}
const META: usize = COUNT * std::mem::size_of::<Descriptor>();

// Ubuntu 6.8 backports affected by LP #2162843 reject an otherwise valid
// buffer ring. Restrict the compatibility retry to the affected ABI family
// and EINVAL. Retain the normal readiness path if registration fails.
fn ubuntu_buf_retry(errno: Option<i32>, release: &str) -> bool {
    errno == Some(libc::EINVAL) && release.trim().strip_prefix("6.8.0-")
        .and_then(|v| v.strip_suffix("-generic"))
        .and_then(|v| v.parse::<u32>().ok()).is_some_and(|abi| abi>=136)
}

// Layout of Linux 6.8's io_uring_buf_reg.
#[repr(C)]
struct BufferRegistration {
    address: u64,
    count: u32,
    group: u16,
    flags: u16,
    reserved: [u64;3],
}
const _: () = assert!(std::mem::size_of::<BufferRegistration>()==40);

struct Pool {
    base: NonNull<u8>,
    end: u16,
    capacity: usize,
}

impl Pool {
    fn register(&self, ring:&IoUring, compatibility:bool) -> io::Result<()> {
        assert_eq!(self.capacity, META+COUNT*WIDTH);
        // SAFETY: this mapping is page aligned, initialized, and owned until
        // the lane drops its ring. Group 1 is unique to this ring.
        let standard=unsafe { ring.submitter().register_buf_ring_with_flags(
            self.base.as_ptr() as u64,COUNT as u16,1,0) };
        let Err(error)=standard else { return Ok(()) };
        if !compatibility || !ubuntu_buf_retry(error.raw_os_error(),
                &std::fs::read_to_string("/proc/sys/kernel/osrelease").unwrap_or_default()){
            return Err(error);
        }
        const REGISTER_PBUF_RING:u32=22;
        let arg=BufferRegistration{address:self.base.as_ptr() as u64,count:COUNT as u32,
                                    group:1,flags:0,reserved:[1,0,0]};
        // SAFETY: same ownership as above. The kernel copies the argument
        // during registration. No request has been submitted on this ring.
        let rc=unsafe { libc::syscall(libc::SYS_io_uring_register,ring.as_raw_fd(),
                                     REGISTER_PBUF_RING,&arg,1u32) };
        if rc<0 { return Err(io::Error::last_os_error()); }
        Ok(())
    }

    fn new(ready:bool) -> io::Result<Self> {
        let capacity = if ready { LEASES*WIDTH } else { META + COUNT*WIDTH };
        // A separate page-aligned mapping lives until after the ring closes.
        let ptr = unsafe {
            libc::mmap(
                ptr::null_mut(),
                capacity,
                libc::PROT_READ | libc::PROT_WRITE,
                libc::MAP_PRIVATE | libc::MAP_ANONYMOUS,
                -1,
                0,
            )
        };
        if ptr == libc::MAP_FAILED {
            return Err(io::Error::last_os_error());
        }
        let mut pool = Self {
            base: NonNull::new(ptr.cast()).unwrap(),
            end: 0,
            capacity,
        };
        if !ready {
            for id in 0..COUNT {
                pool.recycle(id as u16);
            }
        }
        Ok(pool)
    }

    fn recycle(&mut self, id: u16) {
        assert!((id as usize) < COUNT);
        // Only publish entries for buffers returned by a CQE or during init.
        // Never overwrite the tail while populating the fields of slot zero.
        unsafe {
            let entries = self.base.as_ptr().cast::<Descriptor>();
            let dst = entries.add(self.end as usize % COUNT);
            (*dst).addr = self.base.as_ptr().add(META + WIDTH * id as usize) as u64;
            (*dst).len = WIDTH as u32;
            (*dst).id = id;
            self.end = self.end.wrapping_add(1);
            (*entries).tail.store(self.end, Ordering::Release);
        }
    }

    fn data(&self, id:u16) -> *mut u8 {
        let header=if self.capacity==LEASES*WIDTH {0} else {META};
        let start=header+id as usize*WIDTH;
        assert!(start+WIDTH<=self.capacity);
        unsafe { self.base.as_ptr().add(start) }
    }

    fn completed(&self, id: u16, n: usize) -> &[u8] {
        assert!(n <= WIDTH);
        // The completion removed this buffer from the pool until recycle().
        unsafe { std::slice::from_raw_parts(self.data(id), n) }
    }
}

impl Drop for Pool {
    fn drop(&mut self) {
        unsafe {
            libc::munmap(self.base.as_ptr().cast(), self.capacity);
        }
    }
}

struct SendOp {
    slot: u32,
    reply: Reply,
    close: bool,
    // Keep an immutable copy alive until this operation's own CQE.
    compact: Option<std::rc::Rc<Vec<u8>>>,
}

impl SendOp {
    fn payload(&mut self, slab:Option<&std::rc::Rc<Vec<u8>>>, cursor:&mut usize) -> &[u8] {
        let bytes=&self.reply.data[self.reply.offset..];
        self.compact=slab.cloned();
        if let Some(copy)=&self.compact {
            let begin=*cursor;
            *cursor+=bytes.len();
            &copy[begin..*cursor]
        } else { bytes }
    }
}

enum Input<'a> {
    Bytes(&'a [u8]),
    Pool(u16, usize, usize, Option<u64>),
}

// A CQE identifies an in-flight reply, not the socket table. Only allocate
// entries for active sends. A moved Vec header never moves the HTTP bytes.
#[derive(Default)]
struct SendBatch {
    slab: std::rc::Rc<Vec<u8>>,
    compact_groups: u64,
    compact_sends: u64,
    compact_bytes: u64,
    active: Vec<Option<SendOp>>,
    free: Vec<u32>,
    ready: Vec<u32>,
    published: u64,
    batches: u64,
    retries: u64,
}

impl SendBatch {
    const SLAB_LIMIT: usize=384*1024;
    fn prepare_large(&mut self)->bool {
        if self.ready.len()<=48 { return false; }
        // One slab per ring. A slow socket holding an earlier send makes
        // get_mut fail. Fall back immediately to the owned reply buffers.
        let Some(buf)=std::rc::Rc::get_mut(&mut self.slab) else {return false;};
        let mut size=0;
        for &id in &self.ready {
            let reply=&self.active[id as usize].as_ref().unwrap().reply;
            let len=reply.data.len()-reply.offset;
            if len>Self::SLAB_LIMIT-size {return false;}
            size+=len;
        }
        buf.clear();
        if buf.try_reserve_exact(Self::SLAB_LIMIT).is_err() { return false; }
        for &id in &self.ready {
            let reply=&self.active[id as usize].as_ref().unwrap().reply;
            buf.extend_from_slice(&reply.data[reply.offset..]);
        }
        self.compact_groups+=1;
        self.compact_sends+=self.ready.len() as u64;
        self.compact_bytes+=size as u64;
        true
    }

    fn queue(&mut self, slot: u32, reply: Reply, close: bool) {
        let id = self.free.pop().unwrap_or_else(|| {
            // Multishot receive backpressure permits one response per slot.
            assert!(self.active.len() < SLOTS);
            self.active.push(None);
            (self.active.len() - 1) as u32
        });
        self.active[id as usize] = Some(SendOp { slot, reply, close, compact:None });
        self.ready.push(id);
    }

    fn publish(&mut self, ring: &mut IoUring, credit: &mut usize) -> io::Result<()> {
        let compact=self.prepare_large();
        let mut cursor=0;
        let mut next = 0;
        while next < self.ready.len() {
            let mut sq = ring.submission();
            let available = sq.capacity() - sq.len();
            if available == 0 {
                drop(sq);
                // A short kernel submission leaves entries in the ring.
                // Never overwrite them or resubmit a staged reply twice.
                *credit = 0;
                if ring.submit()? == 0 {
                    return Err(io::Error::other("no submission queue progress"));
                }
                continue;
            }
            let end = (next + available).min(self.ready.len());
            for &id in &self.ready[next..end] {
                let send = self.active[id as usize].as_mut().unwrap();
                let slot=send.slot;
                let bytes = send.payload(compact.then_some(&self.slab), &mut cursor);
                let entry = opcode::Send::new(Fixed(slot), bytes.as_ptr(), bytes.len() as u32)
                    .flags(libc::MSG_NOSIGNAL | libc::MSG_WAITALL)
                    .build()
                    .user_data(PACKED_SEND | id as u64);
                // SAFETY: active owns the unmodified buffer through its CQE.
                // The sole issuer checked room for this entire group.
                unsafe { sq.push(&entry) }.map_err(|_| io::Error::other("send batch overflow"))?;
            }
            // Drop publishes the whole group with one SQ tail update.
            *credit += end-next;
            self.batches += 1;
            next = end;
        }
        self.published += next as u64;
        self.ready.clear();
        Ok(())
    }

    fn complete(&mut self, id: u32, n: i32) -> io::Result<Option<(u32, bool)>> {
        let entry = self.active.get_mut(id as usize)
            .filter(|s| s.is_some()).ok_or_else(|| io::Error::other("unexpected send CQE"))?;
        let send = entry.as_mut().unwrap();
        // The CQE releases the copy. A retry uses the original reply's
        // advanced offset and can safely choose either path again.
        send.compact=None;
        if n > 0 {
            if n as usize > send.reply.data.len() - send.reply.offset {
                return Err(io::Error::other("oversized send CQE"));
            }
            send.reply.offset += n as usize;
        }
        if n == -libc::EAGAIN || (n > 0 && send.reply.offset < send.reply.data.len()) {
            self.ready.push(id);
            self.retries += 1;
            return Ok(None);
        }
        let result = (send.slot, n <= 0 || send.close);
        let completed = entry.take().unwrap();
        crate::store::recycle(completed.reply.data);
        self.free.push(id);
        Ok(Some(result))
    }
}

// A Submitter borrowed from IoUring loses its registered index on drop.
// Keep the kernel's per-thread index next to the ring for the burst path.
#[repr(C)]
struct RingUpdate { offset:u32, reserved:u32, data:u64 }
// Linux io_uring_getevents_arg for IORING_ENTER_EXT_ARG.
#[repr(C)]
struct EnterArgs { mask:u64, len:u32, pad:u32, timeout:u64 }
const ENTER_EVENTS:u32=1;
const ENTER_EXTENDED:u32=8;
const ENTER_REGISTERED:u32=16;
struct Registered { fd:i32, index:u32 }

impl Registered {
    fn new(fd:i32) -> Option<Self> {
        let mut arg=RingUpdate{offset:u32::MAX,reserved:0,data:fd as u64};
        // SAFETY: Linux copies one io_uring_rsrc_update and fills offset.
        let rc=unsafe {libc::syscall(libc::SYS_io_uring_register,fd,20u32,&mut arg,1u32)};
        (rc==1).then(||Self{fd,index:arg.offset})
    }
}
impl Drop for Registered {
    fn drop(&mut self) {
        let arg=RingUpdate{offset:self.index,reserved:0,data:0};
        // Registered before any submits and removed before ring storage.
        unsafe {libc::syscall(libc::SYS_io_uring_register,self.fd,21u32,&arg,1u32);}
    }
}

fn accept_room(live:usize, closing:usize, pending:usize) -> bool {
    live + closing + pending + RESERVE < SLOTS
}

fn set_tcp(socket:&Socket, opt:i32, value:i32) -> io::Result<()> {
    // SAFETY: setsockopt synchronously copies a single int.
    let rc=unsafe {libc::setsockopt(socket.as_raw_fd(),libc::IPPROTO_TCP,opt,
                     std::ptr::from_ref(&value).cast(),std::mem::size_of::<i32>() as _)};
    if rc!=0 {return Err(io::Error::last_os_error());}
    Ok(())
}

pub struct Inline<'a,'db> {
    pub pass:&'a mut crate::store::ReadPass<'db>,
    pub limit:usize,
    pub served:usize,
    pub protected:usize,
    pub deadline:std::time::Instant,
}

// In plain receive mode the first complete, unfragmented read gets the
// bounded admission share. Never report a fabricated packet timestamp.
fn inline_policy(first: bool, stamp: Option<u64>, now: u64, waiting: usize,
                 served: usize, limit: usize, protected: usize) -> (bool, bool) {
    let timely = stamp.map(|seen| now.saturating_sub(seen) < Order::RECENT_US);
    let priority = first && timely != Some(false) && protected>0;
    let ordinary = served < limit && !(waiting>1024 && timely==Some(false));
    (priority || ordinary, priority)
}

#[test]
fn protected_slots_only_apply_to_first_reads_unless_known_late() {
    let choose=|first,seen,room| inline_policy(first,seen,40_000,2048,5,5,room);
    assert_eq!(choose(true,Some(6001),1),(true,true));
    assert_eq!(choose(true,Some(6000),1),(false,false));
    assert_eq!(choose(false,Some(6100),1),(false,false));
    assert_eq!(choose(true,None,1),(true,true));
    assert_eq!(choose(false,None,1),(false,false));
    assert_eq!(choose(true,Some(6100),0),(false,false));
    assert_eq!(inline_policy(false,Some(1),42_000,4,0,1,0),(true,false));
    assert_eq!(inline_policy(false,None,42_000,3000,0,1,0),(true,false));
    assert_eq!(inline_policy(false,Some(1),42_000,3000,0,1,0),(false,false));
}

#[derive(Default)]
struct Metrics {
    linked:u64, plain:u64, first:u64, first_inline:u64, protected:u64,
    late:u64, fallback:u64, first_stamp:u64,
}

pub fn report_admission(lanes:&[Lane]) {
    let (groups,sends,bytes)=lanes.iter().filter_map(|l|l.packed.as_ref())
        .fold((0,0,0),|(g,n,b),q|(g+q.compact_groups,n+q.compact_sends,b+q.compact_bytes));
    eprintln!("COMPACT {groups} {sends} {bytes}");
    let mut total=[0u64;13];
    for l in lanes {
        let m=&l.metrics;
        let (on,valid,missing,invalid)=l.stamp.stats();
        let row=[m.linked,m.plain,m.first,m.first_inline,m.protected,m.late,m.fallback,
                 m.first_stamp,on as u64,valid as u64,missing as u64,invalid as u64,l.admission.linked() as u64];
        for (sum,n) in total.iter_mut().zip(row){*sum+=n;}
    }
    eprintln!("LINKED {:?}",total);
}

// A queued response that already missed the usual delayed ACK interval
// makes a standalone ACK on the next request likely. This is a hint only.
// Two bits per fixed slot, allocated once, with no socket queries.
struct ReplyHistory(Vec<u64>);

impl ReplyHistory {
    const LATE: u64 = 1;
    const YIELDED: u64 = 2;

    fn new(slots: usize) -> Self {
        Self(vec![0; slots.div_ceil(32)])
    }

    fn cell(&mut self, slot: u32) -> (&mut u64, u32) {
        (&mut self.0[slot as usize / 32], (slot % 32) * 2)
    }

    fn reset(&mut self, slot: u32) {
        let (word, shift) = self.cell(slot);
        *word &= !(3 << shift);
    }

    fn allow_inline(&mut self, slot: u32, contested: bool) -> bool {
        let (word, shift) = self.cell(slot);
        let yield_once = contested && (*word >> shift) & 3 == Self::LATE;
        *word &= !(3 << shift);
        if yield_once {
            *word |= Self::YIELDED << shift;
        }
        !yield_once
    }

    fn late(&mut self, slot: u32) {
        let (word, shift) = self.cell(slot);
        // A read that yielded inline priority may still use the ordinary
        // spare budget. Never make it yield twice in a row.
        if (*word >> shift) & Self::YIELDED == 0 {
            *word |= Self::LATE << shift;
        }
    }
}

#[test]
fn history_is_bounded_and_cannot_defer_successive_reads() {
    let mut h = ReplyHistory::new(SLOTS);
    assert_eq!(h.0.len() * 8, 16 * 1024);
    for slot in [0, 31, 32, SLOTS as u32 - 1] {
        h.late(slot);
    }
    assert!(h.allow_inline(1, true));
    assert!(!h.allow_inline(31, true));
    h.late(31);
    assert!(h.allow_inline(31, true));
    assert!(h.allow_inline(32, false));
    assert!(h.allow_inline(32, true));
    h.reset(0);
    assert!(h.allow_inline(0, true));
    assert!(!h.allow_inline(SLOTS as u32 - 1, true));
}

// The sole issuer does not consume any CQEs across a single enter. Track
// the change in depth, including on timeout. A pre-existing CQE is real
// work but is not evidence that re-entering the kernel made progress.
#[derive(Default)]
struct Progress {
    small: bool,
    counts: [u64; 6],
}

impl Progress {
    fn observe(&mut self, before: usize, after: usize, soft: bool) {
        let added = after - before;
        self.counts[0] += 1;
        self.counts[1] += u64::from(added == 0);
        self.counts[2] += added as u64;
        self.counts[3] += u64::from(soft && after > 0);
        self.counts[4] += u64::from(soft && after > 0 && added == 0);
        // Never defer a full 256-entry drain or a batch that reached
        // the normal 128-event wake target on its own.
        self.small = soft && after < 256 && added < 128;
        self.counts[5] += u64::from(self.small);
    }

    fn veto(&self, growing: bool, residual: bool, remaining: usize) -> bool {
        remaining != 0 || (residual && !(growing && self.small))
    }
}

fn wake_target(ready: usize, pending: usize, sync: usize, target: usize) -> usize {
    (ready + sync.min(pending).min(192) + target).min(4096)
}

#[test]
fn growth_is_measured_before_draining_and_waits_require_an_empty_queue() {
    let mut p = Progress::default();
    p.observe(7, 7, true);
    assert_eq!(p.counts, [1, 1, 0, 1, 1, 1]);
    assert!(p.veto(true, true, 7));
    assert!(p.veto(false, true, 0));
    assert!(!p.veto(true, true, 0));
    p.observe(7, 12, true);
    assert_eq!(p.counts, [2, 1, 5, 2, 1, 2]);
    assert!(p.veto(true, false, 1));
    assert!(!p.veto(true, true, 0));
    p.observe(0, 0, true);
    assert!(!p.veto(true, true, 0));
    assert!(p.veto(false, true, 0));
}

#[test]
fn hard_barriers_and_large_batches_still_veto_waits() {
    let mut p = Progress::default();
    p.observe(0, 1, true);
    for (before, after, soft) in [(0, 1, false), (0, 128, true), (252, 256, true)] {
        p.observe(before, after, soft);
        assert!(p.veto(true, true, 0));
    }
}

#[test]
fn linked_accepts_do_not_raise_the_predicted_send_count() {
    assert_eq!(wake_target(0, 512, 0, 128), 128);
    assert_eq!(wake_target(3, 206, 6, 32), 41);
    assert_eq!(wake_target(0, 4, 14, 24), 28);
    assert_eq!(wake_target(4050, 8192, 8192, 128), 4096);
}

// Outside connection growth, keep the previous one-retry idle policy.
#[derive(Default)]
struct PollGuard {
    retry_used: bool,
    empty: u64,
    yielded: u64,
    progressed: u64,
    hard: u64,
}

impl PollGuard {
    fn immediate(&mut self, task: bool, overflow: bool, pending: bool, visible: usize) -> bool {
        if overflow || pending {
            self.retry_used = false;
            self.hard += 1;
            return true;
        }
        if !task || visible != 0 {
            self.retry_used = false;
            self.progressed += u64::from(task);
            // Readiness itself is checked after draining, in Burst::finish.
            return task;
        }
        self.empty += 1;
        let retry = !self.retry_used;
        self.retry_used = true;
        self.yielded += u64::from(!retry);
        retry
    }
}

#[test]
fn task_notification_with_no_cqe_allows_only_one_immediate_retry() {
    let mut g = PollGuard::default();
    assert!(g.immediate(true, false, false, 0));
    for _ in 0..1000 { assert!(!g.immediate(true, false, false, 0)); }
    assert_eq!((g.empty, g.yielded), (1001, 1000));
    assert!(g.immediate(true, false, false, 1));
    assert!(g.immediate(true, false, false, 0));
    assert!(!g.immediate(true, false, false, 0));
    assert!(!g.immediate(false, false, false, 0));
    assert!(g.immediate(true, false, false, 0));
}

#[test]
fn overflow_and_unsent_submissions_always_require_service() {
    for (overflow, pending) in [(true, false), (false, true), (true, true)] {
        let mut g = PollGuard::default();
        assert!(g.immediate(true, false, false, 0));
        assert!(!g.immediate(true, false, false, 0));
        for task in [true, false] {
            assert!(g.immediate(task, overflow, pending, 0));
        }
        assert_eq!(g.hard, 2);
        assert!(g.immediate(true, false, false, 0));
    }
}

pub fn report_polling(lanes: &[Lane]) {
    let mut counts = [0u64; 4];
    let mut growth = [0u64; 6];
    for lane in lanes {
        for (total, n) in growth.iter_mut().zip(lane.progress.counts) { *total += n; }
        let g = &lane.guard;
        for (total, n) in counts.iter_mut().zip([g.empty, g.yielded, g.progressed, g.hard]) {
            *total += n;
        }
    }
    eprintln!("POLL_GUARD {counts:?}");
    eprintln!("PROGRESS {growth:?}");
}

pub struct Lane {
    // Drop order matters. Close the ring before freeing receive or send storage.
    registered:Option<Registered>,
    ring: IoUring,
    // Drop the ring before the stable recvmsg template and receive buffers.
    stamp: stamp::Receiver,
    admission: Admission,
    metrics: Metrics,
    burst:bool,
    accepts:[usize;crate::policy::LANES],
    closing:usize,
    pub enters:u64,
    residual:bool,
    progress:Progress,
    sync_credit:usize,
    guard: PollGuard,
    pub harvests:u64,
    pub busy_harvests:u64,
    plain_events:bool,
    pool: Pool,
    reads: Option<Box<ReadyReads>>,
    task_flags: bool,
    listener: Socket,
    index: usize,
    fragments: HashMap<u32, Vec<u8>>,
    outbound: HashMap<u32, (Reply, bool)>,
    packed: Option<SendBatch>,
    streams: Option<Vec<Stream>>,
    history: ReplyHistory,
    pub live: usize,
    pub peer_exits: usize,
    pub starved: usize,
    pub peak: usize,
}

impl Lane {
    pub fn bind(index: usize, addr: SocketAddr, multi: bool, deferred: bool, packed: bool, ready:bool, direct:bool, burst:bool) -> io::Result<Self> {
        let listener = {
            let sock = Socket::new(Domain::for_address(addr), Type::STREAM, None)?;
            sock.set_reuse_address(true)?;
            sock.set_reuse_port(true)?;
            sock.set_tcp_nodelay(true)?;
            if burst {
                sock.set_recv_buffer_size(16384)?;
                set_tcp(&sock,libc::TCP_DEFER_ACCEPT,1)?;
            }
            sock.bind(&addr.into())?;
            sock
        };
        listener.listen(4096)?;
        if burst {
            set_tcp(&listener,libc::TCP_QUICKACK,0)?;
        }
        let mut ready = ready && !direct;
        let mut pool = Pool::new(ready)?;
        let mut builder = IoUring::builder();
        if deferred {
            builder.setup_single_issuer().setup_defer_taskrun();
        }
        if direct {
            builder.setup_coop_taskrun().setup_taskrun_flag();
        }
        builder.setup_cqsize(if burst && index==0 {32768} else {16384});
        let ring = if burst {
            builder.setup_submit_all();
            match builder.clone().setup_no_sqarray().build(2048) {
                Err(e) if e.raw_os_error()==Some(libc::EINVAL) => builder.build(2048)?,
                result => result?,
            }
        } else {builder.build(4096)?};
        let slots=if burst {SLOTS} else {56_000};
        ring.submitter().register_files_sparse(slots as u32)?;
        // The ring owns the pool until drop. No registered user data uses stack addresses.
        if !ready {
            if let Err(e)=pool.register(&ring,direct) {
                if !direct { return Err(e); }
                eprintln!("Lane {index} provided buffers unavailable ({e}), falling back to readiness");
                pool=Pool::new(true)?;
                ready=true;
            }
        }
        if direct { eprintln!("DIRECT lane={index} multishot={}",!ready); }
        let registered=if burst {Registered::new(ring.as_raw_fd())} else {None};
        if burst {eprintln!("BURST lane={index} registered={}",registered.is_some());}
        // Keep linked acceptance but use plain provided-buffer RECV on
        // every socket. Queue age starts at application intake.
        let stamp=stamp::Receiver::new(&listener,false);
        let admission=Admission::new(if burst {slots}else{0},burst && !ready && multi && direct);
        let mut lane = Self {
            stamp, admission, metrics: Metrics::default(),
            burst, registered, accepts:[0;crate::policy::LANES], closing:0, enters:0,
            residual:false, harvests:0, busy_harvests:0, plain_events:false,
            guard: PollGuard::default(),
            progress: Progress::default(), sync_credit: 0,
            ring,
            pool,
            reads:ready.then(||Box::new(ReadyReads::new())),
            task_flags:direct,
            listener,
            index,
            fragments: HashMap::new(),
            outbound: HashMap::new(),
            packed: packed.then(SendBatch::default),
            streams: multi.then(|| vec![Stream::default(); slots]),
            history: ReplyHistory::new(if burst { slots } else { 0 }),
            live: 0,
            peer_exits: 0,
            starved: 0,
            peak: 0,
        };
        if !burst {lane.accept()?;}
        lane.flush()?;
        Ok(lane)
    }

    pub fn poll_fd(&self) -> libc::pollfd {
        libc::pollfd {
            fd: self.ring.as_raw_fd(),
            events: libc::POLLIN,
            revents: 0,
        }
    }

    pub fn pending(&mut self) -> usize {
        self.ring.submission().len()
    }

    pub fn staged(&self) -> usize {
        self.packed.as_ref().map_or(0, |batch| batch.ready.len())
    }

    pub fn mergeable_sqes(&mut self) -> usize {
        let sq = self.ring.submission();
        if sq.taskrun() && !sq.cq_overflow() { sq.len() } else { 0 }
    }

    pub fn ready_count(&mut self) -> usize { self.ring.completion().len() }

    pub fn needs_service(&mut self, growing: bool) -> bool {
        let remaining = self.ready_count();
        self.progress.veto(growing, self.residual, remaining)
    }

    // Include the primary lane's TX in the timed enter. A synchronous
    // completion from our own send is not a request for another read pass.
    // A short send, a partial submit or an empty lane can only delay the
    // next harvest up to the supplied timeout. No CQE is consumed here.
    pub fn wait_burst(&mut self, us:u64, target:usize) -> io::Result<()> {
        let ready=self.ready_count();
        let pending=self.pending();
        // Only published sends and closes are expected to complete inline.
        // On a partial submit undercount the next wake rather than carry
        // stale credit. The kernel SQ head still controls actual ownership.
        let minimum=wake_target(ready,pending,std::mem::take(&mut self.sync_credit),target);
        let timeout=io_uring::types::Timespec::new().nsec((us*1000) as u32);
        let args=io_uring::types::SubmitArgs::new().timespec(&timeout);
        self.enters+=1;
        match self.ring.submitter().submit_with_args(minimum,&args) {
            Ok(_) => Ok(()),
            Err(e) if matches!(e.raw_os_error(),
                Some(libc::ETIME|libc::EINTR|libc::EAGAIN|libc::EBUSY)) => Ok(()),
            Err(e) => Err(e),
        }
    }

    // Keep eight independent listener backlogs but fill one fixed file
    // table at a time. Previously issued accepts can finish on old lanes.
    pub fn replenish(lanes:&mut [Self], index:&mut usize) -> io::Result<()> {
        let room=|l:&Self| accept_room(l.live,l.closing,DEPTH*l.accepts.len())
            && l.admission.available() > RESERVE;
        if !room(&lanes[*index]) {
            let Some(i)=lanes.iter().position(room) else {return Ok(())};
            *index=i;
        }
        for i in 0..lanes.len() {
            let fd=io_uring::types::Fd(lanes[i].listener.as_raw_fd());
            let l=&mut lanes[*index];
            while l.accepts[i]<DEPTH {
                if l.admission.available()<=RESERVE { return Ok(()) }
                let Some(slot)=l.admission.reserve() else { return Ok(()) };
                let dest=io_uring::types::DestinationSlot::try_from_slot_target(slot)
                    .map_err(|_|io::Error::other("invalid direct slot"))?;
                let op=opcode::Accept::new(fd,ptr::null_mut(),ptr::null_mut())
                    .file_index(Some(dest))
                    .build().user_data(ACCEPT|((i as u64)<<16)|slot as u64);
                if l.admission.linked() {
                    // Both SQEs must reach the same submission. Never link the
                    // receive to a failed accept or suppress its completion.
                    let pair=[op.flags(squeue::Flags::IO_LINK),l.stamp.op(slot,READ,STAMPED)];
                    let mut sq=l.ring.submission();
                    if sq.capacity()-sq.len()<2 {
                        drop(sq);
                        l.flush()?;
                        sq=l.ring.submission();
                    }
                    // SAFETY: sole issuer, reserved fixed slot, stable message
                    // template and provided buffers owned until ring shutdown.
                    unsafe {sq.push_multiple(&pair)}
                        .map_err(|_|io::Error::other("no room for linked accept"))?;
                } else { l.submit(op)?; }
                l.accepts[i]+=1;
            }
        }
        Ok(())
    }

    // Secondary TX calls must not interleave unrelated deferred receive
    // work. The next harvest uses GETEVENTS even when no SQEs are pending.
    pub fn enter_burst(&mut self, harvest:bool) -> io::Result<()> {
        if harvest {self.residual=false; self.progress.small=false;}
        let (n,work,overflow)={
            let sq=self.ring.submission();
            (sq.len() as u32,sq.taskrun(),sq.cq_overflow())
        };
        if n==0 && !overflow && !(harvest && work) {
            if harvest { self.guard.retry_used = false; }
            return Ok(());
        }
        if n!=0 {self.sync_credit=0;}
        let (fd,mut flags)=match &self.registered {
            Some(r)=>(r.index as i32,ENTER_REGISTERED),
            None=>(self.ring.as_raw_fd(),0)
        };
        if overflow || (harvest && work) {flags|=ENTER_EVENTS;}
        let before = (harvest && (work || overflow)).then(||self.ready_count());
        if let Some(depth) = before {
            self.harvests+=1;
            // A plain GETEVENTS with minimum zero can return after just
            // a few deferred receives. Ask for one drain's worth beyond
            // the already visible CQEs, with an explicit zero timeout.
            if !self.plain_events {
                let min=(depth as u32+256).min(8192);
                let ts=[0i64;2];
                let arg=EnterArgs { mask:0,len:0,pad:0,timeout:ts.as_ptr() as u64 };
                self.enters+=1;
                // SAFETY: Linux copies the argument and __kernel_timespec
                // during this call. Neither address is retained by an SQE.
                let rc=unsafe {libc::syscall(libc::SYS_io_uring_enter,fd,n,min,
                    flags|ENTER_EXTENDED,&arg,std::mem::size_of::<EnterArgs>())};
                if rc>=0 {return self.after_harvest(before);}
                let err=io::Error::last_os_error();
                match err.raw_os_error() {
                    Some(libc::ETIME|libc::EINTR|libc::EAGAIN|libc::EBUSY)=>return self.after_harvest(before),
                    Some(libc::EINVAL)=>self.plain_events=true,
                    _=>return Err(err),
                }
            }
        }
        // After a rejected extended enter, read the current SQ head
        // again before fallback. Never replay a consumed submission.
        let n=if harvest && self.plain_events {self.pending() as u32} else {n};
        self.enters+=1;
        // SAFETY: all SQEs are published and owned until CQE. The kernel
        // head, never the requested length, determines remaining work.
        let rc=unsafe {libc::syscall(libc::SYS_io_uring_enter,fd,n,0u32,flags,
                                      ptr::null::<libc::sigset_t>(),8usize)};
        if rc<0 {
            let err=io::Error::last_os_error();
            if !matches!(err.raw_os_error(),Some(libc::EINTR|libc::EAGAIN|libc::EBUSY)) {return Err(err);}
        }
        if harvest {return self.after_harvest(before);}
        Ok(())
    }

    fn after_harvest(&mut self, before:Option<usize>) -> io::Result<()> {
        let (task, overflow, pending) = {
            let sq = self.ring.submission();
            (sq.taskrun(), sq.cq_overflow(), !sq.is_empty())
        };
        // Keep HARVEST directly comparable to the prior build. A ring
        // with no visible CQEs cannot have gained a CQE during this enter:
        // only this issuer advances its CQ head.
        self.busy_harvests += u64::from(task || overflow || pending);
        let visible = if task || before.is_some() { self.ready_count() } else { 0 };
        if let Some(old) = before {
            self.progress.observe(old, visible, task && !overflow && !pending);
        }
        self.residual = self.guard.immediate(task, overflow, pending, visible);
        Ok(())
    }

    pub fn publish(&mut self) -> io::Result<()> {
        if let Some(batch) = &mut self.packed {
            batch.publish(&mut self.ring, &mut self.sync_credit)?;
        }
        Ok(())
    }

    pub fn send_stats(&self) -> (u64, u64, u64) {
        let b = self.packed.as_ref().unwrap();
        (b.published, b.batches, b.retries)
    }

    pub fn flush(&mut self) -> io::Result<()> {
        self.sync_credit=0;
        if !self.ring.submission().is_empty() {
            self.ring.submit()?;
        }
        Ok(())
    }

    // Deferred completions require GETEVENTS even on a lane with no new
    // submissions. Only one rotating lane can block, after the others submit.
    pub fn drive(&mut self, wait_us: Option<u64>, large: bool) -> io::Result<()> {
        let (pending,work) = {
            let sq=self.ring.submission();
            (sq.len() as u32,!self.task_flags || sq.taskrun() || sq.cq_overflow())
        };
        // A single lane still waits on the rotating timer. Never skip
        // submitted work or CQ overflow, even if a service is overloaded.
        if !work && pending==0 && wait_us.is_none() { return Ok(()); }
        let submitter = self.ring.submitter();
        let result = if large {
            // Ask for more deferred work per visit when returning larger
            // response batches. A zero timeout avoids waiting to fill them.
            let timeout = io_uring::types::Timespec::new();
            let args = io_uring::types::SubmitArgs::new().timespec(&timeout);
            submitter.submit_with_args(256, &args)
        } else if let Some(us) = wait_us {
            let timeout = io_uring::types::Timespec::new().nsec((us * 1000) as u32);
            let args = io_uring::types::SubmitArgs::new().timespec(&timeout);
            submitter.submit_with_args(16, &args)
        } else if !work {
            submitter.submit()
        } else {
            // SAFETY: this thread is the sole issuer. Submit just the
            // published SQ entries and request task work without waiting.
            const IORING_ENTER_GETEVENTS: u32 = 1;
            unsafe { submitter.enter::<libc::sigset_t>(pending, 0, IORING_ENTER_GETEVENTS, None) }
        };
        match result {
            Ok(_) => Ok(()),
            Err(e) if matches!(e.raw_os_error(), Some(libc::ETIME | libc::EINTR | libc::EAGAIN)) => Ok(()),
            Err(e) => Err(e),
        }
    }

    fn submit(&mut self, op: squeue::Entry) -> io::Result<()> {
        if self.ring.submission().is_full() {
            self.flush()?;
        }
        // Every operation's buffers remain allocated until its CQE is consumed.
        unsafe { self.ring.submission().push(&op) }
            .map_err(|_| io::Error::other("submission queue full"))
    }

    fn accept(&mut self) -> io::Result<()> {
        self.submit(
            opcode::AcceptMulti::new(io_uring::types::Fd(self.listener.as_raw_fd()))
                .allocate_file_index(true)
                .build()
                .user_data(ACCEPT),
        )
    }

    fn receive(&mut self, slot: u32) -> io::Result<()> {
        if let Some(reads)=self.reads.as_mut() {
            let s=&mut self.streams.as_mut().unwrap()[slot as usize];
            if s.claim() {
                reads.pending.push_back(slot);
            }
            if s.has(Stream::ARMED|Stream::FETCHING|Stream::BUSY|Stream::CLOSING) {
                return Ok(());
            }
            s.set(Stream::ARMED,true);
            let mask=(libc::POLLIN|libc::POLLRDHUP) as u32;
            return self.submit(opcode::PollAdd::new(Fixed(slot),mask).multi(true)
                .build().user_data(READY|slot as u64));
        }
        if let Some(streams) = &mut self.streams {
            let s = &mut streams[slot as usize];
            if s.has(Stream::EOF) {
                return self.close(slot);
            }
            if s.has(Stream::ARMED) {
                return Ok(());
            }
            s.set(Stream::ARMED, true);
            return self.submit(self.stamp.op(slot,READ,STAMPED));
        }
        self.submit(
            opcode::Recv::new(Fixed(slot), ptr::null_mut(), WIDTH as u32)
                .buf_group(1)
                .build()
                .flags(squeue::Flags::BUFFER_SELECT)
                .user_data(READ | slot as u64),
        )
    }

    fn close(&mut self, slot: u32) -> io::Result<()> {
        self.fragments.remove(&slot);
        self.outbound.remove(&slot);
        if let Some(streams) = &mut self.streams {
            let s = &mut streams[slot as usize];
            s.set(Stream::BUSY, false);
            s.set(Stream::CLOSING, true);
            if s.has(Stream::ARMED) && !s.has(Stream::SHUTDOWN) {
                s.set(Stream::SHUTDOWN, true);
                if self.reads.is_some() {
                    // The cancel and terminal poll CQEs may arrive in either
                    // order. Wait for both before allowing slot reuse.
                    return self.submit(opcode::AsyncCancel::new(READY|slot as u64)
                        .build().user_data(CANCEL|slot as u64));
                }
                return self.submit(opcode::Shutdown::new(Fixed(slot), libc::SHUT_RDWR)
                    .build().user_data(SHUTDOWN | slot as u64));
            }
            if !s.can_release() {
                return Ok(());
            }
        }
        self.live -= 1;
        if self.burst {self.closing+=1;}
        self.submit(
            opcode::Close::new(Fixed(slot))
                .build()
                .user_data(CLOSE | slot as u64),
        )?;
        if self.burst { self.sync_credit+=1; }
        Ok(())
    }

    fn send_part(&mut self, slot: u32) -> io::Result<()> {
        let reply = &self.outbound[&slot].0;
        let bytes = &reply.data[reply.offset..];
        let op = opcode::Send::new(Fixed(slot), bytes.as_ptr(), bytes.len() as u32)
            .flags(libc::MSG_NOSIGNAL)
            .build()
            .user_data(SEND | slot as u64);
        self.submit(op)
    }

    pub fn late_read(&mut self, slot: u32) {
        self.history.late(slot);
    }

    pub fn respond(&mut self, key: Ticket, reply: Reply) -> io::Result<()> {
        if let Some(batch) = &mut self.packed {
            debug_assert!(self.streams.as_ref().unwrap()[key.slot as usize].has(Stream::BUSY));
            batch.queue(key.slot, reply, key.close);
            return Ok(());
        }
        assert!(self.outbound.insert(key.slot, (reply, key.close)).is_none());
        self.send_part(key.slot)
    }

    fn frame(
        &mut self,
        slot: u32,
        source: Input<'_>,
        secret: &[u8],
        now: u64,
        order: &mut Order,
        inline: Option<&mut Inline<'_, '_>>,
    ) -> io::Result<()> {
        let (bytes,arrival) = match source {
            Input::Bytes(bytes) => (bytes,None),
            Input::Pool(id, offset, len, seen) => (&self.pool.completed(id, offset+len)[offset..],seen),
        };
        let mut partial = self.fragments.remove(&slot);
        let single_chunk = partial.is_none();
        let input = match &mut partial {
            Some(data) => {
                data.extend_from_slice(bytes);
                data.as_slice()
            }
            None => bytes,
        };
        let mut key = Ticket {
            lane: self.index,
            slot,
            close: false,
        };
        match api::decode(input, secret) {
            Ok(Some(Frame { job, close, used })) => {
                let first=self.admission.take_first(slot);
                let read=matches!(&job,api::Job::Feed|api::Job::Item(_));
                // A TCP chunk need not be a single HTTP request. Preserve
                // intake order and timing for fragments, pipelines and writes.
                let seen=if read && single_chunk && used==input.len() {arrival} else {None};
                if first && read {
                    self.metrics.first+=1;
                    self.metrics.first_stamp+=u64::from(seen.is_some());
                }
                if let Some(streams) = &mut self.streams {
                    streams[slot as usize].set(Stream::BUSY, true);
                }
                if !close && input.len() > used {
                    self.fragments.insert(slot, input[used..].to_vec());
                }
                key.close = close;
                if let Some(turn)=inline {
                    let complete_first=first && single_chunk && used==input.len();
                    let (eligible,priority)=inline_policy(complete_first,seen,now,order.ready_reads(),
                                                     turn.served,turn.limit,turn.protected);
                    let allow = self.history.allow_inline(slot,read && eligible && order.ready_reads() > 1024);
                    if read && seen.is_some_and(|t|now.saturating_sub(t)>=Order::RECENT_US) {
                        self.metrics.late+=1;
                    }
                    if read && eligible && allow {
                        if turn.served%8!=0 || std::time::Instant::now()<turn.deadline {
                            if first {self.metrics.first_inline+=1;}
                            if priority {
                                turn.protected-=1;
                                turn.limit+=1;
                                self.metrics.protected+=1;
                            }
                            let reply=turn.pass.read(&job,close).unwrap_or_else(|e|{
                                eprintln!("read failed {e}");
                                Reply::failure(close)
                            });
                            turn.served+=1;
                            return self.respond(key,reply);
                        }
                        turn.limit=turn.served;
                        turn.protected=0;
                    }
                }
                order.enqueue(key, job, seen.unwrap_or(now));
                Ok(())
            }
            Ok(None) => {
                self.fragments
                    .insert(slot, partial.unwrap_or_else(|| bytes.to_vec()));
                self.receive(slot)
            }
            Err(()) => {
                if let Some(streams) = &mut self.streams {
                    streams[slot as usize].set(Stream::BUSY, true);
                }
                key.close = true;
                self.respond(key, Reply::error(400, "bad request", true))
            }
        }
    }

    fn ready_event(&mut self, slot:u32, n:i32, more:bool) -> io::Result<()> {
        let s=&mut self.streams.as_mut().unwrap()[slot as usize];
        s.set(Stream::ARMED,more);
        if s.has(Stream::CLOSING) {
            if s.can_release() { return self.close(slot); }
            return Ok(());
        }
        if n<0 && n != -libc::EINTR {
            return Err(io::Error::from_raw_os_error(-n));
        }
        if n>0 {
            s.set(Stream::WANT,true);
            // A half-close can accompany the last request. Drain data and
            // queued HTTP frames before observing EOF in a plain recv.
            if n & (libc::POLLHUP|libc::POLLRDHUP|libc::POLLERR) as i32 != 0 {
                if !s.has(Stream::EOF) { self.peer_exits += 1; }
                s.set(Stream::EOF,true);
            }
        }
        self.receive(slot)
    }

    fn issue_reads(&mut self) -> io::Result<()> {
        while let Some((slot,id))=self.reads.as_mut().unwrap().next() {
            // The mapping is stable and owned by this ring. No other receive
            // can use the lease until parsing finishes after its terminal CQE.
            let op=opcode::Recv::new(Fixed(slot),self.pool.data(id),WIDTH as u32)
                .flags(libc::MSG_DONTWAIT).build()
                .user_data(FETCH | ((id as u64)<<16) | slot as u64);
            self.submit(op)?;
        }
        Ok(())
    }

    fn fetched(&mut self, tag:u32, n:i32, flags:u32, secret:&[u8], now:u64,
               order:&mut Order) -> io::Result<()> {
        let (slot,id)=(tag&0xffff,(tag>>16) as u16);
        if cqueue::more(flags) || self.reads.as_ref().unwrap().owner.get(id as usize)!=Some(&Some(slot)) {
            return Err(io::Error::other("invalid one-shot completion"));
        }
        let s=&mut self.streams.as_mut().unwrap()[slot as usize];
        s.set(Stream::FETCHING,false);
        let result=if s.has(Stream::CLOSING) {
            self.close(slot)
        } else if n>0 {
            // Never clear a concurrent readiness edge here. A full buffer
            // or kernel-reported unread data also needs another turn.
            const SOCK_NONEMPTY:u32=1<<2; // IORING_CQE_F_SOCK_NONEMPTY
            if n as usize==WIDTH || flags & SOCK_NONEMPTY != 0 {
                s.set(Stream::WANT,true);
            }
            self.frame(slot,Input::Pool(id,0,n as usize,None),secret,now,order,None)
        } else if n == -libc::EINTR {
            s.set(Stream::WANT,true);
            self.receive(slot)
        } else if n == -libc::EAGAIN && !s.has(Stream::EOF) {
            self.receive(slot)
        } else if n == -libc::EINVAL || n == -libc::EOPNOTSUPP {
            Err(io::Error::from_raw_os_error(-n))
        } else {
            self.close(slot)
        };
        self.reads.as_mut().unwrap().release(slot,id)?;
        result
    }

    pub fn collect(
        &mut self,
        now: u64,
        secret: &[u8],
        order: &mut Order,
        batch: &mut Vec<cqueue::Entry>,
        mut inline:Option<&mut Inline<'_, '_>>,
    ) -> io::Result<usize> {
        batch.clear();
        batch.extend(self.ring.completion().take(256));
        if self.burst && !batch.is_empty() && self.stamp.stats().0 { self.stamp.begin_batch(now); }
        for event in batch.iter() {
            let tag = event.user_data();
            let slot = tag as u32;
            let n = event.result();
            match tag & !0xffff_ffff {
                ACCEPT if self.burst => {
                    let listener=(slot>>16) as usize;
                    let slot=slot & 0xffff;
                    self.accepts[listener]-=1;
                    let state=self.admission.accepted(slot,n)?;
                    if state==Accepted::Rejected { continue; }
                    let armed=state==Accepted::Linked;
                    let stream=&mut self.streams.as_mut().unwrap()[slot as usize];
                    *stream=Stream::default();
                    stream.set(Stream::ARMED,armed);
                    self.history.reset(slot);
                    self.live+=1;
                    self.peak=self.peak.max(self.live);
                    if armed {
                        self.metrics.linked+=1;
                    } else {
                        self.metrics.plain+=1;
                        self.receive(slot)?;
                    }
                }
                ACCEPT => {
                    if n >= 0 {
                        if let Some(streams) = &mut self.streams {
                            streams[n as usize] = Stream::default();
                        }
                        self.live += 1;
                        self.peak = self.peak.max(self.live);
                        self.receive(n as u32)?;
                    } else if n != -libc::ECONNABORTED && n != -libc::EINTR {
                        return Err(io::Error::from_raw_os_error(-n));
                    }
                    if !cqueue::more(event.flags()) {
                        self.accept()?;
                    }
                }
                READY => self.ready_event(slot,n,cqueue::more(event.flags()))?,
                FETCH => self.fetched(slot,n,event.flags(),secret,now,order)?,
                CANCEL => {
                    if n<0 && n != -libc::ENOENT && n != -libc::EALREADY {
                        return Err(io::Error::from_raw_os_error(-n));
                    }
                    let s=&mut self.streams.as_mut().unwrap()[slot as usize];
                    s.set(Stream::SHUTDOWN,false);
                    if s.can_release() || (n == -libc::EALREADY && s.has(Stream::ARMED)) {
                        self.close(slot)?;
                    }
                }
                READ | STAMPED => {
                    let id = cqueue::buffer_select(event.flags());
                    let more = cqueue::more(event.flags());
                    let stamped=tag & !0xffff_ffff == STAMPED;
                    if self.burst {
                        let unsupported=stamped && self.stamp.unsupported(n,more);
                        let action=self.admission.read(slot,n,more)?;
                        if action!=Read::Deliver || unsupported {
                            if let Some(buf)=id {self.pool.recycle(buf);}
                            if action==Read::Discard { continue; }
                            self.metrics.fallback+=1;
                            let s=&mut self.streams.as_mut().unwrap()[slot as usize];
                            s.set(Stream::ARMED,false);
                            if s.can_release() { self.close(slot)?; }
                            else if !s.has(Stream::CLOSING | Stream::BUSY) {
                                self.receive(slot)?;
                            }
                            continue;
                        }
                    }
                    // The tag records the SQE format even if another socket
                    // has since switched the lane to the plain recv fallback.
                    let (offset,n,arrival)=if stamped && n>0 {
                        let buf=id.ok_or_else(||io::Error::other("missing timestamped buffer"))?;
                        let packet=self.stamp.decode(self.pool.completed(buf,n as usize))?;
                        (packet.offset,packet.len as i32,packet.seen)
                    } else {(0,n,None)};
                    if let Some(streams) = &mut self.streams {
                        let s = &mut streams[slot as usize];
                        s.set(Stream::ARMED, more);
                        if n==0 && !s.has(Stream::EOF|Stream::CLOSING) { self.peer_exits+=1; }
                        if s.has(Stream::CLOSING) || s.has(Stream::BUSY) {
                            // Preserve wire order. Only decode the next request
                            // after the preceding response has finished sending.
                            if n > 0 && !s.has(Stream::CLOSING) && !s.has(Stream::OVERFLOW) {
                                let buf = id.ok_or_else(|| io::Error::other("missing receive buffer"))?;
                                let bytes = &self.pool.completed(buf,offset+n as usize)[offset..];
                                let pending = self.fragments.entry(slot).or_default();
                                if pending.len() + bytes.len() <= 2 * api::MAX_FRAME {
                                    pending.extend_from_slice(bytes);
                                } else {
                                    s.set(Stream::OVERFLOW, true);
                                }
                            } else if n == -libc::ENOBUFS || n == -libc::EAGAIN {
                                self.starved += 1;
                            } else if n <= 0 {
                                s.set(Stream::EOF, true);
                            }
                            if let Some(buf) = id {
                                self.pool.recycle(buf);
                            }
                            if s.can_release() {
                                self.close(slot)?;
                            }
                            continue;
                        }
                        if n == -libc::EINVAL || n == -libc::EOPNOTSUPP {
                            return Err(io::Error::from_raw_os_error(-n));
                        }
                    }
                    if n > 0 {
                        let id = id.ok_or_else(|| io::Error::other("missing receive buffer"))?;
                        if self.packed.is_some() {
                            // Only owned jobs or fragments survive frame(). The kernel
                            // cannot reuse the receive buffer until after parsing.
                            let result = self.frame(slot, Input::Pool(id,offset,n as usize,arrival), secret, now, order,inline.as_deref_mut());
                            self.pool.recycle(id);
                            result?;
                        } else {
                            let mut local = [0u8; WIDTH];
                            let bytes = &mut local[..n as usize];
                            bytes.copy_from_slice(&self.pool.completed(id,offset+n as usize)[offset..]);
                            self.pool.recycle(id);
                            self.frame(slot, Input::Bytes(bytes), secret, now, order,None)?;
                        }
                    } else {
                        if let Some(id) = id {
                            self.pool.recycle(id);
                        }
                        if n == -libc::ENOBUFS || n == -libc::EAGAIN {
                            self.starved += 1;
                            self.receive(slot)?;
                        } else {
                            self.close(slot)?;
                        }
                    }
                }
                PACKED_SEND => {
                    if let Some((socket, close)) = self.packed.as_mut().unwrap().complete(slot, n)? {
                        self.finish_send(socket, close, secret, now, order)?;
                    }
                }
                SEND => {
                    if n == -libc::EAGAIN {
                        self.send_part(slot)?;
                        continue;
                    }
                    if n <= 0 {
                        self.close(slot)?;
                        continue;
                    }
                    let (reply, close) = self.outbound.get_mut(&slot).unwrap();
                    reply.offset += n as usize;
                    if reply.offset < reply.data.len() {
                        self.send_part(slot)?;
                    } else {
                        let close = *close;
                        self.outbound.remove(&slot);
                        self.finish_send(slot, close, secret, now, order)?;
                    }
                }
                SHUTDOWN => {
                    if n < 0 && n != -libc::ENOTCONN {
                        return Err(io::Error::from_raw_os_error(-n));
                    }
                    let s = &mut self.streams.as_mut().unwrap()[slot as usize];
                    s.set(Stream::SHUTDOWN, false);
                    if s.can_release() {
                        self.close(slot)?;
                    }
                }
                CLOSE => {
                    if n < 0 {
                        return Err(io::Error::from_raw_os_error(-n));
                    }
                    if self.burst {
                        self.admission.closed(slot)?;
                        self.closing-=1;
                    }
                }
                _ => unreachable!(),
            }
        }
        if self.reads.is_some() { self.issue_reads()?; }
        Ok(batch.len())
    }

    fn finish_send(&mut self, slot: u32, close: bool, secret: &[u8], now: u64,
                   order: &mut Order) -> io::Result<()> {
        if close || self.streams.as_ref().is_some_and(|s| s[slot as usize].has(Stream::OVERFLOW)) {
            return self.close(slot);
        }
        if let Some(streams) = &mut self.streams {
            streams[slot as usize].set(Stream::BUSY, false);
        }
        if self.fragments.contains_key(&slot) {
            self.frame(slot, Input::Bytes(&[]), secret, now, order,None)
        } else {
            self.receive(slot)
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rollover_leaves_room_for_accepts_and_pending_closes() {
        let pending=crate::policy::LANES*DEPTH;
        let limit=SLOTS-RESERVE-pending;
        assert!(accept_room(limit-1,0,pending));
        assert!(!accept_room(limit,0,pending));
        assert!(!accept_room(limit-30,30,pending));
        assert!(limit*5>=320_000 && limit*crate::policy::LANES>=400_000);
    }

    #[test]
    fn buffer_registration_retry_is_abi_specific() {
        let err=Some(libc::EINVAL);
        assert!(ubuntu_buf_retry(err,"6.8.0-163-generic\n"));
        assert!(!ubuntu_buf_retry(Some(libc::EPERM),"6.8.0-163-generic"));
        for release in ["6.8.0-135-generic","6.8.0-163-gcp","7.0.0-200-generic",""] {
            assert!(!ubuntu_buf_retry(err,release));
        }
    }

    fn example() -> Reply {
        Reply { data: b"--test".to_vec(), offset: 2 }
    }

    #[test]
    fn ready_queue_owns_each_buffer_once_and_resumes_fifo() {
        let mut r=ReadyReads::new();
        let pool=Pool::new(true).unwrap();
        assert_eq!(pool.capacity*crate::policy::LANES,2<<20);
        r.pending.extend(0..LEASES as u32+2);
        for i in 0..LEASES {
            assert_eq!(r.next(),Some((i as u32,i as u16)));
            assert_eq!(pool.data(i as u16) as usize-pool.base.as_ptr() as usize,i*WIDTH);
        }
        assert_eq!(r.next(),None);
        assert!(r.release(42,43).is_err());
        r.release(43,43).unwrap();
        assert!(r.release(43,43).is_err());
        assert_eq!(r.next(),Some((LEASES as u32,43)));
        assert!(r.release(43,43).is_err());
        assert_eq!(r.next(),None);
    }

    #[test]
    fn readiness_survives_backpressure_and_half_close() {
        let mut s=Stream(Stream::ARMED|Stream::WANT);
        assert!(s.claim());
        for _ in 0..4 {
            s.set(Stream::WANT,true);
            assert!(!s.claim());
        }
        s.set(Stream::FETCHING,false);
        s.set(Stream::BUSY,true);
        assert!(!s.claim());
        s.set(Stream::BUSY,false);
        assert!(s.claim());
        s.set(Stream::FETCHING,false);
        assert!(!s.claim());
        s.set(Stream::EOF,true);
        assert!(s.claim());
        s.set(Stream::CLOSING,true);
        s.set(Stream::ARMED,false);
        assert!(!s.can_release());
        s.set(Stream::FETCHING,false);
        assert!(s.can_release());
        assert!(!s.claim());
    }

    #[test]
    fn large_groups_hold_immutable_bytes_until_each_completion() {
        let mut b=SendBatch::default();
        for id in 0..48 {b.queue(id,example(),false);}
        assert!(!b.prepare_large());
        b.queue(48,example(),false);
        assert!(b.prepare_large());
        let ptr=b.slab.as_ptr();
        let mut pos=0;
        for id in 0..49 {
            let op=b.active[id].as_mut().unwrap();
            let expected=op.reply.data[op.reply.offset..].to_vec();
            assert_eq!(op.payload(Some(&b.slab),&mut pos),expected);
        }
        assert_eq!(pos,b.slab.len());
        b.ready.clear();
        assert_eq!(b.complete(0,1).unwrap(),None);
        assert_eq!(b.complete(1,-libc::EAGAIN).unwrap(),None);
        for id in 2..48 {assert_eq!(b.complete(id,4).unwrap(),Some((id,false)));}
        for id in 49..96 {b.queue(id,example(),false);}
        assert!(!b.prepare_large());
        assert_eq!(b.slab.as_ptr(),ptr);
        assert_eq!(b.complete(48,4).unwrap(),Some((48,false)));
        assert!(b.prepare_large());
        assert_eq!(b.slab.as_ptr(),ptr);
        assert_eq!(b.slab.len(),49*4-1);
        assert_eq!(b.active[0].as_mut().unwrap().payload(None,&mut pos).len(),3);
    }

    #[test]
    fn oversized_group_stays_on_original_buffers() {
        let mut b=SendBatch::default();
        for id in 0..49 {b.queue(id,example(),false);}
        b.active[1].as_mut().unwrap().reply.data.resize(SendBatch::SLAB_LIMIT,0);
        assert!(!b.prepare_large());
        assert_eq!(b.slab.capacity(),0);
    }

    #[test]
    fn packed_sends_keep_their_buffer_across_partial_and_retry_completions() {
        let mut b = SendBatch::default();
        let first = example();
        let address = first.data.as_ptr();
        b.queue(812, first, false);
        for i in 0..512 { b.queue(i, example(), true); }
        b.ready.clear(); // model a published group
        assert_eq!(b.complete(1, 4).unwrap(), Some((0, true)));
        assert_eq!(b.complete(0, 1).unwrap(), None);
        assert_eq!(b.ready, [0]);
        b.ready.clear();
        assert_eq!(b.complete(0, -libc::EAGAIN).unwrap(), None);
        let reply = &b.active[0].as_ref().unwrap().reply;
        assert_eq!(reply.data.as_ptr(), address);
        assert_eq!(&reply.data[reply.offset..], b"est");
        b.queue(993, example(), false);
        assert_eq!(b.ready, [0, 1]);
        b.ready.clear();
        assert_eq!(b.complete(1, 4).unwrap(), Some((993, false)));
        assert_eq!(b.complete(0, 3).unwrap(), Some((812, false)));
        assert_eq!(b.retries, 2);
        assert!(b.complete(0, 3).is_err());
    }

    #[test]
    fn packed_send_closes_on_terminal_errors_and_checks_lengths() {
        let mut b = SendBatch::default();
        for n in [0, -libc::ECONNRESET, -libc::EPIPE] {
            b.queue(891, example(), false);
            assert_eq!(b.ready.pop(), Some(0));
            assert_eq!(b.complete(0, n).unwrap(), Some((891, true)));
        }
        b.queue(103, example(), false);
        assert!(b.complete(0, 5).is_err());
        assert!(b.complete(1, 4).is_err());
    }

    #[test]
    fn close_waits_for_both_completions_in_either_order() {
        for read_first in [true, false] {
            assert_eq!(std::mem::size_of::<Stream>(),1);
            let mut s = Stream(Stream::ARMED | Stream::CLOSING | Stream::SHUTDOWN);
            assert!(!s.can_release());
            if read_first { s.set(Stream::ARMED, false); } else { s.set(Stream::SHUTDOWN, false); }
            assert!(!s.can_release());
            s.set(Stream::ARMED, false);
            s.set(Stream::SHUTDOWN, false);
            assert!(s.can_release());
            s.set(Stream::BUSY, true);
            assert!(!s.can_release());
        }
    }
}
