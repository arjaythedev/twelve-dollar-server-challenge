//! Optional WAL scheduling. SQLite remains the sole owner of WAL contents,
//! locking, sync and recovery. No hook or advisory operation can fail a commit.
use rusqlite::{ffi, Connection};
use std::io;
use std::sync::{Arc, atomic::{AtomicU64, Ordering}};
use std::time::{Duration, Instant};
use std::os::fd::AsRawFd;
use std::fs::File;

unsafe extern "C" {
    fn td_vfs_install() -> i32;
    fn td_commit_begin();
    fn td_commit_end();
}

pub fn open_stock(path: &str) -> rusqlite::Result<Connection> {
    static INSTALL: std::sync::OnceLock<i32> = std::sync::OnceLock::new();
    // The VFS and its name live for the lifetime of the process.
    let rc = *INSTALL.get_or_init(|| unsafe { td_vfs_install() });
    if rc != ffi::SQLITE_OK {
        return Err(rusqlite::Error::SqliteFailure(ffi::Error::new(rc), None));
    }
    Connection::open_with_flags_and_vfs(path, rusqlite::OpenFlags::default(), "td-stock")
}

// No other work can interleave on the single writer during this synchronous call.
pub fn commit(tx: rusqlite::Transaction<'_>) -> rusqlite::Result<()> {
    struct Finish;
    impl Drop for Finish {
        fn drop(&mut self) { unsafe { td_commit_end() } }
    }
    unsafe { td_commit_begin() };
    let _finish = Finish;
    tx.commit()
}

const TRIGGER: u32 = 8000;
// In the pipelined mode copied pages are discarded as the worker advances.
// Let repeated updates to the same hot pages collapse into one database
// write. The higher trigger adds about 16 MiB at 4 KiB per frame.
const PIPELINED_TRIGGER: u32 = 12000;
// Permit one extra 80 MiB of WAL growth at 4 KiB per page while the
// reactor is catching up. Do not postpone a copy already in progress.
const COPY_LIMIT: u32 = PIPELINED_TRIGGER + 20_000;
type Mark = Arc<AtomicU64>;

#[cfg(feature="cursor")]
unsafe extern "C" {
    fn td_io_start(db: *mut ffi::sqlite3, release: i32) -> i32;
    fn td_io_counts(stats: *mut u64);
    fn td_io_kick(cb: Option<unsafe extern "C" fn(*mut libc::c_void)>, ctx: *mut libc::c_void);
}

pub fn enable_io(db: &Connection, warm: bool) -> bool {
    #[cfg(feature="cursor")]
    // Both connections are owned by the calling thread at activation.
    // SQLite retains the descriptor and never hands ownership to Rust.
    unsafe { return td_io_start(db.handle(), warm as i32) == 1; }
    #[cfg(not(feature="cursor"))]
    { let _=(db,warm); false }
}

pub fn counters() -> [u64;6] {
    #[cfg(feature="cursor")]
    {
        let mut stats = [0;6];
        unsafe { td_io_counts(stats.as_mut_ptr()); }
        stats
    }
    #[cfg(not(feature="cursor"))]
    { [0;6] }
}

// NOOP is -1 in the pinned 3.54.1 header. The older Rust binding doesn't
// name this constant. It reads both counters without making another copy.
pub fn status(db: &Connection, mode: i32) -> rusqlite::Result<(i64,i64)> {
    let (mut log,mut back)=(-1,-1);
    let rc=unsafe { ffi::sqlite3_wal_checkpoint_v2(db.handle(),c"main".as_ptr(),mode,&mut log,&mut back) };
    if rc!=ffi::SQLITE_OK {
        return Err(rusqlite::Error::SqliteFailure(ffi::Error::new(rc),None));
    }
    Ok((i64::from(log),i64::from(back)))
}

// One publisher on the writer connection. Packing sequence and end position
// into a single atomic also disambiguates two commits with the same end.
unsafe extern "C" fn publish(ctx: *mut libc::c_void, _: *mut ffi::sqlite3,
                             _: *const libc::c_char, frames: libc::c_int) -> i32 {
    let dst = &*(ctx as *const AtomicU64);
    let seq = (dst.load(Ordering::Relaxed) >> 32).wrapping_add(1);
    dst.store((seq << 32) | frames.max(0) as u64, Ordering::Release);
    ffi::SQLITE_OK
}

pub struct Plan {
    mark: Mark,
    prefix: Option<Mark>,
    start: u64,
    last: u64,
    copied: u32,
    soft: u32,
    hard: u32,
    hold: Option<Instant>,
    retry: Option<Instant>,
    defer: Option<Instant>,
    postponed: Option<Instant>,
}

impl Plan {
    fn new(mark: Mark, soft: u32) -> Self {
        Self { mark, prefix:None, soft, hard: soft + soft/4, start: 0, last: 0, copied: 0,
               hold: None, retry: None, defer: None, postponed: None }
    }

    // Install only after wal_autocheckpoint=0. Store declares its writer
    // before Plan so the callback allocation outlives the SQLite connection.
    pub fn install(db: &Connection, path: &str, frames: bool, writeback: bool)
            -> io::Result<(Self, Option<Writeback>)> {
        let page: u64 = db.query_row("PRAGMA page_size", [], |r| r.get(0)).map_err(io::Error::other)?;
        let stride = page + 24;
        let mark = Arc::new(AtomicU64::new(0));
        let soft = if frames {
            let name = std::ffi::CString::new(path)?;
            let mut s = std::mem::MaybeUninit::uninit();
            if unsafe { libc::statvfs(name.as_ptr(), s.as_mut_ptr()) } != 0 {
                return Err(io::Error::last_os_error());
            }
            let s = unsafe { s.assume_init() };
            let free = (s.f_bavail as u64).saturating_mul(s.f_frsize as u64);
            let budget = (free/2).min(8 << 30);
            if budget < 8 << 20 { return Err(io::Error::other("insufficient free disk for WAL")); }
            ((budget-32)/stride) as u32
        } else { 0 };
        let io = if writeback {
            // Open only the existing WAL, never the main database or shm.
            // One descriptor for this worker's lifetime. No writes or sync
            // substitutes, no eviction of uncheckpointed data by position.
            let file = File::options().read(true).write(true).open(format!("{path}-wal"))?;
            let unit = unsafe { libc::sysconf(libc::_SC_PAGESIZE) };
            if unit <= 0 { return Err(io::Error::last_os_error()); }
            Some(Writeback { file, mark: mark.clone(), stride, unit: unit as u64, prefix:None, salt:None,
                             last: 0, sent: 0, dropped: 0, submitted: 0, errors: 0 })
        } else { None };
        let plan = Self::new(mark, soft);
        eprintln!("WALPLAN {stride} {soft} {} {}", plan.hard, writeback as u8);
        unsafe {
            ffi::sqlite3_wal_hook(db.handle(), Some(publish), Arc::as_ptr(&plan.mark) as *mut _);
        }
        Ok((plan, io))
    }

    pub fn enabled(&self) -> bool { self.soft != 0 }

    pub fn pipeline(&mut self, io: &mut Writeback) {
        let prefix=Arc::new(AtomicU64::new(0));
        self.prefix=Some(prefix.clone());
        io.prefix=Some(prefix);
    }

    fn trigger(&self) -> u32 {
        if self.prefix.is_some() {
            PIPELINED_TRIGGER.min(self.soft / 2).max(TRIGGER)
        } else {
            TRIGGER
        }
    }

    // The writer is between transactions, the worker has returned and this
    // process is the only writer. Read the actual current WAL generation
    // instead of treating a moving log as entirely uncheckpointed.
    pub fn reconcile(&mut self, db: &Connection, result: (i64,i64,u128)) -> io::Result<(i64,i64,u128)> {
        let current=self.mark.load(Ordering::Acquire);
        if self.start==current && result.0==current as u32 as i64 { return Ok(result); }
        let (log,back)=status(db,-1).map_err(io::Error::other)?;
        if back<0 || back>log || log!=current as u32 as i64 {
            return Err(io::Error::other("unexpected live WAL position"));
        }
        self.start=current;
        Ok((log,back,result.2))
    }

    pub fn unchanged(&self) -> bool {
        self.postponed.is_none() && self.hold.is_none() && self.retry.is_none() && self.defer.is_none() &&
            self.mark.load(Ordering::Relaxed)==self.last
    }

    // Only one checkpoint can be outstanding, and there is no other
    // checkpointer. A partial PASSIVE copy cannot itself permit a reset.
    #[cfg(test)]
    fn tick(&mut self, now: Instant, busy: bool, result: Option<(i64,i64,u128)>)
            -> io::Result<(bool,bool)> {
        self.schedule(now,busy,result,false)
    }

    pub fn schedule(&mut self, now: Instant, busy: bool, result: Option<(i64,i64,u128)>,
                    backlog: bool)
            -> io::Result<(bool,bool)> {
        let current = self.mark.load(Ordering::Acquire);
        let live = current as u32;
        if current != self.last && live <= self.last as u32 {
            self.copied = 0;
            self.postponed = None;
        }
        self.last = current;
        if let Some((log, copied, us)) = result {
            if copied < 0 || log < copied { return Err(io::Error::other("invalid WAL counters")); }
            let stable = self.start == current && log == live as i64;
            // Only the writer reconciles a moving checkpoint with SQLite's
            // current generation. A partial backfill cannot rewind before
            // our sole worker performs another checkpoint. Never publish a
            // complete copy: its WAL might already be about to restart.
            if stable && copied>0 && copied<log {
                if let Some(prefix)=&self.prefix {
                    prefix.store((log as u64)<<32 | copied as u64, Ordering::Release);
                }
            }
            eprintln!("FRAMES {log} {copied} {us} {live} {} {}", stable as u8, self.hold.is_some() as u8);
            if stable && log == copied {
                self.copied = live;
                self.hold = None;
                return Ok((false, false));
            }
            // Discard credit on ambiguous completion. In particular, a new
            // writer may have rewound and already reached the old end again.
            let credit = if copied < log && log <= live as i64 { copied as u32 } else { 0 };
            if stable && credit<=self.copied && live.saturating_sub(credit)>=self.trigger() {
                self.defer=Some(now+Duration::from_millis(25));
            }
            self.copied = credit;
        }
        let lag = live.saturating_sub(self.copied);
        if !busy && lag == 0 && self.hold.is_none() { return Ok((false, false)); }
        let hard = live >= self.hard;
        if let Some(since) = self.hold {
            if now.duration_since(since) >= Duration::from_millis(1500) && !hard {
                self.hold = None;
                self.retry = Some(now + Duration::from_millis(500));
            } else if now.duration_since(since) >= Duration::from_secs(5) {
                return Err(io::Error::other("checkpoint failed to drain at hard limit"));
            }
        }
        if hard || (live >= self.soft && lag <= 2000 && lag > 0 &&
                    self.retry.is_none_or(|t| now >= t)) {
            self.hold.get_or_insert(now);
        }
        if self.retry.is_some_and(|t| t<=now) { self.retry=None; }
        if self.defer.is_some_and(|t| t<=now) { self.defer=None; }
        let copy = !busy && (self.hold.is_some() ||
            (self.defer.is_none() && (lag>=self.trigger() || (live>=self.soft && lag>2000))));
        if copy {
            // While the decoded queue alone can fill a turn, leave the
            // core for reads and their sends. Always recheck, even if the
            // writer goes idle. New writes cannot slide this deadline.
            if self.prefix.is_some() && self.hold.is_none() && live < self.soft
                && backlog && lag < COPY_LIMIT {
                let since = *self.postponed.get_or_insert(now);
                if now.duration_since(since) < Duration::from_secs(4) {
                    return Ok((false, false));
                }
            }
            if let Some(since) = self.postponed.take() {
                eprintln!("COPY_DELAY {} {lag}", now.duration_since(since).as_micros());
            }
            self.start = current;
        }
        Ok((copy, self.hold.is_some()))
    }
}

pub struct Writeback {
    file: File,
    mark: Mark,
    prefix: Option<Mark>,
    salt: Option<[u8;8]>,
    stride: u64,
    unit: u64,
    last: u64,
    sent: u64,
    dropped: u64,
    submitted: u64,
    errors: u64,
}

impl Writeback {
    #[cfg(not(feature="cursor"))]
    pub fn checkpoint(&mut self,db:&Connection) -> rusqlite::Result<(i64,i64)> {
        status(db,ffi::SQLITE_CHECKPOINT_PASSIVE)
    }

    #[cfg(feature="cursor")]
    pub fn checkpoint(&mut self, db:&Connection) -> rusqlite::Result<(i64,i64)> {
        // Synchronous call, same thread only. No Rust access to self until
        // SQLite returns, no retained pointer after the guard is dropped.
        unsafe extern "C" fn kick(ctx:*mut libc::c_void) {
            let io=unsafe { &mut *ctx.cast::<Writeback>() };
            io.poll();
        }
        struct Clear;
        impl Drop for Clear {
            fn drop(&mut self) { unsafe { td_io_kick(None, std::ptr::null_mut()); } }
        }
        unsafe { td_io_kick(Some(kick),std::ptr::from_mut(self).cast()); }
        let _guard=Clear;
        status(db,ffi::SQLITE_CHECKPOINT_PASSIVE)
    }

    fn submit_to(&mut self, end:u64) -> bool {
        if end<=self.sent {return true;}
        let bytes=end-self.sent;
        if unsafe { libc::sync_file_range(self.file.as_raw_fd(), self.sent as i64,
                bytes as i64,libc::SYNC_FILE_RANGE_WRITE) } != 0 {
            self.errors+=1;
            return false;
        }
        self.submitted+=bytes;
        self.sent=end;
        true
    }

    fn evict_prefix(&mut self) {
        use std::os::unix::fs::FileExt;
        let Some(prefix)=&self.prefix else {return};
        let grant=prefix.swap(0,Ordering::AcqRel);
        let (log,back)=(grant>>32,grant as u32 as u64);
        if back==0 || back>=log || (self.last as u32 as u64)<log {return;}
        // Detect a reset even if a large first commit passed the old end.
        // Salts only reset our advisory offsets, never grant permission.
        let mut salt=[0u8;8];
        if self.file.read_exact_at(&mut salt,16).is_err() {self.errors+=1;return;}
        if self.salt.replace(salt).is_some_and(|prev|prev!=salt) {
            self.sent=0;
            self.dropped=0;
        }
        let end=(32+back*self.stride)/self.unit*self.unit;
        if end<=self.dropped || !self.submit_to(end) {return;}
        let from=self.dropped as i64;
        let len=(end-self.dropped) as i64;
        let fd=self.file.as_raw_fd();
        // Separate advisory fd. Never replace or suppress SQLite's sync.
        if unsafe { libc::sync_file_range(fd,from,len,libc::SYNC_FILE_RANGE_WAIT_BEFORE) } != 0
            || unsafe { libc::posix_fadvise(fd,from,len,libc::POSIX_FADV_DONTNEED) } != 0 {
            self.errors+=1;
            return;
        }
        self.dropped=end;
        eprintln!("ADVICE 0 {len} 0");
    }

    fn poll(&mut self) -> u64 {
        let mark = self.mark.load(Ordering::Acquire);
        if mark != self.last && mark as u32 <= self.last as u32 {
            self.sent = 0;
            self.dropped = 0;
        }
        self.last = mark;
        let end = (32 + (mark as u32 as u64)*self.stride)/self.unit*self.unit;
        if end.saturating_sub(self.sent) >= 2 << 20 {
            self.submit_to(end);
        }
        mark
    }

    pub fn wait(&mut self, rx: &std::sync::mpsc::Receiver<()>) -> bool {
        loop {
            let event = rx.recv_timeout(Duration::from_millis(25));
            self.poll();
            // Consume the grant before starting the next copy even when
            // the writer scheduled another one immediately.
            self.evict_prefix();
            match event {
                Ok(()) => return true,
                Err(std::sync::mpsc::RecvTimeoutError::Disconnected) => return false,
                _ => (),
            }
        }
    }

    pub fn copied(&mut self, log: i64, copied: i64) {
        let before = self.last;
        let after = self.poll();
        // DONTNEED is advisory only. Align inward to whole kernel pages.
        // Skip a possible reset rather than using an old full copy's offset.
        let mut bytes = 0;
        if self.prefix.is_none() && copied > 0 && log <= (after as u32) as i64 && (log != copied || before == after) {
            let end = (32 + copied as u64*self.stride)/self.unit*self.unit;
            if end > self.dropped {
                let len = end - self.dropped;
                let rc = unsafe { libc::posix_fadvise(self.file.as_raw_fd(), self.dropped as i64,
                                                len as i64, libc::POSIX_FADV_DONTNEED) };
                if rc == 0 { bytes = len; } else { self.errors += 1; }
                self.dropped = end;
            }
        }
        eprintln!("ADVICE {} {bytes} {}", self.submitted, self.errors);
        self.submitted = 0;
        self.errors = 0;
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn backlog_copy_resumes_on_drain_time_frame_or_disk_limit() {
        let t = Instant::now();
        for (delay,frames,backlog) in [(1, 12000, false), (4000, 13000, true), (2, COPY_LIMIT, true)] {
            let mark = Arc::new(AtomicU64::new(12000));
            let mut plan = Plan::new(mark.clone(), 100_000);
            plan.prefix = Some(Arc::new(AtomicU64::new(0)));
            assert_eq!(plan.schedule(t,false,None,true).unwrap(), (false,false));
            assert!(!plan.unchanged());
            mark.store(u64::from(frames), Ordering::Release);
            assert_eq!(plan.schedule(t+Duration::from_millis(delay),false,None,backlog).unwrap(), (true,false));
            assert!(plan.postponed.is_none());
            assert_eq!(plan.schedule(t+Duration::from_secs(5),true,None,true).unwrap(), (false,false));
        }
        let mark = Arc::new(AtomicU64::new(12_000));
        let mut plan = Plan::new(mark.clone(), 20_000);
        plan.prefix = Some(Arc::new(AtomicU64::new(0)));
        assert_eq!(plan.schedule(t,false,None,true).unwrap(), (false,false));
        mark.store(20_000, Ordering::Release);
        assert_eq!(plan.schedule(t,false,None,true).unwrap(), (true,false));
        mark.store(25_000, Ordering::Release);
        assert_eq!(plan.schedule(t,false,None,true).unwrap(), (true,true));
    }

    #[test]
    fn pipelined_threshold_uses_backfill_credit_and_preserves_hard_stop() {
        let mark=Arc::new(AtomicU64::new(12_999));
        let mut p=Plan::new(mark.clone(), 100_000);
        p.prefix=Some(Arc::new(AtomicU64::new(0)));
        p.copied=1000;
        let t=Instant::now();
        assert_eq!(p.tick(t,false,None).unwrap(), (false,false));
        mark.store(13_000, Ordering::Release);
        assert_eq!(p.tick(t,false,None).unwrap(), (true,false));
        mark.store(125_000, Ordering::Release);
        assert_eq!(p.tick(t,true,None).unwrap(), (false,true));
    }

    #[test]
    fn frame_credit_partial_stale_reset_and_hard_guard() {
        let mark = Arc::new(AtomicU64::new(8000));
        let mut p = Plan::new(mark.clone(), 20000);
        let t = Instant::now();
        assert_eq!(p.tick(t,false,None).unwrap(), (true,false));
        mark.store((1<<32)+9000, Ordering::Release);
        assert_eq!(p.tick(t,false,Some((8000,7000,1))).unwrap(), (false,false));
        mark.store((2<<32)+15000, Ordering::Release);
        assert_eq!(p.tick(t,false,None).unwrap(), (true,false));
        mark.store((3<<32)+15000, Ordering::Release);
        assert_eq!(p.tick(t,false,Some((15000,15000,1))).unwrap(), (true,false));
        mark.store((4<<32)+20000, Ordering::Release);
        assert_eq!(p.tick(t,false,Some((20000,19000,1))).unwrap(), (true,true));
        assert_eq!(p.tick(t+Duration::from_millis(1501),true,None).unwrap(), (false,false));
        mark.store((5<<32)+26000, Ordering::Release);
        assert_eq!(p.tick(t+Duration::from_millis(1510),true,None).unwrap(), (false,true));
        // The outstanding pass began at 20k, so even equal counters must
        // be verified with a fresh pass under the hold.
        assert_eq!(p.tick(t+Duration::from_secs(2),false,Some((26000,26000,1))).unwrap(), (true,true));
        assert_eq!(p.tick(t+Duration::from_secs(2),false,Some((26000,26000,1))).unwrap(), (false,false));
        mark.store((6<<32)+1, Ordering::Release);
        assert_eq!(p.tick(t+Duration::from_secs(2),false,None).unwrap(), (false,false));
        assert_eq!(p.copied,0);
    }

    #[test]
    fn hook_live_commit_rollback_writeback_and_reopen() {
        let path = format!("/tmp/test-wal-{}.db",std::process::id());
        let db = Connection::open(&path).unwrap();
        db.execute_batch("PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0; CREATE TABLE x(v);").unwrap();
        let (p, mut io) = Plan::install(&db, &path, true, true).unwrap();
        db.execute_batch("BEGIN; INSERT INTO x VALUES (0); ROLLBACK;").unwrap();
        assert_eq!(p.mark.load(Ordering::Acquire), 0);
        db.execute_batch("INSERT INTO x VALUES (zeroblob(3145728));").unwrap();
        let io = io.as_mut().unwrap();
        assert_eq!(io.poll() >> 32, 1);
        assert!(io.submitted >= 2 << 20);
        let (log, back) = super::super::checkpoint(&db).unwrap();
        io.copied(log, back);
        assert_eq!(io.errors,0);
        assert!(io.dropped>0);
        db.execute_batch("INSERT INTO x VALUES (2)").unwrap();
        assert_eq!(io.poll() >> 32, 2);
        assert_eq!(io.dropped,0);
        drop(db);
        let reopened = Connection::open(&path).unwrap();
        assert_eq!(reopened.query_row("SELECT count(*) FROM x",[],|r|r.get::<_,i64>(0)).unwrap(),2);
        drop(reopened);
        std::fs::remove_file(path).unwrap();
    }
}

#[cfg(test)]
mod io_tests {
    use super::*;
    use std::process::Command;

    fn scratch(suffix: &str) -> String {
        format!("/tmp/td-io-{}-{suffix}.db", std::process::id())
    }

    fn open(path:&str) -> Connection {
        let c=open_stock(path).unwrap();
        c.execute_batch("PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;
            PRAGMA wal_autocheckpoint=0; PRAGMA cache_size=-12288;").unwrap();
        assert!(enable_io(&c,false));
        c
    }

    #[test]
    fn stock_version_and_small_page_passthrough() {
        let path = scratch("stock");
        let db = open_stock(&path).unwrap();
        let id: String = db.query_row("SELECT sqlite_source_id()", [], |r| r.get(0)).unwrap();
        assert_eq!(id, "2026-10-16 14:45:20 555e07ef33f69a0957d24d8e555b702464a131d6f1607f4c3c1e4551e8e6ca76");
        db.execute_batch("PRAGMA page_size=512; PRAGMA journal_mode=WAL;
                          PRAGMA synchronous=NORMAL; CREATE TABLE t(x);").unwrap();
        counters();
        let tx = db.unchecked_transaction().unwrap();
        tx.execute_batch("INSERT INTO t VALUES(zeroblob(131072))").unwrap();
        commit(tx).unwrap();
        assert_eq!(counters()[0],0);
        let reader = Connection::open(&path).unwrap();
        assert_eq!(reader.query_row("SELECT length(x) FROM t",[],|r|r.get::<_,usize>(0)).unwrap(),131072);
        drop((reader,db));
        std::fs::remove_file(path).unwrap();
    }

    #[test]
    fn pipeline_advises_only_a_verified_partial_prefix_before_reset() {
        let path=scratch("prefix");
        let db=open(&path);
        let worker=open(&path);
        db.execute_batch("CREATE TABLE t(v BLOB);").unwrap();
        let (mut plan,wb)=Plan::install(&db,&path,true,true).unwrap();
        let mut io=wb.unwrap();
        plan.pipeline(&mut io);
        db.execute_batch("INSERT INTO t VALUES(zeroblob(4194304))").unwrap();
        let reader=open(&path);
        reader.execute_batch("BEGIN; SELECT * FROM t LIMIT 1;").unwrap();
        db.execute_batch("INSERT INTO t VALUES(zeroblob(16384))").unwrap();
        let (log,n)=io.checkpoint(&worker).unwrap();
        assert!(n>0 && n<log);
        assert!(io.submitted>=2<<20, "writeback must run inside the copy loop");
        db.execute_batch("INSERT INTO t VALUES(zeroblob(4096))").unwrap();
        let result=plan.reconcile(&db,(log,n,10)).unwrap();
        assert!(result.0>log && result.1==n);
        plan.tick(Instant::now(),false,Some(result)).unwrap();
        io.poll();
        io.evict_prefix();
        let expected=(32+n as u64*io.stride)/io.unit*io.unit;
        assert_eq!((io.dropped,io.errors),(expected,0));
        io.evict_prefix();
        assert_eq!(io.dropped,expected);
        reader.execute_batch("COMMIT").unwrap();
        let (log,n)=io.checkpoint(&worker).unwrap();
        assert_eq!(log,n);
        let result=plan.reconcile(&db,(log,n,10)).unwrap();
        plan.tick(Instant::now(),false,Some(result)).unwrap();
        assert_eq!(plan.prefix.as_ref().unwrap().load(Ordering::Acquire),0);
        db.execute_batch("INSERT INTO t VALUES(zeroblob(42))").unwrap();
        io.poll();
        io.evict_prefix();
        assert_eq!(io.dropped,0);
        drop((io,reader,worker,db));
        let reopen=open(&path);
        assert_eq!(reopen.query_row("SELECT count(*) FROM t",[],|r|r.get::<_,usize>(0)).unwrap(),4);
        assert_eq!(reopen.query_row("PRAGMA integrity_check",[],|r|r.get::<_,String>(0)).unwrap(),"ok");
        drop(reopen);
        std::fs::remove_file(path).unwrap();
    }

    #[test]
    fn grouped_writes_survive_partial_checkpoint_reset_and_rollback() {
        let path=scratch("copy");
        let db=open(&path);
        let worker=open(&path);
        db.execute_batch("CREATE TABLE t(id INTEGER PRIMARY KEY,v BLOB);").unwrap();
        let (mut plan,_)=Plan::install(&db,&path,true,true).unwrap();
        counters();
        let tx=db.unchecked_transaction().unwrap();
        tx.execute_batch("INSERT INTO t VALUES(1,zeroblob(4194304))").unwrap();
        commit(tx).unwrap();
        let io=counters();
        assert!(io[0]>=1024 && io[1]<io[0]/10);
        let reader=open(&path);
        reader.execute_batch("BEGIN;").unwrap();
        let count=|c:&Connection| c.query_row("SELECT count(*) FROM t",[],|r|r.get::<_,usize>(0)).unwrap();
        assert_eq!(count(&reader),1);
        db.execute_batch("INSERT INTO t VALUES(2,zeroblob(1048576));").unwrap();
        let (log,n)=status(&worker,ffi::SQLITE_CHECKPOINT_PASSIVE).unwrap();
        assert!(n>0 && n<log);
        assert_eq!(count(&reader),1);
        assert_eq!(count(&db),2);
        let io=counters();
        assert!(io[2]>=1000 && io[3]==io[2] && io[4]>=3);
        assert!(io[5]>0);
        reader.execute_batch("COMMIT").unwrap();
        let start=plan.mark.load(Ordering::Acquire);
        plan.start=start;
        // A later commit arrives while the completion is in transit.
        let (log,n)=status(&worker,ffi::SQLITE_CHECKPOINT_PASSIVE).unwrap();
        assert_eq!(log,n);
        db.execute_batch("INSERT INTO t VALUES(3,zeroblob(64));").unwrap();
        let fresh=plan.reconcile(&db,(log,n,10)).unwrap();
        assert!(fresh.0<log && fresh.1==0);
        assert_eq!(plan.tick(Instant::now(),false,Some(fresh)).unwrap(),(false,false));
        // A long WAL with real progress must not prompt a redundant pass.
        db.execute_batch("BEGIN; INSERT INTO t VALUES(4,zeroblob(34603008)); COMMIT;").unwrap();
        assert_eq!(plan.tick(Instant::now(),false,None).unwrap(),(true,false));
        reader.execute_batch("BEGIN").unwrap();
        assert_eq!(count(&reader),4);
        db.execute_batch("INSERT INTO t VALUES(5,zeroblob(1000));").unwrap();
        let (log,n)=status(&worker,ffi::SQLITE_CHECKPOINT_PASSIVE).unwrap();
        let progress=plan.reconcile(&db,(log,n,10)).unwrap();
        assert!(progress.1>=8000 && progress.1<progress.0);
        assert_eq!(plan.tick(Instant::now(),false,Some(progress)).unwrap(),(false,false));
        reader.execute_batch("COMMIT").unwrap();
        db.execute_batch("PRAGMA cache_size=8; BEGIN; UPDATE t SET v=zeroblob(8192); ROLLBACK;").unwrap();
        drop((reader,worker,db));
        let check=Connection::open(&path).unwrap();
        assert_eq!(check.query_row("PRAGMA integrity_check",[],|r|r.get::<_,String>(0)).unwrap(),"ok");
        assert_eq!(check.query_row("SELECT length(v) FROM t WHERE id=4",[],|r|r.get::<_,usize>(0)).unwrap(),34603008);
        assert_eq!(count(&check),5);
        drop(check);
        std::fs::remove_file(path).unwrap();
    }

    #[test]
    fn recover_after_abrupt_exit_or_short_write() {
        if let Ok(path)=std::env::var("TD_IO_TEST_CHILD") {
            let db=open(&path);
            db.execute_batch("PRAGMA synchronous=FULL; CREATE TABLE t(x);
                INSERT INTO t VALUES(zeroblob(1048576));").unwrap();
            let fault=std::env::var("TD_IO_FAULT").unwrap();
            if fault=="crash" {
                db.execute_batch("BEGIN; INSERT INTO t VALUES(zeroblob(16384))").unwrap();
            } else {
                // In this disposable child only, force either a short WAL
                // write or a short main-file checkpoint without a fake VFS.
                let wal_len=std::fs::metadata(format!("{path}-wal")).unwrap().len();
                let limit=if fault=="db" { 9000 } else { wal_len+9000 };
                unsafe {
                    libc::signal(libc::SIGXFSZ,libc::SIG_IGN);
                    let size=libc::rlimit{rlim_cur:limit,rlim_max:limit};
                    assert_eq!(libc::setrlimit(libc::RLIMIT_FSIZE,&size),0);
                }
                if fault=="db" {
                    assert!(status(&db,ffi::SQLITE_CHECKPOINT_PASSIVE).is_err());
                } else if fault=="grouped" {
                    db.execute_batch("PRAGMA synchronous=NORMAL").unwrap();
                    let tx=db.unchecked_transaction().unwrap();
                    tx.execute_batch("INSERT INTO t VALUES(zeroblob(262144))").unwrap();
                    assert!(commit(tx).is_err());
                    let io=counters();
                    assert!(io[0]>1 && io[1]>0);
                } else {
                    assert!(db.execute_batch("INSERT INTO t VALUES(zeroblob(262144))").is_err());
                }
            }
            // No sqlite3_close or destructor, as for a killed server.
            std::process::exit(42);
        }
        for kind in ["crash","wal","db","grouped"] {
            let path=scratch(kind);
            let result=Command::new(std::env::current_exe().unwrap())
                .args(["--exact","store::wal::io_tests::recover_after_abrupt_exit_or_short_write","--nocapture"])
                .env("TD_IO_TEST_CHILD",&path).env("TD_IO_FAULT",kind).output().unwrap();
            assert_eq!(result.status.code(),Some(42),"{kind} {:?}",result);
            let db=Connection::open(&path).unwrap();
            assert_eq!(db.query_row("PRAGMA integrity_check",[],|r|r.get::<_,String>(0)).unwrap(),"ok");
            assert_eq!(db.query_row("SELECT sum(length(x)) FROM t",[],|r|r.get::<_,i64>(0)).unwrap(),1048576);
            drop(db);
            std::fs::remove_file(path).unwrap();
        }
    }
}
