//! Q6: writer ON OUR AMALGAMATION vs system lib — does the shim's
//! begin_read survive writer commits when BOTH sides run the same
//! SQLite copy?

use rusqlite::Connection;
use sqlite_ffi::{BtreeConn, TableCursor};
use std::ffi::{CStr, CString};
use std::os::raw::{c_char};

fn setup(name: &str) -> String {
    let src = std::env::var("SEED").unwrap_or_else(|_| "seed/feed.db".into());
    let dir = std::env::temp_dir().join(format!(
        "same_{}_{}_{}",
        name,
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .subsec_nanos()
    ));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let db_path = dir.join("feed.db");
    std::fs::copy(&src, &db_path).unwrap();
    db_path.to_str().unwrap().to_string()
}

#[test]
fn same_lib_writer() {
    let path = setup("same");

    // rusqlite (system lib) only to read the roots — NOT for writes
    let writer = Connection::open(&path).unwrap();
    let mut posts_root = 0u32;
    let mut st = writer
        .prepare("SELECT rootpage FROM sqlite_schema WHERE name='posts'")
        .unwrap();
    posts_root = st
        .query_row([], |r| r.get::<_, i64>(0))
        .unwrap() as u32;

    // our-lib connection for the WRITES (READWRITE = 0x2)
    let cpath = CString::new(path.as_str()).unwrap();
    let mut wdb: *mut sqlite_ffi::sqlite3 = std::ptr::null_mut();
    let rc = unsafe { sqlite_ffi::sqlite3_open_v2(cpath.as_ptr(), &mut wdb, 0x2, std::ptr::null()) };
    assert_eq!(rc, 0, "open rw");
    let exec = |sql: &str| {
        let csql = CString::new(sql).unwrap();
        let mut err: *mut c_char = std::ptr::null_mut();
        let rc = unsafe {
            sqlite_ffi::sqlite3_exec(wdb, csql.as_ptr(), None, std::ptr::null_mut(), &mut err)
        };
        if !err.is_null() {
            let msg = unsafe { CStr::from_ptr(err).to_string_lossy().into_owned() };
            unsafe { sqlite_ffi::sqlite3_free(err.cast()) };
            panic!("exec '{sql}' rc={rc}: {msg}");
        }
        rc
    };
    let libver = unsafe {
        CStr::from_ptr(sqlite_ffi::sqlite3_libversion())
            .to_string_lossy()
            .into_owned()
    };
    eprintln!("same: our lib version = {libver}");

    exec("PRAGMA journal_mode=WAL");
    exec("PRAGMA wal_autocheckpoint=0");

    let conn = BtreeConn::open_readonly(&path).unwrap();
    let mut open_txn = false;
    for pass in 0..6 {
        if open_txn {
            let rc = unsafe { sqlite_ffi::sqlite3_ffi_end_read(conn.btree) };
            eprintln!("same pass {pass}: end_read rc={rc}");
            open_txn = false;
        }
        let rc = unsafe { sqlite_ffi::sqlite3_ffi_begin_read(conn.btree) };
        eprintln!("same pass {pass}: begin_read rc={rc}");
        open_txn = rc == 0;
        {
            let posts = TableCursor::table(conn.btree, posts_root).unwrap();
            let ok = posts.moveto(250000);
            eprintln!("same pass {pass}: moveto(250000)={ok}");
        }
        exec(&format!(
            "INSERT INTO likes (user_id, post_id, created_at) VALUES ({}, 500000, '2026-12-02T00:00:00.000Z')",
            900000 + pass
        ));
        eprintln!("same pass {pass}: inserted like (our lib)");
    }
    unsafe { sqlite_ffi::sqlite3_close_v2(wdb) };
}
