//! The five endpoints' data plane. Every read has two paths: the mmap
//! reader (hot) and the bundled-SQLite fallback (REQ-URIK-R7 degradation
//! ladder). The differential oracle proves path-1 against path-2.

use crate::store::{PostRow, Store};
use rusqlite::Connection;
use sqlite_btree::btree::{Cursor, Step, TableSeek};
use sqlite_btree::record::{decode_header, Field};
use sqlite_btree::scan::IndexScan;
use sqlite_btree::ReaderError;

const FIELDS: usize = 8;

fn de_err(e: sqlite_btree::DecodeError) -> ReaderError {
    match e {
        sqlite_btree::DecodeError::Truncated | sqlite_btree::DecodeError::VarintTooLong
        | sqlite_btree::DecodeError::SizeMismatch => ReaderError::Corrupt("record truncated"),
        other => ReaderError::Corrupt(match other {
            sqlite_btree::DecodeError::BadSerialType => "bad serial type",
            sqlite_btree::DecodeError::TooManyFields => "too many fields",
            _ => "record decode",
        })
    }
}

fn decode_fields(payload: &[u8]) -> Result<([Field; FIELDS], usize), ReaderError> {
    let mut f = [Field { serial_type: 0, offset: 0, len: 0 }; FIELDS];
    let (_, n) = decode_header(payload, &mut f).map_err(de_err)?;
    Ok((f, n))
}

fn field_int(p: &[u8], f: &Field) -> Option<i64> {
    let b = &p[f.offset..f.offset + f.len];
    Some(match f.serial_type {
        1 => b[0] as i8 as i64,
        2 => i16::from_be_bytes([b[0], b[1]]) as i64,
        3 => ((b[0] as i64) << 16) | ((b[1] as i64) << 8) | (b[2] as i64),
        4 => i32::from_be_bytes([b[0], b[1], b[2], b[3]]) as i64,
        5 => {
            let mut v = ((b[0] as i64) << 40)
                | ((b[1] as i64) << 32)
                | ((b[2] as i64) << 24)
                | ((b[3] as i64) << 16)
                | ((b[4] as i64) << 8)
                | (b[5] as i64);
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

/// Decode a posts table record: (id=NULL [rowid alias], user_id, body,
/// created_at). The NULL slot for the rowid alias is SQLite's storage choice
/// (differential-oracle catch, 2026-11-22).
fn decode_post(payload: &[u8]) -> Result<(i64, Vec<u8>, Vec<u8>), ReaderError> {
    let (f, n) = decode_fields(payload)?;
    if n < 4 || f[0].serial_type != 0 {
        return Err(ReaderError::Corrupt("unexpected posts record shape"));
    }
    let user_id = field_int(payload, &f[1]).ok_or(ReaderError::Corrupt("user_id type"))?;
    Ok((
        user_id,
        payload[f[2].offset..f[2].offset + f[2].len].to_vec(),
        payload[f[3].offset..f[3].offset + f[3].len].to_vec(),
    ))
}

/// users record: (id=NULL, username, created_at)
fn decode_username(payload: &[u8]) -> Result<Vec<u8>, ReaderError> {
    let (f, n) = decode_fields(payload)?;
    if n < 2 || f[0].serial_type != 0 {
        return Err(ReaderError::Corrupt("unexpected users record shape"));
    }
    Ok(payload[f[1].offset..f[1].offset + f[1].len].to_vec())
}

// ---- reader-path reads -----------------------------------------------------

/// One resolved feed/post entry.
pub struct PostFull {
    pub id: i64,
    pub user_id: i64,
    pub body: Vec<u8>,
    pub created_at: Vec<u8>,
    pub author: Vec<u8>,
    pub like_count: i64,
}

/// Feed head via backward walk over the posts table (ADR 0002), with author
/// resolve and like counts per row. JOIN semantics: a post without a user
/// row is dropped (SPEC reference SQL joins users).
pub fn reader_feed(store: &Store, max: usize) -> Result<Vec<PostFull>, ReaderError> {
    let r = store.reader().ok_or(ReaderError::OutOfRange)?;
    let roots = &store.roots;
    let mut cur = Cursor::table(r, roots.posts)?;
    let mut out = Vec::with_capacity(max);
    if cur.last()? != Step::Moved {
        return Ok(out);
    }
    loop {
        let id = cur.rowid()?;
        let payload = cur.payload()?;
        let (user_id, body, created) = decode_post(payload)?;
        let mut ucur = Cursor::table(r, roots.users)?;
        let username = match ucur.table_seek(user_id)? {
            TableSeek::Found => decode_username(ucur.payload()?)?,
            // JOIN drops author-less posts
            _ => {
                if cur.prev()? != Step::Moved {
                    return Ok(out);
                }
                continue;
            }
        };
        let mut scan = IndexScan::new(r, roots.likes_idx)?;
        let like_count = scan.count_prefix(id)?;
        out.push(PostFull {
            id,
            user_id,
            body: body.clone(),
            created_at: created.clone(),
            author: username,
            like_count,
        });
        if out.len() == max || cur.prev()? != Step::Moved {
            return Ok(out);
        }
    }
}

/// Like count for one post via the in-order index scanner.
pub fn reader_like_count(store: &Store, post_id: i64) -> Result<i64, ReaderError> {
    let r = store.reader().ok_or(ReaderError::OutOfRange)?;
    let mut scan = IndexScan::new(r, store.roots.likes_idx)?;
    scan.count_prefix(post_id)
}

/// Single post by id via table seek.
pub fn reader_post(store: &Store, id: i64) -> Result<Option<PostRow>, ReaderError> {
    let r = store.reader().ok_or(ReaderError::OutOfRange)?;
    let mut cur = Cursor::table(r, store.roots.posts)?;
    if cur.table_seek(id)? != TableSeek::Found {
        return Ok(None);
    }
    let payload = cur.payload()?;
    let (user_id, body, created) = decode_post(payload)?;
    Ok(Some(PostRow { id, user_id, body, created_at: created }))
}

/// Author username for a user_id (users table seek).
pub fn reader_username(store: &Store, user_id: i64) -> Result<Option<Vec<u8>>, ReaderError> {
    let r = store.reader().ok_or(ReaderError::OutOfRange)?;
    let mut cur = Cursor::table(r, store.roots.users)?;
    if cur.table_seek(user_id)? != TableSeek::Found {
        return Ok(None);
    }
    decode_username(cur.payload()?).map(Some)
}

/// Zero-copy feed emitter (E18): walks the posts table backward and writes
/// the SPEC feed JSON straight into `out`, pulling body/created_at bytes as
/// views into the mmap and resolving authors/counts per row. No PostFull
/// intermediates. JOIN semantics preserved (posts without users drop).
pub fn reader_feed_emit(store: &Store, max: usize, out: &mut Vec<u8>) -> Result<(), ReaderError> {
    // rule-2-compliant path first: SQLite's own B-tree API (the shim).
    // A shim fault falls through to the mmap reader, then bundled (R7).
    // shim first (rule 2 path) — but ONLY with an open read txn; a
    // failed begin_pass leaves the shim inactive and the reads go to
    // plain SQL through SQLite (never raw cursors without a txn,
    // never the mmap reader)
    if store.shim_active() {
        if let Some(shim) = &store.shim {
            if crate::shim_reader::feed_emit(&mut shim.borrow_mut(), max, out).is_ok() {
                return Ok(());
            }
        }
        out.clear();
        return Err(ReaderError::OutOfRange);
    }
    // no shim (it disabled itself): the reads are plain SQL through the
    // bundled writer connection — rule-2 legal (SQLite is the database)
    let rows = fallback_feed(&store.writer, max);
    out.reserve(4096);
    out.extend_from_slice(b"{\"posts\":[");
    for (i, p) in rows.iter().enumerate() {
        if i > 0 {
            out.push(b',');
        }
        out.extend_from_slice(b"{\"id\":");
        let mut num = [0u8; 20];
        let nd = uring_http::json::write_decimal(&mut num, 0, p.id);
        out.extend_from_slice(&num[..nd]);
        out.extend_from_slice(b",\"body\":\"");
        let mut esc = [0u8; 3072]; // 500-char body worst case: 500x6
        let nesc = uring_http::json::write_escaped(&mut esc, &p.body);
        out.extend_from_slice(&esc[..nesc]);
        out.extend_from_slice(b"\",\"created_at\":\"");
        out.extend_from_slice(&p.created_at);
        out.extend_from_slice(b"\",\"author\":\"");
        out.extend_from_slice(&p.author);
        out.extend_from_slice(b"\",\"like_count\":");
        let nd2 = uring_http::json::write_decimal(&mut num, 0, p.like_count);
        out.extend_from_slice(&num[..nd2]);
        out.push(b'}');
    }
    out.extend_from_slice(b"]}");
    Ok(())
}

/// Zero-copy single-post GET (E19): seeks the posts row, resolves the
/// author, counts likes, and writes the SPEC `{"post":{...}}` body straight
/// into `out` from mmap views. No PostRow intermediates. Byte-parity with
/// the fallback composite path (write_post_json format; author escaped).
/// Ok(true) = emitted, Ok(false) = post or author not found.
pub fn reader_post_get_emit(
    store: &Store,
    id: i64,
    out: &mut Vec<u8>,
) -> Result<bool, ReaderError> {
    // shim first (rule 2 path), only with an open read txn; otherwise
    // plain SQL through the writer connection — the mmap reader is
    // off the path entirely (rule 2)
    if store.shim_active() {
        if let Some(shim) = &store.shim {
            let mut buf = Vec::with_capacity(2048);
            if let Ok(found) = crate::shim_reader::post_get_emit(&mut shim.borrow_mut(), id, &mut buf) {
                out.extend_from_slice(&buf);
                return Ok(found);
            }
        }
        out.clear();
        return Err(ReaderError::OutOfRange);
    }
    // SQL composite (rule-2 legal: SQLite is the database). JOIN
    // semantics: a post without a user row 404s.
    let Some(row) = fallback_post(&store.writer, id) else {
        return Ok(false);
    };
    let Some(username) = fallback_username(&store.writer, row.user_id) else {
        return Ok(false);
    };
    let like_count = fallback_like_count(&store.writer, id).unwrap_or(0);
    out.extend_from_slice(b"{\"post\":{\"id\":");
    let mut num = [0u8; 20];
    let mut nd = uring_http::json::write_decimal(&mut num, 0, id);
    out.extend_from_slice(&num[..nd]);
    out.extend_from_slice(b",\"body\":\"");
    let mut esc = [0u8; 3072]; // 500-char body worst case: 500x6
    let nesc = uring_http::json::write_escaped(&mut esc, &row.body);
    out.extend_from_slice(&esc[..nesc]);
    out.extend_from_slice(b"\",\"created_at\":\"");
    out.extend_from_slice(&row.created_at);
    out.extend_from_slice(b"\",\"author\":\"");
    let na = uring_http::json::write_escaped(&mut esc, &username);
    out.extend_from_slice(&esc[..na]);
    out.extend_from_slice(b"\",\"like_count\":");
    nd = uring_http::json::write_decimal(&mut num, 0, like_count);
    out.extend_from_slice(&num[..nd]);
    out.extend_from_slice(b"}}");
    Ok(true)
}

// ---- fallback-path reads (bundled SQLite) -----------------------------------

pub fn fallback_post(conn: &Connection, id: i64) -> Option<PostRow> {
    conn.query_row(
        "SELECT id, user_id, body, created_at FROM posts WHERE id = ?1",
        [id],
        |r| {
            Ok(PostRow {
                id: r.get(0).unwrap(),
                user_id: r.get(1).unwrap(),
                body: r.get::<_, String>(2).unwrap_or_default().into_bytes(),
                created_at: r.get::<_, String>(3).unwrap_or_default().into_bytes(),
            })
        },
    )
    .ok()
}

pub fn fallback_username(conn: &Connection, user_id: i64) -> Option<Vec<u8>> {
    conn.query_row("SELECT username FROM users WHERE id = ?1", [user_id], |r| {
        r.get::<_, String>(0)
    })
    .ok()
    .map(|s| s.into_bytes())
}

pub fn fallback_like_count(conn: &Connection, post_id: i64) -> Option<i64> {
    conn.query_row(
        "SELECT COUNT(*) FROM likes WHERE post_id = ?1",
        [post_id],
        |r| r.get(0),
    )
    .ok()
}

/// SPEC reference query (SPEC.md), used by the feed fallback path.
/// The SQL-side feed: ONE statement builds the whole response body
/// inside SQLite (json_group_array + json_object) — C-speed row
/// iteration, SQLite-native escaping, zero Rust-side copies. The
/// catalog's biggest feed-path lever (~30 leaderboard entries ship
/// this trick). Byte-shape matches write_post_json exactly (verified
/// against the shim's output on the seed DB); CAST(body AS TEXT)
/// because the posts.body column stores BLOBs (rusqlite binds &[u8]).
pub fn sql_feed(conn: &Connection, max: usize) -> Result<Vec<u8>, String> {
    let mut st = conn
        .prepare_cached(
            "SELECT json_group_array(json_object(\
               'id', p.id, \
               'body', CAST(p.body AS TEXT), \
               'created_at', p.created_at, \
               'author', u.username, \
               'like_count', (SELECT COUNT(*) FROM likes l WHERE l.post_id = p.id))) \
             FROM (SELECT id, user_id, body, created_at FROM posts \
                   INDEXED BY posts_created_at_id_idx \
                   ORDER BY created_at DESC, id DESC LIMIT ?1) p \
             JOIN users u ON u.id = p.user_id",
        )
        .map_err(|e| e.to_string())?;
    // json_group_array returns TEXT (rusqlite's Vec<u8> FromSql only
    // accepts BLOB — the Text case errored and silently demoted every
    // feed to the shim; the feed_sql/feed_shim gauges caught it)
    let feed_json: Option<String> = st
        .query_row([max as i64], |r| r.get(0))
        .map_err(|e| e.to_string())?;
    // an empty feed: the aggregate over zero rows yields NULL -> []
    let feed_json = feed_json.unwrap_or_else(|| "[]".to_string()).into_bytes();
    let mut out = Vec::with_capacity(feed_json.len() + 16);
    out.extend_from_slice(b"{\"posts\":");
    out.extend_from_slice(&feed_json);
    out.push(b'}');
    Ok(out)
}

pub fn fallback_feed(conn: &Connection, max: usize) -> Vec<PostFull> {
    let mut st = match conn.prepare(
        "SELECT p.id, p.user_id, p.body, p.created_at, u.username, \
         (SELECT COUNT(*) FROM likes l WHERE l.post_id = p.id) \
         FROM posts p JOIN users u ON u.id = p.user_id \
         ORDER BY p.created_at DESC, p.id DESC LIMIT ?1",
    ) {
        Ok(st) => st,
        Err(_) => return Vec::new(),
    };
    let mut rows = match st.query([max as i64]) {
        Ok(rows) => rows,
        Err(_) => return Vec::new(),
    };
    let mut out = Vec::new();
    while let Some(r) = rows.next().unwrap_or(None) {
        out.push(PostFull {
            id: r.get(0).unwrap_or_default(),
            user_id: r.get(1).unwrap_or_default(),
            body: r.get::<_, String>(2).unwrap_or_default().into_bytes(),
            created_at: r.get::<_, String>(3).unwrap_or_default().into_bytes(),
            author: r.get::<_, String>(4).unwrap_or_default().into_bytes(),
            like_count: r.get(5).unwrap_or_default(),
        });
    }
    out
}

// ---- writes (bundled SQLite; group commit is the pass layer's job) ----------

pub fn insert_post(conn: &Connection, user_id: i64, body: &[u8]) -> Result<(i64, Vec<u8>), String> {
    // prepared statements cache the query plan, not the data (rule 5
    // explicitly allows them) — re-parsing the SQL per write showed as
    // sqlite3RunParser+yy_reduce in the live profile
    conn.prepare_cached("INSERT INTO posts (user_id, body) VALUES (?1, ?2)")
        .map_err(|e| e.to_string())?
        .execute(rusqlite::params![user_id, body])
        .map_err(|e| e.to_string())?;
    let id = conn.last_insert_rowid();
    let created: Vec<u8> = conn
        .prepare_cached("SELECT created_at FROM posts WHERE id = ?1")
        .map_err(|e| e.to_string())?
        .query_row([id], |r| r.get::<_, String>(0))
        .map(|s| s.into_bytes())
        .map_err(|e| e.to_string())?;
    Ok((id, created))
}

/// true = first like (201), false = already liked (200).
pub fn insert_like(conn: &Connection, user_id: i64, post_id: i64) -> Result<bool, String> {
    conn.prepare_cached(
        "INSERT INTO likes (user_id, post_id) VALUES (?1, ?2) ON CONFLICT (user_id, post_id) DO NOTHING",
    )
    .map_err(|e| e.to_string())?
    .execute(rusqlite::params![user_id, post_id])
    .map_err(|e| e.to_string())?;
    Ok(conn.changes() > 0)
}

// ---- unified read surface with the degradation ladder -----------------------
// Rule 2 (arjay's ruling): the mmap reader is OFF the read path. The
// composite reads go plain SQL through the writer connection — SQLite
// is the database. (The shim serves the hot emit paths only.)

pub fn read_post(store: &Store, conn: &Connection, id: i64) -> Option<PostRow> {
    let _ = store;
    fallback_post(conn, id)
}

pub fn read_like_count(store: &Store, conn: &Connection, post_id: i64) -> Option<i64> {
    let _ = store;
    fallback_like_count(conn, post_id)
}

pub fn read_username(store: &Store, conn: &Connection, user_id: i64) -> Option<Vec<u8>> {
    let _ = store;
    fallback_username(conn, user_id)
}

pub fn read_feed(store: &Store, conn: &Connection, max: usize) -> Vec<PostFull> {
    let _ = store;
    fallback_feed(conn, max)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn setup() -> (Connection, Store, String) {
        let dir = std::env::temp_dir().join(format!("handlers-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let db = dir.join("handlers.db");
        let _ = std::fs::remove_file(&db);
        let conn = Connection::open(&db).unwrap();
        conn.pragma_update(None, "journal_mode", "WAL").unwrap();
        conn.pragma_update(None, "synchronous", "NORMAL").unwrap();
        conn.pragma_update(None, "wal_autocheckpoint", 0).unwrap();
        conn.execute_batch(
            "CREATE TABLE users (id INTEGER PRIMARY KEY, username TEXT NOT NULL UNIQUE, created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));
             CREATE TABLE posts (id INTEGER PRIMARY KEY, user_id INTEGER NOT NULL REFERENCES users(id), body TEXT NOT NULL, created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));
             CREATE TABLE likes (user_id INTEGER NOT NULL, post_id INTEGER NOT NULL, created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')), PRIMARY KEY (user_id, post_id));
             CREATE INDEX posts_created_at_id_idx ON posts (created_at DESC, id DESC);
             CREATE INDEX likes_post_id_idx ON likes (post_id);",
        )
        .unwrap();
        for i in 1..=10i64 {
            conn.execute("INSERT INTO users (username) VALUES (?1)", [format!("u{i}")]).unwrap();
        }
        for i in 1..=50i64 {
            conn.execute(
                "INSERT INTO posts (user_id, body) VALUES (?1, ?2)",
                rusqlite::params![i % 10 + 1, format!("body {i}")],
            )
            .unwrap();
        }
        for i in 1..=20i64 {
            conn.execute(
                "INSERT OR IGNORE INTO likes (user_id, post_id) VALUES (?1, ?2)",
                [(i % 10) + 1, (i * 2) % 50 + 1],
            )
            .unwrap();
        }
        let store = Store::open(db.to_str().unwrap(), "twelve-dollar-challenge").unwrap();
        (conn, store, db.to_string_lossy().into_owned())
    }

    #[test]
    fn shim_and_sql_agree() {
        let (conn, mut store, _dir) = setup();
        store.refresh_snapshot();
        assert!(store.shim_active(), "shim must be active after begin_pass");
        for id in 1..=50i64 {
            let mut out = Vec::new();
            let found = crate::shim_reader::post_get_emit(
                &mut store.shim.as_ref().unwrap().borrow_mut(),
                id,
                &mut out,
            )
            .unwrap();
            let row = fallback_post(&conn, id);
            assert_eq!(found, row.is_some(), "seek id {id}");
            if let Some(row) = row {
                let username = fallback_username(&conn, row.user_id).unwrap_or_default();
                let lc = fallback_like_count(&conn, id).unwrap();
                let want = format!(
                    "{{\"post\":{{\"id\":{},\"body\":\"{}\",\"created_at\":\"{}\",\"author\":\"{}\",\"like_count\":{}}}}}",
                    id,
                    String::from_utf8_lossy(&row.body),
                    String::from_utf8_lossy(&row.created_at),
                    String::from_utf8_lossy(&username),
                    lc,
                );
                assert_eq!(String::from_utf8_lossy(&out), want, "post id {id}");
            }
        }
        // write path: insert a post, refresh, it appears at the feed head
        let (id, _created) = insert_post(&conn, 3, b"new head post").unwrap();
        store.refresh_snapshot();
        let mut out = Vec::new();
        crate::shim_reader::feed_emit(&mut store.shim.as_ref().unwrap().borrow_mut(), 1, &mut out)
            .unwrap();
        let head = String::from_utf8_lossy(&out).into_owned();
        assert!(head.contains("\"new head post\""), "feed head body: {head}");
        assert!(head.contains(&format!("\"id\":{id}")), "feed head id: {head}");
        // like it via writer, refresh, count updates
        insert_like(&conn, 5, id).unwrap();
        store.refresh_snapshot();
        let lc = fallback_like_count(&conn, id).unwrap();
        assert_eq!(lc, 1, "fresh like visible after commit+refresh");
        let mut out = Vec::new();
        crate::shim_reader::post_get_emit(
            &mut store.shim.as_ref().unwrap().borrow_mut(),
            id,
            &mut out,
        )
        .unwrap();
        let body = String::from_utf8_lossy(&out).into_owned();
        assert!(body.contains("\"like_count\":1"), "like_count after like: {body}");
        let _ = std::fs::remove_dir_all(std::env::temp_dir().join(format!("handlers-{}", std::process::id())));
    }
}

#[cfg(test)]
mod ranking {
    use super::*;
    use crate::store::Store;

    /// In-process hotspot driver for callgrind (ch53-style ranking):
    /// valgrind --tool=callgrind cargo test --release ranking_driver
    /// then callgrind_annotate. Exercises feed emit + post get + parse.
    #[test]
    fn ranking_driver() {
        let db = std::env::var("RANKING_DB")
            .unwrap_or_else(|_| format!("{}/.cache/calib/seed.db", std::env::var("HOME").unwrap_or_else(|_| "/home".into())));
        let Ok(mut store) = Store::open(&db, "calib-secret") else {
            eprintln!("ranking driver: no seed DB — skipping");
            return;
        };
        // the shim reads only run inside a pass: open the read txn the
        // way the event loop does (otherwise this driver silently
        // profiles the SQL fallback — the 2026-12-03 profile lesson)
        store.refresh_snapshot();
        assert!(store.shim_active(), "shim must be active for the ranking driver");
        let mut out = Vec::with_capacity(1 << 16);
        let req_bytes: &[u8] =
            b"GET /posts/42 HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer abc\r\n\r\n";

        // warm-up
        let _ = reader_feed_emit(&store, 25, &mut out);
        let _ = reader_post_get_emit(&store, 42, &mut out);
        let _ = uring_http::http::parse(req_bytes);

        // measured loop: 1000 hot-path iterations
        for i in 0..1000i64 {
            out.clear();
            let id = 1 + (i % 50000);
            let _ = reader_feed_emit(&store, 25, &mut out);
            let _ = reader_post_get_emit(&store, id, &mut out);
            let parsed = uring_http::http::parse(req_bytes).expect("parses");
            std::hint::black_box(parsed);
            std::hint::black_box(&out);
        }
    }
}
