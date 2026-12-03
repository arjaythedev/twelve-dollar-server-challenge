//! Scenario probes: pin down the begin_read rc=26 trigger and validate
//! the like_count fix approach (backward-walk to the run head).

use rusqlite::Connection;
use sqlite_btree::record::{decode_header, Field};
use sqlite_ffi::{BtreeConn, IndexCursor, TableCursor};

fn field_int(p: &[u8], f: &Field) -> Option<i64> {
    let b = &p[f.offset..f.offset + f.len];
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

fn setup(name: &str, with_writer: bool) -> (String, Option<Connection>) {
    let src = std::env::var("SEED").unwrap_or_else(|_| "seed/feed.db".into());
    let dir = std::env::temp_dir().join(format!(
        "shim_{}_{}_{}",
        name,
        std::process::id(),
        rand_tail()
    ));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let db_path = dir.join("feed.db");
    std::fs::copy(&src, &db_path).unwrap();
    let path = db_path.to_str().unwrap().to_string();
    let mut writer = None;
    if with_writer {
        let w = Connection::open(&path).unwrap();
        w.pragma_update(None, "journal_mode", "WAL").unwrap();
        w.pragma_update(None, "synchronous", "NORMAL").unwrap();
        w.pragma_update(None, "wal_autocheckpoint", 0).unwrap();
        w.pragma_update(None, "busy_timeout", 5000).unwrap();
        writer = Some(w);
    }
    (path, writer)
}

fn rand_tail() -> u64 {
    use std::time::{SystemTime, UNIX_EPOCH};
    SystemTime::now().duration_since(UNIX_EPOCH).unwrap().subsec_nanos() as u64
}

fn roots_of(writer: &Connection) -> (u32, u32) {
    let mut posts_root = 0u32;
    let mut likes_idx_root = 0u32;
    let mut st = writer
        .prepare("SELECT name, rootpage FROM sqlite_schema WHERE name IN ('posts','likes_post_id_idx')")
        .unwrap();
    let mut rows = st.query([]).unwrap();
    while let Some(r) = rows.next().unwrap() {
        let name: String = r.get(0).unwrap();
        let page: i64 = r.get(1).unwrap();
        match name.as_str() {
            "posts" => posts_root = page as u32,
            "likes_post_id_idx" => likes_idx_root = page as u32,
            _ => {}
        }
    }
    (posts_root, likes_idx_root)
}

/// Q1: pure read-only lifecycle over the seed (delete mode, no writer).
/// Does begin/end/begin/end alone produce rc=26?
#[test]
fn pure_lifecycle() {
    let (path, _) = setup("pure", false);
    let conn = BtreeConn::open_readonly(&path).unwrap();
    let mut open_txn = false;
    for pass in 0..4 {
        if open_txn {
            let rc = unsafe { sqlite_ffi::sqlite3_ffi_end_read(conn.btree) };
            eprintln!("pure pass {pass}: end_read rc={rc}");
            open_txn = false;
        }
        let rc = unsafe { sqlite_ffi::sqlite3_ffi_begin_read(conn.btree) };
        eprintln!("pure pass {pass}: begin_read rc={rc}");
        open_txn = rc == 0;
    }
}

/// Q2: writer in WAL mode (pragma-only, NO writes), shim lifecycle.
#[test]
fn wal_no_writes() {
    let (path, writer) = setup("wal", true);
    let (posts_root, likes_idx_root) = roots_of(writer.as_ref().unwrap());
    let conn = BtreeConn::open_readonly(&path).unwrap();
    let posts = TableCursor::table(conn.btree, posts_root).unwrap();
    let mut open_txn = false;
    for pass in 0..4 {
        if open_txn {
            let rc = unsafe { sqlite_ffi::sqlite3_ffi_end_read(conn.btree) };
            eprintln!("wal pass {pass}: end_read rc={rc}");
            open_txn = false;
        }
        let rc = unsafe { sqlite_ffi::sqlite3_ffi_begin_read(conn.btree) };
        eprintln!("wal pass {pass}: begin_read rc={rc}");
        open_txn = rc == 0;
        let ok = posts.moveto(250000);
        eprintln!("wal pass {pass}: moveto(250000)={ok}");
    }
}

/// Q3: writer + insert between passes (the full server pattern).
#[test]
fn wal_with_writes() {
    let (path, writer) = setup("wrw", true);
    let (posts_root, likes_idx_root) = roots_of(writer.as_ref().unwrap());
    let conn = BtreeConn::open_readonly(&path).unwrap();
    let posts = TableCursor::table(conn.btree, posts_root).unwrap();
    let likes = conn.asc_int_cursor(likes_idx_root).unwrap();
    let mut open_txn = false;
    for pass in 0..4 {
        if open_txn {
            let rc = unsafe { sqlite_ffi::sqlite3_ffi_end_read(conn.btree) };
            eprintln!("wrw pass {pass}: end_read rc={rc}");
            open_txn = false;
        }
        let rc = unsafe { sqlite_ffi::sqlite3_ffi_begin_read(conn.btree) };
        eprintln!("wrw pass {pass}: begin_read rc={rc}");
        open_txn = rc == 0;
        let ok = posts.moveto(250000);
        eprintln!("wrw pass {pass}: moveto(250000)={ok}");
        writer
            .as_ref()
            .unwrap()
            .execute(
                &format!("INSERT INTO likes (user_id, post_id, created_at) VALUES ({}, 500000, '2026-12-02T00:00:00.000Z')", 900000 + pass),
                [],
            )
            .unwrap();
        eprintln!("wrw pass {pass}: inserted like");
    }
}

/// Q3b: same as wal_with_writes but cursors are CLOSED before end_read
/// and reopened after begin_read each pass (the sqlite contract: no
/// cursors span a transaction boundary).
#[test]
fn wal_with_writes_cursor_churn() {
    let (path, writer) = setup("churn", true);
    let (posts_root, likes_idx_root) = roots_of(writer.as_ref().unwrap());
    let conn = BtreeConn::open_readonly(&path).unwrap();
    let mut open_txn = false;
    for pass in 0..6 {
        if open_txn {
            let rc = unsafe { sqlite_ffi::sqlite3_ffi_end_read(conn.btree) };
            eprintln!("churn pass {pass}: end_read rc={rc}");
            open_txn = false;
        }
        let rc = unsafe { sqlite_ffi::sqlite3_ffi_begin_read(conn.btree) };
        eprintln!("churn pass {pass}: begin_read rc={rc}");
        open_txn = rc == 0;
        // cursors opened INSIDE the txn, dropped before the next commit
        let posts = TableCursor::table(conn.btree, posts_root).unwrap();
        let _likes = conn.asc_int_cursor(likes_idx_root).unwrap();
        let ok = posts.moveto(250000);
        eprintln!("churn pass {pass}: moveto(250000)={ok}");
        writer
            .as_ref()
            .unwrap()
            .execute(
                &format!("INSERT INTO likes (user_id, post_id, created_at) VALUES ({}, 500000, '2026-12-02T00:00:00.000Z')", 900000 + pass),
                [],
            )
            .unwrap();
        eprintln!("churn pass {pass}: inserted like");
        drop(posts);
        drop(_likes);
    }
}

/// Q4: recovery map — after a failed begin_read, what do retry/end/begin do?
#[test]
fn recovery_map() {
    let (path, writer) = setup("rec", true);
    let (posts_root, _likes) = roots_of(writer.as_ref().unwrap());
    let conn = BtreeConn::open_readonly(&path).unwrap();
    let posts = TableCursor::table(conn.btree, posts_root).unwrap();
    let b = || unsafe { sqlite_ffi::sqlite3_ffi_begin_read(conn.btree) };
    let e = || unsafe { sqlite_ffi::sqlite3_ffi_end_read(conn.btree) };
    eprintln!("rec step1 begin: {}", b());
    eprintln!("rec step2 end: {}", e());
    eprintln!("rec step3 begin: {}", b());
    eprintln!("rec step4 retry begin: {}", b());
    eprintln!("rec step5 end: {}", e());
    eprintln!("rec step6 begin: {}", b());
    eprintln!("rec step7 end: {}", e());
    eprintln!("rec step8 begin: {}", b());
    let ok = posts.moveto(250000);
    eprintln!("rec final moveto: {ok}");
}

/// Q5: like_count fix validation — on a healthy txn, moveto then walk
/// BACKWARD to the run head, then count forward. Expect 5.
#[test]
fn like_count_fix_probe() {
    let (path, writer) = setup("lc", true);
    let (_, likes_idx_root) = roots_of(writer.as_ref().unwrap());
    let conn = BtreeConn::open_readonly(&path).unwrap();
    let likes = conn.asc_int_cursor(likes_idx_root).unwrap();
    unsafe { sqlite_ffi::sqlite3_ffi_begin_read(conn.btree) };

    let key_of = |likes: &IndexCursor| -> Option<i64> {
        let mut buf = [0u8; 512];
        let size = likes.payload_size() as usize;
        if size == 0 || size > buf.len() {
            return None;
        }
        let n = likes.payload_copy(&mut buf[..size]);
        if n < 0 {
            return None;
        }
        let mut f = [Field { serial_type: 0, offset: 0, len: 0 }; 8];
        let Ok(nf) = decode_header(&buf[..n as usize], &mut f) else {
            return None;
        };
        if nf.1 == 0 {
            return None;
        }
        field_int(&buf[..n as usize], &f[0])
    };

    for target in [1i64, 500000, 250000] {
        if !likes.moveto_i64(target) {
            eprintln!("lc {target}: moveto failed");
            continue;
        }
        eprintln!("lc {target}: landed on {:?}", key_of(&likes));
        // walk backward to the head of the equal run
        let mut back = 0;
        loop {
            if likes.prev() != 1 || likes.eof() {
                break;
            }
            match key_of(&likes) {
                Some(k) if k == target => back += 1,
                Some(k) => {
                    // stepped before the run: step forward once to re-enter
                    eprintln!("lc {target}: back-stepped past run (saw {k}), fwd");
                    if likes.next() != 1 {
                        eprintln!("lc {target}: fwd failed after back-step");
                    }
                    break;
                }
                None => break,
            }
        }
        // count forward
        let mut count = 0i64;
        loop {
            if likes.eof() {
                break;
            }
            match key_of(&likes) {
                Some(k) if k == target => count += 1,
                _ => break,
            }
            if likes.next() != 1 {
                break;
            }
        }
        eprintln!("lc {target}: backward steps={back}, forward count={count}");
    }
    unsafe { sqlite_ffi::sqlite3_ffi_end_read(conn.btree) };
}
