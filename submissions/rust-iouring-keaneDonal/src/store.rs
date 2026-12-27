//! Single SQLite writer. Each request reads the live database within its snapshot.
use crate::api::Job;
use rusqlite::{Connection, Result, Row, TransactionBehavior};
#[cfg(test)]
use rusqlite::params;
use std::io::Write;
use std::sync::mpsc::{sync_channel, Receiver, SyncSender};
use std::time::Instant;
#[path = "feed.rs"]
mod feed;
#[path = "wal.rs"]
mod wal;
use feed::Reader;
#[cfg(feature = "cursor")]
#[path = "cursor.rs"]
mod cursor;

pub struct Reply {
    pub data: Vec<u8>,
    pub offset: usize,
}

const SPACE: usize = 128;

// Only drained sends reach this per-thread free list. Keep a small number
// of ordinary buffers and discard exceptional or deeply queued responses.
thread_local! {
    static BUFFERS: std::cell::RefCell<[Vec<Vec<u8>>;3]> =
        const { std::cell::RefCell::new([Vec::new(),Vec::new(),Vec::new()]) };
}
fn pool_class(size: usize) -> usize {
    if size<=512 { 0 } else if size<=1024 { 1 } else { 2 }
}
pub fn recycle(mut data: Vec<u8>) {
    let cap=data.capacity();
    if cap>8192 { return; }
    data.clear();
    BUFFERS.with_borrow_mut(|b| {
        let queue=&mut b[pool_class(cap)];
        // A single large dispatch can fill both the feed and item pools.
        // Keep at most 256 of each class, with 8 KiB as the per-buffer cap.
        if queue.len()<256 { queue.push(data); }
    });
}
fn body(cap: usize) -> Vec<u8> {
    let size=SPACE+cap;
    let mut bytes=BUFFERS.with_borrow_mut(|b| b[pool_class(size)].pop()).unwrap_or_default();
    if bytes.capacity()<size { bytes.reserve_exact(size); }
    bytes.resize(SPACE, 0);
    bytes
}

impl Reply {
    fn new(status: u16, mut bytes: Vec<u8>, close: bool) -> Self {
        if status==200 && !close {
            const PREFIX:&[u8]=b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ";
            let mut size=bytes.len()-SPACE;
            let mut pos=SPACE-4;
            bytes[pos..SPACE].copy_from_slice(b"\r\n\r\n");
            loop {
                pos-=1;
                bytes[pos]=b'0'+(size%10) as u8;
                size/=10;
                if size==0 {break}
            }
            let offset=pos-PREFIX.len();
            bytes[offset..pos].copy_from_slice(PREFIX);
            return Reply{data:bytes,offset};
        }
        let line = match status {
            200 => "200 OK",
            201 => "201 Created",
            400 => "400 Bad Request",
            401 => "401 Unauthorized",
            404 => "404 Not Found",
            503 => "503 Service Unavailable",
            _ => "500 Internal Server Error",
        };
        let mut header = [0; SPACE];
        let mut out = header.as_mut_slice();
        let connection = if close { "Connection: close\r\n" } else { "" };
        write!(out, "HTTP/1.1 {line}\r\nContent-Type: application/json\r\nContent-Length: {}\r\n{connection}\r\n",
               bytes.len()-SPACE).unwrap();
        let offset = out.len();
        bytes[offset..SPACE].copy_from_slice(&header[..SPACE - offset]);
        Reply {
            data: bytes,
            offset,
        }
    }

    pub fn error(code: u16, message: &'static str, close: bool) -> Self {
        let mut bytes = body(70);
        write!(bytes, "{{\"error\":\"{message}\"}}").unwrap();
        Self::new(code, bytes, close)
    }

    pub fn failure(close: bool) -> Self {
        Self::error(500, "internal server error", close)
    }
}

// Optional serializer for the three already validated UTF-8 fields of a post.
// The build keeps the original post writer as post_serde for unusual strings.
#[inline(always)]
fn special_word(word: u64) -> bool {
    const ONES: u64 = 0x0101_0101_0101_0101;
    const HIGH: u64 = ONES * 128;
    let quote = word ^ (ONES * b'"' as u64);
    let slash = word ^ (ONES * b'\\' as u64);
    // A byte less than 32 borrows into its high bit. XOR turns each
    // delimiter into zero, so subtracting one also marks those bytes.
    ((word.wrapping_sub(32 * ONES) & !word)
        | (quote.wrapping_sub(ONES) & !quote)
        | (slash.wrapping_sub(ONES) & !slash)) & HIGH != 0
}

#[inline]
fn needs_escape(text: &str) -> bool {
    let bytes = text.as_bytes();
    if bytes.len() < 8 {
        return bytes.iter().any(|&b| b < 32 || b == b'"' || b == b'\\');
    }
    let last = bytes.len() - 8;
    let mut at = 0;
    while at < last {
        if special_word(u64::from_ne_bytes(bytes[at..at + 8].try_into().unwrap())) {
            return true;
        }
        at += 8;
    }
    // Overlap the preceding word for a non-aligned tail. No overread.
    special_word(u64::from_ne_bytes(bytes[last..].try_into().unwrap()))
}

#[inline]
fn post(bytes: &mut Vec<u8>, id: i64, text: &str, time: &str, user: &str, likes: i64) {
    post_fast(bytes, id, text, time, user, likes);
}

#[inline]
fn post_fast(bytes: &mut Vec<u8>, id: i64, text: &str, time: &str, user: &str, likes: i64) {
    if needs_escape(text) || needs_escape(time) || needs_escape(user) {
        return post_serde(bytes, id, text, time, user, likes);
    }
    bytes.extend_from_slice(b"{\"id\":");
    serde_json::to_writer(&mut *bytes, &id).unwrap();
    bytes.extend_from_slice(b",\"body\":\"");
    bytes.extend_from_slice(text.as_bytes());
    bytes.extend_from_slice(b"\",\"created_at\":\"");
    bytes.extend_from_slice(time.as_bytes());
    bytes.extend_from_slice(b"\",\"author\":\"");
    bytes.extend_from_slice(user.as_bytes());
    bytes.extend_from_slice(b"\",\"like_count\":");
    if (0..10).contains(&likes) {
        bytes.push(b'0' + likes as u8);
    } else {
        serde_json::to_writer(&mut *bytes, &likes).unwrap();
    }
    bytes.push(b'}');
}

#[cfg(test)]
mod fast_json_tests {
    use super::*;

    fn compare(id: i64, text: &str, time: &str, author: &str, likes: i64) {
        let mut actual = vec![b'x'];
        let mut expected = actual.clone();
        post(&mut actual, id, text, time, author, likes);
        post_serde(&mut expected, id, text, time, author, likes);
        assert_eq!(actual, expected);
    }

    #[test]
    fn fast_json_matches_serde_for_ascii_at_every_word_position() {
        for n in 1..=25 {
            for pos in 0..n {
                for ch in 0..=127 {
                    let mut data = vec![b'x'; n];
                    data[pos] = ch;
                    let field = std::str::from_utf8(&data).unwrap();
                    assert_eq!(needs_escape(field), ch < 32 || ch == b'"' || ch == b'\\');
                    compare(42, field, "2026-03-01T10:00:00.001Z", "ann", 0);
                }
            }
        }
    }

    #[test]
    fn fast_json_handles_extremes_and_escapes_in_all_fields() {
        for id in [i64::MIN, -1, 0, 9, 10, 1234567, i64::MAX] {
            compare(id, "", "", "", id);
            compare(id, &"🦀".repeat(500), "東京", "Ånne☕", id);
            compare(id, "🐟\u{1f}tail", "t", "ok", id);
            compare(id, "abc", "\n\r\t", "joe", id);
            compare(id, "abc", "t", "abcde\\\"f\0", id);
        }
    }
}


fn post_serde(bytes: &mut Vec<u8>, id: i64, text: &str, time: &str, user: &str, likes: i64) {
    write!(bytes, "{{\"id\":{id},\"body\":").unwrap();
    serde_json::to_writer(&mut *bytes, text).unwrap();
    bytes.extend_from_slice(b",\"created_at\":");
    serde_json::to_writer(&mut *bytes, time).unwrap();
    bytes.extend_from_slice(b",\"author\":");
    serde_json::to_writer(&mut *bytes, user).unwrap();
    write!(bytes, ",\"like_count\":{likes}}}").unwrap();
}

fn field<'a>(row: &'a Row<'_>, i: usize) -> Result<&'a str> {
    row.get_ref(i)?.as_str().map_err(|e| {
        rusqlite::Error::FromSqlConversionFailure(i, rusqlite::types::Type::Text, Box::new(e))
    })
}

const FEED: &str = "SELECT p.id,p.body,p.created_at,u.username,
        (SELECT COUNT(*) FROM likes WHERE post_id=p.id)
        FROM posts AS p JOIN users AS u ON p.user_id=u.id
        ORDER BY p.created_at DESC,p.id DESC LIMIT 20";

// Read the posts table backwards. The two independent scalar subqueries use
// the existing covering indexes once per statement. A NULL maximum means
// there are no likes. Every id at or below the maximum gets an exact count.
const TAIL: &str = "SELECT p.id,p.body,p.created_at,u.username,
        CASE WHEN p.id <= (SELECT MAX(post_id) FROM likes)
             THEN (SELECT COUNT(*) FROM likes WHERE post_id=p.id) ELSE 0 END,
        (SELECT id FROM posts ORDER BY created_at DESC,id DESC LIMIT 1 OFFSET 19)
        FROM posts AS p CROSS JOIN users AS u ON u.id=p.user_id
        ORDER BY p.id DESC LIMIT 20";

// The ID scan is already in tie-break order. Verify descending timestamps
// and check the last row against rank 20 in the time index. If the test
// passes, all 19 preceding distinct rows must be exactly the ones above it.
// For shorter feeds the scan has already visited every matching row.
type Fields<'a> = (i64, &'a str, &'a str, &'a str, i64, Option<i64>);
fn fields<'r>(row: &'r rusqlite::Row<'_>) -> Option<Fields<'r>> {
    use rusqlite::types::ValueRef;
    if row.as_ref().column_count() != 6 { return None; }
    let rank = match row.get_ref(5).ok()? {
        ValueRef::Null => None,
        ValueRef::Integer(n) => Some(n),
        _ => return None,
    };
    Some((row.get_ref(0).ok()?.as_i64().ok()?,
          row.get_ref(1).ok()?.as_str().ok()?,
          row.get_ref(2).ok()?.as_str().ok()?,
          row.get_ref(3).ok()?.as_str().ok()?,
          row.get_ref(4).ok()?.as_i64().ok()?, rank))
}

fn latest(db: &Connection) -> Result<Option<Vec<u8>>> {
    let mut stmt = db.prepare_cached(TAIL)?;
    let mut scan = stmt.query([])?;
    let mut output = body(5000);
    output.extend_from_slice(b"{\"posts\":[");
    let mut previous = [u8::MAX; 24];
    let mut count = 0;
    while let Some(row) = scan.next()? {
        let Some((key, text, time, user, likes, rank)) = fields(row) else {
            return Ok(None);
        };
        if time.len() != previous.len() || time.as_bytes() > previous.as_slice() {
            return Ok(None);
        }
        previous.copy_from_slice(time.as_bytes());
        count += 1;
        if count == 20 && rank != Some(key) {
            return Ok(None);
        }
        if count > 1 {
            output.push(b',');
        }
        post(&mut output, key, text, time, user, likes);
    }
    output.extend_from_slice(b"]}");
    Ok(Some(output))
}

fn select(db: &Connection, id: Option<i64>, close: bool, reader: Reader) -> Result<Reply> {
    if id.is_none() {
        if let Some(page) = reader.page(db)? {
            return Ok(Reply::new(200, page, close));
        }
    }
    const ITEM: &str = "SELECT p.id,p.body,p.created_at,u.username,
        (SELECT COUNT(*) FROM likes WHERE post_id=p.id)
        FROM posts AS p JOIN users AS u ON p.user_id=u.id WHERE p.id=?1";
    let mut stmt = db.prepare_cached(if id.is_some() { ITEM } else { FEED })?;
    let mut rows = if let Some(key) = id {
        stmt.query([key])?
    } else {
        stmt.query([])?
    };
    let mut output = body(if id.is_some() { 320 } else { 5000 });
    output.extend_from_slice(if id.is_some() {
        b"{\"post\":"
    } else {
        b"{\"posts\":["
    });
    let mut first = true;
    while let Some(row) = rows.next()? {
        if !first {
            output.push(b',');
        }
        first = false;
        post(
            &mut output,
            row.get(0)?,
            field(row, 1)?,
            field(row, 2)?,
            field(row, 3)?,
            row.get(4)?,
        );
    }
    if id.is_none() {
        output.push(b']');
    } else if first {
        return Ok(Reply::error(404, "post not found", close));
    }
    output.push(b'}');
    Ok(Reply::new(200, output, close))
}

// Keep bindings and preparation local to a single transaction. SQLite
// supplies the same UTC format as the schema default. IDs break time ties.
struct Mutations<'db> {
    db: &'db Connection,
    stamp: String,
    create: rusqlite::CachedStatement<'db>,
    like: rusqlite::CachedStatement<'db>,
}

impl<'db> Mutations<'db> {
    fn new(db: &'db Connection) -> Result<Self> {
        let stamp: String = db.prepare_cached("SELECT strftime('%Y-%m-%dT%H:%M:%fZ','now')")?
            .query_row([], |r| r.get(0))?;
        let mut create = db.prepare_cached(
            "INSERT INTO posts(user_id,body,created_at) VALUES(?1,?2,?3)")?;
        let mut like = db.prepare_cached(
            "INSERT INTO likes(user_id,post_id,created_at) VALUES(?1,?2,?3)
             ON CONFLICT(user_id,post_id) DO NOTHING")?;
        // SQLite retains bindings across statement resets. Bind the shared
        // transaction timestamp once, then replace both row-specific values
        // before every execution, including after a constraint failure.
        create.raw_bind_parameter(3, &stamp)?;
        like.raw_bind_parameter(3, &stamp)?;
        Ok(Self { db, stamp, create, like })
    }

    fn apply(&mut self, job: &Job, close: bool) -> Result<Reply> {
        match job {
            Job::Create(uid, username, text) => {
                self.create.raw_bind_parameter(1, uid)?;
                self.create.raw_bind_parameter(2, text)?;
                self.create.raw_execute()?;
                let id = self.db.last_insert_rowid();
                let mut out = body(128 + text.len() + username.len());
                out.extend_from_slice(b"{\"post\":");
                post(&mut out, id, text, &self.stamp, username, 0);
                out.push(b'}');
                Ok(Reply::new(201, out, close))
            }
            Job::Like(uid, id) => {
                // Both foreign keys are immediate. Let SQLite check once.
                // A missing post aborts just this statement. Other constraint
                // errors must still roll back the entire batch.
                self.like.raw_bind_parameter(1, uid)?;
                self.like.raw_bind_parameter(2, id)?;
                let count = match self.like.raw_execute() {
                    Ok(n) => n,
                    Err(e) if matches!(&e, rusqlite::Error::SqliteFailure(code, _)
                        if code.extended_code == rusqlite::ffi::SQLITE_CONSTRAINT_FOREIGNKEY)
                        && !self.db.is_autocommit()
                        && !self.db.prepare_cached("SELECT 1 FROM posts WHERE id=?1")?.exists([id])? =>
                    {
                        return Ok(Reply::error(404, "post not found", close));
                    }
                    Err(e) => return Err(e),
                };
                let mut out = body(80);
                write!(out, "{{\"liked\":true,\"already_liked\":{},\"post_id\":{id}}}", count == 0)
                    .unwrap();
                Ok(Reply::new(if count == 0 { 200 } else { 201 }, out, close))
            }
            _ => unreachable!("read in transaction queue"),
        }
    }
}

pub struct Store {
    #[cfg(feature = "cursor")]
    use_cursors: bool,
    #[cfg(feature = "cursor")]
    group: bool,
    db: Connection,
    plan: Option<wal::Plan>,
    pub separate: bool,
    integrated: bool,
    reader: Reader,
    boot: Instant,
    checkpoints: SyncSender<()>,
    copied: Receiver<(i64, i64, u128)>,
    since_checkpoint: usize,
    checkpoint_interval: usize,
    asynchronous: bool,
    drain_first: bool,
    paced: bool,
    pending: Pending,
}

pub struct ReadPass<'a> {
    store: &'a Store,
    lazy:bool,
    opened:bool,
    #[cfg(feature = "cursor")]
    unopened: bool,
    #[cfg(feature = "cursor")]
    batch: Option<cursor::Batch<'a>>,
    #[cfg(feature = "cursor")]
    hits: usize,
}

// Telemetry is consumed only between passes. Publish both counters once
// even on an early return or a mid-pass fallback to SQL.
#[cfg(feature = "cursor")]
impl Drop for ReadPass<'_> {
    fn drop(&mut self) {
        if self.hits>0 {
            GROUP_OK.fetch_add(self.hits, std::sync::atomic::Ordering::Relaxed);
            CURSOR_OK.fetch_add(self.hits, std::sync::atomic::Ordering::Relaxed);
        }
    }
}

impl ReadPass<'_> {
    pub fn defer_snapshot(&mut self) { self.lazy=true; }
    pub fn opened_snapshot(&self)->bool { self.opened }
    pub fn read(&mut self, job: &Job, close: bool) -> Result<Reply> {
        if self.lazy && !self.opened && matches!(job, Job::Feed | Job::Item(_)) {
            self.store.snapshot(true)?;
            self.opened=true;
        }
        // Accept and send completions can fill an entire turn. Establish
        // the SQLite snapshot only at the first feed or item read.
        #[cfg(feature = "cursor")]
        if self.unopened && matches!(job, Job::Feed | Job::Item(_)) {
            self.unopened = false;
            // SAFETY: the enclosing deferred transaction lives until the
            // loop drops this pass, before any write or checkpoint handoff.
            self.batch = unsafe { cursor::Batch::open(&self.store.db)? };
        }
        #[cfg(feature = "cursor")]
        if let Some(batch) = self.batch.as_mut() {
            let id = match job {
                Job::Feed => None,
                Job::Item(id) => Some(*id),
                _ => return self.store.read(job, close),
            };
            if let Some(reply) = batch.read(id, close) {
                self.hits+=1;
                return Ok(reply);
            }
            // Close on an unsupported record before falling back to SQL.
            self.batch = None;
            CURSOR_FALLBACK.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
            return select(&self.store.db, id, close, self.store.reader);
        }
        self.store.read(job, close)
    }
}

#[derive(Clone, Copy, PartialEq, Debug)]
enum Pending {
    None,
    Bulk,
    Tail(Instant),
}

impl Store {
    #[cfg(test)]
    pub fn open(path: String) -> Result<Self> {
        Self::configured(path, false, false)
    }

    pub fn configured(path: String, idle: bool, asynchronous: bool) -> Result<Self> {
        let options = if asynchronous { crate::OPTIONS } else { "" };
        let enabled = |key| options.split('-').any(|flag| flag == key);
        let paced = enabled("paced");
        let integrated=enabled("integrated");
        let changes = if integrated { "reads,frames,writeback" } else { "" };
        if rusqlite::version_number() != 3_054_001 {
            return Err(rusqlite::Error::InvalidQuery);
        }
        let change = |name| changes.split(',').any(|c| c == name);
        let separate = change("reads");
        if paced && (idle || !asynchronous || enabled("drain")) {
            return Err(rusqlite::Error::InvalidQuery);
        }
        let db = wal::open_stock(&path)?;
        db.execute_batch(
            "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;
            PRAGMA foreign_keys=ON; PRAGMA wal_autocheckpoint=0;
            PRAGMA cache_size=-49152;",
        )?;
        // The like fast path requires immediate foreign key enforcement.
        if !db.query_row("PRAGMA foreign_keys", [], |row| row.get::<_, bool>(0))? {
            return Err(rusqlite::Error::InvalidQuery);
        }
        // Use the same SQLite page budget in both modes. With mmap disabled,
        // hot pages can retain their parsed headers between author lookups.
        let mmap = 0;
        // In-memory test databases have no mapping and return no PRAGMA row.
        if path != ":memory:" {
            let actual: i64 = db.query_row(&format!("PRAGMA mmap_size={mmap}"), [], |r| r.get(0))?;
            eprintln!("PAGER mmap_size={actual}");
        }
        let reader = Reader::Scalar;
        if integrated {
            // Warm actual pager pages only, in decreasing working-set order.
            // No rows, derived results, tokens or application keys survive.
            db.execute_batch("PRAGMA cache_size=-61440;")?;
            for sql in [
                "SELECT total(user_id + post_id) FROM likes INDEXED BY sqlite_autoindex_likes_1",
                "SELECT count(user_id) FROM posts INDEXED BY posts_user_id_idx",
                "SELECT total(length(created_at)) FROM users NOT INDEXED",
                "SELECT total(length(body)) FROM (SELECT body FROM posts ORDER BY created_at DESC,id DESC LIMIT 200)"
            ] { db.query_row(sql, [], |_| Ok(()))?; }
            if !wal::enable_io(&db,true) { return Err(rusqlite::Error::InvalidQuery); }
        }
        feed::register(&db)?;
        eprintln!("FEED {reader:?} neon={}", cfg!(all(target_arch = "aarch64", target_feature = "neon")));
        let worker = wal::open_stock(&path)?;
        worker.execute_batch("PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;
                              PRAGMA wal_autocheckpoint=0;")?;
        if integrated {
            worker.execute_batch("PRAGMA cache_size=16; PRAGMA mmap_size=0;")?;
        }
        let burst=integrated && enabled("burst");
        let (mut plan, mut advice) = if change("frames") || change("writeback") {
            let (plan, advice) = wal::Plan::install(&db, &path, change("frames"), change("writeback"))
                .map_err(|e| { eprintln!("WAL setup failed {e}"); rusqlite::Error::InvalidQuery })?;
            (Some(plan), advice)
        } else { (None,None) };
        if burst {
            plan.as_mut().unwrap().pipeline(advice.as_mut().unwrap());
        }
        eprintln!("CHANGES {changes} sqlite={}", rusqlite::version());
        let (tx, rx) = sync_channel(1);
        let (done, copied) = sync_channel(1);
        let (started, ready) = sync_channel(1);
        std::thread::spawn(move || {
            // Lower only this worker's scheduling priority.
            let ok = unsafe {
                if idle {
                    let param = libc::sched_param { sched_priority: 0 };
                    libc::sched_setscheduler(0, libc::SCHED_IDLE, &param) == 0
                        && libc::sched_getscheduler(0) == libc::SCHED_IDLE
                } else if integrated {
                    let nice=if burst {16} else {19};
                    libc::sched_getscheduler(0)==libc::SCHED_OTHER && libc::nice(nice)==nice
                        && wal::enable_io(&worker,false)
                } else if paced {
                    // This thread starts at normal priority. Keep it below
                    // the request loop but runnable under sustained load.
                    libc::sched_getscheduler(0) == libc::SCHED_OTHER && libc::nice(10) == 10
                } else {
                    libc::nice(15) >= 15
                }
            };
            if started.send(ok).is_err() || !ok {
                return;
            }
            while match &mut advice { Some(io) => io.wait(&rx), None => rx.recv().is_ok() } {
                let delay=|| std::fs::read_to_string("/proc/thread-self/schedstat").ok()
                    .and_then(|line|line.split_whitespace().nth(1)?.parse::<u64>().ok());
                let wait=if burst {delay()} else {None};
                let cpu = paced.then(crate::netmeter::cpu).transpose();
                let begin = Instant::now();
                let result = if burst { advice.as_mut().unwrap().checkpoint(&worker) }
                             else if integrated { wal::status(&worker,rusqlite::ffi::SQLITE_CHECKPOINT_PASSIVE) }
                             else { checkpoint(&worker) };
                match result {
                    Ok(stats) if stats.0 >= 0 => {
                        let elapsed = begin.elapsed().as_micros();
                        if paced {
                            let (Ok(Some(start)), Ok(end)) = (cpu, crate::netmeter::cpu()) else {
                                eprintln!("checkpoint failed to read thread CPU time");
                                break;
                            };
                            eprintln!("WORKER {elapsed} {}", (end - start) / 1000);
                            if let Some(t)=wait {
                                if let Some(u)=delay() {eprintln!("RUNQUEUE {}",u.saturating_sub(t)/1000);}
                            }
                            if integrated {
                                let [_,_,pages,writes,slices,dropped]=wal::counters();
                                eprintln!("DBIO {pages} {writes} {slices} {dropped}");
                            }
                        }
                        if done.send((stats.0, stats.1, elapsed)).is_err() {
                            break;
                        }
                        if let Some(io) = &mut advice { io.copied(stats.0, stats.1); }
                    }
                    Ok(_) => { eprintln!("checkpoint failed to open WAL"); break; }
                    Err(e) => { eprintln!("checkpoint failed {e}"); break; }
                }
            }
        });
        if ready.recv() != Ok(true) {
            return Err(rusqlite::Error::InvalidQuery);
        }
        if paced && !change("frames") {
            eprintln!("CHECKPOINT nice=10 trigger=4096 reset=drain");
        }
        if integrated { eprintln!("STORAGE td-stock"); }
        if integrated { eprintln!("CHECKPOINT nice={} trigger=12000 reset=natural io=wal-vfs",if burst {16} else {19}); }
        Ok(Self {
            #[cfg(feature = "cursor")]
            use_cursors: enabled("cursor"),
            #[cfg(feature = "cursor")]
            group: enabled("group"),
            db,
            plan,
            separate,
            integrated,
            reader,
            boot: Instant::now(),
            checkpoints: tx,
            copied,
            since_checkpoint: 0,
            checkpoint_interval: 4096,
            asynchronous,
            drain_first: enabled("drain"),
            paced,
            pending: Pending::None,
        })
    }

    // Called outside any read or write transaction. When the bulk copy
    // finishes there can be newer commits. The drain-first experiment
    // holds writes from the worker's first pass, which may then be enough.
    // Reads can still run. The same completion and timeout rules apply.
    #[cfg(test)]
    fn hold_writes(&mut self) -> std::io::Result<bool> {
        self.poll_checkpoint(false)
    }

    pub fn poll_checkpoint(&mut self, backlog: bool) -> std::io::Result<bool> {
        use std::sync::mpsc::TryRecvError;
        if let Some(plan) = self.plan.as_mut().filter(|p| p.enabled()) {
            if self.pending==Pending::None && plan.unchanged() { return Ok(false); }
            let failed = || std::io::Error::other("checkpoint worker unavailable");
            let result = if self.pending == Pending::Bulk {
                match self.copied.try_recv() {
                    Ok(r) => {
                        self.pending = Pending::None;
                        if self.integrated {
                            let [frames,writes,..]=wal::counters();
                            eprintln!("WALIO {frames} {writes}");
                            Some(plan.reconcile(&self.db,r)?)
                        } else { Some(r) }
                    }
                    Err(TryRecvError::Disconnected) => return Err(failed()),
                    Err(TryRecvError::Empty) => None,
                }
            } else { None };
            let (copy, hold) = plan.schedule(Instant::now(), self.pending == Pending::Bulk, result, backlog)?;
            if copy {
                self.checkpoints.try_send(()).map_err(|_| failed())?;
                self.pending = Pending::Bulk;
            }
            return Ok(hold);
        }
        if !self.asynchronous || self.pending == Pending::None {
            return Ok(false);
        }
        let failed = || std::io::Error::other("checkpoint worker unavailable");
        if let Pending::Tail(since) = self.pending {
            if since.elapsed().as_secs() >= 5 {
                return Err(std::io::Error::other("checkpoint failed to drain WAL"));
            }
        }
        match self.copied.try_recv() {
            Err(TryRecvError::Disconnected) => return Err(failed()),
            Err(TryRecvError::Empty) => (),
            Ok((log, copied, us)) => {
                let started = match self.pending {
                    Pending::Bulk => {
                        eprintln!("COPY bulk {log} {copied} {us}");
                        Instant::now()
                    }
                    Pending::Tail(since) => {
                        eprintln!("COPY tail {log} {copied} {us} {}", since.elapsed().as_micros());
                        if log == copied {
                            if self.paced {
                                // The writer is paused for every tail pass. A
                                // complete tail therefore covers even commits
                                // that arrived while the worker was copying.
                                eprintln!("COVERED {}", self.since_checkpoint);
                                self.since_checkpoint = 0;
                            }
                            self.pending = Pending::None;
                            return Ok(false);
                        }
                        since
                    }
                    Pending::None => unreachable!(),
                };
                self.checkpoints.try_send(()).map_err(|_| failed())?;
                self.pending = Pending::Tail(started);
            }
        }
        Ok(matches!(self.pending, Pending::Tail(_)))
    }

    // All reads in this pass have arrived before we open the snapshot.
    // Writes run only after the snapshot is released. Every GET reads the DB.
    pub fn can_reuse_snapshot(&self) -> bool {
        self.pending == Pending::None && self.plan.as_ref().is_none_or(wal::Plan::unchanged)
    }

    pub fn snapshot(&self, begin: bool) -> Result<()> {
        let statement = if begin { "BEGIN DEFERRED" } else { "COMMIT" };
        self.db.prepare_cached(statement)?.execute([])?;
        Ok(())
    }

    /// Ask SQLite to release unused pager memory between transactions.
    /// Pending mutations live outside SQLite until their group is committed.
    pub fn release_idle_pages(&self) {
        if !self.db.is_autocommit() { return; }
        // SAFETY: this thread owns the connection, with no live read pass.
        // SQLite retains dirty and pinned pages. No file or WAL is truncated.
        unsafe {
            rusqlite::ffi::sqlite3_db_release_memory(self.db.handle());
            #[cfg(all(target_os="linux", target_env="gnu"))]
            libc::malloc_trim(0);
        }
    }

    pub fn read_pass(&self, _shared: bool) -> Result<ReadPass<'_>> {
        Ok(ReadPass {
            store: self,
            lazy:false, opened:false,
            #[cfg(feature = "cursor")]
            unopened: _shared && self.use_cursors && self.group,
            #[cfg(feature = "cursor")]
            batch: None,
            #[cfg(feature = "cursor")]
            hits: 0,
        })
    }

    pub fn read(&self, job: &Job, close: bool) -> Result<Reply> {
        #[cfg(feature = "cursor")]
        if self.use_cursors && matches!(job, Job::Feed | Job::Item(_)) {
            let key = if let Job::Item(id) = job { Some(*id) } else { None };
            if let Some(reply) = cursor::read(&self.db, key, close)? {
                CURSOR_OK.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                return Ok(reply);
            }
            CURSOR_FALLBACK.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        }
        match job {
            Job::Feed => select(&self.db, None, close, self.reader),
            Job::Item(id) => select(&self.db, Some(*id), close, self.reader),
            Job::Reject(code, msg) => Ok(Reply::error(*code, msg, close)),
            Job::Health => {
                let mut out = body(96);
                if self
                    .db
                    .query_row("SELECT 1", [], |r| r.get::<_, usize>(0))
                    .is_ok()
                {
                    write!(
                        out,
                        "{{\"status\":\"ok\",\"db\":\"ok\",\"uptime_s\":{}}}",
                        self.boot.elapsed().as_secs()
                    )
                    .unwrap();
                    Ok(Reply::new(200, out, close))
                } else {
                    out.extend_from_slice(
                        br#"{"status":"degraded","db":"unreachable","error":"query failed"}"#,
                    );
                    Ok(Reply::new(503, out, close))
                }
            }
            _ => unreachable!("write outside transaction"),
        }
    }

    // Choose only when a batch is ready to commit. Never reset accumulated
    // work on a policy change. If pressure subsides, the next commit can
    // trigger a copy immediately under the normal threshold.
    pub fn adjust_interval(&mut self, queued: usize) {
        self.checkpoint_interval = if queued >= 8192 { 12_288 } else { 4096 };
    }

    // Drop rolls back the transaction on any error. The caller cannot see
    // individual successes until COMMIT has succeeded for the complete batch.
    pub fn commit<'a>(
        &mut self,
        jobs: impl Iterator<Item = (&'a Job, bool)>,
    ) -> Result<Vec<Reply>> {
        // A passive checkpoint can finish behind the moving writer. Drain
        // the residual frames between transactions so the next writer can
        // rewind the WAL instead of appending to it indefinitely.
        assert!(!matches!(self.pending, Pending::Tail(_)));
        if let Some((log, copied, us)) = (!self.asynchronous).then(|| self.copied.try_recv().ok()).flatten() {
            let begin = Instant::now();
            let (tail, complete) = checkpoint(&self.db)?;
            eprintln!("COPY inline {tail} {complete} {} {us}", begin.elapsed().as_micros());
            eprintln!("WAL {log} {copied} {tail} {complete}");
        }
        let tx = self
            .db
            .transaction_with_behavior(TransactionBehavior::Immediate)?;
        let answers = {
            let mut statements = Mutations::new(&tx)?;
            jobs.map(|(job, close)| statements.apply(job, close))
                .collect::<Result<Vec<_>>>()?
        };
        wal::commit(tx)?;
        if self.plan.as_ref().is_some_and(wal::Plan::enabled) { return Ok(answers); }
        self.since_checkpoint += answers.len();
        if self.since_checkpoint >= self.checkpoint_interval && self.pending == Pending::None {
            // The mutation is already committed. A disconnected worker
            // invalidates this benchmark but must not turn it into a 500.
            match self.checkpoints.try_send(()) {
                Ok(()) => {
                    if self.checkpoint_interval > 4096 {
                        eprintln!("INTERVAL {} {}", self.checkpoint_interval, self.since_checkpoint);
                    }
                    if self.asynchronous {
                        self.pending = if self.drain_first {
                            Pending::Tail(Instant::now())
                        } else {
                            Pending::Bulk
                        };
                    }
                    self.since_checkpoint = 0;
                }
                Err(std::sync::mpsc::TrySendError::Disconnected(_)) => {
                    eprintln!("checkpoint failed: worker disconnected");
                }
                Err(std::sync::mpsc::TrySendError::Full(_)) => (),
            }
        }
        Ok(answers)
    }
}

#[cfg(feature = "cursor")]
pub static CURSOR_OK: std::sync::atomic::AtomicUsize = std::sync::atomic::AtomicUsize::new(0);
#[cfg(feature = "cursor")]
pub static GROUP_OK: std::sync::atomic::AtomicUsize = std::sync::atomic::AtomicUsize::new(0);
#[cfg(feature = "cursor")]
pub static CURSOR_FALLBACK: std::sync::atomic::AtomicUsize = std::sync::atomic::AtomicUsize::new(0);

fn checkpoint(db: &Connection) -> Result<(i64, i64)> {
    db.query_row("PRAGMA wal_checkpoint(PASSIVE)", [], |r| {
        Ok((r.get(1)?, r.get(2)?))
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn keepalive_header_matches_content_length() {
        for n in [0,1,9,10,99,100,999,1000,8192,65536] {
            let mut b=body(n);
            b.resize(SPACE+n,b'!');
            let r=Reply::new(200,b,false);
            let expected=format!("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {n}\r\n\r\n");
            assert_eq!(&r.data[r.offset..SPACE],expected.as_bytes());
            assert_eq!(&r.data[SPACE..],vec![b'!';n]);
            recycle(r.data);
        }
    }

    fn fixture() -> Connection {
        let db = Connection::open_in_memory().unwrap();
        feed::register(&db).unwrap();
        db.execute_batch(include_str!("../schema.sql")).unwrap();
        db.execute_batch("INSERT INTO users(id,username) VALUES(1,'ann'),(2,'josé'),(3,'sam')").unwrap();
        db
    }

    #[test]
    fn drain_first_holds_after_commit_and_retries_partial_copy() {
        let mut store = Store::open(":memory:".into()).unwrap();
        store.db.execute_batch(include_str!("../schema.sql")).unwrap();
        store.db.execute_batch("INSERT INTO users(id,username) VALUES(1,'alex')").unwrap();
        let (send, requests) = sync_channel(1);
        let (completions, receive) = sync_channel(1);
        store.checkpoints = send;
        store.copied = receive;
        store.asynchronous = true;
        store.drain_first = true;
        store.since_checkpoint = 4095;
        let job = Job::Create(1, "alex".into(), "ready".into());
        let replies = store.commit(std::iter::once((&job, false))).unwrap();
        assert_eq!(replies.len(), 1);
        assert!(store.db.is_autocommit());
        requests.try_recv().unwrap();
        assert!(store.hold_writes().unwrap());
        assert!(store.read(&Job::Feed, false).is_ok());
        completions.send((17, 15, 70)).unwrap();
        assert!(store.hold_writes().unwrap());
        requests.try_recv().unwrap();
        completions.send((17, 17, 20)).unwrap();
        assert!(!store.hold_writes().unwrap());
        assert!(requests.try_recv().is_err());
    }

    #[test]
    fn longer_interval_retains_progress_and_reverts_after_backlog() {
        let mut store = Store::open(":memory:".into()).unwrap();
        store.db.execute_batch(include_str!("../schema.sql")).unwrap();
        store.db.execute_batch("INSERT INTO users(id,username) VALUES(1,'alex')").unwrap();
        let (send, requests) = sync_channel(1);
        store.checkpoints = send;
        store.asynchronous = true;
        store.paced = true;
        let job = Job::Create(1, "alex".into(), "test".into());
        store.since_checkpoint = 4095;
        store.adjust_interval(8192);
        store.commit(std::iter::once((&job, false))).unwrap();
        assert_eq!(store.since_checkpoint, 4096);
        assert!(requests.try_recv().is_err());
        store.adjust_interval(8191);
        store.commit(std::iter::once((&job, false))).unwrap();
        requests.try_recv().unwrap();
        assert_eq!(store.pending, Pending::Bulk);
        store.pending = Pending::None;
        store.adjust_interval(9000);
        store.since_checkpoint = 12_286;
        store.commit(std::iter::once((&job, false))).unwrap();
        assert!(requests.try_recv().is_err());
        store.commit(std::iter::once((&job, false))).unwrap();
        requests.try_recv().unwrap();
        assert_eq!(store.since_checkpoint, 0);
    }

    #[test]
    fn paced_counts_only_new_writes_after_a_confirmed_drain() {
        let mut store = Store::open(":memory:".into()).unwrap();
        store.db.execute_batch(include_str!("../schema.sql")).unwrap();
        store.db.execute_batch("INSERT INTO users(id,username) VALUES(1,'alex')").unwrap();
        let (send, requests) = sync_channel(1);
        let (completions, receive) = sync_channel(1);
        store.checkpoints = send;
        store.copied = receive;
        store.asynchronous = true;
        store.paced = true;
        store.pending = Pending::Bulk;
        store.since_checkpoint = 4200;
        completions.send((2800, 2800, 50)).unwrap();
        assert!(store.hold_writes().unwrap());
        requests.try_recv().unwrap();
        assert_eq!(store.since_checkpoint, 4200);
        completions.send((4600, 4500, 30)).unwrap();
        assert!(store.hold_writes().unwrap());
        requests.try_recv().unwrap();
        assert_eq!(store.since_checkpoint, 4200);
        completions.send((4600, 4600, 10)).unwrap();
        assert!(!store.hold_writes().unwrap());
        assert_eq!(store.since_checkpoint, 0);
        let job = Job::Create(1, "alex".into(), "fresh".into());
        store.commit(std::iter::once((&job, false))).unwrap();
        assert_eq!(store.since_checkpoint, 1);
        assert!(requests.try_recv().is_err());
        store.since_checkpoint = 4095;
        store.commit(std::iter::once((&job, false))).unwrap();
        requests.try_recv().unwrap();
        assert_eq!(store.pending, Pending::Bulk);
    }

    #[test]
    fn async_drain_requires_a_fresh_complete_pass() {
        let mut store = Store::open(":memory:".into()).unwrap();
        let (send, requests) = sync_channel(1);
        let (completions, receive) = sync_channel(1);
        store.checkpoints = send;
        store.copied = receive;
        store.pending = Pending::Bulk;
        store.asynchronous = true;
        assert!(!store.hold_writes().unwrap());
        // Even a complete bulk copy may already be stale.
        completions.send((8192, 8192, 50)).unwrap();
        assert!(store.hold_writes().unwrap());
        requests.try_recv().unwrap();
        assert!(store.hold_writes().unwrap());
        assert!(requests.try_recv().is_err());
        completions.send((8300, 8299, 30)).unwrap();
        assert!(store.hold_writes().unwrap());
        requests.try_recv().unwrap();
        completions.send((8300, 8300, 8)).unwrap();
        assert!(!store.hold_writes().unwrap());
        assert_eq!(store.pending, Pending::None);
        store.pending = Pending::Bulk;
        drop(completions);
        assert!(store.hold_writes().is_err());
    }

    #[test]
    fn rowid_search_matches_ordered_keys_across_gaps_and_splits() {
        use rusqlite::OptionalExtension;
        use std::collections::BTreeSet;
        let db = Connection::open_in_memory().unwrap();
        db.execute_batch("PRAGMA page_size=512; CREATE TABLE t(k INTEGER PRIMARY KEY, v TEXT); BEGIN").unwrap();
        let mut keys = BTreeSet::new();
        let mut insert = db.prepare("INSERT INTO t VALUES(?1,printf('%lld',?1))").unwrap();
        // Force splits in non-key order, including negative and extreme ids.
        for i in 0..4096 {
            let x = (i * 1487 % 4096) as i64 - 2048;
            let k = if x < 0 { x * 7 } else { x };
            insert.execute([k]).unwrap();
            keys.insert(k);
        }
        for k in [i64::MIN, i64::MIN+1, i64::MAX-1, i64::MAX] {
            insert.execute([k]).unwrap();
            keys.insert(k);
        }
        db.execute_batch("DELETE FROM t WHERE k BETWEEN -1000 AND 1000 AND k%11=0; COMMIT").unwrap();
        keys.retain(|k| !(-1000..=1000).contains(k) || k%11 != 0);
        let mut exact = db.prepare("SELECT v FROM t WHERE k=?1").unwrap();
        let mut next = db.prepare("SELECT k FROM t WHERE k>=?1 ORDER BY k LIMIT 1").unwrap();
        let mut prev = db.prepare("SELECT k FROM t WHERE k<=?1 ORDER BY k DESC LIMIT 1").unwrap();
        for k in (-14500..=2100).chain([i64::MIN, i64::MIN+1, i64::MIN+2, i64::MAX-2, i64::MAX-1, i64::MAX]) {
            let value: Option<String> = exact.query_row([k], |r| r.get(0)).optional().unwrap();
            let hi: Option<i64> = next.query_row([k], |r| r.get(0)).optional().unwrap();
            let lo: Option<i64> = prev.query_row([k], |r| r.get(0)).optional().unwrap();
            assert_eq!(value, keys.get(&k).map(i64::to_string));
            assert_eq!(hi, keys.range(k..).next().copied());
            assert_eq!(lo, keys.range(..=k).next_back().copied());
        }
        assert_eq!(db.query_row("PRAGMA integrity_check", [], |r| r.get::<_, String>(0)).unwrap(), "ok");
    }

    // Compare the entire wire body to the original time-ordered query.
    fn check_feed(db: &Connection, fast: bool) {
        let mut stmt = db.prepare(FEED).unwrap();
        let mut cursor = stmt.query([]).unwrap();
        let mut expected = Vec::new();
        while let Some(r) = cursor.next().unwrap() {
            expected.push(serde_json::json!({
                "id": r.get::<_, i64>(0).unwrap(),
                "body": field(r, 1).unwrap(),
                "created_at": field(r, 2).unwrap(),
                "author": field(r, 3).unwrap(),
                "like_count": r.get::<_, i64>(4).unwrap()
            }));
        }
        for reader in [Reader::Scalar, Reader::Vector, Reader::Aggregate, Reader::Both] {
            assert_eq!(reader.page(db).unwrap().is_some(), fast, "{reader:?}");
            let reply = select(db, None, false, reader).unwrap();
            let wire = &reply.data[reply.offset..];
            let split = wire.windows(4).position(|w| w == b"\r\n\r\n").unwrap() + 4;
            let actual: serde_json::Value = serde_json::from_slice(&wire[split..]).unwrap();
            assert_eq!(actual, serde_json::json!({"posts": expected}), "{reader:?}");
        }
    }

    #[test]
    fn readers_handle_growing_unicode_arena() {
        let db = fixture();
        for i in 1..=20 {
            db.execute("INSERT INTO posts(user_id,body,created_at) VALUES(2,?1,?2)",
                params!["🚀".repeat(500), format!("2026-03-01T10:00:00.{i:03}Z")]).unwrap();
        }
        check_feed(&db, true);
    }

    #[test]
    fn newest_page_handles_ties_sparse_ids_and_live_likes() {
        let db = fixture();
        check_feed(&db, true);
        for i in 1..=25 {
            db.execute("INSERT INTO posts(id,user_id,body,created_at)
                        VALUES(?1,?2,?3,'2026-02-01T00:00:00.000Z')",
                       params![i * 17, 1 + i % 3, format!("line\n\"{i}\" ✓")]).unwrap();
            if [1, 19, 20, 21, 25].contains(&i) {
                check_feed(&db, true);
            }
        }
        for id in [17, 102, 306, 425] {
            db.execute("INSERT INTO likes(user_id,post_id) VALUES(1,?1),(2,?1)", [id]).unwrap();
            check_feed(&db, true);
        }
        db.execute_batch("DELETE FROM likes WHERE post_id >= 306;").unwrap();
        check_feed(&db, true);
    }

    #[test]
    fn rejects_displaced_page_and_inverted_timestamps() {
        let db = fixture();
        db.execute_batch("WITH RECURSIVE seq(id) AS (VALUES(1) UNION ALL SELECT id+1 FROM seq WHERE id < 25)
            INSERT INTO posts(id,user_id,body,created_at)
            SELECT id,1,'post','2026-01-01T00:00:00.000Z' FROM seq;").unwrap();
        // The largest 20 IDs look correctly ordered, but a smaller ID outranks them.
        db.execute_batch("UPDATE posts SET created_at='2026-02-01T00:00:00.000Z' WHERE id=2").unwrap();
        check_feed(&db, false);
        db.execute_batch("DELETE FROM posts WHERE id=2;
                          UPDATE posts SET created_at='2026-02-01T00:00:00.000Z' WHERE id=23").unwrap();
        check_feed(&db, false);
        db.execute_batch("DELETE FROM posts WHERE id<19").unwrap();
        check_feed(&db, false);
    }

    #[test]
    fn newest_page_uses_both_existing_indexes() {
        let db = fixture();
        let mut stmt = db.prepare(&format!("EXPLAIN QUERY PLAN {TAIL}")).unwrap();
        let plan = stmt.query_map([], |r| r.get::<_, String>(3)).unwrap()
            .collect::<Result<Vec<_>>>().unwrap().join("\n");
        assert!(plan.contains("posts_created_at_id_idx"), "{plan}");
        assert!(plan.matches("likes_post_id_idx").count() >= 2, "{plan}");
        assert!(!plan.contains("TEMP B-TREE"), "{plan}");
    }

    #[test]
    #[cfg(feature = "cursor")]
    fn deferred_batch_opens_only_for_reads_and_releases_before_writes() {
        let mut db = Store::open(":memory:".into()).unwrap();
        db.db.execute_batch(include_str!("../schema.sql")).unwrap();
        db.db.execute("INSERT INTO users(id,username) VALUES(1,'ann')", []).unwrap();
        db.use_cursors=true;
        db.group=true;
        for expected in [404,200] {
            let mut pass=db.read_pass(true).unwrap();
            pass.defer_snapshot();
            pass.read(&Job::Health,false).unwrap();
            assert!(!pass.opened_snapshot() && db.db.is_autocommit());
            for _ in 0..2 {
                let reply=pass.read(&Job::Item(1),false).unwrap();
                assert!(pass.opened_snapshot() && !db.db.is_autocommit());
                assert!(reply.data[reply.offset..].starts_with(format!("HTTP/1.1 {expected} ").as_bytes()));
            }
            drop(pass);
            db.snapshot(false).unwrap();
            assert!(db.db.is_autocommit());
            if expected==404 {
                let create=Job::Create(1,"ann".into(),"title".into());
                db.commit([(&create,false)].into_iter()).unwrap();
            }
        }
    }

    #[test]
    #[cfg(feature = "cursor")]
    fn no_snapshot_for_completions_then_refresh_after_commit() {
        let mut db = Store::open(":memory:".into()).unwrap();
        db.db.execute_batch(include_str!("../schema.sql")).unwrap();
        db.db.execute("INSERT INTO users(id,username) VALUES(1,'ann')", []).unwrap();
        db.use_cursors = true;
        db.group = true;
        for expected in [404, 200] {
            db.snapshot(true).unwrap();
            {
                let mut pass = db.read_pass(true).unwrap();
                assert!(pass.unopened && pass.batch.is_none());
                let reply = pass.read(&Job::Item(1), false).unwrap();
                assert!(!pass.unopened && pass.batch.is_some());
                assert!(reply.data[reply.offset..].starts_with(format!("HTTP/1.1 {expected} ").as_bytes()));
            }
            db.snapshot(false).unwrap();
            if expected == 404 {
                let add = Job::Create(1, "ann".into(), "visible".into());
                db.commit([(&add, false)].into_iter()).unwrap();
            }
        }
    }

    #[test]
    fn missing_post_keeps_batch_and_bad_user_rolls_back() {
        let mut db = Store::open(":memory:".into()).unwrap();
        db.db.execute_batch(include_str!("../schema.sql")).unwrap();
        db.db.execute("INSERT INTO users VALUES(1,'ann','x')", []).unwrap();
        let create = Job::Create(1, "ann".into(), "title".into());
        let missing = Job::Like(1, 2);
        let replies = db.commit([&create, &missing, &create, &missing, &missing]
            .into_iter().map(|j| (j, false))).unwrap();
        for (r, status) in replies.iter().zip([201, 404, 201, 201, 200]) {
            assert!(r.data[r.offset..].starts_with(format!("HTTP/1.1 {status} ").as_bytes()));
        }
        for (index, id) in [(0, 1), (2, 2)] {
            let saved: String = db.db.query_row("SELECT created_at FROM posts WHERE id=?1",
                [id], |r| r.get(0)).unwrap();
            assert_eq!(saved.len(), 24);
            let wire = std::str::from_utf8(&replies[index].data[replies[index].offset..]).unwrap();
            assert!(wire.contains(&format!("\"id\":{id},")));
            assert!(wire.contains(&format!("\"created_at\":\"{saved}\"")));
        }
        let bad = Job::Like(9, 2);
        assert!(db.commit([(&create, false), (&bad, false)].into_iter()).is_err());
        assert_eq!(db.db.query_row("SELECT count(*) FROM posts", [], |r| r.get::<_,i64>(0)).unwrap(), 2);
    }

    #[test]
    fn commit_visibility_and_rollback() {
        let mut db = Store::open(":memory:".into()).unwrap();
        db.db.execute_batch(include_str!("../schema.sql")).unwrap();
        db.db
            .execute_batch("INSERT INTO users(id,username) VALUES(1,'ann')")
            .unwrap();
        let add = Job::Create(1, "ann".into(), "title".into());
        let bad = Job::Create(7, "nobody".into(), "bad".into());
        assert!(db
            .commit([(&add, false), (&bad, false)].into_iter())
            .is_err());
        assert!(!db
            .db
            .prepare("SELECT 1 FROM posts")
            .unwrap()
            .exists([])
            .unwrap());
        let like = Job::Like(1, 1);
        let replies = db
            .commit([(&add, false), (&like, false), (&like, false)].into_iter())
            .unwrap();
        assert_eq!(replies.len(), 3);
        db.snapshot(true).unwrap();
        db.release_idle_pages();
        assert!(!db.db.is_autocommit());
        db.snapshot(false).unwrap();
        db.release_idle_pages();
        let out = db.read(&Job::Item(1), false).unwrap();
        assert!(std::str::from_utf8(&out.data[out.offset..])
            .unwrap()
            .contains("\"like_count\":1"));
    }
}

#[test]
fn borrowed_fields_require_a_complete_typed_utf8_row() {
    let db = Connection::open_in_memory().unwrap();
    for sql in [
        "SELECT 1,'post','time','author',3",
        "SELECT 1,'post','time','author',3,2,7",
        "SELECT 1,X'61','time','author',3,2",
        "SELECT 1,CAST(X'FF' AS TEXT),'time','author',3,2",
        "SELECT 1,'post',NULL,'author',3,2",
        "SELECT 1,'post','time',1,3,2",
        "SELECT 1,'post','time','author',1.5,2",
        "SELECT 1,'post','time','author',3,'2'",
    ] {
        db.query_row(sql, [], |row| {
                assert!(fields(row).is_none(), "{sql}");
            Ok(())
        }).unwrap();
    }
    db.query_row("SELECT -1,'a'||char(0)||'b','','☕',7,NULL", [], |row| {
        assert_eq!(fields(row), Some((-1, "a\0b", "", "☕", 7, None)));
        Ok(())
    }).unwrap();
}

#[test]
fn stock_lookups_survive_collisions_splits_and_deletes() {
    use rusqlite::OptionalExtension;
    let db = Connection::open_in_memory().unwrap();
    db.execute_batch("PRAGMA page_size=512; CREATE TABLE t(k INTEGER PRIMARY KEY, v INTEGER);")
        .unwrap();
    // Force repeated collisions in low key bits and multiple b-tree levels.
    let mut keys: Vec<i64> = (-2048..2048).map(|i| i * 1024i64).collect();
    keys.extend([i64::MIN, i64::MAX]);
    let mut expected = std::collections::BTreeMap::new();
    for pass in 0..3 {
        db.execute_batch("BEGIN").unwrap();
        for (i, &key) in keys.iter().enumerate() {
            if pass == 1 && i % 3 == 0 {
                db.execute("DELETE FROM t WHERE k=?", [key]).unwrap();
                expected.remove(&key);
            } else if pass != 1 {
                let v = i as i64 + pass * 10000;
                db.execute("INSERT OR REPLACE INTO t VALUES(?, ?)", [key, v]).unwrap();
                expected.insert(key, v);
            }
        }
        db.execute_batch("COMMIT").unwrap();
        if pass == 1 {
            db.execute_batch("VACUUM").unwrap();
        }
        let mut get = db.prepare("SELECT v FROM t WHERE k=?").unwrap();
        let mut next = db.prepare("SELECT k FROM t WHERE k>=? ORDER BY k LIMIT 1").unwrap();
        for &key in keys.iter().rev() {
            for probe in [key, key.saturating_add(1)] {
                let v: Option<i64> = get.query_row([probe], |r| r.get(0)).optional().unwrap();
                assert_eq!(v, expected.get(&probe).copied());
                let k: Option<i64> = next.query_row([probe], |r| r.get(0)).optional().unwrap();
                assert_eq!(k, expected.range(probe..).next().map(|(&k, _)| k));
            }
        }
        let check: String = db.query_row("PRAGMA integrity_check", [], |r| r.get(0)).unwrap();
        assert_eq!(check, "ok");
    }
}

#[test]
fn reduced_sqlite_options_are_active() {
    let db = Connection::open_in_memory().unwrap();
    for opt in ["DEFAULT_MEMSTATUS=0", "OMIT_SHARED_CACHE", "OMIT_PROGRESS_CALLBACK",
                "DISABLE_PAGECACHE_OVERFLOW_STATS"] {
        assert!(db.query_row("SELECT sqlite_compileoption_used(?1)", [opt],
                             |r| r.get::<_, bool>(0)).unwrap(), "{opt}");
    }
}
