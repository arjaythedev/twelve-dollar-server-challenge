//! Rule-2-compliant read path: reads go through SQLite's own internal
//! B-tree cursor API via `sqlite-ffi` (the unmodified amalgamation is
//! the database). The mmap reader is off the benchmark path; this
//! module mirrors its emission bytes exactly (SPEC exact-bytes rule).

use crate::store::Roots;
use sqlite_ffi::{BtreeConn, IndexCursor, TableCursor};
use sqlite_btree::record::{decode_header, Field};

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
        Ok(ShimReader {
            conn,
            posts: None,
            users: None,
            likes: None,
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

    /// Per-pass snapshot: end the previous read transaction and start
    /// a fresh one — every request reads the database as of its pass
    /// (rule 5's "reads its data from SQLite while it is being served").
    ///
    /// On failure the shim stays enabled but inactive: reads fall back
    /// to SQL this pass, and the next begin_pass reopens the whole
    /// connection first (a fresh pager/WAL view — self-healing without
    /// ever serving data outside a txn).
    pub fn begin_pass(&mut self) -> Result<(), String> {
        // a failed pass leaves the pager in a state sqlite never
        // exercises with raw-btree readers; reconnect before retrying
        if !self.txn_open {
            self.reconnect()?;
        } else {
            // end the previous pass: close cursors FIRST (no cursor
            // spans a commit), then commit the read txn
            self.close_cursors();
            let rc = unsafe { sqlite_ffi::sqlite3_ffi_end_read(self.conn.btree) };
            self.txn_open = false;
            if rc != 0 {
                let msg = self.conn.err_str(rc);
                eprintln!("shim: end_read rc={rc}: {msg}; reconnecting");
                self.reconnect()?;
            }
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
    let n = likes.payload_copy(&mut buf[..size]);
    if n < 0 {
        return None;
    }
    let mut f = [Field { serial_type: 0, offset: 0, len: 0 }; 8];
    let Ok(nf) = fields_of(&buf[..n as usize], &mut f) else {
        return None;
    };
    if nf == 0 {
        return None;
    }
    field_int(&buf[..n as usize], &f[0])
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
fn like_count_at(shim: &ShimReader, post_id: i64) -> i64 {
    let likes = match shim.likes.as_ref() {
        Some(l) => l,
        None => return 0,
    };
    if post_id <= 0 || !likes.moveto_i64(post_id - 1) {
        return 0;
    }
    let mut buf = [0u8; 512];
    if likes.eof() {
        return 0;
    }
    match index_key(likes, &mut buf) {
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
        match index_key(likes, &mut buf) {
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
/// counts likes via the index cursor, and emits the exact feed bytes.
pub fn feed_emit(shim: &mut ShimReader, max: usize, out: &mut Vec<u8>) -> Result<(), String> {
    if !shim.active() {
        return Err("shim: no read txn this pass".into());
    }
    out.reserve(4096);
    out.extend_from_slice(b"{\"posts\":[");
    let mut buf = [0u8; 8192];
    let mut emitted = 0usize;
    if shim.posts.as_ref().unwrap().last() != 1 {
        out.extend_from_slice(b"]}");
        return Ok(());
    }
    loop {
        let posts = shim.posts.as_ref().unwrap();
        let id = posts.rowid();
        let size = posts.payload_size() as usize;
        if size > buf.len() {
            return Err("shim: payload too large".into());
        }
        let n = posts.payload_copy(&mut buf[..size]);
        if n < 0 {
            return Err("shim: payload read".into());
        }
        let mut f = [Field { serial_type: 0, offset: 0, len: 0 }; 8];
        let nf = fields_of(&buf[..n as usize], &mut f)?;
        if nf < 4 || f[0].serial_type == 0 && nf != 4 {
            return Err("shim: posts record shape".into());
        }
        let user_id = field_int(&buf[..n as usize], &f[1]).ok_or("shim: user_id type")?;
        let created = field_bytes(&buf[..n as usize], &f[3]).to_vec();
        let body = field_bytes(&buf[..n as usize], &f[2]).to_vec();
        // author resolve (users seek by rowid); JOIN drops author-less posts
        if !shim.users.as_ref().unwrap().moveto(user_id) {
            if shim.posts.as_ref().unwrap().prev() != 1 {
                break;
            }
            continue;
        }
        let usize_n = shim.users.as_ref().unwrap().payload_size() as usize;
        let cap = buf.len();
        let un = shim.users.as_ref().unwrap().payload_copy(&mut buf[..usize_n.min(cap)]);
        if un < 0 {
            return Err("shim: users payload read".into());
        }
        let mut uf = [Field { serial_type: 0, offset: 0, len: 0 }; 8];
        let unf = fields_of(&buf[..un as usize], &mut uf)?;
        if unf < 2 {
            return Err("shim: users record short".into());
        }
        let username = field_bytes(&buf[..un as usize], &uf[1]).to_vec();
        // like_count via the ascending index cursor (back-walk to the
        // run head first — the moveto landing inside a duplicate run
        // is arbitrary)
        let like_count = like_count_at(shim, id);
        // emit row
        if emitted > 0 {
            out.push(b',');
        }
        out.extend_from_slice(b"{\"id\":");
        let mut num = [0u8; 20];
        let nd = uring_http::json::write_decimal(&mut num, 0, id);
        out.extend_from_slice(&num[..nd]);
        out.extend_from_slice(b",\"body\":\"");
        let mut esc = [0u8; 2048];
        let nesc = uring_http::json::write_escaped(&mut esc, &body);
        out.extend_from_slice(&esc[..nesc]);
        out.extend_from_slice(b"\",\"created_at\":\"");
        out.extend_from_slice(&created);
        out.extend_from_slice(b"\",\"author\":\"");
        out.extend_from_slice(&username);
        out.extend_from_slice(b"\",\"like_count\":");
        let nd2 = uring_http::json::write_decimal(&mut num, 0, like_count);
        out.extend_from_slice(&num[..nd2]);
        out.push(b'}');
        emitted += 1;
        if emitted == max || shim.posts.as_ref().unwrap().prev() != 1 {
            break;
        }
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
    let mut buf = [0u8; 8192];
    if !shim.posts.as_ref().unwrap().moveto(id) {
        return Ok(false);
    }
    let size = shim.posts.as_ref().unwrap().payload_size() as usize;
    if size > buf.len() {
        return Err("shim: payload too large".into());
    }
    let n = shim.posts.as_ref().unwrap().payload_copy(&mut buf[..size]);
    if n < 0 {
        return Err("shim: payload read".into());
    }
    let mut f = [Field { serial_type: 0, offset: 0, len: 0 }; 8];
    let nf = fields_of(&buf[..n as usize], &mut f)?;
    if nf < 4 {
        return Err("shim: posts record shape".into());
    }
    let user_id = field_int(&buf[..n as usize], &f[1]).ok_or("shim: user_id type")?;
    let created = field_bytes(&buf[..n as usize], &f[3]).to_vec();
    let body = field_bytes(&buf[..n as usize], &f[2]).to_vec();
    if !shim.users.as_ref().unwrap().moveto(user_id) {
        return Ok(false);
    }
    let usize_n = shim.users.as_ref().unwrap().payload_size() as usize;
    let cap = buf.len();
    let un = shim.users.as_ref().unwrap().payload_copy(&mut buf[..usize_n.min(cap)]);
    if un < 0 {
        return Err("shim: users payload read".into());
    }
    let mut uf = [Field { serial_type: 0, offset: 0, len: 0 }; 8];
    let unf = fields_of(&buf[..un as usize], &mut uf)?;
    if unf < 2 {
        return Err("shim: users record short".into());
    }
    let username = field_bytes(&buf[..un as usize], &uf[1]).to_vec();
    let like_count = like_count_at(shim, id);
    out.extend_from_slice(b"{\"post\":{\"id\":");
    let mut num = [0u8; 20];
    let nd = uring_http::json::write_decimal(&mut num, 0, id);
    out.extend_from_slice(&num[..nd]);
    out.extend_from_slice(b",\"body\":\"");
    let mut esc = [0u8; 2048];
    let nesc = uring_http::json::write_escaped(&mut esc, &body);
    out.extend_from_slice(&esc[..nesc]);
    out.extend_from_slice(b"\",\"created_at\":\"");
    out.extend_from_slice(&created);
    out.extend_from_slice(b"\",\"author\":\"");
    out.extend_from_slice(&username);
    out.extend_from_slice(b"\",\"like_count\":");
    let nd2 = uring_http::json::write_decimal(&mut num, 0, like_count);
    out.extend_from_slice(&num[..nd2]);
    out.extend_from_slice(b"}}");
    Ok(true)
}
