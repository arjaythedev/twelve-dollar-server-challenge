// SQLite ABI and the passive checkpoint worker. The amalgamation is stock.
#define _GNU_SOURCE
#include "sqlite3.c"
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static _Atomic int pending;
static sqlite3 *checkpoint_db;

// Only the worker uses checkpoint_db. Keep pending set until the disk
// sync completes so the event loop can defer the next batch of writes.
int db_checkpointing(void) {
    return atomic_load(&pending);
}

// Hint only on the main database, not the WAL. The working set already
// has a home in SQLite's page cache. Borrow the worker's own handle:
// closing an extra descriptor would drop this process's POSIX locks.
static void release_clean_pages(void) {
    sqlite3_file *file = NULL;
    if (sqlite3_file_control(checkpoint_db, "main", SQLITE_FCNTL_FILE_POINTER, &file) == SQLITE_OK &&
        file && file->pMethods == &posixIoMethods) {
        (void)posix_fadvise(((unixFile *)file)->h, 0, 0, POSIX_FADV_DONTNEED);
    }
}

// Kick a checkpoint after roughly 4 MiB of 4 KiB frames, before the
// log and the database compete for the last pages of the file cache.
static int committed(void *arg, sqlite3 *db, const char *schema, int frames) {
    (void)arg; (void)db; (void)schema;
    if (frames >= 1024 && !atomic_exchange(&pending, 1)) {
        pthread_mutex_lock(&lock);
        pthread_cond_signal(&wake);
        pthread_mutex_unlock(&lock);
    }
    return SQLITE_OK;
}

static void *checkpoint(void *unused) {
    (void)unused;
    unsigned complete = 0;
    for (;;) {
        pthread_mutex_lock(&lock);
        while (!atomic_load(&pending)) pthread_cond_wait(&wake, &lock);
        pthread_mutex_unlock(&lock);
        int frames, copied;
        int rc = sqlite3_wal_checkpoint_v2(checkpoint_db, "main", SQLITE_CHECKPOINT_PASSIVE,
                                           &frames, &copied);
        atomic_store(&pending, 0);
        if (rc != SQLITE_OK && rc != SQLITE_BUSY)
            fprintf(stderr, "checkpoint: %s\n", sqlite3_errmsg(checkpoint_db));
        // Amortize the walk of the file cache. Never make the writer
        // wait for this optional hint or apply it to a partial pass.
        if (rc == SQLITE_OK && frames > 0 && frames == copied && ++complete % 32 == 0)
            release_clean_pages();
    }
    return NULL;
}

sqlite3 *db_open(const char *path) {
    sqlite3 *db = NULL;
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX;
    if (sqlite3_open_v2(path, &db, flags, NULL) != SQLITE_OK) goto error;
    if (sqlite3_exec(db, "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;"
                         "PRAGMA temp_store=MEMORY; PRAGMA cache_size=-32768;"
                         "PRAGMA foreign_keys=ON; PRAGMA busy_timeout=250;",
                     NULL, NULL, NULL) != SQLITE_OK) goto error;
    if (sqlite3_open_v2(path, &checkpoint_db, flags, NULL) != SQLITE_OK) goto error;
    if (sqlite3_exec(checkpoint_db, "PRAGMA synchronous=NORMAL; SELECT count(*) FROM sqlite_schema;",
                     NULL, NULL, NULL) != SQLITE_OK) goto error;
    pthread_t thread;
    if (pthread_create(&thread, NULL, checkpoint, NULL) != 0) goto error;
    pthread_detach(thread);
    sqlite3_wal_hook(db, committed, NULL);
    return db;
error:
    fprintf(stderr, "open: %s\n", sqlite3_errmsg(db));
    return NULL;
}

sqlite3_stmt *db_plan(sqlite3 *db, const char *sql) {
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v3(db, sql, -1, SQLITE_PREPARE_PERSISTENT, &s, NULL) != SQLITE_OK)
        fprintf(stderr, "prepare: %s\n", sqlite3_errmsg(db));
    return s;
}

int db_bind_text(sqlite3_stmt *s, int col, const void *text, size_t len) {
    return sqlite3_bind_text(s, col, text, (int)len, SQLITE_TRANSIENT);
}

int db_text(sqlite3_stmt *s, int col, void *dest, size_t cap) {
    const void *p = sqlite3_column_text(s, col);
    int n = sqlite3_column_bytes(s, col);
    if (!p || (size_t)n > cap) return -1;
    memcpy(dest, p, n);
    return n;
}


// Narrow adapter to the stock B-tree cursor API, not a second pager. All
// payload pointers are consumed before calling another B-tree function.
// Only SQLite moves the cursors. Their positions live for one read pass.
enum { ORDER = 0, LAST_LIKE = 1, SEEK_LIKE = 2, POSTS = 3, AUTHORS = POSTS + 32, TOTAL = AUTHORS + 32 };
struct scan {
    sqlite3 *db;
    Btree *tree;
    KeyInfo *order, *likes;
    UnpackedRecord *key;
    int post_root, user_root, order_root, likes_root, cookie;
    void *space;
    BtCursor *cursor[TOTAL], *opened[TOTAL];
    int count;
};

struct scan *db_scan(sqlite3 *db) {
    Table *p = sqlite3FindTable(db, "posts", "main");
    Table *u = sqlite3FindTable(db, "users", "main");
    Index *o = sqlite3FindIndex(db, "posts_created_at_id_idx", "main");
    Index *l = sqlite3FindIndex(db, "likes_post_id_idx", "main");
    if (!p || !u || !o || !l || db->enc != SQLITE_UTF8) return NULL;
    struct scan *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->db = db;
    s->tree = sqlite3DbNameToBtree(db, "main");
    s->cookie = db->aDb[0].pSchema->schema_cookie;
    s->post_root = p->tnum;
    s->user_root = u->tnum;
    s->order_root = o->tnum;
    s->likes_root = l->tnum;
    Parse parse = { .db = db };
    s->order = sqlite3KeyInfoOfIndex(&parse, o);
    s->likes = sqlite3KeyInfoOfIndex(&parse, l);
    s->space = calloc(TOTAL, sqlite3BtreeCursorSize());
    if (!s->order || !s->likes || !s->space) goto fail;
    s->key = sqlite3VdbeAllocUnpackedRecord(s->likes);
    if (!s->key) goto fail;
    s->key->nField = 1;
    s->key->default_rc = 1;  // SeekGE on just the post_id prefix
    sqlite3VdbeMemInit(s->key->aMem, db, MEM_Null);
    return s;
fail:
    sqlite3KeyInfoUnref(s->order);
    sqlite3KeyInfoUnref(s->likes);
    free(s->space);
    free(s);
    return NULL;
}

int db_begin_scan(struct scan *s) {
    int version;
    int rc = sqlite3BtreeBeginTrans(s->tree, 0, &version);
    return rc == SQLITE_OK && version == s->cookie;
}

void db_end_scan(struct scan *s) {
    while (s->count) sqlite3BtreeCloseCursor(s->opened[--s->count]);
    memset(s->cursor, 0, sizeof s->cursor);
}

static inline BtCursor *acquire(struct scan *s, unsigned i) {
    if (s->cursor[i]) return s->cursor[i];
    BtCursor *b = (BtCursor *)((char *)s->space + i * sqlite3BtreeCursorSize());
    int root = i == ORDER ? s->order_root : i < POSTS ? s->likes_root :
               i < AUTHORS ? s->post_root : s->user_root;
    KeyInfo *info = i == ORDER ? s->order : i < POSTS ? s->likes : NULL;
    sqlite3BtreeCursorZero(b);
    if (sqlite3BtreeCursor(s->tree, root, 0, info, b) != SQLITE_OK) return NULL;
    s->opened[s->count++] = b;
    return s->cursor[i] = b;
}

// Read the next LIMIT rowids from the chronological index in its actual
// sort order. No assumption about dense ids or monotonic timestamps.
int db_newest(struct scan *s, int64_t *ids, size_t limit) {
    BtCursor *c = acquire(s, ORDER);
    int empty, n = 0;
    if (!c || sqlite3BtreeFirst(c, &empty) != SQLITE_OK) return -1;
    if (empty) return 0;
    while ((size_t)n < limit) {
        i64 id;
        if (sqlite3VdbeIdxRowid(s->db, c, &id) != SQLITE_OK || id < 1) return -1;
        ids[n++] = id;
        if ((size_t)n == limit) break;
        int rc = sqlite3BtreeNext(c, 0);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_OK) return -1;
    }
    return n;
}

// Seek for every lookup. A cursor already at the requested key can satisfy
// the seek in SQLite itself. Copy the new payload into Blood's scratch slice.
int db_lookup(struct scan *s, int author, unsigned slot, int64_t id, void *buf, size_t cap) {
    BtCursor *c = acquire(s, (author ? AUTHORS : POSTS) + (slot & 31));
    int cmp;
    if (!c || sqlite3BtreeTableMoveto(c, id, 0, &cmp) != SQLITE_OK || cmp) return -1;
    u32 n = sqlite3BtreePayloadSize(c), local;
    if (!n || n > cap) return -1;
    const void *p = sqlite3BtreePayloadFetch(c, &local);
    if (n <= local) memcpy(buf, p, n);
    else if (sqlite3BtreePayload(c, 0, n, buf) != SQLITE_OK) return -1;
    return n;
}

static inline i64 first_integer(BtCursor *b) {
    u32 len = sqlite3BtreePayloadSize(b), avail;
    const u8 *p = sqlite3BtreePayloadFetch(b, &avail);
    if (avail < len || len < 3 || p[0] != 3 || p[1] < 1 || p[1] == 7 ||
        p[1] > 9 || sqlite3VdbeSerialTypeLen(p[1]) > len - 3) return -1;
    Mem v;
    sqlite3VdbeSerialGet(p + 3, p[1], &v);
    return v.u.i;
}

// The last key is an exact upper bound for this request, even after a
// random like or a clock jump. A negative result asks for the SQL fallback.
int64_t db_last_like(struct scan *s) {
    BtCursor *c = acquire(s, LAST_LIKE);
    int empty;
    if (!c || sqlite3BtreeLast(c, &empty) != SQLITE_OK) return -1;
    return empty ? 0 : first_integer(c);
}

int64_t db_count(struct scan *s, int64_t id) {
    BtCursor *c = acquire(s, SEEK_LIKE);
    if (!c) return -1;
    int cmp;
    sqlite3VdbeMemSetInt64(s->key->aMem, id);
    if (sqlite3BtreeIndexMoveto(c, s->key, &cmp) != SQLITE_OK) return -1;
    int rc = cmp < 0 ? sqlite3BtreeNext(c, 0) : SQLITE_OK;
    int64_t n = 0;
    while (rc == SQLITE_OK) {
        i64 k = first_integer(c);
        if (k < id) return -1;
        if (k != id) return n;
        ++n;
        rc = sqlite3BtreeNext(c, 0);
    }
    return rc == SQLITE_DONE ? n : -1;
}
