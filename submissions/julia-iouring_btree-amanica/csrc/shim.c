/* WAL checkpoints on a background thread, so their fsyncs never block the event loop.
 *
 * sqlite3_wal_hook on the writing connection (the writer thread's below, or the event loop's) replaces
 * SQLite's automatic checkpoint: after each commit it records the WAL size and wakes this thread once the
 * WAL has reached the threshold. The thread runs PASSIVE checkpoints on its own connection (WAL mode:
 * readers and the writer carry on meanwhile). At a higher mark it also asks the writer to hold writes
 * until the checkpoint has caught up.
 * It never touches Julia, so it is outside Julia's GC and scheduler. Public SQLite API only.
 */
#define _GNU_SOURCE             /* sync_file_range */
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include "sqlite3.h"

static sqlite3 *ck_db;
/* The VFS every connection opens with (src/db.jl, JR_VFS): "unix-excl" by default (rust-iouring-kensac,
 * fsharp-uring-delneg): the process keeps the file's lock for its life and the WAL index lives in its own
 * memory, shared by its connections (no -shm file, no file locks per transaction). NULL: SQLite's default. */
static char jr_vfs_name[32];
static const char *jr_vfs(void) { return jr_vfs_name[0] ? jr_vfs_name : NULL; }
/* Coalesced WAL writes (JR_WALBUF=on, dev A/B; idea: nish-std-amritk #607, its nish-wal VFS). SQLite writes each WAL
 * frame as two pwrites, its 24-byte header and then the page. This VFS wraps the one the connections use
 * (jr_vfs_name) and, for WAL files only, gathers writes that follow on from each other in one buffer
 * (up to WB_CAP) and writes it with one pwrite. The buffer goes to the file when a commit frame's page has
 * been added (frame header bytes 4..7, the database size after the commit, are not 0), before any read,
 * sync, truncate, size query, file control, shared-memory call or close of that file, and before a write
 * that doesn't follow on. So a commit is in the file before SQLite publishes it in the WAL index, as
 * without the buffer (synchronous=NORMAL: no fsync on commit either way). Public VFS API only: SQLite is
 * unchanged. */
#define WB_CAP (124 * 1024)

typedef struct WbFile {
    sqlite3_file base;          /* pMethods: wb_io */
    sqlite3_file *real;         /* the wrapped VFS's file, allocated right after this struct */
    int is_wal;
    sqlite3_int64 buf_off;      /* file offset of buf[0] */
    int buf_len;
    int commit_next;            /* the last write was a commit frame's header: flush after its page */
    unsigned char *buf;
} WbFile;

static sqlite3_vfs wb_vfs;
static sqlite3_vfs *wb_base;
static sqlite3_io_methods wb_io;
static atomic_long wb_writes, wb_flushes;     /* JR_DEBUG stats: writes asked of us, pwrites done */

static int wb_flush(WbFile *f) {
    if (f->buf_len == 0) return SQLITE_OK;
    int rc = f->real->pMethods->xWrite(f->real, f->buf, f->buf_len, f->buf_off);
    atomic_fetch_add(&wb_flushes, 1);
    f->buf_len = 0;
    return rc;
}

static int wb_close(sqlite3_file *p) {
    WbFile *f = (WbFile *)p;
    int rc = wb_flush(f);
    int rc2 = f->real->pMethods->xClose(f->real);
    sqlite3_free(f->buf);
    f->buf = NULL;
    return rc != SQLITE_OK ? rc : rc2;
}

static int wb_read(sqlite3_file *p, void *out, int amt, sqlite3_int64 off) {
    WbFile *f = (WbFile *)p;
    int rc = wb_flush(f);
    return rc != SQLITE_OK ? rc : f->real->pMethods->xRead(f->real, out, amt, off);
}

static int wb_write(sqlite3_file *p, const void *data, int amt, sqlite3_int64 off) {
    WbFile *f = (WbFile *)p;
    if (!f->is_wal || !f->buf) return f->real->pMethods->xWrite(f->real, data, amt, off);
    atomic_fetch_add(&wb_writes, 1);
    int rc;
    if (f->buf_len > 0 && (off != f->buf_off + f->buf_len || f->buf_len + amt > WB_CAP))
        if ((rc = wb_flush(f)) != SQLITE_OK) return rc;
    if (amt > WB_CAP) return f->real->pMethods->xWrite(f->real, data, amt, off);
    if (f->buf_len == 0) f->buf_off = off;
    memcpy(f->buf + f->buf_len, data, amt);
    f->buf_len += amt;
    if (f->commit_next) {                       /* the commit frame's page: the transaction is complete */
        f->commit_next = 0;
        return wb_flush(f);
    }
    if (amt == 24 && off >= 32) {               /* a frame header (the WAL header is the 32 bytes at 0) */
        const unsigned char *h = data;
        f->commit_next = (h[4] | h[5] | h[6] | h[7]) != 0;
    }
    return SQLITE_OK;
}

#define WB_FLUSH_THEN(call) do { int rc_ = wb_flush((WbFile *)p); if (rc_ != SQLITE_OK) return rc_; \
                                 return call; } while (0)
#define WB_REAL(p) (((WbFile *)(p))->real)

static int wb_truncate(sqlite3_file *p, sqlite3_int64 size) { WB_FLUSH_THEN(WB_REAL(p)->pMethods->xTruncate(WB_REAL(p), size)); }
static int wb_sync(sqlite3_file *p, int flags) { WB_FLUSH_THEN(WB_REAL(p)->pMethods->xSync(WB_REAL(p), flags)); }
static int wb_file_size(sqlite3_file *p, sqlite3_int64 *size) { WB_FLUSH_THEN(WB_REAL(p)->pMethods->xFileSize(WB_REAL(p), size)); }
static int wb_lock(sqlite3_file *p, int lock) { return WB_REAL(p)->pMethods->xLock(WB_REAL(p), lock); }
static int wb_unlock(sqlite3_file *p, int lock) { WB_FLUSH_THEN(WB_REAL(p)->pMethods->xUnlock(WB_REAL(p), lock)); }
static int wb_check_lock(sqlite3_file *p, int *out) { return WB_REAL(p)->pMethods->xCheckReservedLock(WB_REAL(p), out); }
static int wb_file_control(sqlite3_file *p, int op, void *arg) { WB_FLUSH_THEN(WB_REAL(p)->pMethods->xFileControl(WB_REAL(p), op, arg)); }
static int wb_sector_size(sqlite3_file *p) { return WB_REAL(p)->pMethods->xSectorSize(WB_REAL(p)); }
static int wb_device_chars(sqlite3_file *p) { return WB_REAL(p)->pMethods->xDeviceCharacteristics(WB_REAL(p)); }
static int wb_shm_map(sqlite3_file *p, int pg, int pgsz, int extend, void volatile **out) {
    WB_FLUSH_THEN(WB_REAL(p)->pMethods->xShmMap(WB_REAL(p), pg, pgsz, extend, out));
}
static int wb_shm_lock(sqlite3_file *p, int off, int n, int flags) {
    WB_FLUSH_THEN(WB_REAL(p)->pMethods->xShmLock(WB_REAL(p), off, n, flags));
}
static void wb_shm_barrier(sqlite3_file *p) { wb_flush((WbFile *)p); WB_REAL(p)->pMethods->xShmBarrier(WB_REAL(p)); }
static int wb_shm_unmap(sqlite3_file *p, int del) { WB_FLUSH_THEN(WB_REAL(p)->pMethods->xShmUnmap(WB_REAL(p), del)); }
static int wb_fetch(sqlite3_file *p, sqlite3_int64 off, int amt, void **out) {
    WB_FLUSH_THEN(WB_REAL(p)->pMethods->xFetch(WB_REAL(p), off, amt, out));
}
static int wb_unfetch(sqlite3_file *p, sqlite3_int64 off, void *ptr) { return WB_REAL(p)->pMethods->xUnfetch(WB_REAL(p), off, ptr); }

static int wb_open(sqlite3_vfs *vfs, sqlite3_filename name, sqlite3_file *p, int flags, int *out_flags) {
    (void)vfs;
    WbFile *f = (WbFile *)p;
    memset(f, 0, sizeof *f);
    f->real = (sqlite3_file *)(f + 1);
    int rc = wb_base->xOpen(wb_base, name, f->real, flags, out_flags);
    if (rc != SQLITE_OK) {
        /* xOpen failed: pMethods stays NULL, so SQLite won't call xClose on us; the base cleans up itself. */
        return rc;
    }
    /* iVersion: what the real file supports, so SQLite never calls a method it lacks. */
    wb_io.iVersion = f->real->pMethods->iVersion;
    f->is_wal = (flags & SQLITE_OPEN_WAL) != 0;
    if (f->is_wal) f->buf = sqlite3_malloc(WB_CAP);   /* no buffer: writes go straight through */
    p->pMethods = &wb_io;
    return SQLITE_OK;
}

static int wb_delete(sqlite3_vfs *v, const char *z, int sync) { (void)v; return wb_base->xDelete(wb_base, z, sync); }
static int wb_access(sqlite3_vfs *v, const char *z, int flags, int *out) { (void)v; return wb_base->xAccess(wb_base, z, flags, out); }
static int wb_full_path(sqlite3_vfs *v, const char *z, int n, char *out) { (void)v; return wb_base->xFullPathname(wb_base, z, n, out); }
static void *wb_dl_open(sqlite3_vfs *v, const char *z) { (void)v; return wb_base->xDlOpen(wb_base, z); }
static void wb_dl_error(sqlite3_vfs *v, int n, char *z) { (void)v; wb_base->xDlError(wb_base, n, z); }
static void (*wb_dl_sym(sqlite3_vfs *v, void *h, const char *z))(void) { (void)v; return wb_base->xDlSym(wb_base, h, z); }
static void wb_dl_close(sqlite3_vfs *v, void *h) { (void)v; wb_base->xDlClose(wb_base, h); }
static int wb_randomness(sqlite3_vfs *v, int n, char *z) { (void)v; return wb_base->xRandomness(wb_base, n, z); }
static int wb_sleep(sqlite3_vfs *v, int us) { (void)v; return wb_base->xSleep(wb_base, us); }
static int wb_current_time(sqlite3_vfs *v, double *t) { (void)v; return wb_base->xCurrentTime(wb_base, t); }
static int wb_last_error(sqlite3_vfs *v, int n, char *z) { (void)v; return wb_base->xGetLastError(wb_base, n, z); }
static int wb_current_time64(sqlite3_vfs *v, sqlite3_int64 *t) { (void)v; return wb_base->xCurrentTimeInt64(wb_base, t); }

/* Registers "jr-walbuf" over the VFS named by base (NULL: SQLite's default) and returns its name. */
static const char *wb_register(const char *base) {
    wb_base = sqlite3_vfs_find(base);
    if (!wb_base) return base;
    wb_io = (sqlite3_io_methods){
        3, wb_close, wb_read, wb_write, wb_truncate, wb_sync, wb_file_size, wb_lock, wb_unlock, wb_check_lock,
        wb_file_control, wb_sector_size, wb_device_chars, wb_shm_map, wb_shm_lock, wb_shm_barrier, wb_shm_unmap,
        wb_fetch, wb_unfetch,
    };
    wb_vfs = (sqlite3_vfs){
        2, (int)sizeof(WbFile) + wb_base->szOsFile, wb_base->mxPathname, NULL, "jr-walbuf", NULL,
        wb_open, wb_delete, wb_access, wb_full_path, wb_dl_open, wb_dl_error, wb_dl_sym, wb_dl_close,
        wb_randomness, wb_sleep, wb_current_time, wb_last_error, wb_current_time64, NULL, NULL, NULL,
    };
    return sqlite3_vfs_register(&wb_vfs, 0) == SQLITE_OK ? "jr-walbuf" : base;
}

long jr_walbuf_writes(void) { return atomic_load(&wb_writes); }
long jr_walbuf_flushes(void) { return atomic_load(&wb_flushes); }

/* Sets the VFS for every connection and returns its name ("": SQLite's default). JR_WALBUF=on wraps it in
 * jr-walbuf above (dev A/B; off by default since fb69c08 on the box, README). */
/* JR_PCACHE_MB (dev A/B; 0: off; idea from ficshscript-iouring-32bitx64bit #592 and fsharp-uring-delneg): SQLite's
 * page cache in one 2 MiB-aligned block with MADV_HUGEPAGE (SQLITE_CONFIG_PAGECACHE, public API), so the cache's
 * pages sit on huge pages: fewer TLB misses on the B-tree walks. Pages past the block come from malloc as before.
 * Must run before SQLite initializes: jr_set_vfs is the first SQLite call (src/db.jl). */
static long pc_slots;
long jr_pcache_slots(void) { return pc_slots; }
static void pcache_setup(void) {
    const char *env_value = getenv("JR_PCACHE_MB");
    long mb = env_value ? atol(env_value) : 0;
    if (mb <= 0) return;
    int hdr = 0;
    if (sqlite3_config(SQLITE_CONFIG_PCACHE_HDRSZ, &hdr) != SQLITE_OK) return;
    long slot = (4096 + hdr + 63) & ~63L;
    size_t bytes = (size_t)mb << 20, huge = 2u << 20;
    void *raw = mmap(NULL, bytes + huge, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) return;
    char *base = (char *)(((uintptr_t)raw + huge - 1) & ~(uintptr_t)(huge - 1));
    madvise(base, bytes, MADV_HUGEPAGE);
    long n = (long)(bytes / slot);
    if (sqlite3_config(SQLITE_CONFIG_PAGECACHE, base, (int)slot, (int)n) == SQLITE_OK) pc_slots = n;
}

const char *jr_set_vfs(const char *name) {
    pcache_setup();
    const char *walbuf = getenv("JR_WALBUF");
    if (walbuf && strcmp(walbuf, "on") == 0) name = wb_register(name && *name ? name : NULL);
    snprintf(jr_vfs_name, sizeof jr_vfs_name, "%s", name ? name : "");
    return jr_vfs_name;
}
/* The checkpoint thread's nice value (JR_CKNICE; 19 by default, as rust-iouring-kensac and fsharp-uring-delneg):
 * on one CPU its page copies and syscalls then wait for the event loop, not the other way round. */
static int ck_nice;
/* Tail holds (JR_TAIL_PAGES; 0: off): after a PASSIVE checkpoint, if no more than this many frames are left
 * to copy, writes are held while the thread copies them and restarts the WAL. A short hold, at the moment
 * the checkpoint has nearly caught up (the pattern of rust-iouring-kensac's bulk/tail checkpoints), instead of
 * a long one when the WAL reaches HOLD_PAGES, which then waited for the whole backlog. Until the tail is that
 * small the thread keeps copying with writes going on. HOLD_PAGES stays as the bound. */
static int ck_tail;
/* JR_TAIL_MIN (default 16,384; 0: any size): a tail hold only once the WAL has at least this many frames
 * (nish-std-amritk #606: 16,384, within 1,024 of the end; the full hold at HOLD_PAGES then only as a cap, theirs
 * 32,768). Below it the thread stops after one pass, as without tail holds. */
static int ck_tail_min;
/* JR_CKLOOP=on (dev A/B; the julia-iouring-amanica session's idea): with no hold, keep checkpointing every 1 ms
 * until every frame is copied, so a checkpoint lands in a write-free gap (the write window) and the next write
 * restarts the WAL, instead of one checkpoint per wake. */
static int ck_loop;
/* JR_WALKICK_MB (0: off; fsharp-uring-delneg #437/#516, c-iouring-jowinjestine #486, as in
 * ficshscript-iouring-32bitx64bit #583): every that many MiB of new WAL frames the commit hook wakes this
 * thread, which starts writeback of the WAL's and the database's dirty pages (sync_file_range WRITE, no wait).
 * The disk then writes them steadily, instead of all at once when a checkpoint's or a WAL restart's fsync
 * needs them, which is what makes a hold long. The fds stay open for the process's life: closing one would
 * drop SQLite's POSIX locks on the file. */
static int ck_kick_pages, ck_kick_last, ck_kick_wanted;
static int ck_db_fd = -1, ck_wal_fd = -1;
static char ck_wal_path[4096];
static atomic_long ck_kicks;
/* JR_WALDROP=on (dev A/B; idea: ficshscript-iouring-32bitx64bit #592): after each checkpoint the thread drops
 * the WAL frames it has copied from the page cache (posix_fadvise DONTNEED; the checkpoint has synced the WAL
 * first, so those pages are clean). The container's memory counts the page cache, so without it a WAL allowed
 * to grow large (HOLD_PAGES) fills memory with pages nobody reads again. ck_dropped: frames already dropped. */
static int ck_waldrop, ck_dropped;
static atomic_long ck_dropped_mb;
static void ck_drop_copied(int done) {
    if (done < ck_dropped) ck_dropped = 0;                          /* the WAL started again */
    if (done - ck_dropped < 256) return;                            /* 1 MiB at a time */
    if (ck_wal_fd < 0) ck_wal_fd = open(ck_wal_path, O_RDONLY | O_CLOEXEC);
    if (ck_wal_fd < 0) return;
    const long long frame = 24 + 4096;                              /* page_size is checked at start */
    posix_fadvise(ck_wal_fd, 32 + ck_dropped * frame, (done - ck_dropped) * frame, POSIX_FADV_DONTNEED);
    atomic_fetch_add(&ck_dropped_mb, (long)((done - ck_dropped) * frame >> 20));
    ck_dropped = done;
}
long jr_ckpt_dropped_mb(void) { return atomic_load(&ck_dropped_mb); }
static pthread_t ck_thread;
static pthread_mutex_t ck_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ck_cv = PTHREAD_COND_INITIALIZER;
static int ck_wanted;
static int ck_threshold;
static int ck_hold_base;                /* 0: never hold */
static atomic_int ck_hold_at;           /* WAL pages at which writes are held next */
static atomic_int ck_hold;              /* writes are held: read by whoever writes */
static atomic_int ck_running;           /* a checkpoint is in progress: the hook need not wake the thread */
static atomic_llong ck_hold_since_ms;
static atomic_int ck_hold_pages;        /* WAL pages when the hold began: a checkpoint must cover them all */
static int ck_restart;                  /* restart the WAL on this thread */
static char ck_restart_sql[64];
static atomic_long ck_restarts;
static atomic_long ck_tail_holds;
static atomic_long ck_count, ck_holds, ck_hold_timeouts, ck_hold_ms_total, ck_max_pages;

#define HOLD_TIMEOUT_MS 500

static long long now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void *ck_main(void *arg) {
    (void)arg;
    if (ck_nice) setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), ck_nice);
    for (;;) {
        pthread_mutex_lock(&ck_mu);
        while (!ck_wanted && !ck_kick_wanted) pthread_cond_wait(&ck_cv, &ck_mu);
        int want = ck_wanted, kick = ck_kick_wanted;
        ck_wanted = 0;
        ck_kick_wanted = 0;
        if (want) atomic_store(&ck_running, 1);
        pthread_mutex_unlock(&ck_mu);
        if (kick) {
            if (ck_wal_fd < 0) ck_wal_fd = open(ck_wal_path, O_RDONLY | O_CLOEXEC);
            if (ck_wal_fd >= 0) sync_file_range(ck_wal_fd, 0, 0, SYNC_FILE_RANGE_WRITE);
            if (ck_db_fd >= 0) sync_file_range(ck_db_fd, 0, 0, SYNC_FILE_RANGE_WRITE);
            atomic_fetch_add(&ck_kicks, 1);
        }
        if (!want) continue;
        int prev_done = -1, stuck = 0;
        for (;;) {
            int log = 0, done = 0;
            int rc = sqlite3_wal_checkpoint_v2(ck_db, "main", SQLITE_CHECKPOINT_PASSIVE, &log, &done);
            atomic_fetch_add(&ck_count, 1);
            if (ck_waldrop && rc == SQLITE_OK) ck_drop_copied(done);
            if (rc != SQLITE_OK && rc != SQLITE_BUSY)
                fprintf(stderr, "checkpoint failed: %s\n", sqlite3_errmsg(ck_db));
            if (!atomic_load(&ck_hold)) {
                if (rc != SQLITE_OK || done >= log) break;                   /* all copied: the next write restarts */
                if (ck_tail <= 0 || log < ck_tail_min) {
                    if (!ck_loop) break;
                    usleep(1000);
                    continue;
                }
                if (log - done > ck_tail) {                 /* still a backlog: copy more, writes go on */
                    if (done <= prev_done) { if (++stuck >= 3) break; usleep(1000); }   /* a reader pins frames */
                    else stuck = 0;
                    prev_done = done;
                    continue;
                }
                atomic_store(&ck_hold_since_ms, now_ms());  /* the tail: hold writes while it is copied */
                atomic_store(&ck_hold_pages, log);
                atomic_fetch_add(&ck_holds, 1);
                atomic_fetch_add(&ck_tail_holds, 1);
                atomic_store(&ck_hold, 1);
                continue;
            }
            /* A PASSIVE checkpoint never blocks writers, so under steady writes it never finds every frame
             * copied and the WAL never starts again from the beginning: it would grow without limit. While
             * writes are held no frames are added, so it catches up; the next write then restarts the WAL. */
            long long waited = now_ms() - atomic_load(&ck_hold_since_ms);
            /* A checkpoint that began before the hold's last commit reports a stale, smaller log: it has not
             * copied everything, the next write could not restart the WAL, and the hold would fire again. */
            int caught = rc == SQLITE_OK && done == log && log >= atomic_load(&ck_hold_pages);
            if (caught || waited >= HOLD_TIMEOUT_MS || (rc != SQLITE_OK && rc != SQLITE_BUSY)) {
                if (caught) {
                    atomic_store(&ck_hold_at, ck_hold_base);
                    /* The first frame after the WAL starts again makes SQLite fsync the WAL file, even with
                     * synchronous=NORMAL, and that fsync can wait behind the checkpoint's writeback. Do it here,
                     * not in the event loop's next write: a no-op commit (same user_version), while writes are
                     * held. If a reader still pins old frames it only adds a frame: the loop restarts it later. */
                    if (ck_restart && sqlite3_exec(ck_db, ck_restart_sql, NULL, NULL, NULL) == SQLITE_OK)
                        atomic_fetch_add(&ck_restarts, 1);
                }
                else { atomic_fetch_add(&ck_hold_at, ck_hold_base); atomic_fetch_add(&ck_hold_timeouts, 1); }
                atomic_fetch_add(&ck_hold_ms_total, waited);
                atomic_store(&ck_hold, 0);
                break;
            }
            usleep(1000);               /* a reader pins some frames for a moment */
        }
        atomic_store(&ck_running, 0);
    }
    return NULL;
}

/* Runs on the writing thread, inside the commit: must stay cheap. */
static int ck_hook(void *arg, sqlite3 *db, const char *name, int pages) {
    (void)arg; (void)db; (void)name;
    if (pages > atomic_load(&ck_max_pages)) atomic_store(&ck_max_pages, pages);
    int hold = ck_hold_base > 0 && pages >= atomic_load(&ck_hold_at);
    if (hold) {
        atomic_store(&ck_hold_since_ms, now_ms());
        atomic_store(&ck_hold_pages, pages);
        atomic_fetch_add(&ck_holds, 1);
        atomic_store(&ck_hold, 1);
    }
    int kick = 0;
    if (ck_kick_pages > 0) {                    /* ck_kick_last: this (the writing) thread only */
        if (pages < ck_kick_last) ck_kick_last = 0;             /* the WAL started again */
        if (pages - ck_kick_last >= ck_kick_pages) { kick = 1; ck_kick_last = pages; }
    }
    if (kick || hold || (pages >= ck_threshold && !atomic_load(&ck_running))) {
        pthread_mutex_lock(&ck_mu);
        if (kick) ck_kick_wanted = 1;
        if (hold || (pages >= ck_threshold && !atomic_load(&ck_running))) ck_wanted = 1;
        pthread_cond_signal(&ck_cv);
        pthread_mutex_unlock(&ck_mu);
    }
    return SQLITE_OK;
}

/* Returns 0 on success. main_db keeps being used by the caller's thread only. */
int jr_ckpt_start(sqlite3 *main_db, const char *path, int threshold_pages, int hold_pages, int restart, int nice,
                  int tail_pages) {
    ck_nice = nice;
    ck_tail = tail_pages;
    const char *cl = getenv("JR_CKLOOP");
    ck_loop = cl && cl[0] == 'o' && cl[1] == 'n';
    const char *tm = getenv("JR_TAIL_MIN");
    ck_tail_min = tm && *tm ? atoi(tm) : 16384;
    const char *km = getenv("JR_WALKICK_MB");
    ck_kick_pages = km && *km ? atoi(km) * 256 : 0;             /* MiB of 4 KiB frames */
    const char *wd = getenv("JR_WALDROP");
    ck_waldrop = wd && strcmp(wd, "on") == 0;
    if (ck_waldrop) snprintf(ck_wal_path, sizeof ck_wal_path, "%s-wal", path);
    if (ck_kick_pages > 0) {
        snprintf(ck_wal_path, sizeof ck_wal_path, "%s-wal", path);
        ck_db_fd = open(path, O_RDONLY | O_CLOEXEC);
    }
    ck_restart = restart;
    ck_threshold = threshold_pages;
    ck_hold_base = hold_pages;
    atomic_store(&ck_hold_at, hold_pages);
    int rc = sqlite3_open_v2(path, &ck_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, jr_vfs());
    if (rc != SQLITE_OK) return rc;
    sqlite3_exec(ck_db, "PRAGMA synchronous=NORMAL", NULL, NULL, NULL);
    sqlite3_busy_timeout(ck_db, 0);
    sqlite3_stmt *st;
    int uv = 0;
    if (sqlite3_prepare_v2(ck_db, "PRAGMA user_version", -1, &st, NULL) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) uv = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    snprintf(ck_restart_sql, sizeof ck_restart_sql, "PRAGMA user_version=%d", uv);
    if (ck_waldrop && sqlite3_prepare_v2(ck_db, "PRAGMA page_size", -1, &st, NULL) == SQLITE_OK) {
        if (sqlite3_step(st) != SQLITE_ROW || sqlite3_column_int(st, 0) != 4096) ck_waldrop = 0;   /* frame size */
        sqlite3_finalize(st);
    }
    if (pthread_create(&ck_thread, NULL, ck_main, NULL) != 0) return SQLITE_ERROR;
    pthread_detach(ck_thread);
    sqlite3_wal_hook(main_db, ck_hook, NULL);
    return SQLITE_OK;
}

int jr_ckpt_hold(void) { return atomic_load(&ck_hold); }
long jr_ckpt_count(void) { return atomic_load(&ck_count); }
long jr_ckpt_holds(void) { return atomic_load(&ck_holds); }
long jr_ckpt_hold_timeouts(void) { return atomic_load(&ck_hold_timeouts); }
long jr_ckpt_hold_ms(void) { return atomic_load(&ck_hold_ms_total); }
long jr_ckpt_tail_holds(void) { return atomic_load(&ck_tail_holds); }
long jr_ckpt_kicks(void) { return atomic_load(&ck_kicks); }
/* Major page faults of the whole process so far (debug stats): pages, code included, read back from disk. */
long jr_majflt(void) { struct rusage usage; getrusage(RUSAGE_SELF, &usage); return usage.ru_majflt; }
long jr_ckpt_restarts(void) { return atomic_load(&ck_restarts); }
long jr_ckpt_max_pages(void) { return atomic_load(&ck_max_pages); }

/* ---- writer thread (io_uring transport; off by default, JR_WRITER=on; PLAN 5.9) ----
 *
 * The event loop validates a POST, appends it to a batch and goes on serving reads; this thread runs one
 * batch at a time on its own connection (one transaction, so group commit comes for free: the batch is
 * everything that arrived while the previous one committed), then writes the eventfd. The loop answers the
 * batch's requests only after that, so no reply claims an uncommitted row. A slow write (a page fault, a WAL
 * hold, the disk) now stalls the writes only, not the reads. The batch memory belongs to the loop (Julia) and
 * is not touched by it while the batch is in flight. Public SQLite API only. */
#include <stdint.h>
#include <string.h>
#include <sys/eventfd.h>

typedef struct {
    int64_t kind;           /* 1: insert post, 2: insert like */
    int64_t uid, pid;       /* pid: the liked post */
    int64_t off, len;       /* post body: bytes[off : off+len) */
    int64_t id;             /* out: new post id */
    int32_t rc;             /* out: post 1 ok; like 1 new, 2 already liked; -1 not written (error) */
    int32_t tlen;           /* out: created_at */
    char ts[32];
} jr_job;                   /* mirrored by WJob in src/db.jl */

static sqlite3 *w_db;
static sqlite3_stmt *w_post, *w_like, *w_begin, *w_commit, *w_rollback;
static pthread_t w_thread;
static pthread_mutex_t w_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t w_cv = PTHREAD_COND_INITIALIZER;
static jr_job *w_jobs;
static long w_n;
static const char *w_bytes;
static int w_efd = -1;
static atomic_long w_batches, w_jobs_total, w_max_us, w_hold_waits;

static long long now_us(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec * 1000000 + now.tv_nsec / 1000;
}

static int w_step_reset(sqlite3_stmt *st) {
    int rc = sqlite3_step(st);
    sqlite3_reset(st);
    return rc;
}

static void w_run(jr_job *jobs, long njobs, const char *bytes) {
    /* The checkpoint thread holds writes while it catches up (see ck_main): wait here, not in the loop. */
    if (atomic_load(&ck_hold)) {
        atomic_fetch_add(&w_hold_waits, 1);
        while (atomic_load(&ck_hold)) usleep(200);
    }
    long long t0 = now_us();
    int ok = w_step_reset(w_begin) == SQLITE_DONE;
    for (long i = 0; ok && i < njobs; i++) {
        jr_job *job = &jobs[i];
        if (job->kind == 1) {
            sqlite3_bind_int64(w_post, 1, job->uid);
            sqlite3_bind_text(w_post, 2, bytes + job->off, (int)job->len, SQLITE_STATIC);
            if (sqlite3_step(w_post) == SQLITE_ROW) {
                job->id = sqlite3_column_int64(w_post, 0);
                const unsigned char *created_at = sqlite3_column_text(w_post, 1);
                int tl = sqlite3_column_bytes(w_post, 1);
                if (tl > (int)sizeof job->ts) tl = sizeof job->ts;
                memcpy(job->ts, created_at, tl);
                job->tlen = tl;
                ok = sqlite3_step(w_post) == SQLITE_DONE;
                job->rc = 1;
            } else ok = 0;
            sqlite3_reset(w_post);
        } else {
            sqlite3_bind_int64(w_like, 1, job->uid);
            sqlite3_bind_int64(w_like, 2, job->pid);
            ok = w_step_reset(w_like) == SQLITE_DONE;
            if (ok) job->rc = sqlite3_changes(w_db) == 1 ? 1 : 2;
        }
    }
    if (ok) ok = w_step_reset(w_commit) == SQLITE_DONE;
    if (!ok) {
        /* Nothing of this batch is committed: every request gets a 500. */
        fprintf(stderr, "writer: batch of %ld failed: %s\n", njobs, sqlite3_errmsg(w_db));
        if (!sqlite3_get_autocommit(w_db)) w_step_reset(w_rollback);
        for (long i = 0; i < njobs; i++) jobs[i].rc = -1;
    }
    long us = (long)(now_us() - t0);
    if (us > atomic_load(&w_max_us)) atomic_store(&w_max_us, us);
    atomic_fetch_add(&w_batches, 1);
    atomic_fetch_add(&w_jobs_total, njobs);
}

static void *w_main(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&w_mu);
        while (w_jobs == NULL) pthread_cond_wait(&w_cv, &w_mu);
        jr_job *jobs = w_jobs; long njobs = w_n; const char *bytes = w_bytes;
        pthread_mutex_unlock(&w_mu);
        w_run(jobs, njobs, bytes);
        pthread_mutex_lock(&w_mu);
        w_jobs = NULL;
        pthread_mutex_unlock(&w_mu);
        uint64_t one = 1;
        while (write(w_efd, &one, sizeof one) < 0) usleep(100);
    }
    return NULL;
}

/* Opens the writer's connection and starts the thread. Returns the eventfd that signals a finished batch,
 * or -1. */
int jr_w_start(const char *path) {
    if (sqlite3_open_v2(path, &w_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, jr_vfs()) != SQLITE_OK) return -1;
    sqlite3_exec(w_db, "PRAGMA synchronous=NORMAL", NULL, NULL, NULL);
    sqlite3_exec(w_db, "PRAGMA cache_size=-16384", NULL, NULL, NULL);
    sqlite3_busy_timeout(w_db, 5000);
    if (sqlite3_prepare_v3(w_db, "INSERT INTO posts (user_id, body) VALUES (?1, ?2) RETURNING id, created_at",
                           -1, SQLITE_PREPARE_PERSISTENT, &w_post, NULL) != SQLITE_OK ||
        sqlite3_prepare_v3(w_db, "INSERT INTO likes (user_id, post_id) VALUES (?1, ?2) "
                           "ON CONFLICT (user_id, post_id) DO NOTHING", -1, SQLITE_PREPARE_PERSISTENT, &w_like, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(w_db, "BEGIN", -1, &w_begin, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(w_db, "COMMIT", -1, &w_commit, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(w_db, "ROLLBACK", -1, &w_rollback, NULL) != SQLITE_OK) {
        fprintf(stderr, "writer: %s\n", sqlite3_errmsg(w_db));
        return -1;
    }
    w_efd = eventfd(0, EFD_CLOEXEC);
    if (w_efd < 0) return -1;
    if (pthread_create(&w_thread, NULL, w_main, NULL) != 0) return -1;
    pthread_detach(w_thread);
    return w_efd;
}

sqlite3 *jr_w_db(void) { return w_db; }

/* Hands a batch to the thread. Only called when the previous batch has signalled the eventfd. */
void jr_w_submit(jr_job *jobs, long njobs, const char *bytes) {
    pthread_mutex_lock(&w_mu);
    w_n = njobs; w_bytes = bytes; w_jobs = jobs;
    pthread_cond_signal(&w_cv);
    pthread_mutex_unlock(&w_mu);
}

long jr_w_batches(void) { return atomic_load(&w_batches); }
long jr_w_jobs(void) { return atomic_load(&w_jobs_total); }
long jr_w_hold_waits(void) { return atomic_load(&w_hold_waits); }
long jr_w_take_max_us(void) { return atomic_exchange(&w_max_us, 0); }
