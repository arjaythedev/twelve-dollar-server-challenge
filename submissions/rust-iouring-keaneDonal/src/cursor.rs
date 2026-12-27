//! Request-local reads, with the original SQL path as the fallback.
use super::{body, post, Connection, Reply, Result};
use std::mem::MaybeUninit;
use std::ffi::c_void;
use std::ptr::NonNull;

#[repr(C)]
#[derive(Default, Clone, Copy)]
struct Row {
    id: i64,
    likes: i64,
    end: [u32; 3],
}

unsafe extern "C" {
    fn td_fetch(db: *mut rusqlite::ffi::sqlite3, feed: i32, id: i64,
                rows: *mut Row, text: *mut u8, capacity: u32) -> i32;
    fn td_batch_open(db: *mut rusqlite::ffi::sqlite3) -> *mut c_void;
    fn td_batch_read(scan: *mut c_void, feed: i32, id: i64,
                     rows: *mut Row, text: *mut u8, capacity: u32) -> i32;
    fn td_batch_json(scan: *mut c_void, feed: i32, id: i64,
                     text: *mut u8, capacity: u32) -> i32;
    fn td_batch_close(scan: *mut c_void);
}

/// Only used inside one dispatch pass. No rows survive a request.
pub(super) struct Batch<'db> {
    _db: &'db Connection,
    handle: NonNull<c_void>,
}

impl<'db> Batch<'db> {
    /// The caller must finish this batch before ending the transaction or
    /// executing any write. Only the event loop owns this SQLite connection.
    pub(super) unsafe fn open(db: &'db Connection) -> Result<Option<Self>> {
        if db.is_autocommit() {
            return Ok(None);
        }
        // BEGIN DEFERRED needs one real read to establish the snapshot.
        db.prepare_cached("SELECT 1 FROM main.sqlite_schema LIMIT 1")?
            .query_row([], |_| Ok(()))?;
        // SAFETY: the explicit read transaction pins this private database
        // until the caller closes the batch. The C allocation never moves.
        let ptr = unsafe { td_batch_open(db.handle()) };
        Ok(NonNull::new(ptr).map(|handle| Self { _db: db, handle }))
    }

    pub(super) fn read(&mut self, id: Option<i64>, close: bool) -> Option<Reply> {
        // Keep ordinary replies in the existing bounded response pool.
        // No stack copy or second UTF-8/escaping pass on the ASCII path.
        let mut out = body(if id.is_none() { 5120 } else { 384 });
        let start = out.len();
        let spare = out.spare_capacity_mut();
        let cap = spare.len().min(65536);
        // SAFETY: this batch exclusively owns the live cursors. The C
        // writer consumes at most cap bytes and retains no output pointer.
        let n = unsafe {
            td_batch_json(self.handle.as_ptr(), id.is_none() as i32, id.unwrap_or_default(),
                          spare.as_mut_ptr().cast(), cap as u32)
        };
        if n > 0 && n as usize <= cap {
            // SAFETY: a positive return guarantees a fully initialized
            // prefix of exactly n bytes, including both JSON delimiters.
            unsafe { out.set_len(start + n as usize) };
            return Some(Reply::new(200, out, close));
        }
        super::recycle(out);
        match n {
            0 if id.is_some() => Some(Reply::error(404, "post not found", close)),
            -2 => render(id, close, Source::Group(self)),
            _ => None, // close this batch and retry with the SQL reader
        }
    }
}

impl Drop for Batch<'_> {
    fn drop(&mut self) {
        // SAFETY: each successful open transfers exactly one handle to us.
        unsafe { td_batch_close(self.handle.as_ptr()) }
    }
}

pub(super) fn read(db: &Connection, id: Option<i64>, close: bool) -> Result<Option<Reply>> {
    // The guard keeps the schema loaded and the read transaction alive across
    // all table and index cursors, including a one-request dispatch pass.
    let mut guard = db.prepare_cached("SELECT 1 FROM main.sqlite_schema LIMIT 1")?;
    let mut snapshot = guard.query([])?;
    if snapshot.next()?.is_none() {
        return Ok(None);
    }
    Ok(render(id, close, Source::Single(db)))
}

enum Source<'a, 'db> {
    Single(&'a Connection),
    Group(&'a mut Batch<'db>),
}

fn render(id: Option<i64>, close: bool, source: Source<'_, '_>) -> Option<Reply> {
    const CAP: usize = 49152;
    let mut bytes = MaybeUninit::<[u8; CAP]>::uninit();
    let mut rows = [Row::default(); 20];
    let dest = rows.as_mut_ptr();
    let data = bytes.as_mut_ptr().cast();
    let feed = id.is_none() as i32;
    let key = id.unwrap_or_default();
    // SAFETY: the stepped statement or explicit batch pins the snapshot.
    // Both paths call td_rows which writes at most 20 descriptors and CAP
    // bytes and never retains these pointers.
    let n = unsafe {
        match source {
            Source::Single(db) => td_fetch(db.handle(), feed, key, dest, data, CAP as u32),
            Source::Group(batch) => td_batch_read(batch.handle.as_ptr(), feed, key, dest, data, CAP as u32),
        }
    };
    if !(0..=20).contains(&n) || (id.is_some() && n > 1) {
        return None;
    }
    if id.is_some() && n == 0 {
        return Some(Reply::error(404, "post not found", close));
    }
    let rows = &rows[..n as usize];
    let used = rows.last().map_or(0, |row| row.end[2] as usize);
    if used > CAP { return None; }
    // SAFETY: td_rows fills one uninterrupted prefix, in field order, and
    // reports a row count only after all of those fields have been copied.
    let data = unsafe { std::slice::from_raw_parts(bytes.as_ptr().cast::<u8>(), used) };
    // Validate once per result. str::get also checks each field boundary,
    // including the case where two malformed fields would form valid UTF-8.
    let page = std::str::from_utf8(data).ok()?;
    // Reserve the observed payload plus punctuation, keys and numbers.
    // Escaping and uncommon integer widths can grow the Vec normally.
    let mut out = body(14 + used + 102*rows.len());
    out.extend_from_slice(if id.is_some() { b"{\"post\":" } else { b"{\"posts\":[" });
    let mut offset = 0;
    for (i, row) in rows.iter().enumerate() {
        let mut fields = [""; 3];
        for (field, end) in fields.iter_mut().zip(row.end) {
            let end = end as usize;
            *field = page.get(offset..end)?;
            offset = end;
        }
        if i != 0 { out.push(b','); }
        post(&mut out, row.id, fields[0], fields[1], fields[2], row.likes);
    }
    if id.is_none() { out.push(b']'); }
    out.push(b'}');
    Some(Reply::new(200, out, close))
}

#[cfg(test)]
mod tests {
    use super::*;
    use super::super::{select, Reader};

    fn compare(db: &Connection, id: Option<i64>) {
        let direct = read(db, id, true).unwrap().unwrap_or_else(|| panic!("unexpected SQL fallback for {id:?}"));
        let sql = select(db, id, true, Reader::Scalar).unwrap();
        assert_eq!(&direct.data[direct.offset..], &sql.data[sql.offset..]);
    }

    #[test]
    fn bounded_json_matches_sql_and_never_touches_guard_bytes() {
        let db = Connection::open_in_memory().unwrap();
        db.execute_batch(include_str!("../schema.sql")).unwrap();
        db.execute_batch("INSERT INTO users(id,username) VALUES(1,'sample_00001');
            INSERT INTO posts(id,user_id,body) VALUES(-9223372036854775808,1,'abcdefghijklmnopqrstuvwxyz0123456789'),
                (9223372036854775807,1,'0123456789abcdef'), (0,1,'one'),
                (100000,1,printf('%064d',1)),(999999,1,printf('%077d',2));
            INSERT INTO likes(user_id,post_id) VALUES(1,0); BEGIN DEFERRED;").unwrap();
        {
            let scan = unsafe { Batch::open(&db) }.unwrap().unwrap();
            for id in [None, Some(i64::MIN), Some(i64::MAX), Some(0), Some(100000), Some(999999)] {
                let expected = select(&db, id, false, Reader::Scalar).unwrap();
                let expected = expected.data.split_at(super::super::SPACE).1;
                let mut buf = vec![0x80; expected.len()+2];
                for cap in 0..=expected.len() {
                    buf.fill(0x80);
                    let n = unsafe { td_batch_json(scan.handle.as_ptr(), id.is_none() as i32,
                        id.unwrap_or_default(), buf[1..].as_mut_ptr(), cap as u32) };
                    assert_eq!(buf[0], 0x80);
                    assert!(buf[cap+1..].iter().all(|&b| b==0x80));
                    if cap == expected.len() {
                        assert_eq!(n as usize, cap);
                        assert_eq!(&buf[1..=cap], expected);
                    } else { assert_eq!(n, -2); }
                }
            }
        }
        db.execute_batch("COMMIT").unwrap();
    }

    #[test]
    fn dense_point_seeks_and_fused_json_match_sql_across_snapshots() {
        let db=Connection::open_in_memory().unwrap();
        db.execute_batch("PRAGMA page_size=512;").unwrap();
        db.execute_batch(include_str!("../schema.sql")).unwrap();
        db.execute_batch("WITH RECURSIVE n(i) AS (VALUES(1) UNION ALL SELECT i+1 FROM n WHERE i<1024)
            INSERT INTO users(id,username) SELECT i+20000,printf('username_%d',i) FROM n;
            INSERT INTO posts(id,user_id,body) SELECT id+479999,id,printf('%0*d',16+id%96,id) FROM users;
            INSERT INTO likes(user_id,post_id) SELECT id,500007 FROM users WHERE id<20013;").unwrap();
        for update in [
            "",
            "DELETE FROM posts WHERE id%11=0 AND id!=500007;
             UPDATE posts SET user_id=20002,body=printf('%049d',77)||char(34) WHERE id=500008;
             UPDATE users SET username='λ' WHERE id=20008;",
            "UPDATE posts SET body=printf('%0280d',id) WHERE id%19=0;
             UPDATE posts SET created_at=printf('%023d',1)||char(92) WHERE id=500007;
             VACUUM;",
        ] {
            db.execute_batch(update).unwrap();
            db.execute_batch("BEGIN DEFERRED").unwrap();
            {
                let mut scan=unsafe {Batch::open(&db)}.unwrap().unwrap();
                for i in 0..1032 {
                    // Visit every slot in a different order from its neighbours.
                    let id=499996+(i*157)%1032;
                    for query in [Some(id), (i%43==0).then_some(id+1)] {
                        if query.is_none() && i%43!=1 {continue;}
                        let got=scan.read(query,false).expect("grouped reader");
                        let want=select(&db,query,false,Reader::Scalar).unwrap();
                        assert_eq!(&got.data[got.offset..],&want.data[want.offset..],"{query:?}");
                    }
                }
            }
            db.execute_batch("COMMIT").unwrap();
        }
    }

    #[test]
    fn grouped_json_retries_escapes_unicode_and_long_pages_in_the_same_snapshot() {
        let db = Connection::open_in_memory().unwrap();
        db.execute_batch(include_str!("../schema.sql")).unwrap();
        db.execute_batch("INSERT INTO users(id,username) VALUES(1,'ann');
            WITH RECURSIVE n(i) AS (VALUES(1) UNION ALL SELECT i+1 FROM n WHERE i<20)
            INSERT INTO posts(id,user_id,body) SELECT i,1,'normal' FROM n;").unwrap();
        for value in ["x".repeat(500), "🦀".repeat(260), "normal".to_owned()].into_iter()
            .chain((1..=33).flat_map(|i| ['"', '\\', '\0', '\n','é'].map(move |c|
                    format!("{}{c}{}", "a".repeat(i),"x".repeat(33-i))))) {
            db.execute("UPDATE posts SET body=?1", [&value]).unwrap();
            db.execute_batch("BEGIN DEFERRED").unwrap();
            {
                let mut scan = unsafe { Batch::open(&db) }.unwrap().unwrap();
                for id in [None, Some(12), Some(21), None] {
                    let actual = scan.read(id, true).expect("inline payload");
                    let sql = select(&db,id,true,Reader::Scalar).unwrap();
                    assert_eq!(&actual.data[actual.offset..], &sql.data[sql.offset..]);
                }
            }
            db.execute_batch("COMMIT").unwrap();
        }
    }

    #[test]
    fn adjacent_invalid_text_fields_cannot_share_a_codepoint() {
        let db = Connection::open_in_memory().unwrap();
        db.execute_batch(include_str!("../schema.sql")).unwrap();
        db.execute_batch("INSERT INTO users(id,username) VALUES(1,'ann');
            INSERT INTO posts(id,user_id,body,created_at)
            VALUES(1,1,CAST(x'41C2' AS TEXT),CAST(x'A142' AS TEXT));").unwrap();
        assert!(read(&db, Some(1), false).unwrap().is_none());
        db.execute_batch("BEGIN DEFERRED").unwrap();
        {
            let mut scan = unsafe { Batch::open(&db) }.unwrap().unwrap();
            assert!(scan.read(None, true).is_none());
        }
        db.execute_batch("COMMIT").unwrap();
    }

    #[test]
    fn consecutive_feed_rechecks_like_boundary_and_all_rows() {
        let db = Connection::open_in_memory().unwrap();
        db.execute_batch("PRAGMA page_size=512;").unwrap();
        db.execute_batch(include_str!("../schema.sql")).unwrap();
        db.execute_batch("WITH RECURSIVE n(i) AS (VALUES(1) UNION ALL SELECT i+1 FROM n WHERE i<32)
            INSERT INTO users(id,username) SELECT i,printf('sample_%04d',i) FROM n;
            INSERT INTO posts(id,user_id,body,created_at)
            SELECT 500000+id,id,printf('%074d',id),'2026-01-01T00:00:00.000Z' FROM users;").unwrap();
        for edit in [
            "",
            "INSERT INTO likes(user_id,post_id) VALUES(1,500012);",
            "INSERT INTO likes(user_id,post_id) VALUES(1,500013),(2,500013);",
            "INSERT INTO likes(user_id,post_id) VALUES(1,500032);",
            "DELETE FROM likes; UPDATE users SET username='updated' WHERE id=31;",
            "UPDATE posts SET body='escape'||char(34) WHERE id=500020;",
            "UPDATE posts SET created_at='2026-02-01T00:00:00.000Z' WHERE id=500001;",
        ] {
            db.execute_batch(edit).unwrap();
            db.execute_batch("BEGIN DEFERRED").unwrap();
            {
                let mut scan = unsafe { Batch::open(&db) }.unwrap().unwrap();
                for id in [None, Some(500001), None, Some(500013), None, None] {
                    let got = scan.read(id, false).unwrap();
                    let want = select(&db, id, false, Reader::Scalar).unwrap();
                    assert_eq!(&got.data[got.offset..], &want.data[want.offset..], "{edit} {id:?}");
                }
            }
            db.execute_batch("COMMIT").unwrap();
        }
    }

    #[test]
    fn grouped_scans_reseek_each_request_and_close_before_writes() {
        let db = Connection::open_in_memory().unwrap();
        db.execute_batch("PRAGMA page_size=512;").unwrap();
        db.execute_batch(include_str!("../schema.sql")).unwrap();
        assert!(unsafe { Batch::open(&db) }.unwrap().is_none());
        db.execute_batch("WITH RECURSIVE n(i) AS (VALUES(1) UNION ALL SELECT i+1 FROM n WHERE i<160)
            INSERT INTO users(id,username) SELECT i,printf('name_%d',i) FROM n;
            INSERT INTO posts(id,user_id,body,created_at)
            SELECT id*3,id,'test'||id,'2026-01-01T00:00:00.000Z' FROM users;
            INSERT INTO likes(user_id,post_id) SELECT id,468 FROM users;").unwrap();
        for update in [
            "DELETE FROM posts WHERE id=471;",
            "UPDATE posts SET created_at='2026-02-01T00:00:00.000Z' WHERE id IN (9,426,435);",
            "DELETE FROM likes; UPDATE users SET username='💜' WHERE id=156;",
            "DELETE FROM posts WHERE id>24;",
            "DELETE FROM posts;",
        ] {
            db.execute_batch(update).unwrap();
            db.execute_batch("BEGIN DEFERRED").unwrap();
            {
                let mut scan = unsafe { Batch::open(&db) }.unwrap().unwrap();
                for id in [None, Some(468), Some(471), None, Some(3), Some(9), None] {
                    let a = scan.read(id, true).expect("grouped reader");
                    let b = select(&db, id, true, Reader::Scalar).unwrap();
                    assert_eq!(&a.data[a.offset..], &b.data[b.offset..]);
                }
            }
            db.execute_batch("COMMIT").unwrap();
        }
    }

    #[test]
    fn exact_sql_equivalence_across_splits_gaps_and_mutations() {
        let db = Connection::open_in_memory().unwrap();
        db.execute_batch("PRAGMA page_size=512;").unwrap();
        db.execute_batch(include_str!("../schema.sql")).unwrap();
        compare(&db, None);
        compare(&db, Some(93));
        db.execute_batch("WITH RECURSIVE n(i) AS (VALUES(1) UNION ALL SELECT i+1 FROM n WHERE i<550)
            INSERT INTO users(id,username) SELECT i,printf('Å_%d',i) FROM n;
            INSERT INTO posts(id,user_id,body,created_at)
            SELECT id*11-21,id,'🦀'||char(0)||id,printf('2026-01-01T00:00:%02d.000Z',id%60)
            FROM users;
            INSERT INTO likes(user_id,post_id) SELECT id,628 FROM users;
            INSERT INTO likes(user_id,post_id) SELECT 2,id FROM posts WHERE user_id%3=0;").unwrap();
        db.execute_batch("BEGIN DEFERRED").unwrap();
        compare(&db, None);
        for id in (1..=550).map(|k| k*11-21).chain([0, i64::MIN, i64::MAX]) {
            compare(&db, Some(id));
        }
        db.execute_batch("COMMIT; DELETE FROM likes WHERE user_id%2=0 OR post_id>650;
            UPDATE users SET username='bob' WHERE id=59;
            DELETE FROM posts WHERE id>650;").unwrap();
        compare(&db, None);
        compare(&db, Some(628));
        db.execute_batch("DELETE FROM likes WHERE post_id>30; DELETE FROM posts WHERE id>30;").unwrap();
        compare(&db, None);
        db.execute("UPDATE posts SET body=?1 WHERE id=1", ["🦀".repeat(500)]).unwrap();
        assert!(read(&db, None, false).unwrap().is_none());
        assert!(read(&db, Some(1), false).unwrap().is_none());
    }
}
