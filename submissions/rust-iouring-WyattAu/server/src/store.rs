//! Server-side store: the rusqlite writer, the pure-Rust mmap reader, and
//! the degradation ladder (REQ-URIK-R7): any reader fault falls back to the
//! bundled-SQLite path for that request; the server never returns wrong
//! data and never dies on reader faults.
//!
//! Pass protocol (ADR 0003/0004): reads go through the reader at the current
//! snapshot; writes batch through rusqlite in one transaction; COMMIT lands
//! before the pass's responses flush; reader.refresh() advances the snapshot
//! at the start of the NEXT pass.

use crate::jwt::KeyedMac;
use rusqlite::Connection;
use sqlite_btree::store::Store as ReaderStore;

pub struct Roots {
    pub users: u32,
    pub posts: u32,
    pub likes_idx: u32,
    pub posts_created_idx: u32,
    pub posts_user_idx: u32,
}

pub struct Store {
    pub writer: Connection,
    pub reader: Option<ReaderStore>,
    /// Rule-2-compliant read path: SQLite's own B-tree cursor API via
    /// the unmodified amalgamation. Tried first; falls back to the mmap
    /// reader, then bundled SQLite (the degradation ladder, R7).
    pub shim: Option<std::cell::RefCell<crate::shim_reader::ShimReader>>,
    pub roots: Roots,
    pub started: std::time::Instant,
    /// Keyed once at startup (P3: midstate reuse); cloned per request.
    pub keyed_mac: crate::jwt::KeyedMac,
    pub jwt_secret: String,
    pub fallback_reads: std::cell::Cell<u64>,
    /// the database path (the WAL-truncate gate stats "<path>-wal")
    db_path: String,
}

/// One decoded post row (reader path or fallback path — same shape).
#[derive(Debug, Clone)]
pub struct PostRow {
    pub id: i64,
    pub user_id: i64,
    pub body: Vec<u8>,
    pub created_at: Vec<u8>,
}

fn io_or_corrupt(_e: std::io::Error) -> sqlite_btree::ReaderError {
    sqlite_btree::ReaderError::Corrupt("io error")
}

impl Store {
    /// Open writer + reader; verify the exact schema layout (refuse to start
    /// on mismatch — the reader decodes fixed column orders).
    pub fn open(path: &str, jwt_secret: &str) -> Result<Self, String> {
        let writer = Connection::open(path).map_err(|e| e.to_string())?;
        writer.pragma_update(None, "journal_mode", "WAL").map_err(|e| e.to_string())?;
        writer.pragma_update(None, "synchronous", "NORMAL").map_err(|e| e.to_string())?;
        // CORRUPTION BISECT RESULT: checkpointing OFF (see the policy
        // comment below — with checkpointing ON the WAL reached 30,993
        // pages unfolded and the database file corrupted).
        writer.pragma_update(None, "wal_autocheckpoint", 0).map_err(|e| e.to_string())?;
        // after the sidecar's TRUNCATE checkpoints, the WAL file resets
        // to zero; this bound keeps the file small even when
        // checkpointing is disabled (the corruption-bisect configs)
        writer.pragma_update(None, "journal_size_limit", 4 * 1024 * 1024)
            .map_err(|e| e.to_string())?;
        // the shim's read txn holds a WAL read-mark across passes; the
        // writer's lock attempts must retry (not insta-BUSY) — the 500s
        // under load were exactly this
        writer.pragma_update(None, "busy_timeout", 5000).map_err(|e| e.to_string())?;
        writer.pragma_update(None, "temp_store", "MEMORY").map_err(|e| e.to_string())?;
        // Checkpoint policy (design v3 — the third attempt, informed by
        // the two failed designs in CL-014b): a side thread runs
        // PRAGMA wal_checkpoint(TRUNCATE) every 2s with busy_timeout 0.
        // - No gate: TRUNCATE resets the WAL FILE to zero on success, so
        //   a file-size gate could never close (the v2 failure — a
        //   PASSIVE fold never shrinks the file).
        // - busy_timeout 0: if the loop holds locks (a pass mid-write,
        //   the shim's read txn open), the checkpoint is SKIPPED — it
        //   never stalls the loop (the v1 failure: unconditional 3.3Hz
        //   PASSIVE checkpoints + fsyncs starved the writer, 7% like
        //   failures).
        // - The TRUNCATE only completes in reader-free windows (the
        //   shim's read txn closes at each pass boundary), so the WAL
        //   stays bounded at ~2s of writes and every fold is
        //   sqlite-native from a single connection — no torn pages.
        writer.pragma_update(None, "wal_autocheckpoint", 0).map_err(|e| e.to_string())?;
        // after the sidecar's TRUNCATE checkpoints, the WAL file resets
        // to zero; this bound keeps the file small even when
        // checkpointing is disabled (the corruption-bisect configs)
        writer.pragma_update(None, "journal_size_limit", 4 * 1024 * 1024)
            .map_err(|e| e.to_string())?;
        let ckpt_path = path.to_string();
        std::thread::Builder::new()
            .name("wal-ckpt".into())
            .spawn(move || {
                let Ok(conn) = Connection::open(&ckpt_path) else { return };
                let _ = conn.pragma_update(None, "busy_timeout", 0);
                loop {
                    std::thread::sleep(std::time::Duration::from_millis(2_000));
                    let _ = conn
                        .query_row("PRAGMA wal_checkpoint(TRUNCATE)", [], |r| Ok(()));
                }
            })
            .map_err(|e| format!("checkpoint thread: {e}"))?;
        // the writer re-reads its own recent pages for the fallback
        // queries and the created_at read-backs — the ladder's write
        // share is ~14% and its read-backs touch the hot tail, which
        // the adaptive budget's tail share covers (CL-031/CL-032)
        let writer_cache = crate::shim_reader::adaptive_cache_kib(path) / 4;
        writer.pragma_update(None, "cache_size", writer_cache).map_err(|e| e.to_string())?;
        writer.pragma_update(None, "mmap_size", 0i64).map_err(|e| e.to_string())?;

        // layout verification: column order must match what the reader decodes
        let expect: &[(&str, &str)] = &[
            ("users", ",id,username,created_at"),
            ("posts", ",id,user_id,body,created_at"),
            ("likes", ",user_id,post_id,created_at"),
        ];
        for (table, want) in expect {
            let mut st = writer
                .prepare(&format!("PRAGMA table_info({table})"))
                .map_err(|e| e.to_string())?;
            let mut got = String::new();
            let mut rows = st.query([]).map_err(|e| e.to_string())?;
            while let Some(r) = rows.next().map_err(|e| e.to_string())? {
                let name: String = r.get(1).map_err(|e| e.to_string())?;
                got.push(',');
                got.push_str(&name);
            }
            if got != *want {
                return Err(format!("layout mismatch for {table}: got [{got}] want [{want}]"));
            }
        }

        let mut roots = Roots { users: 0, posts: 0, likes_idx: 0, posts_created_idx: 0, posts_user_idx: 0 };
        {
            let mut st = writer
                .prepare("SELECT name, rootpage FROM sqlite_schema WHERE name IN ('users','posts','likes_post_id_idx','posts_created_at_id_idx','posts_user_id_idx')")
                .map_err(|e| e.to_string())?;
            let mut rows = st.query([]).map_err(|e| e.to_string())?;
            while let Some(r) = rows.next().map_err(|e| e.to_string())? {
                let name: String = r.get(0).map_err(|e| e.to_string())?;
                let page: i64 = r.get(1).map_err(|e| e.to_string())?;
                match name.as_str() {
                    "users" => roots.users = page as u32,
                    "posts" => roots.posts = page as u32,
                    "likes_post_id_idx" => roots.likes_idx = page as u32,
                    "posts_created_at_id_idx" => roots.posts_created_idx = page as u32,
                    "posts_user_id_idx" => roots.posts_user_idx = page as u32,
                    _ => {}
                }
            }
        }
        if roots.users == 0 || roots.posts == 0 || roots.likes_idx == 0 {
            return Err("rootpage lookup failed".into());
        }

        // The mmap reader (sqlite-btree's own file-format engine) is NOT
        // opened in the server: rule 2 keeps it off the read path and the
        // benchmark box's 2 GB RAM has no room for a second pager. It
        // lives on as the published oracle-validated crate + its own tests.
        let reader: Option<ReaderStore> = None;
        let shim = match crate::shim_reader::ShimReader::open(path, &roots) {
            Ok(s) => Some(std::cell::RefCell::new(s)),
            Err(e) => {
                eprintln!("store: shim reader unavailable ({e}); reads fall back");
                None
            }
        };
        Ok(Self {
            writer,
            reader,
            shim,
            roots,
            started: std::time::Instant::now(),
            keyed_mac: KeyedMac::new(jwt_secret.as_bytes()),
            jwt_secret: jwt_secret.to_string(),
            fallback_reads: std::cell::Cell::new(0),
            db_path: path.to_string(),
        })
    }

    fn open_reader(path: &str) -> Result<ReaderStore, sqlite_btree::ReaderError> {
        sqlite_btree::store::Store::open(path)
    }

    /// Reader access; None once a fatal reader fault switched the store to
    /// full-fallback mode (all reads via rusqlite for the rest of the run).
    pub fn reader(&self) -> Option<&ReaderStore> {
        self.reader.as_ref()
    }

    /// Fatal reader fault: drop the reader permanently.
    pub fn disable_reader(&mut self) {
        self.reader = None;
        eprintln!("store: reader disabled; all reads via bundled sqlite (fallback)");
    }

    /// True only when the shim holds an open read txn with bound
    /// cursors. When false, the handlers MUST use the SQL fallback —
    /// reading through raw cursors without a txn is the undefined
    /// snapshot that produced the wrong like_counts (2026-12-02).
    pub fn shim_active(&self) -> bool {
        self.shim
            .as_ref()
            .map(|s| s.borrow().active())
            .unwrap_or(false)
    }

    pub fn note_fallback(&self) {
        self.fallback_reads.set(self.fallback_reads.get() + 1);
    }

    /// Advance the shim snapshot after write batches committed through
    /// the writer connection.
    pub fn refresh_snapshot(&mut self) {
        // shim: close the previous pass's read txn first — this opens
        // the READER-FREE WINDOW for the WAL TRUNCATE checkpoint below
        // (rule 5: reads as-of the serving pass; failures fall back to
        // plain SQL — never the mmap reader, rule 2)
        if let Some(shim) = &self.shim {
            if let Err(e) = shim.borrow_mut().end_pass() {
                eprintln!("store: shim end_pass failed ({e}); reads fall back to SQL this pass");
            }
        }
        // bound the WAL: TRUNCATE in the reader-free window (a PASSIVE
        // fold against the shim's open read mark never progresses — the
        // 30,993-page WAL, 2026-12-03); 16MB threshold
        let wal = format!("{}-wal", self.db_path);
        let wal_bytes = std::fs::metadata(&wal).map(|m| m.len()).unwrap_or(0);
        if wal_bytes > 16 * 1024 * 1024 {
            let _ = self.writer.query_row(
                "PRAGMA wal_checkpoint(TRUNCATE)",
                [],
                |r| Ok(()),
            );
        }
        // reopen the shim's read txn + cursors for the new pass
        if let Some(shim) = &self.shim {
            if let Err(e) = shim.borrow_mut().begin_pass() {
                eprintln!("store: shim begin_pass failed ({e}); reads fall back to SQL this pass");
            }
        }
    }

    pub fn writer_conn(&self) -> &Connection {
        &self.writer
    }

    pub fn health_db(&self) -> bool {
        self.writer
            .query_row("SELECT 1", [], |_| Ok(()))
            .is_ok()
    }

    pub fn uptime_s(&self) -> u64 {
        self.started.elapsed().as_secs()
    }
}
