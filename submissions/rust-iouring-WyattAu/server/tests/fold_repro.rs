//! The checkpoint-corruption reproducer: the shim (raw B-tree, read
//! txn held across folds) + the writer (rusqlite INSERT batches
//! crossing the 1000-page autocheckpoint) + integrity_check after
//! each batch, from a fresh connection.
//!
//! If the DB corrupts here, the vector is the autocheckpoint fold
//! interacting with the shim's raw-B-tree state (the same pattern as
//! the server's pass loop). If clean after all batches, the vector is
//! elsewhere (the load pattern, the scale, the connection count).

use rusqlite::Connection;
use sqlite_ffi::{BtreeConn, TableCursor};

#[test]
fn fold_corruption_repro() {
    let dir = std::env::temp_dir().join(format!("ckpt_repro_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let db = dir.join("repro.db");
    let db_path = db.to_str().unwrap().to_string();

    // the schema creator: WAL + autocheckpoint 1000 + the schema + the
    // seed rows; then dropped (the shim and the writer open after)
    {
        let setup = Connection::open(&db).unwrap();
        setup
            .execute_batch(
                "PRAGMA journal_mode=WAL;
                 PRAGMA synchronous=NORMAL;
                 PRAGMA wal_autocheckpoint=1000;
                 CREATE TABLE users (id INTEGER PRIMARY KEY, username TEXT, created_at TEXT);
                 CREATE TABLE posts (id INTEGER PRIMARY KEY, user_id INTEGER, body TEXT, created_at TEXT);
                 CREATE TABLE likes (user_id INTEGER, post_id INTEGER, created_at TEXT, PRIMARY KEY (user_id, post_id));
                 CREATE INDEX likes_post_id_idx ON likes(post_id);
                 CREATE INDEX posts_created_at_id_idx ON posts(created_at DESC, id DESC);
                 CREATE INDEX posts_user_id_idx ON posts(user_id);
                 INSERT INTO users (id, username, created_at) VALUES (1, 'u1', '2025-01-01T00:00:00.000Z');
                 INSERT INTO posts (id, user_id, body, created_at) VALUES (1, 1, 'seed post one', '2025-01-01T00:00:00.000Z');",
            )
            .unwrap();
    }

    // the shim: open readonly + BEGIN the read txn — HELD ACROSS ALL
    // THE FOLDS (the server's pass-loop condition)
    let shim = BtreeConn::open_readonly(&db_path).unwrap();
    let posts_root: u32 = {
        let probe = Connection::open_with_flags(&db, rusqlite::OpenFlags::SQLITE_OPEN_READ_ONLY)
            .unwrap();
        probe
            .query_row(
                "SELECT rootpage FROM sqlite_schema WHERE name = 'posts'",
                [],
                |r| r.get::<_, i64>(0),
            )
            .unwrap() as u32
    };
    unsafe {
        let rc = sqlite_ffi::sqlite3_ffi_begin_read(shim.btree);
        assert_eq!(rc, 0, "the shim's begin_read failed");
    }
    // the shim's cursor: open once, held (the server holds the cursor
    // set across the pass; closed only at end_pass)
    let posts = TableCursor::table(shim.btree, posts_root).unwrap();
    let _ = posts.last();

    // the writer: its own connection; the autocheckpoint threshold
    let writer = Connection::open(&db).unwrap();
    writer.pragma_update(None, "journal_mode", "WAL").unwrap();
    writer.pragma_update(None, "synchronous", "NORMAL").unwrap();
    writer
        .pragma_update(None, "wal_autocheckpoint", 1000)
        .unwrap();
    let body = "x".repeat(500);

    let mut folds_seen = 0u32;
    let mut integrity_failures = 0u32;

    for batch in 0..80u32 {
        // the shim: walk a few rows (the reads INSIDE the open txn,
        // before the writer's next commit — the server's phase-1 shape)
        {
            let cursor = TableCursor::table(shim.btree, posts_root).unwrap();
            let _ = cursor.last();
            let _ = cursor.payload_size();
            // the cursor drops at the scope end (the pages unpinned)
        }

        // the writer: 2000 x ~550B rows ≈ crossing the 1000-page
        // autocheckpoint within this batch
        for i in 0..2000u32 {
            let id = batch * 2000 + i + 2;
            if let Err(e) = writer.execute(
                "INSERT INTO posts (id, user_id, body, created_at) VALUES (?1, 1, ?2, '2025-01-02T00:00:00.000Z')",
                rusqlite::params![id, body],
            ) {
                panic!("insert failed at id {id}: {e}");
            }
        }

        // the integrity: from a FRESH readonly connection (the
        // external view — catches the file-level corruption)
        let chk = Connection::open_with_flags(&db, rusqlite::OpenFlags::SQLITE_OPEN_READ_ONLY)
            .unwrap();
        let quick: String = chk
            .query_row("PRAGMA quick_check", [], |r| r.get(0))
            .unwrap();
        if quick != "ok" {
            integrity_failures += 1;
            eprintln!("CORRUPTION at batch {batch}: {quick}");
            break;
        }
        folds_seen += 1;
    }

    eprintln!("batches survived: {folds_seen}, integrity failures: {integrity_failures}");
    drop(posts);
    let _ = shim;
    let _ = writer;
    let _ = std::fs::remove_dir_all(&dir);
    assert_eq!(integrity_failures, 0, "the database corrupted under the fold loop");
}
