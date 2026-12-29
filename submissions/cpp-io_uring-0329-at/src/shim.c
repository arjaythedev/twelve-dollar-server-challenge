#include "shim.h"
#include "sqlite3.c"

#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/eventfd.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

/* =====================================================================================
 *  SQLite access layer for the rewritten server.
 *  - unmodified SQLite 3.54.1 amalgamation included in this translation unit
 *  - "tdsc-wal" VFS: coalesces sequential WAL frame writes into <=128 KiB pwrites
 *  - "tdsc-ck"  VFS: streaming checkpoint writes with async writeback + clean page
 *    eviction (sync_file_range + POSIX_FADV_DONTNEED), used only by the ckdb worker
 *  - 50 MiB THP page-cache slab via SQLITE_CONFIG_PAGECACHE + PCACHE2 truncate shim
 *  - 101 reusable B-tree cursors with position-only hints (no row data cached)
 *  - carry-over read transactions, LIFO cursor close before writes
 *  - nice-19 background PASSIVE checkpoint worker with WAL reuse on rewind
 * ===================================================================================== */

static void shim_logf(const char* fmt, ...) {
  char buf[256];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  if (n < 0) return;
  if (n > (int)sizeof buf - 1) n = (int)sizeof buf - 1;
  fwrite(buf, 1, (size_t)n, stderr);
  fputc('\n', stderr);
}

static long long mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* ---------------- shared mappers / syscalls ---------------- */

static void* map_anon2m(size_t sz) {
  size_t round = (sz + 2097151ULL) & ~2097151ULL;
  if (round < 2097152ULL) round = 2097152ULL;
  size_t want = round + 2097152ULL;
  void* raw = mmap(0, want, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (raw == MAP_FAILED) return 0;
  unsigned long a = (unsigned long)raw;
  unsigned long aligned = (a + 2097151UL) & ~2097151UL;
  if (aligned != a) munmap(raw, aligned - a);
  unsigned long tail = (a + want) - (aligned + round);
  if (tail) munmap((void*)(aligned + round), tail);
  return (void*)aligned;
}

/* =====================================================================================
 *  PCACHE2 truncate shortcut + PAGECACHE slab
 * ===================================================================================== */

#define LOCK_BYTE_OFFSET 0x40000000u

struct wcache {
  sqlite3_pcache* base;
  unsigned max_key;
  unsigned lock_page;
  unsigned n_parked;
};
static sqlite3_pcache_methods2 g_pcache_base;

static int wc_init(void* arg) { (void)arg; return g_pcache_base.xInit(g_pcache_base.pArg); }
static void wc_shutdown(void* arg) { (void)arg; g_pcache_base.xShutdown(g_pcache_base.pArg); }
static sqlite3_pcache* wc_create(int szPage, int szExtra, int bPurgeable) {
  struct wcache* w = (struct wcache*)sqlite3_malloc(sizeof *w);
  if (!w) return 0;
  w->base = g_pcache_base.xCreate(szPage, szExtra, bPurgeable);
  if (!w->base) { sqlite3_free(w); return 0; }
  w->max_key = 0;
  w->lock_page = LOCK_BYTE_OFFSET / (unsigned)szPage + 1;
  w->n_parked = 0;
  return (sqlite3_pcache*)w;
}
static void wc_cachesize(sqlite3_pcache* p, int n) { g_pcache_base.xCachesize(((struct wcache*)p)->base, n); }
static int wc_pagecount(sqlite3_pcache* p) { return g_pcache_base.xPagecount(((struct wcache*)p)->base); }
static sqlite3_pcache_page* wc_fetch(sqlite3_pcache* p, unsigned key, int create) {
  struct wcache* w = (struct wcache*)p;
  sqlite3_pcache_page* pg = g_pcache_base.xFetch(w->base, key, create);
  if (pg && create) {
    if (key == w->lock_page) w->n_parked++;
    else if (key > w->max_key) w->max_key = key;
  }
  return pg;
}
static void wc_unpin(sqlite3_pcache* p, sqlite3_pcache_page* pg, int discard) {
  g_pcache_base.xUnpin(((struct wcache*)p)->base, pg, discard);
}
static void wc_rekey(sqlite3_pcache* p, sqlite3_pcache_page* pg, unsigned old_key, unsigned new_key) {
  struct wcache* w = (struct wcache*)p;
  g_pcache_base.xRekey(w->base, pg, old_key, new_key);
  if (old_key == w->lock_page && w->n_parked) w->n_parked--;
  if (new_key == w->lock_page) w->n_parked++;
  else if (new_key > w->max_key) w->max_key = new_key;
}
static void wc_truncate(sqlite3_pcache* p, unsigned limit) {
  struct wcache* w = (struct wcache*)p;
  if (w->n_parked == 0 && w->max_key < limit) return;
  g_pcache_base.xTruncate(w->base, limit);
  if (limit > 0 && w->max_key >= limit) w->max_key = limit - 1;
  if (w->lock_page >= limit) w->n_parked = 0;
}
static void wc_destroy(sqlite3_pcache* p) {
  struct wcache* w = (struct wcache*)p;
  g_pcache_base.xDestroy(w->base);
  sqlite3_free(w);
}
static void wc_shrink(sqlite3_pcache* p) { g_pcache_base.xShrink(((struct wcache*)p)->base); }

/* Returns 1 when the 50 MiB page-cache slab was installed. */
static int pcache_install(int* out_pages) {
  int hdrsz = 0;
  sqlite3_config(SQLITE_CONFIG_PCACHE_HDRSZ, &hdrsz);
  long long slot = 4416;
  long long min_slot = 4096 + (long long)hdrsz;
  if (min_slot > slot) slot = ((min_slot + 63) & ~63LL) | 64LL;
  int n_slots = (int)(52428800LL / slot);
  if (n_slots > 11872) n_slots = 11872;
  void* slab = map_anon2m((size_t)n_slots * (size_t)slot);
  int slab_ok = 0;
  if (slab) {
    madvise(slab, (size_t)n_slots * (size_t)slot, MADV_HUGEPAGE);
#ifdef MADV_COLLAPSE
    madvise(slab, (size_t)n_slots * (size_t)slot, MADV_COLLAPSE);
#endif
    if (sqlite3_config(SQLITE_CONFIG_PAGECACHE, slab, (int)slot, n_slots) == SQLITE_OK) slab_ok = 1;
  }
  if (sqlite3_config(SQLITE_CONFIG_GETPCACHE2, &g_pcache_base) == SQLITE_OK) {
    static sqlite3_pcache_methods2 m;
    m = g_pcache_base;
    m.pArg = 0;
    m.xInit = wc_init;
    m.xShutdown = wc_shutdown;
    m.xCreate = wc_create;
    m.xCachesize = wc_cachesize;
    m.xPagecount = wc_pagecount;
    m.xFetch = wc_fetch;
    m.xUnpin = wc_unpin;
    m.xRekey = wc_rekey;
    m.xTruncate = wc_truncate;
    m.xDestroy = wc_destroy;
    m.xShrink = wc_shrink;
    sqlite3_config(SQLITE_CONFIG_PCACHE2, &m);
  }
  if (out_pages) *out_pages = slab_ok ? n_slots : 0;
  return slab_ok;
}

/* =====================================================================================
 *  VFS helpers
 * ===================================================================================== */

static sqlite3_vfs* g_real_vfs = 0;
static int g_vfs_state = 0;

/* ---- tdsc-wal: WAL write-coalescing VFS over unix-excl ---- */
#define WF_CAP 0x1ffff

struct wfile {
  sqlite3_file base;
  sqlite3_file* real;
  int is_wal;
  int commit_pending;
  int len;
  sqlite3_int64 off;
  unsigned char* buf;
};
#define WF(p) ((struct wfile*)(p))

static int wf_flush(struct wfile* f) {
  if (!f->len) return SQLITE_OK;
  int n = f->len;
  f->len = 0;
  return f->real->pMethods->xWrite(f->real, f->buf, n, f->off);
}
static int wf_close(sqlite3_file* p) {
  struct wfile* f = WF(p);
  int rc = wf_flush(f);
  int rc2 = f->real->pMethods ? f->real->pMethods->xClose(f->real) : SQLITE_OK;
  if (f->buf) sqlite3_free(f->buf);
  f->buf = 0;
  f->real->pMethods = 0;
  return rc != SQLITE_OK ? rc : rc2;
}
static int wf_read(sqlite3_file* p, void* b, int n, sqlite3_int64 off) {
  struct wfile* f = WF(p);
  int rc = wf_flush(f);
  if (rc != SQLITE_OK) return rc;
  return f->real->pMethods->xRead(f->real, b, n, off);
}
static int wf_write(sqlite3_file* p, const void* b, int n, sqlite3_int64 off) {
  struct wfile* f = WF(p);
  if (!f->is_wal) return f->real->pMethods->xWrite(f->real, b, n, off);
  if (n <= 0) return SQLITE_OK;
  if (f->len > 0 && off != f->off + f->len) {
    int rc = wf_flush(f);
    if (rc != SQLITE_OK) return rc;
  }
  if (n > WF_CAP) {
    int rc = wf_flush(f);
    if (rc != SQLITE_OK) return rc;
    return f->real->pMethods->xWrite(f->real, b, n, off);
  }
  if (n == 24 && f->len + 24 + 8192 > WF_CAP) {
    int rc = wf_flush(f);
    if (rc != SQLITE_OK) return rc;
  }
  if (f->len + n > WF_CAP) {
    int rc = wf_flush(f);
    if (rc != SQLITE_OK) return rc;
  }
  if (f->len == 0) {
    if (!f->buf && !(f->buf = (unsigned char*)sqlite3_malloc(WF_CAP))) {
      return f->real->pMethods->xWrite(f->real, b, n, off);
    }
    f->off = off;
    f->commit_pending = 0;
  }
  memcpy(f->buf + f->len, b, (size_t)n);
  f->len += n;
  if (f->commit_pending) {
    f->commit_pending = 0;
    return wf_flush(f);
  }
  if (n == 24) {
    const unsigned char* h = (const unsigned char*)b;
    if ((h[4] | h[5] | h[6] | h[7]) != 0) f->commit_pending = 1;
  }
  return SQLITE_OK;
}
static int wf_truncate(sqlite3_file* p, sqlite3_int64 sz) {
  struct wfile* f = WF(p);
  int rc = wf_flush(f);
  if (rc != SQLITE_OK) return rc;
  return f->real->pMethods->xTruncate(f->real, sz);
}
static int wf_sync(sqlite3_file* p, int flags) {
  struct wfile* f = WF(p);
  int rc = wf_flush(f);
  if (rc != SQLITE_OK) return rc;
  return f->real->pMethods->xSync(f->real, flags);
}
static int wf_filesize(sqlite3_file* p, sqlite3_int64* sz) {
  struct wfile* f = WF(p);
  int rc = wf_flush(f);
  if (rc != SQLITE_OK) return rc;
  return f->real->pMethods->xFileSize(f->real, sz);
}
static int wf_lock(sqlite3_file* p, int l) { return WF(p)->real->pMethods->xLock(WF(p)->real, l); }
static int wf_unlock(sqlite3_file* p, int l) { return WF(p)->real->pMethods->xUnlock(WF(p)->real, l); }
static int wf_check_reserved(sqlite3_file* p, int* out) {
  return WF(p)->real->pMethods->xCheckReservedLock(WF(p)->real, out);
}
static int wf_file_control(sqlite3_file* p, int op, void* arg) {
  struct wfile* f = WF(p);
  int rc = wf_flush(f);
  if (rc != SQLITE_OK) return rc;
  return f->real->pMethods->xFileControl(f->real, op, arg);
}
static int wf_sector_size(sqlite3_file* p) { return WF(p)->real->pMethods->xSectorSize(WF(p)->real); }
static int wf_device_chars(sqlite3_file* p) {
  return WF(p)->real->pMethods->xDeviceCharacteristics(WF(p)->real);
}
static int wf_shm_map(sqlite3_file* p, int pg, int sz, int extend, void volatile** out) {
  return WF(p)->real->pMethods->xShmMap(WF(p)->real, pg, sz, extend, out);
}
static int wf_shm_lock(sqlite3_file* p, int off, int n, int flags) {
  return WF(p)->real->pMethods->xShmLock(WF(p)->real, off, n, flags);
}
static void wf_shm_barrier(sqlite3_file* p) { WF(p)->real->pMethods->xShmBarrier(WF(p)->real); }
static int wf_shm_unmap(sqlite3_file* p, int del) {
  return WF(p)->real->pMethods->xShmUnmap(WF(p)->real, del);
}
static int wf_fetch(sqlite3_file* p, sqlite3_int64 off, int n, void** pp) {
  struct wfile* f = WF(p);
  int rc = wf_flush(f);
  if (rc != SQLITE_OK) return rc;
  return f->real->pMethods->xFetch(f->real, off, n, pp);
}
static int wf_unfetch(sqlite3_file* p, sqlite3_int64 off, void* pg) {
  return WF(p)->real->pMethods->xUnfetch(WF(p)->real, off, pg);
}

static const sqlite3_io_methods wf_methods = {
    3, wf_close, wf_read, wf_write, wf_truncate, wf_sync, wf_filesize, wf_lock, wf_unlock,
    wf_check_reserved, wf_file_control, wf_sector_size, wf_device_chars, wf_shm_map, wf_shm_lock,
    wf_shm_barrier, wf_shm_unmap, wf_fetch, wf_unfetch};
#define WF_REAL_OFFSET ((sizeof(struct wfile) + 7) & ~(size_t)7)

static int wv_open(sqlite3_vfs* vfs, sqlite3_filename name, sqlite3_file* p, int flags,
                   int* out_flags) {
  (void)vfs;
  struct wfile* f = WF(p);
  memset(f, 0, sizeof *f);
  f->real = (sqlite3_file*)((char*)p + WF_REAL_OFFSET);
  int rc = g_real_vfs->xOpen(g_real_vfs, name, f->real, flags, out_flags);
  if (f->real->pMethods == 0) return rc;
  f->is_wal = (flags & SQLITE_OPEN_WAL) != 0;
  f->base.pMethods = &wf_methods;
  return rc;
}
static int wv_delete(sqlite3_vfs* v, const char* z, int sync) {
  (void)v; return g_real_vfs->xDelete(g_real_vfs, z, sync);
}
static int wv_access(sqlite3_vfs* v, const char* z, int flags, int* out) {
  (void)v; return g_real_vfs->xAccess(g_real_vfs, z, flags, out);
}
static int wv_fullpath(sqlite3_vfs* v, const char* z, int n, char* out) {
  (void)v; return g_real_vfs->xFullPathname(g_real_vfs, z, n, out);
}
static void* wv_dlopen(sqlite3_vfs* v, const char* z) { (void)v; return g_real_vfs->xDlOpen(g_real_vfs, z); }
static void wv_dlerror(sqlite3_vfs* v, int n, char* z) { (void)v; g_real_vfs->xDlError(g_real_vfs, n, z); }
static void (*wv_dlsym(sqlite3_vfs* v, void* h, const char* z))(void) {
  (void)v; return g_real_vfs->xDlSym(g_real_vfs, h, z);
}
static void wv_dlclose(sqlite3_vfs* v, void* h) { (void)v; g_real_vfs->xDlClose(g_real_vfs, h); }
static int wv_randomness(sqlite3_vfs* v, int n, char* z) { (void)v; return g_real_vfs->xRandomness(g_real_vfs, n, z); }
static int wv_sleep(sqlite3_vfs* v, int us) { (void)v; return g_real_vfs->xSleep(g_real_vfs, us); }
static int wv_current_time(sqlite3_vfs* v, double* t) { (void)v; return g_real_vfs->xCurrentTime(g_real_vfs, t); }
static int wv_last_error(sqlite3_vfs* v, int n, char* z) { (void)v; return g_real_vfs->xGetLastError(g_real_vfs, n, z); }
static int wv_current_time64(sqlite3_vfs* v, sqlite3_int64* t) {
  (void)v; return g_real_vfs->xCurrentTimeInt64(g_real_vfs, t);
}

static sqlite3_vfs g_wv;

static int install_wal_vfs(void) {
  if (g_vfs_state) return g_vfs_state > 0 ? 0 : -1;
  g_vfs_state = -1;
  g_real_vfs = sqlite3_vfs_find("unix-excl");
  if (!g_real_vfs || g_real_vfs->iVersion < 2) return -1;
  memset(&g_wv, 0, sizeof g_wv);
  g_wv.iVersion = 2;
  g_wv.szOsFile = (int)(WF_REAL_OFFSET + (size_t)g_real_vfs->szOsFile);
  g_wv.mxPathname = g_real_vfs->mxPathname;
  g_wv.zName = "tdsc-wal";
  g_wv.xOpen = wv_open;
  g_wv.xDelete = wv_delete;
  g_wv.xAccess = wv_access;
  g_wv.xFullPathname = wv_fullpath;
  g_wv.xDlOpen = wv_dlopen;
  g_wv.xDlError = wv_dlerror;
  g_wv.xDlSym = wv_dlsym;
  g_wv.xDlClose = wv_dlclose;
  g_wv.xRandomness = wv_randomness;
  g_wv.xSleep = wv_sleep;
  g_wv.xCurrentTime = wv_current_time;
  g_wv.xGetLastError = wv_last_error;
  g_wv.xCurrentTimeInt64 = wv_current_time64;
  if (sqlite3_vfs_register(&g_wv, 0) != SQLITE_OK) return -1;
  g_vfs_state = 1;
  return 0;
}

/* ---- tdsc-ck: streaming checkpoint VFS over unix-excl (ckdb worker only) ---- */
#define CK_VFS_BUF_CAP 126976
#define CK_SLICE_BYTES 1048576
#define CK_SLICE_GAP_MAX 2097152

struct ckfile {
  sqlite3_file base;
  sqlite3_file* real;
  int is_main;
};
#define CKF(p) ((struct ckfile*)(p))
#define CK_REAL_OFFSET ((sizeof(struct ckfile) + 7) & ~(size_t)7)

static sqlite3_vfs g_ckv;
static int g_ck_vfs_state = 0;

static int g_ck_db_fd = -1;
static char g_wal_path[1024];
static char g_db_path[1024];
static int g_wal_fd = -1;
static int g_page_ok = 1;
static pthread_mutex_t g_wal_mu = PTHREAD_MUTEX_INITIALIZER;
static long long g_ck_wb_off = 0;
static long long g_ck_dropped_off = 0;
static int g_ck_worker_copied = 0;
static _Atomic int g_ck_wb_frames = 0;
static long long g_ck_walkick_bytes = 2097152;
static int g_ck_walkick_frames = 512;

/* ck VFS writer state (worker thread only) */
static unsigned char* g_ck_vbuf = 0;
static sqlite3_file* g_ck_vfile = 0;
static long long g_ck_voff = 0;
static int g_ck_vlen = 0;
static int g_ck_verr = SQLITE_OK;
static int g_ck_in_ckpt = 0;
static long long g_ck_s_lo[3], g_ck_s_hi[3], g_ck_s_cnt[3];

static void ck_evict_range(long long lo, long long hi) {
  int fd = g_ck_db_fd;
  if (fd < 0 || hi <= lo) return;
  long long p_lo = lo & ~4095LL;
  long long p_hi = (hi + 4095LL) & ~4095LL;
  long long span = p_hi - p_lo;
  if (span <= 0) return;
  sync_file_range(fd, p_lo, span, SYNC_FILE_RANGE_WAIT_BEFORE);
  posix_fadvise(fd, p_lo, span, POSIX_FADV_DONTNEED);
}

static void ck_worker_walkick(int min_bytes);

static void ck_roll_slice(void) {
  if (g_ck_s_cnt[0] <= 0) return;
  if (g_ck_s_cnt[2] > 0) ck_evict_range(g_ck_s_lo[2], g_ck_s_hi[2]);
  int fd = g_ck_db_fd;
  if (fd >= 0 && g_ck_s_hi[0] > g_ck_s_lo[0]) {
    long long p_lo = g_ck_s_lo[0] & ~4095LL;
    long long p_hi = (g_ck_s_hi[0] + 4095LL) & ~4095LL;
    if (p_hi > p_lo) sync_file_range(fd, p_lo, p_hi - p_lo, SYNC_FILE_RANGE_WRITE);
  }
  g_ck_s_lo[2] = g_ck_s_lo[1]; g_ck_s_hi[2] = g_ck_s_hi[1]; g_ck_s_cnt[2] = g_ck_s_cnt[1];
  g_ck_s_lo[1] = g_ck_s_lo[0]; g_ck_s_hi[1] = g_ck_s_hi[0]; g_ck_s_cnt[1] = g_ck_s_cnt[0];
  g_ck_s_lo[0] = 0; g_ck_s_hi[0] = 0; g_ck_s_cnt[0] = 0;
  if (g_ck_walkick_bytes > 0) ck_worker_walkick(g_ck_walkick_bytes >= 2147483647 ? 2147483647 : (int)g_ck_walkick_bytes);
}

static void ck_record_written(long long off, long long len) {
  if (!g_ck_in_ckpt || len <= 0) return;
  if (g_ck_s_cnt[0] > 0) {
    if (off < g_ck_s_lo[0] || (off - g_ck_s_hi[0]) > CK_SLICE_GAP_MAX) ck_roll_slice();
  }
  if (g_ck_s_cnt[0] == 0) {
    g_ck_s_lo[0] = off;
    g_ck_s_hi[0] = off + len;
    g_ck_s_cnt[0] = len;
  } else {
    if (off + len > g_ck_s_hi[0]) g_ck_s_hi[0] = off + len;
    g_ck_s_cnt[0] += len;
  }
  if (g_ck_s_cnt[0] >= CK_SLICE_BYTES) ck_roll_slice();
}

static int ck_flush_buf(struct ckfile* f) {
  if (!g_ck_vlen) return SQLITE_OK;
  unsigned char* buf = g_ck_vbuf;
  int len = g_ck_vlen;
  long long off = g_ck_voff;
  g_ck_vlen = 0;
  if (!f->real || !buf) return SQLITE_OK;
  int rc = f->real->pMethods->xWrite(f->real, buf, len, off);
  if (rc == SQLITE_OK) ck_record_written(off, len);
  else if (g_ck_verr == SQLITE_OK) g_ck_verr = rc;
  return rc;
}

static int ckf_close(sqlite3_file* p) {
  struct ckfile* f = CKF(p);
  int frc = SQLITE_OK;
  if (g_ck_vlen > 0 && (sqlite3_file*)f == g_ck_vfile) frc = ck_flush_buf(f);
  g_ck_in_ckpt = 0;
  memset(g_ck_s_cnt, 0, sizeof g_ck_s_cnt);
  if (g_ck_vfile == (sqlite3_file*)f) g_ck_vfile = 0;
  int crc = f->real->pMethods ? f->real->pMethods->xClose(f->real) : SQLITE_OK;
  if (f->real) f->real->pMethods = 0;
  return frc != SQLITE_OK ? frc : crc;
}
static int ckf_read(sqlite3_file* p, void* b, int n, sqlite3_int64 off) {
  struct ckfile* f = CKF(p);
  if (g_ck_vlen > 0 && (sqlite3_file*)f == g_ck_vfile) {
    int rc = ck_flush_buf(f);
    if (rc != SQLITE_OK) return rc;
  }
  return f->real->pMethods->xRead(f->real, b, n, off);
}
static int ckf_write(sqlite3_file* p, const void* b, int n, sqlite3_int64 off) {
  struct ckfile* f = CKF(p);
  if (!f->is_main) return f->real->pMethods->xWrite(f->real, b, n, off);
  if (g_ck_in_ckpt && n > 0 && n <= CK_VFS_BUF_CAP && g_ck_vbuf) {
    if (g_ck_vlen > 0 && ((sqlite3_file*)f != g_ck_vfile || off != g_ck_voff + g_ck_vlen ||
                          g_ck_vlen + n > CK_VFS_BUF_CAP)) {
      int rc = ck_flush_buf(f);
      if (rc != SQLITE_OK) return rc;
    }
    if (g_ck_vlen == 0) {
      g_ck_vfile = (sqlite3_file*)f;
      g_ck_voff = off;
    }
    memcpy(g_ck_vbuf + g_ck_vlen, b, (size_t)n);
    g_ck_vlen += n;
    if (g_ck_vlen >= CK_VFS_BUF_CAP) return ck_flush_buf(f);
    return SQLITE_OK;
  }
  if (g_ck_vlen > 0 && (sqlite3_file*)f == g_ck_vfile) {
    int rc = ck_flush_buf(f);
    if (rc != SQLITE_OK) return rc;
  }
  int rc = f->real->pMethods->xWrite(f->real, b, n, off);
  if (rc == SQLITE_OK && g_ck_in_ckpt) ck_record_written(off, n);
  else if (rc != SQLITE_OK && g_ck_verr == SQLITE_OK) g_ck_verr = rc;
  return rc;
}
static int ckf_truncate(sqlite3_file* p, sqlite3_int64 sz) {
  struct ckfile* f = CKF(p);
  if (g_ck_vlen > 0 && (sqlite3_file*)f == g_ck_vfile) {
    int rc = ck_flush_buf(f);
    if (rc != SQLITE_OK) return rc;
  }
  if (g_ck_verr != SQLITE_OK) return g_ck_verr;
  return f->real->pMethods->xTruncate(f->real, sz);
}
static int ckf_sync(sqlite3_file* p, int flags) {
  struct ckfile* f = CKF(p);
  if (g_ck_vlen > 0 && (sqlite3_file*)f == g_ck_vfile) {
    int rc = ck_flush_buf(f);
    if (rc != SQLITE_OK) return rc;
  }
  if (g_ck_verr != SQLITE_OK) return g_ck_verr;
  return f->real->pMethods->xSync(f->real, flags);
}
static int ckf_filesize(sqlite3_file* p, sqlite3_int64* sz) {
  struct ckfile* f = CKF(p);
  if (g_ck_vlen > 0 && (sqlite3_file*)f == g_ck_vfile) {
    int rc = ck_flush_buf(f);
    if (rc != SQLITE_OK) return rc;
  }
  return f->real->pMethods->xFileSize(f->real, sz);
}
static int ckf_lock(sqlite3_file* p, int l) { return CKF(p)->real->pMethods->xLock(CKF(p)->real, l); }
static int ckf_unlock(sqlite3_file* p, int l) { return CKF(p)->real->pMethods->xUnlock(CKF(p)->real, l); }
static int ckf_check_reserved(sqlite3_file* p, int* out) {
  return CKF(p)->real->pMethods->xCheckReservedLock(CKF(p)->real, out);
}
static int ckf_file_control(sqlite3_file* p, int op, void* arg) {
  struct ckfile* f = CKF(p);
  if (f->is_main && op == SQLITE_FCNTL_CKPT_START) {
    g_ck_verr = SQLITE_OK;
    g_ck_vlen = 0;
    memset(g_ck_s_cnt, 0, sizeof g_ck_s_cnt);
    g_ck_in_ckpt = 1;
  } else if (f->is_main && op == SQLITE_FCNTL_CKPT_DONE) {
    int frc = SQLITE_OK;
    if (g_ck_vlen > 0 && (sqlite3_file*)f == g_ck_vfile) frc = ck_flush_buf(f);
    g_ck_in_ckpt = 0;
    if (frc == SQLITE_OK && g_ck_verr == SQLITE_OK) {
      int fd = g_ck_db_fd;
      if (g_ck_s_cnt[0] > 0 && fd >= 0 && g_ck_s_hi[0] > g_ck_s_lo[0]) {
        long long p_lo = g_ck_s_lo[0] & ~4095LL;
        long long p_hi = (g_ck_s_hi[0] + 4095LL) & ~4095LL;
        if (p_hi > p_lo) sync_file_range(fd, p_lo, p_hi - p_lo, SYNC_FILE_RANGE_WRITE);
      }
      if (g_ck_s_cnt[2] > 0) ck_evict_range(g_ck_s_lo[2], g_ck_s_hi[2]);
      if (g_ck_s_cnt[1] > 0) ck_evict_range(g_ck_s_lo[1], g_ck_s_hi[1]);
      if (g_ck_s_cnt[0] > 0) ck_evict_range(g_ck_s_lo[0], g_ck_s_hi[0]);
      memset(g_ck_s_cnt, 0, sizeof g_ck_s_cnt);
      if (g_ck_walkick_bytes > 0) ck_worker_walkick(g_ck_walkick_bytes >= 2147483647 ? 2147483647 : (int)g_ck_walkick_bytes);
    } else {
      memset(g_ck_s_cnt, 0, sizeof g_ck_s_cnt);
    }
    int brc = f->real->pMethods->xFileControl(f->real, op, arg);
    return frc != SQLITE_OK ? frc : brc;
  }
  return f->real->pMethods->xFileControl(f->real, op, arg);
}
static int ckf_sector_size(sqlite3_file* p) { return CKF(p)->real->pMethods->xSectorSize(CKF(p)->real); }
static int ckf_device_chars(sqlite3_file* p) {
  return CKF(p)->real->pMethods->xDeviceCharacteristics(CKF(p)->real);
}
static int ckf_shm_map(sqlite3_file* p, int pg, int sz, int extend, void volatile** out) {
  return CKF(p)->real->pMethods->xShmMap(CKF(p)->real, pg, sz, extend, out);
}
static int ckf_shm_lock(sqlite3_file* p, int off, int n, int flags) {
  return CKF(p)->real->pMethods->xShmLock(CKF(p)->real, off, n, flags);
}
static void ckf_shm_barrier(sqlite3_file* p) { CKF(p)->real->pMethods->xShmBarrier(CKF(p)->real); }
static int ckf_shm_unmap(sqlite3_file* p, int del) {
  return CKF(p)->real->pMethods->xShmUnmap(CKF(p)->real, del);
}
static int ckf_fetch(sqlite3_file* p, sqlite3_int64 off, int n, void** pp) {
  struct ckfile* f = CKF(p);
  if (g_ck_vlen > 0 && (sqlite3_file*)f == g_ck_vfile) {
    int rc = ck_flush_buf(f);
    if (rc != SQLITE_OK) return rc;
  }
  return f->real->pMethods->xFetch(f->real, off, n, pp);
}
static int ckf_unfetch(sqlite3_file* p, sqlite3_int64 off, void* pg) {
  return CKF(p)->real->pMethods->xUnfetch(CKF(p)->real, off, pg);
}

static const sqlite3_io_methods ck_methods = {
    3, ckf_close, ckf_read, ckf_write, ckf_truncate, ckf_sync, ckf_filesize, ckf_lock, ckf_unlock,
    ckf_check_reserved, ckf_file_control, ckf_sector_size, ckf_device_chars, ckf_shm_map,
    ckf_shm_lock, ckf_shm_barrier, ckf_shm_unmap, ckf_fetch, ckf_unfetch};

static int ckv_open(sqlite3_vfs* vfs, sqlite3_filename name, sqlite3_file* p, int flags,
                    int* out_flags) {
  (void)vfs;
  struct ckfile* f = CKF(p);
  memset(f, 0, sizeof *f);
  f->real = (sqlite3_file*)((char*)p + CK_REAL_OFFSET);
  int rc = g_real_vfs->xOpen(g_real_vfs, name, f->real, flags, out_flags);
  if (f->real->pMethods == 0) return rc;
  f->is_main = (flags & SQLITE_OPEN_MAIN_DB) != 0;
  f->base.pMethods = &ck_methods;
  return rc;
}
static int ckv_delete(sqlite3_vfs* v, const char* z, int sync) { (void)v; return g_real_vfs->xDelete(g_real_vfs, z, sync); }
static int ckv_access(sqlite3_vfs* v, const char* z, int flags, int* out) { (void)v; return g_real_vfs->xAccess(g_real_vfs, z, flags, out); }
static int ckv_fullpath(sqlite3_vfs* v, const char* z, int n, char* out) { (void)v; return g_real_vfs->xFullPathname(g_real_vfs, z, n, out); }
static void* ckv_dlopen(sqlite3_vfs* v, const char* z) { (void)v; return g_real_vfs->xDlOpen(g_real_vfs, z); }
static void ckv_dlerror(sqlite3_vfs* v, int n, char* z) { (void)v; g_real_vfs->xDlError(g_real_vfs, n, z); }
static void (*ckv_dlsym(sqlite3_vfs* v, void* h, const char* z))(void) { (void)v; return g_real_vfs->xDlSym(g_real_vfs, h, z); }
static void ckv_dlclose(sqlite3_vfs* v, void* h) { (void)v; g_real_vfs->xDlClose(g_real_vfs, h); }
static int ckv_randomness(sqlite3_vfs* v, int n, char* z) { (void)v; return g_real_vfs->xRandomness(g_real_vfs, n, z); }
static int ckv_sleep(sqlite3_vfs* v, int us) { (void)v; return g_real_vfs->xSleep(g_real_vfs, us); }
static int ckv_current_time(sqlite3_vfs* v, double* t) { (void)v; return g_real_vfs->xCurrentTime(g_real_vfs, t); }
static int ckv_last_error(sqlite3_vfs* v, int n, char* z) { (void)v; return g_real_vfs->xGetLastError(g_real_vfs, n, z); }
static int ckv_current_time64(sqlite3_vfs* v, sqlite3_int64* t) { (void)v; return g_real_vfs->xCurrentTimeInt64(g_real_vfs, t); }

static int install_ck_vfs(void) {
  if (g_ck_vfs_state) return g_ck_vfs_state > 0 ? 0 : -1;
  g_ck_vfs_state = -1;
  if (!g_real_vfs) return -1;
  memset(&g_ckv, 0, sizeof g_ckv);
  g_ckv.iVersion = 2;
  g_ckv.szOsFile = (int)(CK_REAL_OFFSET + (size_t)g_real_vfs->szOsFile);
  g_ckv.mxPathname = g_real_vfs->mxPathname;
  g_ckv.zName = "tdsc-ck";
  g_ckv.xOpen = ckv_open;
  g_ckv.xDelete = ckv_delete;
  g_ckv.xAccess = ckv_access;
  g_ckv.xFullPathname = ckv_fullpath;
  g_ckv.xDlOpen = ckv_dlopen;
  g_ckv.xDlError = ckv_dlerror;
  g_ckv.xDlSym = ckv_dlsym;
  g_ckv.xDlClose = ckv_dlclose;
  g_ckv.xRandomness = ckv_randomness;
  g_ckv.xSleep = ckv_sleep;
  g_ckv.xCurrentTime = ckv_current_time;
  g_ckv.xGetLastError = ckv_last_error;
  g_ckv.xCurrentTimeInt64 = ckv_current_time64;
  if (sqlite3_vfs_register(&g_ckv, 0) != SQLITE_OK) return -1;
  g_ck_vfs_state = 1;
  return 0;
}

/* =====================================================================================
 *  Background checkpoint worker (nice 19) + event-loop side state machine
 * ===================================================================================== */

static _Atomic int g_wal_frames = 0;
static _Atomic int g_wal_frames_seen = 0;
static _Atomic long long g_wal_frames_total = 0;
static _Atomic int g_ck_done = 0;
static sqlite3* g_ckdb = 0;
static int g_ck_efd = -1;
static int g_ck_efd_armed = 0;
static pthread_t g_ck_thread;
static pthread_mutex_t g_ck_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_ck_cv = PTHREAD_COND_INITIALIZER;
static int g_ck_req = 0;      /* 0 idle, 1 checkpoint, 2 tail checkpoint, 3 cache maintenance, -1 stop */
static int g_ck_stop = 0;
static int g_ck_running = 0;
static int g_ck_cur_req = 0;
static int g_ck_last_rc = SQLITE_OK;
static int g_ck_last_nlog = -1;
static int g_ck_last_nckpt = -1;
static int g_ck_copied_mark = 0;
static int g_ck_rewind_pending = 0;
static int g_ck_writes_held = 0;
static long long g_ck_hold_t0 = 0;
static long long g_ck_hold_cooldown = 0;
static long long g_ck_last_drop_kick = 0;
static long long g_ck_last_db_drop = 0;
static int g_ck_soft_limit = 1048576;
static int g_ck_hard_limit = 1310720;
static long long g_ck_hold_ns = 1500000000LL;
static int g_ck_gate = 8000;
static long long g_ck_db_drop_ns = 2000000000LL;
static int g_ck_thread_ok = 0;
static int g_ck_nice = 19;
static uint64_t g_stat_ck_bulk = 0, g_stat_ck_err = 0, g_stat_ck_drop = 0, g_stat_ck_wb = 0;

static int wal_cb(void* p, sqlite3* db, const char* name, int frames) {
  (void)p; (void)db; (void)name;
  int prev = atomic_load_explicit(&g_wal_frames_seen, memory_order_relaxed);
  if (frames >= prev) {
    atomic_fetch_add_explicit(&g_wal_frames_total, (long long)(frames - prev), memory_order_relaxed);
  } else {
    atomic_fetch_add_explicit(&g_wal_frames_total, (long long)frames, memory_order_relaxed);
  }
  atomic_store_explicit(&g_wal_frames_seen, frames, memory_order_relaxed);
  atomic_store_explicit(&g_wal_frames, frames, memory_order_release);
  return SQLITE_OK;
}

static void ck_worker_walkick(int min_bytes) {
  int frames = atomic_load_explicit(&g_wal_frames, memory_order_acquire);
  if (frames <= 0 || !g_page_ok) return;
  pthread_mutex_lock(&g_wal_mu);
  if (g_wal_fd < 0) g_wal_fd = open(g_wal_path, O_RDONLY | O_CLOEXEC);
  int fd = g_wal_fd;
  if (fd >= 0) {
    long long wal_end = 32 + (long long)frames * 4120LL;
    if (wal_end < g_ck_wb_off) {
      g_ck_wb_off = 0;
      g_ck_dropped_off = 0;
      g_ck_worker_copied = 0;
      atomic_store_explicit(&g_ck_wb_frames, 0, memory_order_release);
    }
    if (wal_end - g_ck_wb_off >= min_bytes) {
      sync_file_range(fd, g_ck_wb_off, wal_end - g_ck_wb_off, SYNC_FILE_RANGE_WRITE);
      g_ck_wb_off = wal_end;
      atomic_store_explicit(&g_ck_wb_frames, frames, memory_order_release);
      g_stat_ck_wb++;
    }
  }
  pthread_mutex_unlock(&g_wal_mu);
}

static void ck_drop_copied_wal(int nckpt) {
  if (nckpt <= 0 || !g_page_ok) return;
  pthread_mutex_lock(&g_wal_mu);
  if (g_wal_fd < 0) g_wal_fd = open(g_wal_path, O_RDONLY | O_CLOEXEC);
  int fd = g_wal_fd;
  if (fd >= 0) {
    if (nckpt < g_ck_worker_copied) {
      g_ck_dropped_off = 0;
      g_ck_wb_off = 0;
      atomic_store_explicit(&g_ck_wb_frames, 0, memory_order_release);
    }
    g_ck_worker_copied = nckpt;
    long long copied_bytes = 32 + (long long)nckpt * 4120LL;
    long long drop_end = copied_bytes & ~4095LL;
    if (drop_end > g_ck_dropped_off) {
      if (drop_end > g_ck_wb_off) {
        sync_file_range(fd, g_ck_wb_off, drop_end - g_ck_wb_off, SYNC_FILE_RANGE_WRITE);
        g_ck_wb_off = drop_end;
        atomic_store_explicit(&g_ck_wb_frames, nckpt, memory_order_release);
      }
      long long span = drop_end - g_ck_dropped_off;
      sync_file_range(fd, g_ck_dropped_off, span, SYNC_FILE_RANGE_WAIT_BEFORE);
      posix_fadvise(fd, g_ck_dropped_off, span, POSIX_FADV_DONTNEED);
      g_ck_dropped_off = drop_end;
      g_stat_ck_drop++;
    }
  }
  pthread_mutex_unlock(&g_wal_mu);
}

static void ck_worker_flush_cache(long long now_ns, int force_db_drop) {
  ck_worker_walkick(262144);
  pthread_mutex_lock(&g_wal_mu);
  int copied = g_ck_worker_copied;
  pthread_mutex_unlock(&g_wal_mu);
  if (copied > 0) ck_drop_copied_wal(copied);
  if (g_ck_db_fd >= 0 && g_ck_db_drop_ns > 0 &&
      (force_db_drop || (now_ns - g_ck_last_db_drop) >= g_ck_db_drop_ns)) {
    g_ck_last_db_drop = now_ns;
    posix_fadvise(g_ck_db_fd, 0, 0, POSIX_FADV_DONTNEED);
    g_stat_ck_drop++;
  }
}

static void* ck_worker_main(void* arg) {
  (void)arg;
  if (setpriority(PRIO_PROCESS, 0, g_ck_nice) != 0) {
    shim_logf("checkpoint worker: setpriority(%d) failed", g_ck_nice);
  }
  for (;;) {
    pthread_mutex_lock(&g_ck_mu);
    while (g_ck_req == 0 && !g_ck_stop) pthread_cond_wait(&g_ck_cv, &g_ck_mu);
    int req = g_ck_req;
    g_ck_req = 0;
    pthread_mutex_unlock(&g_ck_mu);
    if (req < 0 || g_ck_stop) break;
    if (req == 3) {
      ck_worker_flush_cache(mono_ns(), 0);
      atomic_store_explicit(&g_ck_done, 1, memory_order_release);
      if (g_ck_efd >= 0) { unsigned long long one = 1; ssize_t r = write(g_ck_efd, &one, 8); (void)r; }
      continue;
    }
    if (req == 1) ck_worker_walkick(262144);
    int nlog = -1, nckpt = -2;
    g_ck_verr = SQLITE_OK;
    int rc = sqlite3_wal_checkpoint_v2(g_ckdb, "main", SQLITE_CHECKPOINT_PASSIVE, &nlog, &nckpt);
    if (rc == SQLITE_OK && g_ck_verr != SQLITE_OK) rc = g_ck_verr;
    if (rc == SQLITE_OK && nckpt > 0) {
      ck_drop_copied_wal(nckpt);
      if (g_ck_db_fd >= 0) {
        int live = atomic_load_explicit(&g_wal_frames, memory_order_acquire);
        if (nlog == nckpt && nckpt == live) {
          posix_fadvise(g_ck_db_fd, 0, 0, POSIX_FADV_DONTNEED);
          g_ck_last_db_drop = mono_ns();
        } else if (req == 2) {
          fdatasync(g_ck_db_fd);
          posix_fadvise(g_ck_db_fd, 0, 0, POSIX_FADV_DONTNEED);
          g_ck_last_db_drop = mono_ns();
        }
      }
    }
    g_ck_last_rc = rc;
    g_ck_last_nlog = nlog;
    g_ck_last_nckpt = nckpt;
    g_stat_ck_bulk++;
    if (rc != SQLITE_OK) g_stat_ck_err++;
    atomic_store_explicit(&g_ck_done, 1, memory_order_release);
    if (g_ck_efd >= 0) { unsigned long long one = 1; ssize_t r = write(g_ck_efd, &one, 8); (void)r; }
  }
  return 0;
}

/* =====================================================================================
 *  dbx: connection state, cursor pools, fast B-tree readers, writes
 * ===================================================================================== */

enum {
  CUR_POSTS_TAIL = 0,
  CUR_POSTS = 1,
  CUR_USERS = 2,
  CUR_LIKES = 3,
  CUR_POST_POOL = 4,             /* 4..35 */
  CUR_POST_USER = CUR_POST_POOL + 32,  /* 36..67 */
  CUR_POST_LIKES = CUR_POST_USER + 32, /* 68..99 */
  CUR_COUNT = CUR_POST_LIKES + 32      /* 100 */
};

struct dbx {
  sqlite3* db;
  Btree* bt;
  BtCursor* cur[CUR_COUNT];
  unsigned char cur_open[CUR_COUNT];
  unsigned char cur_stack[CUR_COUNT];
  int cur_depth;
  long long post_hint[32];
  long long user_hint[32];
  int in_tx;
  int wrote;
  int tx_broken;
  int write_failed;
  int feed_table_ok;
  int feed_checked;
  char max_created[24];
  int has_max_created;
  long long last_pid;
  sqlite3_stmt* st_begin;
  sqlite3_stmt* st_commit;
  sqlite3_stmt* st_rollback;
  sqlite3_stmt* st_create;
  sqlite3_stmt* st_like;
  sqlite3_stmt* st_health;
  sqlite3_stmt* st_post_full;
  sqlite3_stmt* st_feed_full;
  unsigned char* cur_mem;
  Pgno root_posts, root_users, root_likes_idx;
  KeyInfo* ki_likes;
  char errbuf[256];
};

static int read_varint(const unsigned char* p, unsigned len, unsigned* pos,
                       unsigned long long* out) {
  unsigned i = *pos;
  if (i >= len) return -1;
  if (p[i] < 0x80) { *out = p[i]; *pos = i + 1; return 0; }
  unsigned long long r = 0;
  for (int k = 0; k < 9; k++) {
    if (i >= len) return -1;
    unsigned char b = p[i++];
    if (k == 8) { r = (r << 8) | b; break; }
    r = (r << 7) | (unsigned long long)(b & 0x7f);
    if (!(b & 0x80)) break;
  }
  *pos = i;
  *out = r;
  return 0;
}

static unsigned serial_len_u(unsigned long long t) {
  if (t == 0) return 0;
  if (t <= 4) return (unsigned)t;
  if (t == 5) return 6;
  if (t == 6 || t == 7) return 8;
  if (t == 8 || t == 9) return 0;
  if (t >= 12) return (unsigned)((t - 12) / 2);
  return 0xffffffffu;
}

static int decode_int_col(unsigned long long t, const unsigned char* q, long long* out) {
  if (t == 8) { *out = 0; return 0; }
  if (t == 9) { *out = 1; return 0; }
  if (t < 1 || t > 6) return -1;
  unsigned w = t == 1 ? 1 : t == 2 ? 2 : t == 3 ? 3 : t == 4 ? 4 : t == 5 ? 6 : 8;
  long long v = (signed char)q[0];
  for (unsigned k = 1; k < w; k++) v = (v << 8) | q[k];
  *out = v;
  return 0;
}

static int decode_post(const unsigned char* p, unsigned n, struct dbx_post* o) {
  if (n < 5) return -1;
  unsigned h = p[0];
  if (h == 5 && p[1] == 0) {
    unsigned tu = p[2], tb = p[3], tc = p[4];
    if (tu >= 1 && tu <= 6 && tc == 61 && (tb & 1) && tb >= 13 && tb < 128) {
      unsigned uw = tu == 1 ? 1 : tu == 2 ? 2 : tu == 3 ? 3 : tu == 4 ? 4 : tu == 5 ? 6 : 8;
      unsigned blen = (tb - 13) / 2;
      if (n == 5 + uw + blen + 24) {
        const unsigned char* q = p + 5;
        long long uid = (signed char)q[0];
        for (unsigned k = 1; k < uw; k++) uid = (uid << 8) | q[k];
        o->uid = uid;
        o->body = q + uw;
        o->blen = blen;
        o->created = o->body + blen;
        o->clen = 24;
        return 0;
      }
    }
  } else if (h == 6 && p[1] == 0) {
    unsigned tu = p[2];
    if (tu >= 1 && tu <= 6 && (p[3] & 0x80) && !(p[4] & 0x80)) {
      unsigned tb = ((unsigned)(p[3] & 0x7f) << 7) | p[4];
      if (p[5] == 61 && (tb & 1) && tb >= 13) {
        unsigned uw = tu == 1 ? 1 : tu == 2 ? 2 : tu == 3 ? 3 : tu == 4 ? 4 : tu == 5 ? 6 : 8;
        unsigned blen = (tb - 13) / 2;
        if (n == 6 + uw + blen + 24) {
          const unsigned char* q = p + 6;
          long long uid = (signed char)q[0];
          for (unsigned k = 1; k < uw; k++) uid = (uid << 8) | q[k];
          o->uid = uid;
          o->body = q + uw;
          o->blen = blen;
          o->created = o->body + blen;
          o->clen = 24;
          return 0;
        }
      }
    }
  }
  /* general 4-column record decoder */
  unsigned pos = 0;
  unsigned long long hs = 0, t[4];
  if (read_varint(p, n, &pos, &hs)) return -1;
  if (hs < (unsigned long long)pos || hs > n) return -1;
  for (int k = 0; k < 4; k++) if (read_varint(p, (unsigned)hs, &pos, &t[k])) return -1;
  /* duplicate key or extra header bytes are valid; columns start at hs */
  unsigned off[4], sz[4], o2 = (unsigned)hs;
  for (int k = 0; k < 4; k++) {
    unsigned s = serial_len_u(t[k]);
    if (s == 0xffffffffu || (unsigned long long)o2 + s > n) return -1;
    off[k] = o2; sz[k] = s; o2 += s;
  }
  if (o2 != n) return -1;
  if (decode_int_col(t[1], p + off[1], &o->uid)) return -1;
  if (!(t[2] >= 13 && (t[2] & 1))) return -1;
  if (!(t[3] >= 13 && (t[3] & 1))) return -1;
  o->body = p + off[2]; o->blen = sz[2];
  o->created = p + off[3]; o->clen = sz[3];
  return 0;
}

static int decode_user(const unsigned char* p, unsigned n, const unsigned char** name,
                       unsigned* len) {
  if (n < 4) return -1;
  if (p[0] == 4 && p[1] == 0 && (p[2] & 1) && p[2] >= 13 && p[2] < 128 && p[3] == 61) {
    unsigned l = (p[2] - 13) / 2;
    if (n == 4u + l + 24u) { *name = p + 4; *len = l; return 0; }
  }
  unsigned pos = 0;
  unsigned long long hs = 0, t[3];
  if (read_varint(p, n, &pos, &hs)) return -1;
  if (hs < (unsigned long long)pos || hs > n) return -1;
  for (int k = 0; k < 3; k++) if (read_varint(p, (unsigned)hs, &pos, &t[k])) return -1;
  unsigned off[3], sz[3], o2 = (unsigned)hs;
  for (int k = 0; k < 3; k++) {
    unsigned s = serial_len_u(t[k]);
    if (s == 0xffffffffu || (unsigned long long)o2 + s > n) return -1;
    off[k] = o2; sz[k] = s; o2 += s;
  }
  if (o2 != n) return -1;
  if (!(t[1] >= 13 && (t[1] & 1))) return -1;
  if (!(t[2] >= 13 && (t[2] & 1))) return -1;
  *name = p + off[1]; *len = sz[1];
  return 0;
}

static int decode_like_pid(const unsigned char* p, unsigned n, long long* pid) {
  if (n >= 3 && p[0] == 3 && p[1] >= 1 && p[1] <= 6) {
    unsigned t = p[1];
    unsigned w = t == 1 ? 1 : t == 2 ? 2 : t == 3 ? 3 : t == 4 ? 4 : t == 5 ? 6 : 8;
    if (3u + w + 1u <= n) {
      const unsigned char* q = p + 3;
      long long v = (signed char)q[0];
      for (unsigned k = 1; k < w; k++) v = (v << 8) | q[k];
      *pid = v;
      return 0;
    }
  }
  unsigned pos = 0;
  unsigned long long hs = 0, t0, t1;
  if (read_varint(p, n, &pos, &hs)) return -1;
  if (hs < (unsigned long long)pos || hs > n) return -1;
  if (read_varint(p, (unsigned)hs, &pos, &t0)) return -1;
  if (read_varint(p, (unsigned)hs, &pos, &t1)) return -1;
  unsigned s0 = serial_len_u(t0);
  if (s0 == 0xffffffffu || (unsigned long long)hs + s0 > n) return -1;
  if (decode_int_col(t0, p + hs, pid)) return -1;
  return 0;
}

static int step_reset(sqlite3_stmt* s) {
  int rc = sqlite3_step(s);
  sqlite3_reset(s);
  return rc;
}

static BtCursor* cur_get(dbx* h, int i);

static void cur_close_one(dbx* h, int i) {
  if (!h->cur_open[i]) return;
  sqlite3BtreeCloseCursor(h->cur[i]);
  h->cur_open[i] = 0;
  if (i >= CUR_POST_POOL && i < CUR_POST_USER) h->post_hint[i - CUR_POST_POOL] = 0;
  else if (i >= CUR_POST_USER && i < CUR_POST_LIKES) h->user_hint[i - CUR_POST_USER] = 0;
}

static void cur_close_all(dbx* h) {
  while (h->cur_depth > 0) {
    int i = h->cur_stack[--h->cur_depth];
    if (h->cur_open[i]) {
      sqlite3BtreeCloseCursor(h->cur[i]);
      h->cur_open[i] = 0;
    }
  }
  memset(h->post_hint, 0, sizeof h->post_hint);
  memset(h->user_hint, 0, sizeof h->user_hint);
}

static BtCursor* cur_get(dbx* h, int i) {
  if (h->cur_open[i]) return h->cur[i];
  BtCursor* c = h->cur[i];
  sqlite3BtreeCursorZero(c);
  Pgno root;
  KeyInfo* ki = 0;
  if (i == CUR_USERS || (i >= CUR_POST_USER && i < CUR_POST_LIKES)) {
    root = h->root_users;
  } else if (i == CUR_LIKES || i >= CUR_POST_LIKES) {
    root = h->root_likes_idx;
    ki = h->ki_likes;
  } else {
    root = h->root_posts;  /* posts tail, posts, post pool */
  }
  if (sqlite3BtreeCursor(h->bt, root, 0, ki, c) != SQLITE_OK) return 0;
  h->cur_open[i] = 1;
  if (h->cur_depth < CUR_COUNT) h->cur_stack[h->cur_depth++] = (unsigned char)i;
  if (i >= CUR_POST_POOL && i < CUR_POST_USER) h->post_hint[i - CUR_POST_POOL] = 0;
  else if (i >= CUR_POST_USER && i < CUR_POST_LIKES) h->user_hint[i - CUR_POST_USER] = 0;
  return c;
}

static const unsigned char* cur_payload(BtCursor* c, unsigned* len) {
  u32 total = sqlite3BtreePayloadSize(c); /* populates cached cell info once per position */
  u32 amt = 0;
  const void* p = sqlite3BtreePayloadFetch(c, &amt);
  if (!p || amt != total) return 0;
  *len = amt;
  return (const unsigned char*)p;
}

/* Same, but the cursor was not moved since the last successful decode, so its
 * cached cell info is already populated; decode_post/decode_user validate the
 * exact record length and fall back to SQL if anything is off. */
static const unsigned char* cur_payload_hint(BtCursor* c, unsigned* len) {
  u32 amt = 0;
  const void* p = sqlite3BtreePayloadFetch(c, &amt);
  if (!p || amt == 0) return 0;
  *len = amt;
  return (const unsigned char*)p;
}

static int likes_seek_ge(dbx* h, BtCursor* c, long long key) {
  Mem m;
  UnpackedRecord r;
  int res = 0;
  memset(&m, 0, sizeof m);
  memset(&r, 0, sizeof r);
  m.flags = MEM_Int;
  m.u.i = key;
  r.pKeyInfo = h->ki_likes;
  r.aMem = &m;
  r.nField = 1;
  r.default_rc = 1;
  if (sqlite3BtreeIndexMoveto(c, &r, &res) != SQLITE_OK) return -1;
  if (sqlite3BtreeEof(c)) return 0;
  if (res < 0) {
    int rc = sqlite3BtreeNext(c, 0);
    if (rc == SQLITE_DONE) return 0;
    if (rc != SQLITE_OK) return -1;
  }
  return 1;
}

static int check_feed_order(dbx* h) {
  sqlite3_stmt *a = 0, *b = 0, *c = 0;
  long long ia[20], ib[20];
  int na = 0, nb = 0;
  if (sqlite3_prepare_v2(h->db, "SELECT id FROM posts ORDER BY created_at DESC, id DESC LIMIT 20",
                         -1, &a, 0)) return 0;
  while (sqlite3_step(a) == SQLITE_ROW && na < 20) ia[na++] = sqlite3_column_int64(a, 0);
  sqlite3_finalize(a);
  if (na < 20) return 0;
  if (sqlite3_prepare_v2(h->db, "SELECT id FROM posts ORDER BY id DESC LIMIT 20", -1, &b, 0))
    return 0;
  while (sqlite3_step(b) == SQLITE_ROW && nb < 20) ib[nb++] = sqlite3_column_int64(b, 0);
  sqlite3_finalize(b);
  if (nb < 20) return 0;
  for (int i = 0; i < 20; i++) if (ia[i] != ib[i]) return 0;
  if (sqlite3_prepare_v2(h->db,
                         "SELECT created_at FROM posts ORDER BY created_at DESC, id DESC LIMIT 1",
                         -1, &c, 0)) return 0;
  if (sqlite3_step(c) == SQLITE_ROW) {
    const unsigned char* t = sqlite3_column_text(c, 0);
    int len = sqlite3_column_bytes(c, 0);
    if (t && len == 24) {
      memcpy(h->max_created, t, 24);
      h->has_max_created = 1;
    }
  }
  sqlite3_finalize(c);
  return h->has_max_created;
}

int dbx_ensure_read(dbx* h) {
  if (h->tx_broken) return -1;
  if (h->in_tx) return 0;
  if (step_reset(h->st_begin) != SQLITE_DONE) {
    shim_logf("begin failed: %s", sqlite3_errmsg(h->db));
    return -1;
  }
  if (sqlite3BtreeBeginTrans(h->bt, 0, 0) != SQLITE_OK) {
    shim_logf("btree begin failed: %s", sqlite3_errmsg(h->db));
    step_reset(h->st_rollback);
    return -1;
  }
  h->in_tx = 1;
  h->wrote = 0;
  if (!h->feed_checked) {
    h->feed_checked = 1;
    h->feed_table_ok = check_feed_order(h);
  }
  return 0;
}

int dbx_in_tx(dbx* h) { return h->in_tx; }
int dbx_has_writes(dbx* h) { return h->wrote; }
int dbx_feed_table_ok(dbx* h) {
  if (dbx_ensure_read(h)) return 0;
  return h->feed_table_ok;
}

int dbx_end_pass(dbx* h, int force) {
  if (!h->in_tx) {
    if (h->write_failed) { h->write_failed = 0; return -1; }
    return 0;
  }
  if (h->tx_broken || h->write_failed) {
    cur_close_all(h);
    if (!sqlite3_get_autocommit(h->db)) step_reset(h->st_rollback);
    h->in_tx = 0;
    h->wrote = 0;
    h->tx_broken = 0;
    h->write_failed = 0;
    return -1;
  }
  if (!force && !h->wrote) return 0;  /* carry over read transaction */
  cur_close_all(h);
  int rc = step_reset(h->st_commit);
  if (rc != SQLITE_DONE) {
    int ec = sqlite3_errcode(h->db);
    if (ec == SQLITE_BUSY || ec == SQLITE_LOCKED) {
      for (int i = 0; i < 3 && rc != SQLITE_DONE; i++) {
        usleep(1000);
        rc = step_reset(h->st_commit);
        ec = sqlite3_errcode(h->db);
      }
    }
    if (rc != SQLITE_DONE) {
      shim_logf("commit failed rc=%d err=%s", rc, sqlite3_errmsg(h->db));
      step_reset(h->st_rollback);
      h->in_tx = 0;
      h->wrote = 0;
      return -1;
    }
  }
  h->in_tx = 0;
  h->wrote = 0;
  return 0;
}

int dbx_health(dbx* h, char* err, int errcap) {
  if (dbx_ensure_read(h)) {
    snprintf(err, (size_t)errcap, "%s", sqlite3_errmsg(h->db));
    return -1;
  }
  int rc = sqlite3_step(h->st_health);
  int ok = rc == SQLITE_ROW && sqlite3_column_int(h->st_health, 0) == 1;
  sqlite3_reset(h->st_health);
  if (!ok) {
    snprintf(err, (size_t)errcap, "%s", sqlite3_errmsg(h->db));
    return -1;
  }
  return 0;
}

int dbx_feed_hi(dbx* h, long long* hi) {
  if (dbx_ensure_read(h)) return -1;
  BtCursor* c = cur_get(h, CUR_POSTS_TAIL);
  if (!c) return -1;
  int empty = 1;
  if (sqlite3BtreeLast(c, &empty) != SQLITE_OK) return -1;
  if (empty) return 0;
  *hi = (long long)sqlite3BtreeIntegerKey(c);
  return 1;
}

int dbx_feed_likes(dbx* h, long long lo, long long hi, unsigned long long* tally, int span) {
  if (span <= 0) return 0;
  memset(tally, 0, sizeof(unsigned long long) * (size_t)span);
  if (dbx_ensure_read(h)) return -1;
  BtCursor* c = cur_get(h, CUR_LIKES);
  if (!c) return -1;
  int r = likes_seek_ge(h, c, lo);
  if (r <= 0) return r < 0 ? -1 : 0;
  for (;;) {
    unsigned n = 0;
    const unsigned char* p = cur_payload(c, &n);
    long long v = 0;
    if (!p || decode_like_pid(p, n, &v)) return -1;
    if (v > hi) break;
    if (v >= lo && v - lo < span) tally[v - lo]++;
    int rc = sqlite3BtreeNext(c, 0);
    if (rc == SQLITE_DONE) break;
    if (rc != SQLITE_OK) return -1;
  }
  return 0;
}

int dbx_feed_fetch(dbx* h, struct dbx_feed_row out[20]) {
  if (dbx_ensure_read(h)) return -1;
  if (!h->feed_table_ok) return -1;
  BtCursor* tc = cur_get(h, CUR_POSTS_TAIL);
  if (!tc) return -1;
  int empty = 1;
  if (sqlite3BtreeLast(tc, &empty) != SQLITE_OK) return -1;
  if (empty) return -1;
  long long hi = (long long)sqlite3BtreeIntegerKey(tc);
  long long lo = hi - 19;
  if (lo < 1) return -1;
  unsigned long long tally[20];
  if (dbx_feed_likes(h, lo, hi, tally, 20) != 0) return -1;
  for (int k = 0; k < 20; k++) {
    long long pid = hi - k;
    int slot = (int)(pid & 31);
    BtCursor* pc = cur_get(h, CUR_POST_POOL + slot);
    if (!pc) return -1;
    struct dbx_post post;
    if (h->post_hint[slot] == pid) {
      unsigned n = 0;
      const unsigned char* p = cur_payload_hint(pc, &n);
      if (!p || decode_post(p, n, &post) != 0) { h->post_hint[slot] = 0; return -1; }
    } else {
      h->post_hint[slot] = 0;
      int res = 0;
      if (sqlite3BtreeTableMoveto(pc, (i64)pid, 0, &res) != SQLITE_OK) return -1;
      if (res != 0 || sqlite3BtreeEof(pc)) return -1;
      unsigned n = 0;
      const unsigned char* p = cur_payload(pc, &n);
      if (!p || decode_post(p, n, &post) != 0) return -1;
      h->post_hint[slot] = pid;
    }
    long long uid = post.uid;
    if (uid <= 0) return -1;
    BtCursor* uc = cur_get(h, CUR_POST_USER + slot);
    if (!uc) return -1;
    const unsigned char* name = 0;
    unsigned alen = 0;
    if (h->user_hint[slot] == uid) {
      unsigned n = 0;
      const unsigned char* p = cur_payload_hint(uc, &n);
      if (!p || decode_user(p, n, &name, &alen) != 0) { h->user_hint[slot] = 0; return -1; }
    } else {
      h->user_hint[slot] = 0;
      int res = 0;
      if (sqlite3BtreeTableMoveto(uc, (i64)uid, 0, &res) != SQLITE_OK) return -1;
      if (res != 0 || sqlite3BtreeEof(uc)) return -1;
      unsigned n = 0;
      const unsigned char* p = cur_payload(uc, &n);
      if (!p || decode_user(p, n, &name, &alen) != 0) return -1;
      h->user_hint[slot] = uid;
    }
    out[k].id = pid;
    out[k].uid = uid;
    out[k].likes = tally[pid - lo];
    out[k].body = post.body;
    out[k].blen = post.blen;
    out[k].created = post.created;
    out[k].clen = post.clen;
    out[k].author = name;
    out[k].alen = alen;
  }
  return 0;
}

int dbx_post_slot(dbx* h, long long pid, int slot, struct dbx_post* out) {
  if (pid <= 0) return DBX_MISSING;
  if (dbx_ensure_read(h)) return DBX_ERR;
  slot &= 31;
  BtCursor* c = cur_get(h, CUR_POST_POOL + slot);
  if (!c) return DBX_ERR;
  if (h->post_hint[slot] == pid) {
    unsigned n = 0;
    const unsigned char* p = cur_payload_hint(c, &n);
    if (p && decode_post(p, n, out) == 0) {
      out->id = pid;
      return DBX_FOUND;
    }
    h->post_hint[slot] = 0;
    return DBX_ERR;
  }
  h->post_hint[slot] = 0;
  int res = 0;
  if (sqlite3BtreeTableMoveto(c, (i64)pid, 0, &res) != SQLITE_OK) return DBX_ERR;
  if (res != 0 || sqlite3BtreeEof(c)) return DBX_MISSING;
  unsigned n = 0;
  const unsigned char* p = cur_payload(c, &n);
  if (!p || decode_post(p, n, out) != 0) return DBX_ERR;
  out->id = pid;
  h->post_hint[slot] = pid;
  return DBX_FOUND;
}

int dbx_user_slot(dbx* h, long long uid, int slot, const unsigned char** name, unsigned* len) {
  slot &= 31;
  if (dbx_ensure_read(h)) return DBX_ERR;
  BtCursor* c = cur_get(h, CUR_POST_USER + slot);
  if (!c) return DBX_ERR;
  if (uid != 0 && h->user_hint[slot] == uid) {
    unsigned n = 0;
    const unsigned char* p = cur_payload_hint(c, &n);
    if (p && decode_user(p, n, name, len) == 0) return DBX_FOUND;
    h->user_hint[slot] = 0;
    return DBX_ERR;
  }
  h->user_hint[slot] = 0;
  int res = 0;
  if (sqlite3BtreeTableMoveto(c, (i64)uid, 0, &res) != SQLITE_OK) return DBX_ERR;
  if (res != 0 || sqlite3BtreeEof(c)) return DBX_MISSING;
  unsigned n = 0;
  const unsigned char* p = cur_payload(c, &n);
  if (!p || decode_user(p, n, name, len) != 0) return DBX_ERR;
  h->user_hint[slot] = uid;
  return DBX_FOUND;
}

int dbx_likes_post(dbx* h, long long pid, int slot, unsigned long long* count) {
  slot &= 31;
  *count = 0;
  if (dbx_ensure_read(h)) return -1;
  BtCursor* c = cur_get(h, CUR_POST_LIKES + slot);
  if (!c) return -1;
  int r = likes_seek_ge(h, c, pid);
  if (r < 0) return -1;
  if (r == 0) return 0;
  unsigned long long cnt = 0;
  for (;;) {
    unsigned n = 0;
    const unsigned char* p = cur_payload(c, &n);
    long long v = 0;
    if (!p || decode_like_pid(p, n, &v)) return -1;
    if (v != pid) break;
    cnt++;
    int rc = sqlite3BtreeNext(c, 0);
    if (rc == SQLITE_DONE) break;
    if (rc != SQLITE_OK) return -1;
  }
  *count = cnt;
  return 0;
}

int dbx_post_exists(dbx* h, long long pid) {
  if (dbx_ensure_read(h)) return -1;
  BtCursor* c = cur_get(h, CUR_POSTS);
  if (!c) return -1;
  int res = 0;
  if (sqlite3BtreeTableMoveto(c, (i64)pid, 0, &res) != SQLITE_OK) return -1;
  if (res == 0 && !sqlite3BtreeEof(c)) return 1;
  return 0;
}

int dbx_post_fast(dbx* h, long long pid, struct dbx_post* out, const unsigned char** auth,
                  unsigned* alen, unsigned long long* likes) {
  int slot = (int)(pid & 31);
  int r = dbx_post_slot(h, pid, slot, out);
  if (r != DBX_FOUND) return r;
  long long uid = out->uid;
  if (uid <= 0) return DBX_MISSING;
  r = dbx_user_slot(h, uid, slot, auth, alen);
  if (r != DBX_FOUND) return r == DBX_MISSING ? DBX_MISSING : DBX_ERR;
  if (dbx_likes_post(h, pid, slot, likes) != 0) return DBX_ERR;
  return DBX_FOUND;
}

/* ---- SQL fallbacks ---- */
static void sql_fill_post(dbx* h, sqlite3_stmt* s, struct dbx_post* out, const unsigned char** auth,
                          unsigned* alen, unsigned long long* likes) {
  (void)h;
  out->id = sqlite3_column_int64(s, 0);
  out->uid = sqlite3_column_int64(s, 1);
  out->body = sqlite3_column_text(s, 2);
  out->blen = (unsigned)sqlite3_column_bytes(s, 2);
  out->created = sqlite3_column_text(s, 3);
  out->clen = (unsigned)sqlite3_column_bytes(s, 3);
  *auth = sqlite3_column_text(s, 4);
  *alen = (unsigned)sqlite3_column_bytes(s, 4);
  *likes = (unsigned long long)sqlite3_column_int64(s, 5);
}

int dbx_sql_post(dbx* h, long long pid, struct dbx_post* out, const unsigned char** auth,
                 unsigned* alen, unsigned long long* likes) {
  if (dbx_ensure_read(h)) return DBX_ERR;
  cur_close_all(h);
  sqlite3_stmt* s = h->st_post_full;
  sqlite3_reset(s);
  sqlite3_bind_int64(s, 1, pid);
  int rc = sqlite3_step(s);
  if (rc == SQLITE_ROW) {
    sql_fill_post(h, s, out, auth, alen, likes);
    return DBX_FOUND;  /* caller must call dbx_sql_post_end after serializing */
  }
  sqlite3_reset(s);
  return rc == SQLITE_DONE ? DBX_MISSING : DBX_ERR;
}

void dbx_sql_post_end(dbx* h) { sqlite3_reset(h->st_post_full); }

int dbx_sql_feed_begin(dbx* h) {
  if (dbx_ensure_read(h)) return -1;
  cur_close_all(h);
  sqlite3_reset(h->st_feed_full);
  return 0;
}

int dbx_sql_feed_next(dbx* h, struct dbx_post* out, const unsigned char** auth, unsigned* alen,
                      unsigned long long* likes) {
  sqlite3_stmt* s = h->st_feed_full;
  int rc = sqlite3_step(s);
  if (rc == SQLITE_ROW) {
    sql_fill_post(h, s, out, auth, alen, likes);
    return 1;
  }
  sqlite3_reset(s);
  return rc == SQLITE_DONE ? 0 : -1;
}

void dbx_sql_feed_end(dbx* h) { sqlite3_reset(h->st_feed_full); }

/* ---- writes ---- */
void dbx_phase2_begin(dbx* h) {
  if (dbx_ensure_read(h)) return;
  cur_close_all(h);
}

long long dbx_insert_post(dbx* h, long long uid, const unsigned char* body, int blen,
                          const char created24[24]) {
  if (!h->in_tx) {
    if (dbx_ensure_read(h)) return -1;
  }
  sqlite3_stmt* s = h->st_create;
  sqlite3_reset(s);
  sqlite3_bind_int64(s, 1, uid);
  sqlite3_bind_text(s, 2, (const char*)body, blen, SQLITE_STATIC);
  sqlite3_bind_text(s, 3, created24, 24, SQLITE_STATIC);
  int rc = sqlite3_step(s);
  sqlite3_reset(s);
  if (rc != SQLITE_DONE) {
    h->write_failed = 1;
    if (!sqlite3_get_autocommit(h->db)) h->tx_broken = 1;
    return -1;
  }
  h->wrote = 1;
  if (h->feed_table_ok && h->has_max_created) {
    if (memcmp(created24, h->max_created, 24) < 0) {
      h->feed_table_ok = 0;
    } else {
      memcpy(h->max_created, created24, 24);
    }
  }
  return sqlite3_last_insert_rowid(h->db);
}

int dbx_insert_like(dbx* h, long long uid, long long pid, const char created24[24]) {
  if (!h->in_tx) {
    if (dbx_ensure_read(h)) return -1;
  }
  sqlite3_stmt* s = h->st_like;
  sqlite3_reset(s);
  sqlite3_bind_int64(s, 1, uid);
  sqlite3_bind_int64(s, 2, pid);
  sqlite3_bind_text(s, 3, created24, 24, SQLITE_STATIC);
  int rc = sqlite3_step(s);
  int ch = sqlite3_changes(h->db);
  sqlite3_reset(s);
  if (rc != SQLITE_DONE) {
    h->write_failed = 1;
    if (!sqlite3_get_autocommit(h->db)) h->tx_broken = 1;
    return -1;
  }
  h->wrote = 1;
  return ch == 1 ? 1 : 0;
}

/* ---- checkpoint tick ---- */
static void ck_kick(int kind) {
  g_ck_running = 1;
  g_ck_cur_req = kind;
  atomic_store_explicit(&g_ck_done, 0, memory_order_release);
  pthread_mutex_lock(&g_ck_mu);
  g_ck_req = kind;
  pthread_cond_signal(&g_ck_cv);
  pthread_mutex_unlock(&g_ck_mu);
}

void dbx_ck_tick(dbx* h, long long now_ns) {
  if (!g_ck_thread_ok) return;
  if (g_ck_running && atomic_load_explicit(&g_ck_done, memory_order_acquire)) {
    g_ck_running = 0;
    if (g_ck_cur_req != 3) {
      int rc = g_ck_last_rc;
      int nlog = g_ck_last_nlog;
      int nckpt = g_ck_last_nckpt;
      if (rc == SQLITE_OK && nckpt >= 0) {
        g_ck_copied_mark = nckpt;
        int live = atomic_load_explicit(&g_wal_frames, memory_order_acquire);
        if (nlog == nckpt && nckpt == live && live > 0) {
          dbx_end_pass(h, 1);
          g_ck_writes_held = 0;
          g_ck_rewind_pending = 1;
          return;
        } else if (g_ck_writes_held) {
          if (live < g_ck_hard_limit && (now_ns - g_ck_hold_t0) > g_ck_hold_ns) {
            g_ck_writes_held = 0;
            g_ck_hold_cooldown = now_ns + 500000000LL;
            return;
          }
          dbx_end_pass(h, 1);
          ck_kick(2);
          return;
        }
      } else {
        g_ck_writes_held = 0;
        g_ck_hold_cooldown = now_ns + 500000000LL;
        return;
      }
    }
  }
  int frames = atomic_load_explicit(&g_wal_frames, memory_order_acquire);
  if (g_ck_writes_held && frames < g_ck_hard_limit &&
      (now_ns - g_ck_hold_t0) > g_ck_hold_ns) {
    g_ck_writes_held = 0;
    g_ck_hold_cooldown = now_ns + 500000000LL;
    return;
  }
  if (frames < g_ck_copied_mark) {
    g_ck_copied_mark = 0;
    g_ck_rewind_pending = 0;
  } else if (g_ck_rewind_pending && frames != g_ck_copied_mark) {
    g_ck_rewind_pending = 0;
  }
  if (g_ck_running || g_ck_rewind_pending) return;
  int uncopied = frames - g_ck_copied_mark;
  if (now_ns >= g_ck_hold_cooldown &&
      (frames >= g_ck_hard_limit || (frames >= g_ck_soft_limit && uncopied <= 2000))) {
    g_ck_writes_held = 1;
    g_ck_hold_t0 = now_ns;
    dbx_end_pass(h, 1);
    ck_kick(2);
    return;
  }
  if (now_ns >= g_ck_hold_cooldown && frames >= g_ck_soft_limit && uncopied > 0) {
    ck_kick(2);
    return;
  }
  if (now_ns >= g_ck_hold_cooldown && uncopied >= g_ck_gate) {
    g_ck_last_drop_kick = now_ns;
    ck_kick(1);
    return;
  }
  int wb_done = atomic_load_explicit(&g_ck_wb_frames, memory_order_acquire);
  int wb_delta = frames - wb_done;
  if (frames < wb_done) wb_delta = frames;
  int need_wb = g_ck_walkick_frames > 0 && wb_delta >= g_ck_walkick_frames;
  int need_db_drop = g_ck_db_drop_ns > 0 && g_ck_copied_mark > 0 &&
                     (now_ns - g_ck_last_drop_kick) >= g_ck_db_drop_ns;
  if (need_wb || need_db_drop) {
    if (need_db_drop) g_ck_last_drop_kick = now_ns;
    ck_kick(3);
  }
}

int dbx_writes_held(dbx* h) { (void)h; return g_ck_writes_held; }
int dbx_ck_should_yield(dbx* h, long long now_ns) {
  (void)h;
  return g_ck_writes_held && g_ck_running && (now_ns - g_ck_hold_t0) >= 15000000LL;
}
int dbx_ck_efd(dbx* h) { (void)h; return g_ck_efd; }
long long dbx_ck_frames(dbx* h) { (void)h; return (long long)atomic_load_explicit(&g_wal_frames, memory_order_relaxed); }
void dbx_ck_stats(dbx* h, char* buf, int cap) {
  (void)h;
  snprintf(buf, (size_t)cap,
           "ck running=%d mark=%d held=%d rewind=%d frames=%d total=%lld bulk=%llu err=%llu drop=%llu wb=%llu",
           g_ck_running, g_ck_copied_mark, g_ck_writes_held, g_ck_rewind_pending,
           (int)atomic_load_explicit(&g_wal_frames, memory_order_relaxed),
           atomic_load_explicit(&g_wal_frames_total, memory_order_relaxed),
           (unsigned long long)g_stat_ck_bulk, (unsigned long long)g_stat_ck_err,
           (unsigned long long)g_stat_ck_drop, (unsigned long long)g_stat_ck_wb);
}

/* =====================================================================================
 *  open / close
 * ===================================================================================== */

static int fail(sqlite3* db, char* err, int n, const char* what) {
  snprintf(err, (size_t)n, "%s: %s", what, db ? sqlite3_errmsg(db) : "no database");
  return -1;
}

static Pgno rootpage(sqlite3* db, const char* name) {
  sqlite3_stmt* s = 0;
  Pgno r = 0;
  if (sqlite3_prepare_v2(db, "SELECT rootpage FROM sqlite_schema WHERE name = ?1", -1, &s, 0))
    return 0;
  sqlite3_bind_text(s, 1, name, -1, SQLITE_STATIC);
  if (sqlite3_step(s) == SQLITE_ROW) r = (Pgno)sqlite3_column_int64(s, 0);
  sqlite3_finalize(s);
  return r;
}

static int columns_match(sqlite3* db, const char* sql, const char* want) {
  sqlite3_stmt* s = 0;
  char got[512];
  size_t n = 0;
  got[0] = 0;
  if (sqlite3_prepare_v2(db, sql, -1, &s, 0)) return 0;
  while (sqlite3_step(s) == SQLITE_ROW) {
    const char* c = (const char*)sqlite3_column_text(s, 0);
    n += (size_t)snprintf(got + n, sizeof got - n, "%s%s", n ? "," : "", c ? c : "");
    if (n >= sizeof got) break;
  }
  sqlite3_finalize(s);
  return strcmp(got, want) == 0;
}

static sqlite3_stmt* prep(sqlite3* db, const char* sql) {
  sqlite3_stmt* s = 0;
  if (sqlite3_prepare_v3(db, sql, -1, SQLITE_PREPARE_PERSISTENT, &s, 0)) {
    shim_logf("prepare failed: %s", sqlite3_errmsg(db));
    return 0;
  }
  return s;
}

void dbx_close(dbx* h) {
  if (!h) return;
  if (g_ck_thread_ok) {
    pthread_mutex_lock(&g_ck_mu);
    g_ck_stop = 1;
    g_ck_req = -1;
    pthread_cond_signal(&g_ck_cv);
    pthread_mutex_unlock(&g_ck_mu);
    pthread_join(g_ck_thread, 0);
    g_ck_thread_ok = 0;
  }
  if (h->db && h->in_tx) {
    cur_close_all(h);
    if (!sqlite3_get_autocommit(h->db)) step_reset(h->st_rollback);
  }
  sqlite3_finalize(h->st_begin);
  sqlite3_finalize(h->st_commit);
  sqlite3_finalize(h->st_rollback);
  sqlite3_finalize(h->st_create);
  sqlite3_finalize(h->st_like);
  sqlite3_finalize(h->st_health);
  sqlite3_finalize(h->st_post_full);
  sqlite3_finalize(h->st_feed_full);
  if (h->ki_likes) sqlite3KeyInfoUnref(h->ki_likes);
  if (h->cur_mem) munmap(h->cur_mem, 64 * CUR_COUNT);
  if (g_ckdb) { sqlite3_close(g_ckdb); g_ckdb = 0; }
  if (g_ck_efd >= 0) { close(g_ck_efd); g_ck_efd = -1; }
  if (g_wal_fd >= 0) { close(g_wal_fd); g_wal_fd = -1; }
  if (g_ck_db_fd >= 0) { close(g_ck_db_fd); g_ck_db_fd = -1; }
  if (h->db) sqlite3_close(h->db);
  sqlite3_free(h);
}

static long long env_ll(const char* name, long long def) {
  const char* v = getenv(name);
  if (!v || !*v) return def;
  char* e = 0;
  long long x = strtoll(v, &e, 10);
  return e && e != v ? x : def;
}

static void ck_defaults(const char* path) {
  g_ck_gate = (int)env_ll("CKPASS", 8000);
  if (g_ck_gate < 256) g_ck_gate = 8000;
  long long walkmb = env_ll("WALKICK_MB", 2);
  g_ck_walkick_bytes = walkmb > 0 ? walkmb * 1024LL * 1024LL : 0;
  g_ck_walkick_frames = (int)(g_ck_walkick_bytes / 4120);
  g_ck_db_drop_ns = env_ll("DBDROP_MS", 2000) * 1000000LL;
  long long holdms = env_ll("HOLDRIDE", env_ll("CK_HOLD_MS", 1500));
  g_ck_hold_ns = holdms * 1000000LL;
  g_ck_nice = (int)env_ll("CKNICE", 19);
  unsigned long long free_half = 0;
  struct statvfs sv;
  if (statvfs(path, &sv) == 0) free_half = (unsigned long long)sv.f_bavail * (unsigned long long)sv.f_frsize / 2;
  unsigned long long cap = 8ULL << 30;
  unsigned long long soft = (free_half && free_half < cap) ? free_half : cap;
  if (soft < (64ULL << 20)) soft = 64ULL << 20;
  long long frames = (long long)(soft / 4120ULL);
  long long envmax = env_ll("HOLDMAX", 0);
  if (envmax > 0) frames = envmax;
  if (frames > 2000000000LL) frames = 2000000000LL;
  g_ck_soft_limit = (int)frames;
  g_ck_hard_limit = g_ck_soft_limit + g_ck_soft_limit / 4;
  if (g_ck_hard_limit <= g_ck_soft_limit) g_ck_hard_limit = g_ck_soft_limit + 4096;
}

dbx* dbx_open(const char* path, char* err, int errcap) {
  static int inited = 0;
  if (!inited) {
    inited = 1;
    int pages = 0;
    pcache_install(&pages);
    if (sqlite3_initialize()) {
      snprintf(err, (size_t)errcap, "sqlite init failed");
      return 0;
    }
  }
  int wal_ok = install_wal_vfs() == 0;
  int ck_ok = install_ck_vfs() == 0;
  const char* env_wal = getenv("WAL_COALESCE");
  const char* vfs_main = (wal_ok && !(env_wal && strcmp(env_wal, "0") == 0)) ? "tdsc-wal" : "unix-excl";
  const char* env_ck = getenv("CK_VFS");
  const char* vfs_ck = (ck_ok && !(env_ck && strcmp(env_ck, "0") == 0)) ? "tdsc-ck" : "unix-excl";

  struct dbx* h = (struct dbx*)sqlite3_malloc((int)sizeof *h);
  if (!h) { snprintf(err, (size_t)errcap, "out of memory"); return 0; }
  memset(h, 0, sizeof *h);

  if (sqlite3_open_v2(path, &h->db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, vfs_main)) {
    fail(h->db, err, errcap, "open");
    dbx_close(h);
    return 0;
  }
  strncpy(g_db_path, path, sizeof g_db_path - 1);
  snprintf(g_wal_path, sizeof g_wal_path, "%s-wal", path);
  g_wal_fd = -1;

  static const char* pragmas[] = {
      "PRAGMA journal_mode = WAL", "PRAGMA synchronous = NORMAL", "PRAGMA temp_store = MEMORY",
      "PRAGMA cache_size = 11856", "PRAGMA mmap_size = 0", "PRAGMA wal_autocheckpoint = 0",
      "PRAGMA journal_size_limit = -1", "SELECT count(*) FROM sqlite_schema",
  };
  for (size_t i = 0; i < sizeof pragmas / sizeof pragmas[0]; i++) {
    if (sqlite3_exec(h->db, pragmas[i], 0, 0, 0)) {
      fail(h->db, err, errcap, "pragmas");
      dbx_close(h);
      return 0;
    }
  }
  {
    sqlite3_stmt* s = 0;
    int ps = 0;
    if (sqlite3_prepare_v2(h->db, "PRAGMA page_size", -1, &s, 0) == SQLITE_OK) {
      if (sqlite3_step(s) == SQLITE_ROW) ps = sqlite3_column_int(s, 0);
      sqlite3_finalize(s);
    }
    g_page_ok = (ps == 4096);
  }
  static const char* checks[][2] = {
      {"SELECT name FROM pragma_table_info('posts')", "id,user_id,body,created_at"},
      {"SELECT name FROM pragma_table_info('users')", "id,username,created_at"},
      {"SELECT name FROM pragma_index_info('posts_created_at_id_idx')", "created_at,id"},
      {"SELECT name FROM pragma_index_info('likes_post_id_idx')", "post_id"},
      {"SELECT desc FROM pragma_index_xinfo('posts_created_at_id_idx') WHERE key", "1,1"},
  };
  for (size_t i = 0; i < sizeof checks / sizeof checks[0]; i++) {
    if (!columns_match(h->db, checks[i][0], checks[i][1])) {
      snprintf(err, (size_t)errcap, "unexpected schema");
      dbx_close(h);
      return 0;
    }
  }
  if (ENC(h->db) != SQLITE_UTF8) {
    snprintf(err, (size_t)errcap, "database is not UTF-8");
    dbx_close(h);
    return 0;
  }
  h->root_posts = rootpage(h->db, "posts");
  h->root_users = rootpage(h->db, "users");
  h->root_likes_idx = rootpage(h->db, "likes_post_id_idx");
  if (!h->root_posts || !h->root_users || !h->root_likes_idx) {
    fail(h->db, err, errcap, "root pages");
    dbx_close(h);
    return 0;
  }
  h->ki_likes = sqlite3KeyInfoAlloc(h->db, 1, 1);
  if (h->ki_likes) {
    for (int i = 0; i < 2; i++) h->ki_likes->aColl[i] = h->db->pDfltColl;
  }
  if (!h->ki_likes) {
    fail(h->db, err, errcap, "keyinfo");
    dbx_close(h);
    return 0;
  }
  h->st_begin = prep(h->db, "BEGIN");
  h->st_commit = prep(h->db, "COMMIT");
  h->st_rollback = prep(h->db, "ROLLBACK");
  h->st_create = prep(h->db, "INSERT INTO posts (user_id, body, created_at) VALUES (?1, ?2, ?3)");
  h->st_like = prep(h->db,
      "INSERT INTO likes (user_id, post_id, created_at) VALUES (?1, ?2, ?3) "
      "ON CONFLICT (user_id, post_id) DO NOTHING");
  h->st_health = prep(h->db, "SELECT 1");
  h->st_post_full = prep(h->db,
      "SELECT p.id, p.user_id, p.body, p.created_at, u.username, "
      "(SELECT count(*) FROM likes l WHERE l.post_id = p.id) "
      "FROM posts p JOIN users u ON u.id = p.user_id WHERE p.id = ?1");
  h->st_feed_full = prep(h->db,
      "SELECT p.id, p.user_id, p.body, p.created_at, u.username, "
      "(SELECT count(*) FROM likes l WHERE l.post_id = p.id) "
      "FROM posts p JOIN users u ON u.id = p.user_id "
      "ORDER BY p.created_at DESC, p.id DESC LIMIT 20");
  if (!h->st_begin || !h->st_commit || !h->st_rollback || !h->st_create || !h->st_like ||
      !h->st_health || !h->st_post_full || !h->st_feed_full) {
    fail(h->db, err, errcap, "prepare");
    dbx_close(h);
    return 0;
  }
  size_t stride = (size_t)((sqlite3BtreeCursorSize() + 63) & ~63);
  h->cur_mem = (unsigned char*)mmap(0, stride * CUR_COUNT, PROT_READ | PROT_WRITE,
                                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (h->cur_mem == MAP_FAILED) {
    snprintf(err, (size_t)errcap, "cursor memory");
    h->cur_mem = 0;
    dbx_close(h);
    return 0;
  }
  for (int i = 0; i < CUR_COUNT; i++) h->cur[i] = (BtCursor*)(h->cur_mem + (size_t)i * stride);
  h->bt = h->db->aDb[0].pBt;

  /* persistent read-only fd for page-cache eviction (fadvise never touches locks) */
  g_ck_db_fd = open(path, O_RDONLY | O_CLOEXEC);
  g_ck_vbuf = (unsigned char*)mmap(0, CK_VFS_BUF_CAP, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (g_ck_vbuf == MAP_FAILED) g_ck_vbuf = 0;
  g_ck_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

  sqlite3_wal_hook(h->db, wal_cb, h);

  /* checkpoint connection on the streaming checkpoint VFS */
  if (sqlite3_open_v2(path, &g_ckdb, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, vfs_ck)) {
    fail(g_ckdb, err, errcap, "checkpoint connection");
    dbx_close(h);
    return 0;
  }
  {
    static const char* ckp[] = {
        "SELECT * FROM sqlite_schema", "PRAGMA synchronous = NORMAL",
        "PRAGMA wal_autocheckpoint = 0", "PRAGMA journal_size_limit = -1",
        "PRAGMA cache_size = 16", "PRAGMA mmap_size = 0",
    };
    for (size_t i = 0; i < sizeof ckp / sizeof ckp[0]; i++) {
      if (sqlite3_exec(g_ckdb, ckp[i], 0, 0, 0)) {
        fail(g_ckdb, err, errcap, "checkpoint pragmas");
        dbx_close(h);
        return 0;
      }
    }
  }
  int init_log = 0, init_done = 0;
  sqlite3_wal_checkpoint_v2(h->db, "main", SQLITE_CHECKPOINT_TRUNCATE, &init_log, &init_done);
  ck_defaults(path);
  if (!(getenv("NO_CKPT") && getenv("NO_CKPT")[0] != '0' && getenv("NO_CKPT")[0] != '\0')) {
    if (pthread_create(&g_ck_thread, 0, ck_worker_main, 0) == 0) g_ck_thread_ok = 1;
  }
  return h;
}

