//! Rule-2-compliant read path: reads go through SQLite's own internal
//! B-tree cursor API via `sqlite-ffi` (the unmodified amalgamation is
//! the database). The mmap reader is off the benchmark path; this
//! module mirrors its emission bytes exactly (SPEC exact-bytes rule).

use crate::store::Roots;
use sqlite_ffi::{BtreeConn, IndexCursor, TableCursor};
use sqlite_btree::record::{decode_header, Field};

/// Uninitialized scratch for payload copies: `payload_copy` returns the
/// exact byte count the kernel-side copy wrote, and only that prefix is
/// ever read back. Zero-initializing an 8KB stack array per call showed
/// as 9% of hot-path instructions (memset) in the 2026-12-03 profile.
struct Scratch<const N: usize> {
    mem: std::mem::MaybeUninit<[u8; N]>,
}

// SAFETY: [u8; N] has no validity invariants; uninitialized bytes are
// never read (every read goes through `written(n)` with n = bytes
// actually written by the payload copy in this call).
unsafe impl<const N: usize> Send for Scratch<N> {}

impl<const N: usize> Scratch<N> {
    fn new() -> Self {
        Scratch { mem: std::mem::MaybeUninit::uninit() }
    }

    fn cap(&self) -> usize {
        N
    }

    /// Writable prefix of length `n` (n <= N).
    fn as_mut_slice(&mut self, n: usize) -> &mut [u8] {
        unsafe { std::slice::from_raw_parts_mut(self.mem.as_mut_ptr().cast(), n.min(N)) }
    }

    /// The bytes actually written by the last payload copy.
    fn written(&self, n: usize) -> &[u8] {
        unsafe { std::slice::from_raw_parts(self.mem.as_ptr().cast(), n.min(N)) }
    }

    fn as_mut_array(&mut self) -> &mut [u8; N] {
        unsafe { &mut *self.mem.as_mut_ptr() }
    }
}

pub struct ShimReader {
    pub conn: BtreeConn,
    /// Cursors live ONLY inside a pass: opened on a successful
    /// begin_pass, closed (sqlite3BtreeCloseCursor) before the next
    /// commit. sqlite's own contract — the VDBE never commits with
    /// live cursors, and freeing the cursor struct without
    /// CloseCursor leaks the pinned pages and corrupts the pcache
    /// (the begin_read rc=26 signature, 2026-12-02).
    posts: Option<TableCursor>,
    users: Option<TableCursor>,
    likes: Option<IndexCursor>,
    /// Row-byte arena: feed/post-get fields (body, created_at, username)
    /// copy here as (start,end) ranges instead of per-field Vec
    /// allocations (~65 heap allocs per feed request before this — the
    /// to_vec()s existed only to free the 8KB payload scratch before its
    /// reuse for the users row). Reused across calls: clear() keeps the
    /// capacity, so steady state is zero allocations. Lives within one
    /// emit call — nothing queued references it (the CL-025 lesson).
    pub arena: Vec<u8>,
    /// A read txn is currently open (arjay's diagnosis: the first pass
    /// called end_read before any begin_read -> SQLITE_ERROR -> the
    /// shim disabled itself at startup).
    txn_open: bool,
    path: String,
    roots: Roots,
}

impl ShimReader {
    /// Opens the connection read-only. Roots come from the writer's
    /// schema (queried once at startup via rusqlite). Cursors are NOT
    /// opened here — begin_pass owns the cursor lifecycle.
    pub fn open(path: &str, roots: &Roots) -> Result<Self, String> {
        let conn = BtreeConn::open_readonly(path)?;
        // Adaptive cache (CL-032): the pcache is both serving models in
        // one knob — full-DB-resident on big-RAM boxes, hot-set LRU on
        // small ones. See adaptive_cache_kib for the sizing rationale
        // (the whole-DB analysis: CL-031; the OOM guard: CL-032).
        let cache_kib = adaptive_cache_kib(path);
        conn.exec(&format!("PRAGMA cache_size = {cache_kib}"))
            .map_err(|e| format!("shim: cache_size: {e}"))?;
        // mmap OFF: mmap page reads bypass the kernel page lock — a
        // concurrent checkpoint fold's pwrite to the same page shows
        // torn bytes to the mmap reader (the pread path takes the page
        // lock and is atomic per page). The torn pages poisoned the
        // pcache and surfaced as SQLITE_CORRUPT on the writer's inserts
        // (the 2026-12-03 rig runs). The 64MB pcache covers the hot set;
        // the pread path is kernel-atomic.
        conn.exec("PRAGMA mmap_size = 0").map_err(|e| format!("shim: mmap_size: {e}"))?;
        Ok(ShimReader {
            conn,
            posts: None,
            users: None,
            likes: None,
            arena: Vec::with_capacity(16 * 1024),
            txn_open: false,
            path: path.to_string(),
            roots: Roots {
                users: roots.users,
                posts: roots.posts,
                likes_idx: roots.likes_idx,
                posts_created_idx: roots.posts_created_idx,
                posts_user_idx: roots.posts_user_idx,
            },
        })
    }

    /// True when a read txn is open AND the cursors are bound — the
    /// only state in which the handlers may read through the shim.
    /// Every pass begins here; when false, reads go to the SQL
    /// fallback (plain SQL through SQLite, never the mmap reader).
    pub fn active(&self) -> bool {
        self.txn_open && self.posts.is_some() && self.users.is_some() && self.likes.is_some()
    }

    /// Drops the cursors the sqlite way (CloseCursor releases the
    /// pinned pages and unlinks from the BtShared cursor list).
    fn close_cursors(&mut self) {
        self.posts = None;
        self.users = None;
        self.likes = None;
    }

    fn open_cursors(&mut self) -> Result<(), String> {
        let posts = TableCursor::table(self.conn.btree, self.roots.posts)
            .ok_or_else(|| "shim: posts cursor".to_string())?;
        let users = TableCursor::table(self.conn.btree, self.roots.users)
            .ok_or_else(|| "shim: users cursor".to_string())?;
        // the likes index is ASC (CREATE INDEX ... ON likes(post_id)):
        // the DESC KeyInfo here inverted the moveto landing — every
        // like_count came back 0 (the arjay ruling-round diagnosis)
        let likes = self.conn.asc_int_cursor(self.roots.likes_idx)
            .ok_or_else(|| "shim: likes cursor".to_string())?;
        self.posts = Some(posts);
        self.users = Some(users);
        self.likes = Some(likes);
        Ok(())
    }

    /// Ends the current pass's read transaction: close cursors FIRST
    /// (no cursor spans a commit), then commit the read txn. After this
    /// returns Ok, the connection holds NO read txn — the reader-free
    /// window the WAL TRUNCATE checkpoint needs (see store.rs).
    pub fn end_pass(&mut self) -> Result<(), String> {
        if !self.txn_open {
            return Ok(());
        }
        self.close_cursors();
        let rc = unsafe { sqlite_ffi::sqlite3_ffi_end_read(self.conn.btree) };
        self.txn_open = false;
        if rc != 0 {
            let msg = self.conn.err_str(rc);
            // self-heal: a failed end leaves the pager in a state sqlite
            // never exercises with raw-btree readers; reopen fresh
            self.reconnect()?;
            return Err(format!("end_read rc={rc}: {msg}"));
        }
        Ok(())
    }

    /// Starts a pass's read transaction and binds the cursors. On
    /// failure the shim stays enabled but inactive: reads fall back
    /// to SQL this pass, and the next begin_pass reopens the whole
    /// connection first (a fresh pager/WAL view — self-healing without
    /// ever serving data outside a txn).
    pub fn begin_pass(&mut self) -> Result<(), String> {
        if !self.txn_open {
            self.reconnect()?;
        }
        let rc = unsafe { sqlite_ffi::sqlite3_ffi_begin_read(self.conn.btree) };
        if rc != 0 {
            self.txn_open = false;
            self.close_cursors();
            let msg = self.conn.err_str(rc);
            return Err(format!("begin_read rc={rc}: {msg}"));
        }
        self.txn_open = true;
        self.open_cursors()?;
        Ok(())
    }

    /// Drops the connection and opens a fresh read-only one. Cheap
    /// (one open + first-page read); guarantees clean pager/WAL state.
    fn reconnect(&mut self) -> Result<(), String> {
        self.close_cursors();
        self.conn = BtreeConn::open_readonly(&self.path)?;
        self.txn_open = false;
        Ok(())
    }
}

// ---- feed emission (byte-identical to the mmap reader's output) ----

pub struct ShimPostFull {
    pub id: i64,
    pub body: Vec<u8>,
    pub created_at: Vec<u8>,
    pub username: Vec<u8>,
    pub like_count: i64,
}

fn fields_of(payload: &[u8], out: &mut [Field; 8]) -> Result<usize, String> {
    let (_, n) = decode_header(payload, out).map_err(|_| "shim: record decode".to_string())?;
    Ok(n)
}

fn field_bytes<'a>(p: &'a [u8], f: &Field) -> &'a [u8] {
    &p[f.offset..f.offset + f.len]
}

fn field_int(p: &[u8], f: &Field) -> Option<i64> {
    let b = field_bytes(p, f);
    Some(match f.serial_type {
        1 => b[0] as i8 as i64,
        2 => i16::from_be_bytes([b[0], b[1]]) as i64,
        3 => ((b[0] as i64) << 16) | ((b[1] as i64) << 8) | b[2] as i64,
        4 => i32::from_be_bytes([b[0], b[1], b[2], b[3]]) as i64,
        5 => {
            let mut v = ((b[0] as i64) << 40)
                | ((b[1] as i64) << 32)
                | ((b[2] as i64) << 24)
                | ((b[3] as i64) << 16)
                | ((b[4] as i64) << 8)
                | b[5] as i64;
            if b[0] & 0x80 != 0 {
                v |= !0i64 << 48;
            }
            v
        }
        6 => i64::from_be_bytes(b.try_into().ok()?),
        8 => 0,
        9 => 1,
        _ => return None,
    })
}

/// Reads the first field of the index entry under the cursor.
fn index_key(likes: &IndexCursor, buf: &mut [u8; 512]) -> Option<i64> {
    let size = likes.payload_size() as usize;
    if size == 0 || size > buf.len() {
        return None;
    }
    let n = likes.payload_copy(buf);
    if n < 0 {
        return None;
    }
    let payload = &buf[..n as usize];
    let mut f = [Field { serial_type: 0, offset: 0, len: 0 }; 8];
    let Ok(nf) = fields_of(payload, &mut f) else {
        return None;
    };
    if nf == 0 {
        return None;
    }
    field_int(payload, &f[0])
}

/// Counts the index entries whose first field equals `post_id`.
///
/// moveto with a 1-field UnpackedRecord (default_rc = -1) reports every
/// equal-prefix entry as "less than the seek key", so the cursor lands
/// on the binary search's LAST PROBED cell — an arbitrary cell of/around
/// the equal run (5 seeded likes -> count 1; 11 -> count 0). The
/// deterministic fix: seek `post_id - 1`. Entries equal to the seek key
/// still report "less", so the landing is either exactly the first
/// `post_id` entry or the cell just below it; a key check + at most one
/// next() positions the run head, then count forward.
fn like_count_at(shim: &mut ShimReader, post_id: i64) -> i64 {
    let Some(likes) = shim.likes.as_ref() else { return 0 };
    if post_id <= 0 || !likes.moveto_i64(post_id - 1) {
        return 0;
    }
    let mut buf = Scratch::<512>::new();
    if likes.eof() {
        return 0;
    }
    match index_key(likes, buf.as_mut_array()) {
        Some(k) if k == post_id => {} // landed directly on the run head
        _ => {
            // landed on the cell below the run: one step forward
            if likes.next() != 1 || likes.eof() {
                return 0;
            }
        }
    }
    let mut count = 0i64;
    loop {
        if likes.eof() {
            break;
        }
        match index_key(likes, buf.as_mut_array()) {
            Some(k) if k == post_id => count += 1,
            _ => break,
        }
        if likes.next() != 1 {
            break;
        }
    }
    count
}

/// Walks the posts table backward (newest first), resolves the author,
/// counts likes via ONE merged range walk of the likes index (the
/// per-post seek×25 showed as TableMoveto+IndexMoveto ~12% of the feed
/// cost in the 2026-12-03 profile), and emits the exact feed bytes.
/// Copies a record field into the row arena, returning its (start,end)
/// range (the arena replaces the per-field Vec allocations).
fn push_arena(arena: &mut Vec<u8>, payload: &[u8], f: &Field) -> (u32, u32) {
    let s = arena.len() as u32;
    arena.extend_from_slice(field_bytes(payload, f));
    (s, arena.len() as u32)
}

/// Adaptive page-cache sizing (CL-032): SQLite's LRU pcache IS both
/// serving models in one knob — on a big-RAM box it holds the whole DB
/// (max latency), under pressure it degrades to hot-set-resident LRU
/// (min memory, good latency). Size it to the DB (caching past the
/// file is waste) and to a safe share of MemAvailable: a mid-hold OOM
/// kill scores 0, and the 310k tier's 1.1-1.5GB on a 2GB no-swap box
/// flirts with that cliff — we stay far below it.
pub fn adaptive_cache_kib(db_path: &str) -> i64 {
    const FLOOR_KIB: i64 = 64 * 1024; // the workload's hot set fits
    const RESERVE_KIB: i64 = 256 * 1024; // process, rings, per-conn state
    let db_kib =
        (std::fs::metadata(db_path).map(|m| m.len()).unwrap_or(0) / 1024) as i64;
    let avail_kib = std::fs::read_to_string("/proc/meminfo")
        .ok()
        .and_then(|s| {
            s.lines()
                .find(|l| l.starts_with("MemAvailable:"))
                .and_then(|l| {
                    l.split_whitespace().nth(1).and_then(|n| n.parse::<i64>().ok())
                })
        })
        .unwrap_or(i64::MAX);
    let budget_kib = (avail_kib / 2 - RESERVE_KIB).max(FLOOR_KIB);
    db_kib.clamp(FLOOR_KIB, budget_kib.max(FLOOR_KIB))
}

pub fn feed_emit(shim: &mut ShimReader, max: usize, out: &mut Vec<u8>) -> Result<(), String> {
    if !shim.active() {
        return Err("shim: no read txn this pass".into());
    }
    out.reserve(4096);
    out.extend_from_slice(b"{\"posts\":[");
    let mut buf = Scratch::<8192>::new();
    let mut esc = Scratch::<3072>::new(); // 500-char body worst case: 500x6
    // phase A: collect the rows (backward, newest first), JOIN applied.
    // Field bytes land in shim.arena as ranges — the 8KB payload scratch
    // is freed (NLL) right after each copy, so its reuse for the users
    // row needs no intermediate to_vec().
    struct Row {
        id: i64,
        body: (u32, u32),
        created: (u32, u32),
        username: (u32, u32),
    }
    shim.arena.clear();
    let mut rows: Vec<Row> = Vec::with_capacity(max);
    if shim.posts.as_ref().unwrap().last() == 1 {
        loop {
            let posts = shim.posts.as_ref().unwrap();
            let id = posts.rowid();
            let size = posts.payload_size() as usize;
            if size > buf.cap() {
                return Err("shim: payload too large".into());
            }
            let n = posts.payload_copy(buf.as_mut_slice(size));
            if n < 0 {
                return Err("shim: payload read".into());
            }
            let payload = buf.written(n as usize);
            let mut f = [Field { serial_type: 0, offset: 0, len: 0 }; 8];
            let nf = fields_of(payload, &mut f)?;
            if nf < 4 || f[0].serial_type == 0 && nf != 4 {
                return Err("shim: posts record shape".into());
            }
            let user_id = field_int(payload, &f[1]).ok_or("shim: user_id type")?;
            let created = push_arena(&mut shim.arena, payload, &f[3]);
            let body = push_arena(&mut shim.arena, payload, &f[2]);
            // author resolve (users seek by rowid); JOIN drops author-less posts
            if !shim.users.as_ref().unwrap().moveto(user_id) {
                if shim.posts.as_ref().unwrap().prev() != 1 {
                    break;
                }
                continue;
            }
            let usize_n = shim.users.as_ref().unwrap().payload_size() as usize;
            let un = shim.users.as_ref().unwrap().payload_copy(buf.as_mut_slice(usize_n));
            if un < 0 {
                return Err("shim: users payload read".into());
            }
            let upayload = buf.written(un as usize);
            let mut uf = [Field { serial_type: 0, offset: 0, len: 0 }; 8];
            let unf = fields_of(upayload, &mut uf)?;
            if unf < 2 {
                return Err("shim: users record short".into());
            }
            let username = push_arena(&mut shim.arena, upayload, &uf[1]);
            rows.push(Row { id, body, created, username });
            if rows.len() == max || shim.posts.as_ref().unwrap().prev() != 1 {
                break;
            }
        }
    }
    // phase B: ONE likes-index range walk for all the rows' counts —
    // seek below the smallest id, walk forward while inside the id set,
    // stop at the first key past the largest id (the index is ASC)
    let mut ids: Vec<i64> = rows.iter().map(|r| r.id).collect();
    ids.sort_unstable();
    let mut counts = vec![0i64; rows.len()];
    if !ids.is_empty() {
        let likes = shim.likes.as_ref().unwrap();
        let min = ids[0];
        let max_id = ids[ids.len() - 1];
        let mut buf2 = Scratch::<512>::new();
        if likes.moveto_i64(min - 1) && !likes.eof() {
            // the landing is the run head of `min` or the cell just
            // below it — normalize then count
            match index_key(likes, buf2.as_mut_array()) {
                Some(k) if k >= min => {}
                _ => {
                    if likes.next() != 1 {
                        // moved off the end
                    }
                }
            }
            while !likes.eof() {
                match index_key(likes, buf2.as_mut_array()) {
                    Some(k) if k > max_id => break,
                    Some(k) if k >= min => {
                        if let Ok(pos) = ids.binary_search(&k) {
                            counts[pos] += 1;
                        }
                    }
                    _ => {}
                }
                if likes.next() != 1 {
                    break;
                }
            }
        }
    }
    // phase C: emit in feed order (newest first); counts live parallel
    // to the SORTED id list, so each row looks its count up by id
    let mut emitted = 0usize;
    for row in rows.iter() {
        let like_count = match ids.binary_search(&row.id) {
            Ok(pos) => counts[pos],
            Err(_) => 0,
        };
        if emitted > 0 {
            out.push(b',');
        }
        emitted += 1;
        out.extend_from_slice(b"{\"id\":");
        let mut num = [0u8; 20];
        let nd = uring_http::json::write_decimal(&mut num, 0, row.id);
        out.extend_from_slice(&num[..nd]);
        out.extend_from_slice(b",\"body\":\"");
        let body = &shim.arena[row.body.0 as usize..row.body.1 as usize];
        let nesc = uring_http::json::write_escaped(esc.as_mut_slice(esc.cap()), body);
        out.extend_from_slice(esc.written(nesc));
        out.extend_from_slice(b"\",\"created_at\":\"");
        out.extend_from_slice(&shim.arena[row.created.0 as usize..row.created.1 as usize]);
        out.extend_from_slice(b"\",\"author\":\"");
        out.extend_from_slice(&shim.arena[row.username.0 as usize..row.username.1 as usize]);
        out.extend_from_slice(b"\",\"like_count\":");
        let nd2 = uring_http::json::write_decimal(&mut num, 0, like_count);
        out.extend_from_slice(&num[..nd2]);
        out.push(b'}');
    }
    out.extend_from_slice(b"]}");
    Ok(())
}

/// Single-post fetch through the shim: seek, resolve, count, emit.
pub fn post_get_emit(
    shim: &mut ShimReader,
    id: i64,
    out: &mut Vec<u8>,
) -> Result<bool, String> {
    if !shim.active() {
        return Err("shim: no read txn this pass".into());
    }
    let mut buf = Scratch::<8192>::new();
    let mut esc = Scratch::<3072>::new();
    if !shim.posts.as_ref().unwrap().moveto(id) {
        return Ok(false);
    }
    let size = shim.posts.as_ref().unwrap().payload_size() as usize;
    if size > buf.cap() {
        return Err("shim: payload too large".into());
    }
    let n = shim.posts.as_ref().unwrap().payload_copy(buf.as_mut_slice(size));
    if n < 0 {
        return Err("shim: payload read".into());
    }
    let payload = buf.written(n as usize);
    let mut f = [Field { serial_type: 0, offset: 0, len: 0 }; 8];
    let nf = fields_of(payload, &mut f)?;
    if nf < 4 {
        return Err("shim: posts record shape".into());
    }
    let user_id = field_int(payload, &f[1]).ok_or("shim: user_id type")?;
    shim.arena.clear();
    let created = push_arena(&mut shim.arena, payload, &f[3]);
    let body = push_arena(&mut shim.arena, payload, &f[2]);
    if !shim.users.as_ref().unwrap().moveto(user_id) {
        return Ok(false);
    }
    let usize_n = shim.users.as_ref().unwrap().payload_size() as usize;
    let un = shim.users.as_ref().unwrap().payload_copy(buf.as_mut_slice(usize_n));
    if un < 0 {
        return Err("shim: users payload read".into());
    }
    let upayload = buf.written(un as usize);
    let mut uf = [Field { serial_type: 0, offset: 0, len: 0 }; 8];
    let unf = fields_of(upayload, &mut uf)?;
    if unf < 2 {
        return Err("shim: users record short".into());
    }
    let username = push_arena(&mut shim.arena, upayload, &uf[1]);
    let like_count = like_count_at(shim, id);
    out.extend_from_slice(b"{\"post\":{\"id\":");
    let mut num = [0u8; 20];
    let nd = uring_http::json::write_decimal(&mut num, 0, id);
    out.extend_from_slice(&num[..nd]);
    out.extend_from_slice(b",\"body\":\"");
    let body_b = &shim.arena[body.0 as usize..body.1 as usize];
    let nesc = uring_http::json::write_escaped(esc.as_mut_slice(esc.cap()), body_b);
    out.extend_from_slice(esc.written(nesc));
    out.extend_from_slice(b"\",\"created_at\":\"");
    out.extend_from_slice(&shim.arena[created.0 as usize..created.1 as usize]);
    out.extend_from_slice(b"\",\"author\":\"");
    out.extend_from_slice(&shim.arena[username.0 as usize..username.1 as usize]);
    out.extend_from_slice(b"\",\"like_count\":");
    let nd2 = uring_http::json::write_decimal(&mut num, 0, like_count);
    out.extend_from_slice(&num[..nd2]);
    out.extend_from_slice(b"}}");
    Ok(true)
}
