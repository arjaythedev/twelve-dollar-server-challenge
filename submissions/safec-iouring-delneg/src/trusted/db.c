/* SQLite (trusted C; contract in src/types/td.h): the stock, unmodified SQLite 3.54.1 amalgamation is #included here,
** so this file reaches SQLite's B-tree layer (sqlite3Btree*) for the reads of GET /feed and GET /posts/:id, the way
** rust-iouring-kensac and the author's objc-uring-delneg do. Nothing here writes SQLite's private state: cursors are
** opened, moved and closed, payloads are read, and only search keys of our own are built.
**
** What crosses to the checked side is copies: record bytes go into the caller's buffer, and the caller (src/record.c,
** checked) decodes them. Index keys (feed ids, like counts) are decoded here, as an SQL engine would, because they
** are a few bytes each and there are ~100 per feed.
**
** Also here: one transaction per loop pass, the writes, a page cache through SQLITE_CONFIG_PCACHE2 (pcache1 with an
** xRekey of its own), a VFS over unix-excl that writes a commit's WAL frames with one pwrite, and the checkpoint
** thread. Ported from the author's fsharp-uring-delneg (Db.fs, Vfs.fs, Pcache.fs). */
#include "sqlite3.c"

#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/syscall.h>

#include "../types/td.h"

_Static_assert(SQLITE_VERSION_NUMBER == 3054001, "check db.c against this SQLite version");

static sqlite3 *td_db;
static sqlite3_stmt *td_sHealth, *td_sFeed, *td_sPost, *td_sCreate, *td_sLike, *td_sExists, *td_sBegin, *td_sCommit, *td_sRollback, *td_sNewest;
static _Atomic int td_walFrames;
static int td_carried;
static char td_errbuf[256];
static const char *td_vfsName = "unix-excl";
static int td_dbErrors;

static void td_logerr(const char *what, int rc) {
    td_dbErrors++;
    if (td_dbErrors <= 20 || td_dbErrors % 1000 == 0)
        fprintf(stderr, "sqlite %s failed: rc %d extended %d %s (%d so far)\n", what, rc, sqlite3_extended_errcode(td_db),
                sqlite3_errmsg(td_db), td_dbErrors);
}

/* ------------------------------------------------------------------ page cache: pcache1 with its own xRekey
** A B-tree split that puts its new pages in order swaps two of them through a temporary page number, the lock-byte
** page's (262,145 for 4,096-byte pages). pcache1 remembers the largest page number it has held and lowers it only when
** a truncate walks the cache, so after every such swap the next commit's truncate scans pcache1's whole hash table to
** find nothing. Here the page waits out the swap under number 0, which SQLite never gives a page. */
static sqlite3_pcache_methods2 td_pcBase, td_pcOurs;
static unsigned td_tempKey;

static void td_pc_rekey(sqlite3_pcache *p, sqlite3_pcache_page *pg, unsigned oldKey, unsigned newKey) {
    unsigned t = td_tempKey;
    if (t && (newKey == t || oldKey == t)) td_pcBase.xRekey(p, pg, oldKey == t ? 0 : oldKey, newKey == t ? 0 : newKey);
    else td_pcBase.xRekey(p, pg, oldKey, newKey);
}

static int td_pc_install(void) {
    if (sqlite3_config(SQLITE_CONFIG_GETPCACHE2, &td_pcBase) != SQLITE_OK || !td_pcBase.xRekey) return 0;
    td_pcOurs = td_pcBase;
    td_pcOurs.xRekey = td_pc_rekey;
    return sqlite3_config(SQLITE_CONFIG_PCACHE2, &td_pcOurs) == SQLITE_OK;
}

/* ------------------------------------------------------------------ WAL writes: one pwrite per commit
** SQLite writes a transaction's frames one after another, each as two writes (its 24-byte header, then the page).
** While the loop thread runs COMMIT, writes that continue where the previous one ended go into a buffer, which goes to
** the file when the commit frame's page arrives (a frame header with a non-zero database size marks the commit
** frame), inside SQLite's own call: the commit is in the kernel before SQLite publishes it in the WAL index and before
** COMMIT returns, and the buffer is empty whenever SQLite isn't inside that call. Any other write, and every read,
** sync, truncate and close of that file, writes the buffer first. */
#define WB_CAP (4u << 20)
#define WB_MAXWRITE 0x1ffff /* the unix VFS hands at most 131,071 bytes to one pwrite and calls a longer one a full disk */
static sqlite3_vfs td_wbVfs, *td_wbBase;
static sqlite3_io_methods td_wbMethods;
static const sqlite3_io_methods *td_wbReal;
static int (*td_bClose)(sqlite3_file *);
static int (*td_bRead)(sqlite3_file *, void *, int, sqlite3_int64);
static int (*td_bWrite)(sqlite3_file *, const void *, int, sqlite3_int64);
static int (*td_bTruncate)(sqlite3_file *, sqlite3_int64);
static int (*td_bSync)(sqlite3_file *, int);
static uint8_t *td_wbBuf;
static sqlite3_file *td_wbFile;
static sqlite3_int64 td_wbOff;
static uint32_t td_wbLen;
static int td_wbCommitPending;
static _Thread_local int td_inCommit;
static pthread_mutex_t td_wbGate = PTHREAD_MUTEX_INITIALIZER;

static int td_wb_flush(void) {
    int rc = SQLITE_OK;
    uint32_t done = 0;
    while (rc == SQLITE_OK && done < td_wbLen) {
        uint32_t n = td_wbLen - done < WB_MAXWRITE ? td_wbLen - done : WB_MAXWRITE;
        rc = td_bWrite(td_wbFile, td_wbBuf + done, (int)n, td_wbOff + done);
        done += n;
    }
    td_wbLen = 0;
    td_wbCommitPending = 0;
    return rc;
}

static int td_wb_write(sqlite3_file *f, const void *p, int amt, sqlite3_int64 off) {
    if (td_inCommit && (uint32_t)amt <= WB_CAP) {
        int rc = SQLITE_OK;
        if (td_wbLen && (f != td_wbFile || off != td_wbOff + td_wbLen || td_wbLen + (uint32_t)amt > WB_CAP) && f == td_wbFile) rc = td_wb_flush();
        if (rc) return rc;
        if (td_wbLen == 0 || f == td_wbFile) {
            if (td_wbLen == 0) { td_wbFile = f; td_wbOff = off; }
            memcpy(td_wbBuf + td_wbLen, p, (size_t)amt);
            td_wbLen += (uint32_t)amt;
            if (td_wbCommitPending) return td_wb_flush(); /* the commit frame's page: the commit goes to the file now */
            if (amt == 24) {
                const uint8_t *q = p;
                td_wbCommitPending = (q[4] | q[5] | q[6] | q[7]) != 0;
            }
            return SQLITE_OK;
        }
        return td_bWrite(f, p, amt, off); /* another handle */
    }
    /* outside COMMIT (or another thread) the buffer is empty: straight through */
    if (td_inCommit && td_wbLen && f == td_wbFile) {
        int rc = td_wb_flush();
        if (rc) return rc;
    }
    return td_bWrite(f, p, amt, off);
}
static int td_wb_read(sqlite3_file *f, void *p, int amt, sqlite3_int64 off) {
    if (td_inCommit && td_wbLen && f == td_wbFile) { int rc = td_wb_flush(); if (rc) return rc; }
    return td_bRead(f, p, amt, off);
}
static int td_wb_truncate(sqlite3_file *f, sqlite3_int64 size) {
    if (td_inCommit && td_wbLen && f == td_wbFile) { int rc = td_wb_flush(); if (rc) return rc; }
    return td_bTruncate(f, size);
}
static int td_wb_sync(sqlite3_file *f, int flags) {
    if (td_inCommit && td_wbLen && f == td_wbFile) { int rc = td_wb_flush(); if (rc) return rc; }
    return td_bSync(f, flags);
}
static int td_wb_close(sqlite3_file *f) {
    int rc = SQLITE_OK;
    if (td_inCommit && td_wbLen && f == td_wbFile) rc = td_wb_flush();
    if (td_inCommit && f == td_wbFile && !td_wbLen) td_wbFile = 0;
    int rc2 = td_bClose(f);
    return rc ? rc : rc2;
}

static int td_wb_open(sqlite3_vfs *v, sqlite3_filename name, sqlite3_file *f, int flags, int *out) {
    (void)v;
    int rc = td_wbBase->xOpen(td_wbBase, name, f, flags, out);
    if (rc != SQLITE_OK || !(flags & SQLITE_OPEN_WAL) || !f->pMethods) return rc;
    pthread_mutex_lock(&td_wbGate);
    if (!td_wbReal) {
        const sqlite3_io_methods *m = f->pMethods;
        if (m->iVersion >= 3) {
            td_wbMethods = *m;
            td_bClose = m->xClose; td_bRead = m->xRead; td_bWrite = m->xWrite; td_bTruncate = m->xTruncate; td_bSync = m->xSync;
            td_wbMethods.xClose = td_wb_close; td_wbMethods.xRead = td_wb_read; td_wbMethods.xWrite = td_wb_write;
            td_wbMethods.xTruncate = td_wb_truncate; td_wbMethods.xSync = td_wb_sync;
            td_wbReal = m;
        }
    }
    if (td_wbReal && f->pMethods == td_wbReal) f->pMethods = &td_wbMethods;
    pthread_mutex_unlock(&td_wbGate);
    return rc;
}

static int td_wb_register(void) {
    td_wbBase = sqlite3_vfs_find("unix-excl");
    if (!td_wbBase) return 0;
    td_wbBuf = malloc(WB_CAP);
    if (!td_wbBuf) return 0;
    td_wbVfs = *td_wbBase;
    td_wbVfs.pNext = 0;
    td_wbVfs.zName = "td-excl";
    td_wbVfs.xOpen = td_wb_open;
    return sqlite3_vfs_register(&td_wbVfs, 0) == SQLITE_OK;
}

/* ------------------------------------------------------------------ opening */

static int td_exec(const char *sql) {
    int rc = sqlite3_exec(td_db, sql, 0, 0, 0);
    if (rc) fprintf(stderr, "%s: %s\n", sql, sqlite3_errmsg(td_db));
    return rc;
}
static sqlite3_stmt *td_prep(const char *sql) {
    sqlite3_stmt *s = 0;
    if (sqlite3_prepare_v3(td_db, sql, -1, SQLITE_PREPARE_PERSISTENT, &s, 0)) {
        fprintf(stderr, "prepare %s: %s\n", sql, sqlite3_errmsg(td_db));
        return 0;
    }
    return s;
}
static i64 td_scalar(const char *sql) {
    sqlite3_stmt *s = 0;
    i64 v = INT64_MIN;
    if (sqlite3_prepare_v2(td_db, sql, -1, &s, 0) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW) v = sqlite3_column_int64(s, 0);
    sqlite3_finalize(s);
    return v;
}

static int td_wal_hook(void *a, sqlite3 *d, const char *name, int frames) {
    (void)a; (void)d; (void)name;
    atomic_store_explicit(&td_walFrames, frames, memory_order_relaxed);
    return SQLITE_OK;
}

static int td_bt_init(void);

int db_open(const char *path, int cache_kb, int warm, int btree, int walbuf, int pcache) {
    int pc = pcache && td_pc_install();
    if (sqlite3_initialize() != SQLITE_OK) { fprintf(stderr, "sqlite3_initialize failed\n"); return -1; }
    if (walbuf && td_wb_register()) td_vfsName = "td-excl";
    if (sqlite3_open_v2(path, &td_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, td_vfsName) != SQLITE_OK) {
        fprintf(stderr, "open %s: %s\n", path, td_db ? sqlite3_errmsg(td_db) : "out of memory");
        return -1;
    }
    char sql[96];
    if (td_exec("PRAGMA journal_mode=WAL") || td_exec("PRAGMA synchronous=NORMAL") || td_exec("PRAGMA mmap_size=0") ||
        td_exec("PRAGMA temp_store=MEMORY") || td_exec("PRAGMA journal_size_limit=0")) return -1;
    snprintf(sql, sizeof sql, "PRAGMA cache_size=-%d", cache_kb);
    if (td_exec(sql)) return -1;
    /* A WAL left by an earlier run is copied into the database and emptied now: this run's WAL starts at zero. */
    sqlite3_exec(td_db, "PRAGMA wal_checkpoint(TRUNCATE)", 0, 0, 0);
    sqlite3_wal_hook(td_db, td_wal_hook, 0); /* also turns SQLite's automatic checkpoints off */
    if (td_exec("SELECT count(*) FROM sqlite_schema")) return -1;
    if (pc && td_scalar("PRAGMA page_size") == 4096) td_tempKey = 0x40000000u / 4096u + 1u;
    td_sHealth = td_prep("SELECT 1");
    const char *post = "SELECT p.id, p.body, p.created_at, u.username, (SELECT count(*) FROM likes l WHERE l.post_id = p.id) "
                       "FROM posts p JOIN users u ON u.id = p.user_id ";
    char q[512];
    snprintf(q, sizeof q, "%sORDER BY p.created_at DESC, p.id DESC LIMIT 20", post);
    td_sFeed = td_prep(q);
    snprintf(q, sizeof q, "%sWHERE p.id = ?1", post);
    td_sPost = td_prep(q);
    /* No RETURNING (it buffers its rows in an ephemeral table set up per insert): created_at is bound in the column
    ** default's format, and the id comes from sqlite3_last_insert_rowid. */
    td_sCreate = td_prep("INSERT INTO posts (user_id, body, created_at) VALUES (?1, ?2, ?3)");
    td_sLike = td_prep("INSERT INTO likes (user_id, post_id, created_at) SELECT ?1, ?2, ?3 WHERE EXISTS "
                 "(SELECT 1 FROM posts WHERE id = ?2) ON CONFLICT DO NOTHING");
    td_sExists = td_prep("SELECT 1 FROM posts WHERE id = ?1");
    td_sBegin = td_prep("BEGIN");
    td_sCommit = td_prep("COMMIT");
    td_sRollback = td_prep("ROLLBACK");
    td_sNewest = td_prep("SELECT id FROM posts ORDER BY created_at DESC, id DESC LIMIT ?1");
    if (!td_sHealth || !td_sFeed || !td_sPost || !td_sCreate || !td_sLike || !td_sExists || !td_sBegin || !td_sCommit || !td_sRollback || !td_sNewest) return -1;
    if (warm) {
        /* Writes land on random leaves of these indexes and authors on random rows of users: read now, while memory is
        ** plentiful, they sit in SQLite's page cache (anonymous memory) instead of being read one by one later. */
        sqlite3_exec(td_db, "SELECT sum(user_id) FROM likes INDEXED BY sqlite_autoindex_likes_1", 0, 0, 0);
        sqlite3_exec(td_db, "SELECT sum(user_id) FROM posts INDEXED BY posts_user_id_idx", 0, 0, 0);
        sqlite3_exec(td_db, "SELECT sum(length(username)) FROM users", 0, 0, 0);
    }
    fprintf(stderr, "SQLite %s, VFS %s, page cache %s\n", sqlite3_libversion(), td_vfsName, pc ? "pcache1 + xRekey" : "pcache1");
    return btree ? td_bt_init() : 0;
}

/* ------------------------------------------------------------------ transactions */

enum { C_TOP, C_POSTS, C_USERS, C_LIKES, C_FEEDPOST, C_AUTHOR = C_FEEDPOST + 20, C_COUNT = C_AUTHOR + 20 };
static BtCursor *td_cur[C_COUNT];
static u8 td_isOpen[C_COUNT];

static void td_end_cursors(void) {
    for (int i = 0; i < C_COUNT; i++)
        if (td_isOpen[i]) { sqlite3BtreeCloseCursor(td_cur[i]); td_isOpen[i] = 0; }
}

int db_carrying(void) { return td_carried; }

int db_begin(void) {
    if (td_carried && !sqlite3_get_autocommit(td_db)) return 1;
    td_carried = 0;
    int rc = sqlite3_step(td_sBegin);
    sqlite3_reset(td_sBegin);
    if (rc != SQLITE_DONE) td_logerr("BEGIN", rc);
    return rc == SQLITE_DONE;
}

void db_keep(void) { td_carried = 1; }

int db_commit(void) {
    td_carried = 0;
    td_end_cursors();
    td_inCommit = 1;
    int rc = sqlite3_step(td_sCommit);
    int f = td_wbLen ? td_wb_flush() : SQLITE_OK; /* a commit frame that was never recognized goes out now */
    td_inCommit = 0;
    if (rc != SQLITE_DONE) td_logerr("COMMIT", rc);
    else if (f != SQLITE_OK) td_logerr("WAL write", f);
    sqlite3_reset(td_sCommit);
    return rc == SQLITE_DONE && f == SQLITE_OK;
}

void db_rollback(void) {
    td_carried = 0;
    td_end_cursors();
    if (!sqlite3_get_autocommit(td_db)) {
        sqlite3_step(td_sRollback);
        sqlite3_reset(td_sRollback);
    }
}

int db_health(void) {
    int rc = sqlite3_step(td_sHealth);
    sqlite3_reset(td_sHealth);
    if (rc != SQLITE_ROW) snprintf(td_errbuf, sizeof td_errbuf, "%s", sqlite3_errmsg(td_db));
    return rc == SQLITE_ROW;
}

const char *db_errmsg(void) { return td_errbuf; }
int db_wal_frames(void) { return atomic_load_explicit(&td_walFrames, memory_order_relaxed); }

/* ------------------------------------------------------------------ writes */

int64_t db_create(int64_t uid, const uint8_t *body, uint32_t n, const uint8_t *ts) {
    sqlite3_bind_int64(td_sCreate, 1, uid);
    sqlite3_bind_text(td_sCreate, 2, (const char *)body, (int)n, SQLITE_STATIC);
    sqlite3_bind_text(td_sCreate, 3, (const char *)ts, 24, SQLITE_STATIC);
    int rc = sqlite3_step(td_sCreate);
    if (rc != SQLITE_DONE) td_logerr("insert post", rc);
    sqlite3_reset(td_sCreate);
    sqlite3_clear_bindings(td_sCreate); /* the bound text is the caller's: not kept past the call */
    return rc == SQLITE_DONE ? sqlite3_last_insert_rowid(td_db) : -1;
}

int db_like(int64_t uid, int64_t pid, const uint8_t *ts) {
    sqlite3_bind_int64(td_sLike, 1, uid);
    sqlite3_bind_int64(td_sLike, 2, pid);
    sqlite3_bind_text(td_sLike, 3, (const char *)ts, 24, SQLITE_STATIC);
    int rc = sqlite3_step(td_sLike);
    if (rc != SQLITE_DONE) td_logerr("insert like", rc);
    sqlite3_reset(td_sLike);
    sqlite3_clear_bindings(td_sLike);
    if (rc != SQLITE_DONE) return -1;
    if (sqlite3_changes(td_db) == 1) return 1;
    sqlite3_bind_int64(td_sExists, 1, pid);
    int e = sqlite3_step(td_sExists);
    sqlite3_reset(td_sExists);
    return e == SQLITE_ROW ? 0 : e == SQLITE_DONE ? 2 : -1;
}

/* ------------------------------------------------------------------ B-tree reads */

static Btree *td_bt;
static Pgno td_rootPosts, td_rootUsers, td_rootTop, td_rootLikes;
static u32 td_cookie;
static KeyInfo *td_topKey, *td_likesKey;
static int td_useBt;

static int td_bt_init(void) {
    static const struct { const char *q; i64 want; } checks[] = {
        {"SELECT count(*) FROM pragma_table_info('posts') WHERE (cid=0 AND name='id') OR (cid=1 AND name='user_id') OR "
         "(cid=2 AND name='body') OR (cid=3 AND name='created_at')", 4},
        {"SELECT count(*) FROM pragma_table_info('users') WHERE (cid=0 AND name='id') OR (cid=1 AND name='username')", 2},
        {"SELECT count(*) FROM pragma_index_xinfo('posts_created_at_id_idx') WHERE (seqno=0 AND name='created_at' AND "
         "desc=1) OR (seqno=1 AND name='id' AND desc=1)", 2},
        {"SELECT count(*) FROM pragma_index_xinfo('likes_post_id_idx') WHERE seqno=0 AND name='post_id' AND desc=0", 1},
    };
    for (size_t i = 0; i < sizeof checks / sizeof checks[0]; i++)
        if (td_scalar(checks[i].q) != checks[i].want) { fprintf(stderr, "B-tree reads: unexpected schema\n"); return 0; }
    if (ENC(td_db) != SQLITE_UTF8) return 0;
    td_rootPosts = (Pgno)td_scalar("SELECT rootpage FROM sqlite_schema WHERE name = 'posts'");
    td_rootUsers = (Pgno)td_scalar("SELECT rootpage FROM sqlite_schema WHERE name = 'users'");
    td_rootTop = (Pgno)td_scalar("SELECT rootpage FROM sqlite_schema WHERE name = 'posts_created_at_id_idx'");
    td_rootLikes = (Pgno)td_scalar("SELECT rootpage FROM sqlite_schema WHERE name = 'likes_post_id_idx'");
    if (!td_rootPosts || !td_rootUsers || !td_rootTop || !td_rootLikes) return 0;
    td_cookie = (u32)td_scalar("PRAGMA schema_version");
    td_bt = sqlite3DbNameToBtree(td_db, "main");
    td_topKey = sqlite3KeyInfoAlloc(td_db, 2, 1);
    td_likesKey = sqlite3KeyInfoAlloc(td_db, 1, 1);
    if (!td_bt || !td_topKey || !td_likesKey) return 0;
    int size = sqlite3BtreeCursorSize();
    for (int i = 0; i < C_COUNT; i++) {
        td_cur[i] = aligned_alloc(64, ((size_t)size + 63) & ~(size_t)63);
        if (!td_cur[i]) return 0;
    }
    td_useBt = 1;
    return 1;
}

static BtCursor *td_cursor(int i) {
    BtCursor *c = td_cur[i];
    if (td_isOpen[i]) return c;
    Pgno root = i == C_TOP ? td_rootTop : i == C_LIKES ? td_rootLikes : (i == C_USERS || i >= C_AUTHOR) ? td_rootUsers : td_rootPosts;
    KeyInfo *k = i == C_TOP ? td_topKey : i == C_LIKES ? td_likesKey : 0;
    memset(c, 0, (size_t)sqlite3BtreeCursorSize());
    sqlite3BtreeCursorZero(c);
    if (sqlite3BtreeCursor(td_bt, root, 0, k, c) != SQLITE_OK) return 0;
    td_isOpen[i] = 1;
    return c;
}

int db_read_begin(void) {
    if (!td_useBt || sqlite3_get_autocommit(td_db)) return -1; /* only inside the pass's BEGIN */
    if (sqlite3BtreeBeginTrans(td_bt, 0, 0) != SQLITE_OK) return -1;
    u32 c = 0;
    sqlite3BtreeGetMeta(td_bt, BTREE_SCHEMA_VERSION, &c);
    return c == td_cookie ? 0 : -1;
}

/* a record's type td_code of 1 or 2 varint bytes at p[*h] (*h moved past it); 0xFFFFFFFF otherwise */
static u32 td_code(const u8 *p, u32 n, u32 *h) {
    if (*h >= n) return 0xFFFFFFFFu;
    u8 b0 = p[*h];
    if (b0 < 0x80) { *h += 1; return b0; }
    if (*h + 1 >= n) return 0xFFFFFFFFu;
    u8 b1 = p[*h + 1];
    if (b1 >= 0x80) return 0xFFFFFFFFu;
    *h += 2;
    return ((u32)(b0 & 0x7f) << 7) | b1;
}
static u32 td_width(u32 t) {
    static const u8 w[12] = {0, 1, 2, 3, 4, 6, 8, 8, 0, 0, 0, 0};
    return t >= 12 ? (t - 12) / 2 : w[t];
}
static int td_is_int(u32 t) { return (t >= 1 && t <= 6) || t == 8 || t == 9; }
static i64 td_int_at(const u8 *p, u32 t) {
    if (t == 8) return 0;
    if (t == 9) return 1;
    u32 n = td_width(t);
    i64 x = (signed char)p[0];
    for (u32 k = 1; k < n; k++) x = (x << 8) | p[k];
    return x;
}

/* The integer in column `col` (0 or 1) of the td_cursor's index entry: a short record wholly on its page. */
static int td_index_int(BtCursor *c, int col, i64 *v) {
    u32 size = sqlite3BtreePayloadSize(c), amt = 0;
    const u8 *p = sqlite3BtreePayloadFetch(c, &amt);
    if (amt < size || size < 2 || p[0] >= 0x80 || p[0] > size) return 0;
    u32 hdr = p[0], h = 1, d = hdr, t = 0;
    for (int i = 0; i <= col; i++) {
        t = td_code(p, hdr, &h);
        if (t == 0xFFFFFFFFu || t == 10 || t == 11) return 0;
        if (i < col) d += td_width(t);
    }
    if (!td_is_int(t) || d + td_width(t) > size) return 0;
    *v = td_int_at(p + d, t);
    return 1;
}

/* the likes_post_id_idx td_cursor to its first entry with post_id >= id: 0 on an entry, 1 none, -1 error */
static int td_likes_seek(BtCursor *c, i64 id) {
    Mem m;
    memset(&m, 0, sizeof m);
    m.flags = MEM_Int;
    m.u.i = id;
    UnpackedRecord key;
    memset(&key, 0, sizeof key);
    key.pKeyInfo = td_likesKey;
    key.aMem = &m;
    key.nField = 1;
    key.default_rc = 1; /* entries equal on post_id sort after the key */
    int res = 0;
    if (sqlite3BtreeIndexMoveto(c, &key, &res) != SQLITE_OK) return -1;
    if (sqlite3BtreeEof(c)) return 1;
    if (res < 0) {
        int rc = sqlite3BtreeNext(c, 0);
        if (rc == SQLITE_DONE) return 1;
        if (rc) return -1;
    }
    return 0;
}

/* adds the likes of post ids lo..hi to cnt[id - lo]: 0 ok, -1 error */
static int td_likes_count(i64 lo, i64 hi, i64 *cnt) {
    BtCursor *c = td_cursor(C_LIKES);
    if (!c) return -1;
    int r = td_likes_seek(c, lo);
    if (r) return r < 0 ? -1 : 0;
    for (;;) {
        i64 v;
        if (!td_index_int(c, 0, &v)) return -1;
        if (v > hi) return 0;
        if (v >= lo) cnt[v - lo]++;
        int rc = sqlite3BtreeNext(c, 0);
        if (rc == SQLITE_DONE) return 0;
        if (rc) return -1;
    }
}

#define SPAN 512

int db_feed_ids(int64_t *ids, int64_t *likes) {
    BtCursor *top = td_cursor(C_TOP);
    if (!top) return -1;
    int n = 0, res = 0;
    int rc = sqlite3BtreeFirst(top, &res); /* the index is (created_at DESC, id DESC): newest first */
    while (rc == SQLITE_OK && !res && n < 20) {
        i64 id;
        if (!td_index_int(top, 1, &id)) return -1;
        ids[n++] = id;
        rc = sqlite3BtreeNext(top, 0);
        if (rc == SQLITE_DONE) { rc = SQLITE_OK; break; }
    }
    if (rc != SQLITE_OK) return -1;
    if (n == 0) return 0;
    i64 lo = ids[0], hi = ids[0];
    for (int i = 1; i < n; i++) { if (ids[i] < lo) lo = ids[i]; if (ids[i] > hi) hi = ids[i]; }
    if (hi - lo < SPAN) {
        i64 cnt[SPAN];
        memset(cnt, 0, sizeof(i64) * (size_t)(hi - lo + 1));
        if (td_likes_count(lo, hi, cnt)) return -1;
        for (int i = 0; i < n; i++) likes[i] = cnt[ids[i] - lo];
    } else {
        for (int i = 0; i < n; i++) {
            likes[i] = 0;
            if (td_likes_count(ids[i], ids[i], (i64 *)&likes[i])) return -1;
        }
    }
    return n;
}

int64_t db_like_count(int64_t id) {
    i64 c = 0;
    return td_likes_count(id, id, &c) ? -1 : c;
}

static int32_t td_record_at(int ci, int64_t key, uint8_t *dst, uint32_t cap) {
    BtCursor *c = td_cursor(ci);
    if (!c) return -1;
    int res = 0;
    if (sqlite3BtreeTableMoveto(c, key, 0, &res) != SQLITE_OK) return -1;
    if (res != 0) return 0;
    u32 size = sqlite3BtreePayloadSize(c), amt = 0;
    if (size == 0 || size > 0x7fffffff) return -1;
    if (size > cap) return (int32_t)size;
    const u8 *p = sqlite3BtreePayloadFetch(c, &amt);
    if (amt >= size) memcpy(dst, p, size);
    else if (sqlite3BtreePayload(c, 0, size, dst) != SQLITE_OK) return -1; /* spills onto overflow pages */
    return (int32_t)size;
}

int32_t db_post_record(int pos, int64_t id, uint8_t *dst, uint32_t cap) {
    return td_record_at(pos >= 0 && pos < 20 ? C_FEEDPOST + pos : C_POSTS, id, dst, cap);
}
int32_t db_user_record(int pos, int64_t id, uint8_t *dst, uint32_t cap) {
    return td_record_at(pos >= 0 && pos < 20 ? C_AUTHOR + pos : C_USERS, id, dst, cap);
}

/* ------------------------------------------------------------------ SQL reads */

static int td_sql_row(sqlite3_stmt *s, int64_t *id, int64_t *likes, uint8_t *dst, uint32_t cap, uint32_t *lens) {
    if (id) *id = sqlite3_column_int64(s, 0);
    *likes = sqlite3_column_int64(s, 4);
    uint32_t at = 0;
    for (int i = 0; i < 3; i++) {
        const unsigned char *t = sqlite3_column_text(s, i + 1);
        int n = sqlite3_column_bytes(s, i + 1);
        if (!t || n < 0 || (uint32_t)n > cap - at) return -2;
        memcpy(dst + at, t, (size_t)n);
        lens[i] = (uint32_t)n;
        at += (uint32_t)n;
    }
    return 1;
}

int db_sql_feed_row(int first, int64_t *id, int64_t *likes, uint8_t *dst, uint32_t cap, uint32_t *lens) {
    if (first) sqlite3_reset(td_sFeed);
    int rc = sqlite3_step(td_sFeed);
    if (rc == SQLITE_ROW) {
        int r = td_sql_row(td_sFeed, id, likes, dst, cap, lens);
        if (r != 1) sqlite3_reset(td_sFeed);
        return r;
    }
    sqlite3_reset(td_sFeed);
    return rc == SQLITE_DONE ? 0 : -1;
}

int db_sql_post(int64_t pid, int64_t *likes, uint8_t *dst, uint32_t cap, uint32_t *lens) {
    sqlite3_bind_int64(td_sPost, 1, pid);
    int rc = sqlite3_step(td_sPost), r;
    if (rc == SQLITE_ROW) r = td_sql_row(td_sPost, 0, likes, dst, cap, lens);
    else r = rc == SQLITE_DONE ? 0 : -1;
    sqlite3_reset(td_sPost);
    return r;
}

int db_sql_newest(int64_t *ids, int n) {
    sqlite3_bind_int(td_sNewest, 1, n);
    int k = 0;
    while (k < n && sqlite3_step(td_sNewest) == SQLITE_ROW) ids[k++] = sqlite3_column_int64(td_sNewest, 0);
    sqlite3_reset(td_sNewest);
    return k;
}

/* ------------------------------------------------------------------ the checkpoint thread
** A thread with its own connection runs PASSIVE checkpoints when the loop asks, so the copy and its fsyncs never stop
** the loop, and signals each finished pass on an eventfd that the loop reads through its ring. */
static struct {
    char path[4096];
    int nice, efd;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int want, sync;
    _Atomic int rc, backfilled;
    _Atomic int64_t wallUs;
} td_CK = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};

static void *td_ck_run(void *a) {
    (void)a;
    if (td_CK.nice) setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), td_CK.nice);
    sqlite3 *cdb = 0;
    int dropFd = -1, walFd = -1;
    i64 frameBytes = 24 + 4096;
    char walPath[4200];
    snprintf(walPath, sizeof walPath, "%s-wal", td_CK.path);
    for (;;) {
        pthread_mutex_lock(&td_CK.mu);
        while (!td_CK.want) pthread_cond_wait(&td_CK.cv, &td_CK.mu);
        td_CK.want = 0;
        int sync = td_CK.sync;
        pthread_mutex_unlock(&td_CK.mu);
        if (!cdb) {
            if (sqlite3_open_v2(td_CK.path, &cdb, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, td_vfsName) == SQLITE_OK) {
                sqlite3_busy_timeout(cdb, 0);
                sqlite3_exec(cdb, "PRAGMA synchronous=NORMAL", 0, 0, 0);
                sqlite3_wal_autocheckpoint(cdb, 0);
                sqlite3_stmt *s = 0;
                if (sqlite3_prepare_v2(cdb, "PRAGMA page_size", -1, &s, 0) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW)
                    frameBytes = 24 + sqlite3_column_int64(s, 0);
                sqlite3_finalize(s);
                /* kept open: closing any descriptor of the file would drop the process's POSIX locks on it */
                dropFd = open(td_CK.path, O_RDONLY | O_CLOEXEC);
            } else {
                sqlite3_close(cdb);
                cdb = 0;
            }
        }
        int log = -1, done = -1;
        uint64_t t0 = os_us();
        int r = cdb ? sqlite3_wal_checkpoint_v2(cdb, "main", SQLITE_CHECKPOINT_PASSIVE, &log, &done) : SQLITE_CANTOPEN;
        /* SQLite syncs the database only at the end of a pass that copied every frame in the WAL: then every page is
        ** clean, and the kernel's copy of the file goes, so it never has to reclaim it on the one CPU. */
        if (dropFd >= 0 && r == SQLITE_OK && done > 0 && done == log && atomic_load_explicit(&td_walFrames, memory_order_relaxed) == done)
            posix_fadvise(dropFd, 0, 0, POSIX_FADV_DONTNEED);
        /* the WAL frames the pass copied are synced and never read again (readers start past them) */
        if (walFd < 0 && cdb) walFd = open(walPath, O_RDONLY | O_CLOEXEC);
        if (walFd >= 0 && r == SQLITE_OK && done > 0) posix_fadvise(walFd, 0, 32 + (off_t)done * frameBytes, POSIX_FADV_DONTNEED);
        /* On the passes that lead up to a write hold, the pages written so far reach the disk now, while writes flow. */
        if (sync && dropFd >= 0 && r == SQLITE_OK) fdatasync(dropFd);
        atomic_store(&td_CK.wallUs, (int64_t)(os_us() - t0));
        atomic_store(&td_CK.backfilled, done);
        atomic_store(&td_CK.rc, r);
        uint64_t one = 1;
        if (write(td_CK.efd, &one, 8) != 8) perror("checkpoint eventfd");
    }
    return 0;
}

int ck_start(const char *path, int nice) {
    snprintf(td_CK.path, sizeof td_CK.path, "%s", path);
    td_CK.nice = nice;
    td_CK.efd = eventfd(0, EFD_CLOEXEC); /* blocking: io_uring would answer EAGAIN on a non-blocking one */
    if (td_CK.efd < 0) return -1;
    atomic_store(&td_CK.backfilled, -1);
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 256 * 1024);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_t t;
    int rc = pthread_create(&t, &at, td_ck_run, 0);
    pthread_attr_destroy(&at);
    return rc ? -1 : td_CK.efd;
}

void ck_request(int sync) {
    pthread_mutex_lock(&td_CK.mu);
    td_CK.want = 1;
    td_CK.sync = sync;
    pthread_cond_signal(&td_CK.cv);
    pthread_mutex_unlock(&td_CK.mu);
}

int ck_rc(void) { return atomic_load(&td_CK.rc); }
int ck_backfilled(void) { return atomic_load(&td_CK.backfilled); }
int64_t ck_wall_us(void) { return atomic_load(&td_CK.wallUs); }
