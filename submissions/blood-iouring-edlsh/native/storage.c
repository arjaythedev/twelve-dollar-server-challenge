// SQLite ABI and the passive checkpoint worker. The amalgamation is stock.
#define _GNU_SOURCE
#include "sqlite3.c"
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <stdatomic.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static _Atomic int pending, hold, logged, copied_to, writeback;
static _Atomic int log_fd = -1;
static sqlite3 *checkpoint_db;

// Log frames of about 4 KiB. Copy pages back after PASS new frames, not
// whenever the log is long: a pass costs two disk syncs however little it
// copies. The file starts over once it holds RESTART frames.
enum { FRAME = 4096 + 24, PASS = 16384, RESTART = 524288 };
static int restart = RESTART;

// SQLite starts the log over only if a write begins when every frame has
// been copied back. The event loop waits with its next batch of writes
// while the worker catches up for that, every few minutes under load.
int db_checkpointing(void) {
    return atomic_load(&hold);
}

// Start writing dirty pages early, in small steps. Linux otherwise lets
// them pile up, and then pauses whichever thread writes next, including
// the event loop. This changes no ordering that SQLite relies on: its own
// syncs still run, and find less left to do.
enum { STEP = 1 << 20 };
static void start_write(int fd, sqlite3_int64 from, sqlite3_int64 to) {
    from &= ~(sqlite3_int64)4095;
    to &= ~(sqlite3_int64)4095;  // the last page may still grow
    if (fd >= 0 && to > from) (void)sync_file_range(fd, from, to - from, SYNC_FILE_RANGE_WRITE);
}

// The checkpoint connection's database file: the system VFS's own, with
// the step above after each megabyte that a checkpoint copies back.
static sqlite3_vfs *system_vfs, join_vfs, copy_vfs;
static sqlite3_io_methods copy_methods;
static int copy_write(sqlite3_file *file, const void *p, int n, sqlite3_int64 at) {
    static sqlite3_int64 low, high, bytes;  // only the worker writes here
    int rc = posixIoMethods.xWrite(file, p, n, at);
    if (rc != SQLITE_OK) return rc;
    if (!bytes || at < low) low = at;
    if (!bytes || at + n > high) high = at + n;
    if ((bytes += n) >= STEP) {
        start_write(((unixFile *)file)->h, low, high);
        bytes = 0;
    }
    return rc;
}

static int copy_open(sqlite3_vfs *vfs, sqlite3_filename name, sqlite3_file *file, int flags, int *out) {
    (void)vfs;
    int rc = system_vfs->xOpen(system_vfs, name, file, flags, out);
    if (rc == SQLITE_OK && (flags & SQLITE_OPEN_MAIN_DB) && file->pMethods == &posixIoMethods)
        file->pMethods = &copy_methods;
    return rc;
}

// Hint only on the main database, not the WAL. The working set already
// has a home in SQLite's page cache. Borrow the worker's own handle:
// closing an extra descriptor would drop this process's POSIX locks.
static void release_clean_pages(void) {
    sqlite3_file *file = NULL;
    if (sqlite3_file_control(checkpoint_db, "main", SQLITE_FCNTL_FILE_POINTER, &file) == SQLITE_OK &&
        file && file->pMethods == &copy_methods) {
        (void)posix_fadvise(((unixFile *)file)->h, 0, 0, POSIX_FADV_DONTNEED);
    }
}

static int committed(void *arg, sqlite3 *db, const char *schema, int frames) {
    (void)arg; (void)db; (void)schema;
    static int started;  // frames handed to the worker for early writing
    atomic_store(&logged, frames);
    if (frames < started) started = 0;
    if (frames < atomic_load(&copied_to)) atomic_store(&copied_to, 0);  // the log started over
    int wanted = 0;
    if (frames - started >= 512) {
        started = frames;
        atomic_store(&writeback, frames);
        wanted = 1;
    }
    if (frames - atomic_load(&copied_to) >= PASS && !atomic_exchange(&pending, 1)) wanted = 1;
    if (wanted) {
        pthread_mutex_lock(&lock);
        pthread_cond_signal(&wake);
        pthread_mutex_unlock(&lock);
    }
    return SQLITE_OK;
}

static int copy_back(int *frames, int *copied) {
    int rc = sqlite3_wal_checkpoint_v2(checkpoint_db, "main", SQLITE_CHECKPOINT_PASSIVE, frames, copied);
    if (rc != SQLITE_OK && rc != SQLITE_BUSY)
        fprintf(stderr, "checkpoint: %s\n", sqlite3_errmsg(checkpoint_db));
    return rc;
}

static void *checkpoint(void *unused) {
    (void)unused;
    // Yield to the event loop when the CPU is busy. A reply can wait for
    // the CPU; copying pages back can wait longer. Linux applies this to
    // the calling thread only.
    (void)setpriority(PRIO_PROCESS, 0, 19);
    for (;;) {
        pthread_mutex_lock(&lock);
        while (!atomic_load(&pending) && !atomic_load(&writeback)) pthread_cond_wait(&wake, &lock);
        pthread_mutex_unlock(&lock);
        int written = atomic_exchange(&writeback, 0);
        start_write(atomic_load(&log_fd), 0, 32 + (sqlite3_int64)written * FRAME);
        if (!atomic_load(&pending)) continue;
        int frames = 0, copied = 0;
        int rc = copy_back(&frames, &copied);
        if (rc == SQLITE_OK && frames >= restart) {
            // Catch up with what arrived meanwhile, holding writes at the end.
            for (int i = 0; i < 4 && rc == SQLITE_OK && copied < atomic_load(&logged); ++i) {
                if (i == 3 || atomic_load(&logged) - copied < 512) atomic_store(&hold, 1);
                rc = copy_back(&frames, &copied);
            }
            atomic_store(&hold, 0);
        }
        if (rc == SQLITE_OK && copied > 0) {
            atomic_store(&copied_to, copied);
            // Reads that begin now take these pages from the database, so drop
            // the copied frames from the file cache, and what an earlier use
            // of the file left behind the part being written.
            int fd = atomic_load(&log_fd);
            sqlite3_int64 done = (sqlite3_int64)copied * FRAME & ~(sqlite3_int64)4095;
            if (fd >= 0) {
                (void)posix_fadvise(fd, 0, done, POSIX_FADV_DONTNEED);
                (void)posix_fadvise(fd, done + 2 * (sqlite3_int64)PASS * FRAME, 0, POSIX_FADV_DONTNEED);
            }
            release_clean_pages();
        }
        atomic_store(&pending, 0);
    }
    return NULL;
}

// When a page splits, SQLite swaps page numbers through one scratch number,
// the lock-byte page that never holds data. The stock page cache remembers
// that high number, so the next commit scans its whole hash table for pages
// past the end of the file. Park the page under 0, also never a real page.
// (Idea: ficshscript-iouring-32bitx64bit.) Everything else stays stock.
static sqlite3_pcache_methods2 stock_cache;
static void cache_rekey(sqlite3_pcache *c, sqlite3_pcache_page *page, unsigned from, unsigned to) {
    enum { SCRATCH = 0x40000000 / 4096 + 1 };
    stock_cache.xRekey(c, page, from == SCRATCH ? 0 : from, to == SCRATCH ? 0 : to);
}

// Every request reads a few random pages of SQLite's 50 MiB page cache. On
// 4 KiB pages most of those reads also miss the CPU's address cache. Take just
// the cache's page slots from an arena of 2 MiB pages, filled from the front, and
// reserved at startup. Everything else, and slots past the end, use the stock
// allocator.
// (Idea: ficshscript-iouring-32bitx64bit.)
enum { HUGE = 2 << 20, ARENA = 28 * HUGE };
static sqlite3_mem_methods stock_memory;
static unsigned char *arena;
static size_t arena_used;
static int slot_size;
static void *arena_free;
static pthread_mutex_t arena_lock = PTHREAD_MUTEX_INITIALIZER;

static inline int in_arena(const void *p) {
    return arena && (uintptr_t)p - (uintptr_t)arena < ARENA;
}

static void *memory_get(int n) {
    void *p = NULL;
    if (n == slot_size && arena) {
        pthread_mutex_lock(&arena_lock);
        if (arena_free) {
            p = arena_free;
            memcpy(&arena_free, p, sizeof p);
        } else if (arena_used + n <= ARENA) {
            p = arena + arena_used;
            arena_used += n;
        }
        pthread_mutex_unlock(&arena_lock);
    }
    return p ? p : stock_memory.xMalloc(n);
}

static void memory_put(void *p) {
    if (!in_arena(p)) {
        stock_memory.xFree(p);
        return;
    }
    pthread_mutex_lock(&arena_lock);
    memcpy(p, &arena_free, sizeof p);
    arena_free = p;
    pthread_mutex_unlock(&arena_lock);
}

static int memory_size(void *p) { return in_arena(p) ? slot_size : stock_memory.xSize(p); }

static void *memory_resize(void *p, int n) {
    if (!in_arena(p)) return stock_memory.xRealloc(p, n);
    void *q = stock_memory.xMalloc(n);
    if (!q) return NULL;
    memcpy(q, p, n < slot_size ? n : slot_size);
    memory_put(p);
    return q;
}

static int huge_page_cache(void) {
    int header = 0, rc = sqlite3_config(SQLITE_CONFIG_PCACHE_HDRSZ, &header);
    if (rc == SQLITE_OK) rc = sqlite3_config(SQLITE_CONFIG_GETMALLOC, &stock_memory);
    if (rc != SQLITE_OK) return rc;
    slot_size = 4096 + header;
    unsigned char *p = mmap(NULL, ARENA + HUGE, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return SQLITE_OK;
    p += -(uintptr_t)p & (HUGE - 1);
    // Without these the arena just has 4 KiB pages. Take the memory now:
    // finding free 2 MiB blocks later can stall the event loop.
    (void)madvise(p, ARENA, MADV_HUGEPAGE);
    (void)madvise(p, ARENA, MADV_POPULATE_WRITE);
    arena = p;
    sqlite3_mem_methods memory = stock_memory;
    memory.xMalloc = memory_get;
    memory.xFree = memory_put;
    memory.xSize = memory_size;
    memory.xRealloc = memory_resize;
    return sqlite3_config(SQLITE_CONFIG_MALLOC, &memory);
}

static int configure(void) {
    int rc = huge_page_cache();
    if (rc == SQLITE_OK) rc = sqlite3_config(SQLITE_CONFIG_GETPCACHE2, &stock_cache);
    if (rc != SQLITE_OK) return rc;
    sqlite3_pcache_methods2 cache = stock_cache;
    cache.xRekey = cache_rekey;
    return sqlite3_config(SQLITE_CONFIG_PCACHE2, &cache);
}

// Join the frames of one commit into a single write to the log. SQLite
// writes each frame as a 24-byte header and a page, two system calls apiece.
// This is a thin public-API VFS over the system one: only the main log's
// xWrite holds bytes back, and never past the frame marked as the commit,
// so SQLite sees any write error before it publishes the transaction.
// 30 frames and padding: SQLite's own unixWrite can't take 128 KiB or more.
#define JOIN_CAP (30 * FRAME)
struct log_file {
    sqlite3_file base;
    sqlite3_int64 start, end;  // unwritten span: start..start+len; end is the append point
    int len, commit;
    char *held;
    sqlite3_file *real;        // the system VFS's own file object, just after this one
};

static int log_flush(struct log_file *f) {
    if (!f->len) return SQLITE_OK;
    // Fill the last page with zeros. What follows a frame is never valid
    // until it is written, and a whole page saves Linux from reading the
    // old one back when the log reuses a part of the file it had dropped.
    int n = f->len, pad = (int)(-(f->start + n) & 4095);
    memset(f->held + n, 0, pad);
    f->len = 0;
    return f->real->pMethods->xWrite(f->real, f->held, n + pad, f->start);
}

static int log_write(sqlite3_file *file, const void *p, int n, sqlite3_int64 at) {
    struct log_file *f = (struct log_file *)file;
    int append = at == f->end, rc;
    // Bytes 4..7 of a frame header hold the database size, only on a commit.
    if (n == 24) f->commit = sqlite3Get4byte((const u8 *)p + 4) != 0;
    if ((!append || f->len + n > JOIN_CAP) && (rc = log_flush(f)) != SQLITE_OK) return rc;
    // The log header, rewritten frames and anything oversized go straight out.
    if (!append || n > JOIN_CAP) {
        f->end = at + n;
        return f->real->pMethods->xWrite(f->real, p, n, at);
    }
    if (!f->len) f->start = at;
    memcpy(f->held + f->len, p, n);
    f->len += n;
    f->end = at + n;
    return n != 24 && f->commit ? log_flush(f) : SQLITE_OK;
}

static int log_read(sqlite3_file *file, void *p, int n, sqlite3_int64 at) {
    struct log_file *f = (struct log_file *)file;
    int rc = log_flush(f);
    return rc != SQLITE_OK ? rc : f->real->pMethods->xRead(f->real, p, n, at);
}

static int log_truncate(sqlite3_file *file, sqlite3_int64 size) {
    struct log_file *f = (struct log_file *)file;
    int rc = log_flush(f);
    f->end = -1;
    return rc != SQLITE_OK ? rc : f->real->pMethods->xTruncate(f->real, size);
}

static int log_sync(sqlite3_file *file, int flags) {
    struct log_file *f = (struct log_file *)file;
    int rc = log_flush(f);
    return rc != SQLITE_OK ? rc : f->real->pMethods->xSync(f->real, flags);
}

static int log_size(sqlite3_file *file, sqlite3_int64 *size) {
    struct log_file *f = (struct log_file *)file;
    int rc = log_flush(f);
    return rc != SQLITE_OK ? rc : f->real->pMethods->xFileSize(f->real, size);
}

static int log_close(sqlite3_file *file) {
    struct log_file *f = (struct log_file *)file;
    atomic_store(&log_fd, -1);
    int rc = log_flush(f), closed = f->real->pMethods->xClose(f->real);
    sqlite3_free(f->held);
    return rc != SQLITE_OK ? rc : closed;
}

static int log_lock(sqlite3_file *f, int level) {
    f = ((struct log_file *)f)->real; return f->pMethods->xLock(f, level);
}
static int log_unlock(sqlite3_file *f, int level) {
    f = ((struct log_file *)f)->real; return f->pMethods->xUnlock(f, level);
}
static int log_reserved(sqlite3_file *f, int *out) {
    f = ((struct log_file *)f)->real; return f->pMethods->xCheckReservedLock(f, out);
}
static int log_control(sqlite3_file *f, int op, void *arg) {
    f = ((struct log_file *)f)->real; return f->pMethods->xFileControl(f, op, arg);
}
static int log_sector(sqlite3_file *f) {
    f = ((struct log_file *)f)->real; return f->pMethods->xSectorSize(f);
}
static int log_traits(sqlite3_file *f) {
    f = ((struct log_file *)f)->real; return f->pMethods->xDeviceCharacteristics(f);
}

static const sqlite3_io_methods log_methods = {
    .iVersion = 1, .xClose = log_close, .xRead = log_read, .xWrite = log_write,
    .xTruncate = log_truncate, .xSync = log_sync, .xFileSize = log_size,
    .xLock = log_lock, .xUnlock = log_unlock, .xCheckReservedLock = log_reserved,
    .xFileControl = log_control, .xSectorSize = log_sector, .xDeviceCharacteristics = log_traits,
};

static int join_open(sqlite3_vfs *vfs, sqlite3_filename name, sqlite3_file *file, int flags, int *out) {
    (void)vfs;
    if (!(flags & SQLITE_OPEN_WAL)) return system_vfs->xOpen(system_vfs, name, file, flags, out);
    struct log_file *f = (struct log_file *)file;
    memset(f, 0, sizeof *f);
    f->end = -1;
    f->real = (sqlite3_file *)(f + 1);
    f->held = sqlite3_malloc(JOIN_CAP + 4096);
    if (!f->held) return SQLITE_NOMEM;
    int rc = system_vfs->xOpen(system_vfs, name, f->real, flags, out);
    if (rc != SQLITE_OK) { sqlite3_free(f->held); return rc; }
    f->base.pMethods = &log_methods;
    // SQLite opens a log without file locks, so it has the other method table.
    if (f->real->pMethods == &nolockIoMethods) atomic_store(&log_fd, ((unixFile *)f->real)->h);
    return SQLITE_OK;
}

static int join_register(void) {
    int rc = sqlite3_initialize();
    if (rc != SQLITE_OK) return rc;
    system_vfs = sqlite3_vfs_find(NULL);
    join_vfs = *system_vfs;
    join_vfs.zName = "join";
    join_vfs.szOsFile += sizeof(struct log_file);
    join_vfs.xOpen = join_open;
    copy_methods = posixIoMethods;
    copy_methods.xWrite = copy_write;
    copy_vfs = *system_vfs;
    copy_vfs.zName = "copy";
    copy_vfs.xOpen = copy_open;
    rc = sqlite3_vfs_register(&copy_vfs, 0);
    return rc != SQLITE_OK ? rc : sqlite3_vfs_register(&join_vfs, 0);
}

sqlite3 *db_open(const char *path) {
    sqlite3 *db = NULL;
    if (configure() != SQLITE_OK || join_register() != SQLITE_OK) return NULL;
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX;
    if (sqlite3_open_v2(path, &db, flags, "join") != SQLITE_OK) goto error;
    if (sqlite3_exec(db, "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;"
                         "PRAGMA temp_store=MEMORY; PRAGMA cache_size=-51200;"
                         "PRAGMA foreign_keys=ON; PRAGMA busy_timeout=250;",
                     NULL, NULL, NULL) != SQLITE_OK) goto error;
    if (sqlite3_open_v2(path, &checkpoint_db, flags, "copy") != SQLITE_OK) goto error;
    if (sqlite3_exec(checkpoint_db, "PRAGMA synchronous=NORMAL; SELECT count(*) FROM sqlite_schema;",
                     NULL, NULL, NULL) != SQLITE_OK) goto error;
    // About 2 GiB of log, or a quarter of what the disk has free.
    struct statvfs disk;
    if (statvfs(path, &disk) == 0) {
        uint64_t fit = (uint64_t)disk.f_bavail * disk.f_frsize / 4 / FRAME;
        if (fit < (uint64_t)restart) restart = fit > 2 * PASS ? (int)fit : 2 * PASS;
    }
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
// Only SQLite moves the cursors. They live as long as the snapshot.
// Slots 0..31 keep the rows of the feed page under their own cursors.
// Slot 32 serves /posts/:id, so those seeks never move a feed cursor.
enum { ORDER = 0, LAST_LIKE = 1, SEEK_LIKE = 2, POSTS = 3, AUTHORS = POSTS + 33, TOTAL = AUTHORS + 33 };
struct scan {
    sqlite3 *db;
    Btree *tree;
    KeyInfo *order, *likes;
    UnpackedRecord *key;
    int post_root, user_root, order_root, likes_root, cookie;
    void *space;
    BtCursor *cursor[TOTAL], *opened[TOTAL];
    int count;
    const uint64_t *log;   // SQLite's shared log index, mapped while the database is open
    uint64_t seen[6];      // its header, read just before the open snapshot began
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

// The first 48 bytes of the log index change with every commit, by any
// process. SQLite compares the same bytes when it opens a snapshot, so a
// snapshot is still the newest one while they are equal. Read them before
// the snapshot begins: a commit in between then only costs a new snapshot.
static void log_header(const struct scan *s, uint64_t *out) {
    for (int i = 0; i < 6; ++i) out[i] = s->log ? __atomic_load_n(s->log + i, __ATOMIC_ACQUIRE) : 0;
}

int db_current(const struct scan *s) {
    uint64_t now[6];
    log_header(s, now);
    return s->log && memcmp(now, s->seen, sizeof now) == 0;
}

int db_begin_scan(struct scan *s) {
    int version;
    log_header(s, s->seen);
    int rc = sqlite3BtreeBeginTrans(s->tree, 0, &version);
    if (rc == SQLITE_OK && !s->log) {
        // The VFS returns the region that SQLite has already mapped.
        sqlite3_file *file = NULL;
        void volatile *map = NULL;
        if (sqlite3_file_control(s->db, "main", SQLITE_FCNTL_FILE_POINTER, &file) == SQLITE_OK &&
            file && file->pMethods && file->pMethods->iVersion >= 2 &&
            file->pMethods->xShmMap(file, 0, 32768, 0, &map) == SQLITE_OK) s->log = (const uint64_t *)map;
    }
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

// Rows are short and their sizes vary, so an inline copy beats a memcpy call.
static inline void copy_row(u8 *to, const u8 *from, u32 n) {
    if (n < 32) { memcpy(to, from, n); return; }
    for (u32 i = 0; i < n - 32; i += 32) {
        memcpy(to + i, from + i, 32);
        __asm__("" : : : "memory");  // keep the loop from becoming a call again
    }
    memcpy(to + n - 32, from + n - 32, 32);
}

// Seek for every lookup. A cursor already at the requested key can satisfy
// the seek in SQLite itself. Copy the new payload into Blood's scratch slice.
int db_lookup(struct scan *s, int author, unsigned slot, int64_t id, void *buf, size_t cap) {
    BtCursor *c = acquire(s, (author ? AUTHORS : POSTS) + (slot < 32 ? slot : 32));
    int cmp;
    if (!c || sqlite3BtreeTableMoveto(c, id, 0, &cmp) != SQLITE_OK || cmp) return -1;
    u32 n = sqlite3BtreePayloadSize(c), local;
    if (!n || n > cap) return -1;
    const void *p = sqlite3BtreePayloadFetch(c, &local);
    if (n <= local) copy_row(buf, p, n);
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
