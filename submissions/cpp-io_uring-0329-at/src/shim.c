#include "shim.h"
#include "sqlite3.c"

#include <stdatomic.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

struct dbx {
  sqlite3 *db;
  sqlite3 *ckdb;
  Btree *bt;
  BtCursor *cur[4];
  /* 作者查找每个槽位一个专属游标（fsharp-uring-delneg #437 的做法）。所有用户的 feed 读的是
   * 同一批最近 20 个帖子及其作者，于是同一个 pass 里第 2 个请求调用 TableMoveto 时，游标已经
   * 停在那一行，sqlite3BtreeTableMoveto 直接走 info.nKey==intKey 的快路径返回，不再从根下降。
   * 50 万个请求/5 分钟里绝大多数都吃到这个路径。 */
  BtCursor *acur[32];
  int acur_open; /* Live author cursors in this transaction; opened on demand. */
  Pgno root[4];
  KeyInfo *ki_feed;
  KeyInfo *ki_likes;
  sqlite3_stmt *st_begin, *st_commit, *st_rollback, *st_post, *st_like, *st_health;
  int in_tx;
  int broken;
  _Atomic int wal_frames;
  /* 只由 wal_cb 写的「SQLite 真正报出来的帧号」。wal_frames 会在检查点整体拷完之后被清零当作
   * 闸门计数用，但 SQLite 的 mxFrame 并没有同时归零，所以差值必须对着这个影子算，否则每次清零
   * 之后第一笔提交都会算出几万帧的假增量。 */
  _Atomic int wal_frames_seen;
  _Atomic long long wal_frames_total;
  _Atomic int gate_held;
  _Atomic long long gate_since;
  /* 检查点状态机（见 dbx_ck_kick）：CK_IDLE → CK_BULK → CK_BULK_DONE → CK_TAIL → CK_TAIL_DONE。 */
  _Atomic int ck_state;
  _Atomic int ck_full;
  /* Published before DONE; consumed through ck_state acquire/release. */
  long long ck_snapshot_total;
  int ck_error;
  int ck_nlog, ck_ndone; /* Worker-published via DONE release/acquire. */
  long long ck_limit_frames, ck_hold_ns, ck_hold_retry;
  uint64_t ck_hold_calls, ck_rewinds;
  _Atomic uint64_t ck_bulk_calls, ck_bulk_errors, ck_bulk_max_ns, ck_bulk_max_backlog;
  _Atomic uint64_t ck_tail_calls, ck_tail_errors, ck_tail_max_ns, ck_tail_max_backlog;
  long long ck_retry_after; /* Event-loop owned; failed cycles cannot spin. */
  uint64_t ck_force_calls, ck_force_max_ns, ck_hold_timeouts; /* Event-loop owned. */
  _Atomic uint64_t ck_tail_incomplete;
  uint64_t ck_resets; /* Event-loop owned: full backfills that actually reset the gate. */
  char *wal_path; /* "<db>-wal": real file size for STATS. */
  unsigned char *rec;
  unsigned rec_cap;
};

static int fail(sqlite3 *db, char *err, int n, const char *what) {
  snprintf(err, (size_t)n, "%s: %s", what, db ? sqlite3_errmsg(db) : "no database");
  return -1;
}

static long long mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int wal_cb(void *p, sqlite3 *db, const char *name, int frames) {
  (void)db;
  (void)name;
  struct dbx *h = (struct dbx *)p;
  long long prev = atomic_load_explicit(&h->wal_frames_seen, memory_order_relaxed);
  /* 差值就是这次提交新写进去的帧。帧号变小只有一种情况：日志在全部拷回之后从第 1 帧重新开始。 */
  long long added = (frames > prev) ? (long long)(frames - prev) : (long long)frames;
  if (frames < prev) ++h->ck_rewinds; /* Observed frame-number drops; not file truncations. */
  atomic_fetch_add_explicit(&h->wal_frames_total, added, memory_order_relaxed);
  atomic_store_explicit(&h->wal_frames_seen, frames, memory_order_relaxed);
  atomic_store_explicit(&h->wal_frames, frames, memory_order_relaxed);
  return SQLITE_OK;
}

static int step_reset(sqlite3_stmt *s) {
  int rc = sqlite3_step(s);
  sqlite3_reset(s);
  return rc;
}

static int read_varint(const unsigned char *p, unsigned len, unsigned *pos, unsigned long long *v) {
  unsigned i = *pos;
  if (i >= len) return -1;
  if (p[i] < 0x80) {
    *v = p[i];
    *pos = i + 1;
    return 0;
  }
  unsigned long long r = 0;
  for (int k = 0; k < 9; k++) {
    if (i >= len) return -1;
    unsigned char b = p[i++];
    if (k == 8) {
      r = (r << 8) | b;
      break;
    }
    r = (r << 7) | (unsigned long long)(b & 0x7f);
    if (!(b & 0x80)) break;
  }
  *pos = i;
  *v = r;
  return 0;
}

static int first_int(const unsigned char *rec, unsigned len, long long *out) {
  unsigned pos = 0;
  unsigned long long hdr = 0;
  if (read_varint(rec, len, &pos, &hdr)) return -1;
  if (hdr < 2 || hdr > len || pos >= hdr) return -1;
  unsigned long long type = 0;
  if (read_varint(rec, (unsigned)hdr, &pos, &type)) return -1;
  unsigned size;
  switch (type) {
    case 8:
      *out = 0;
      return 0;
    case 9:
      *out = 1;
      return 0;
    case 1: size = 1; break;
    case 2: size = 2; break;
    case 3: size = 3; break;
    case 4: size = 4; break;
    case 5: size = 6; break;
    case 6: size = 8; break;
    default: return -1;
  }
  if (hdr + size > len) return -1;
  long long v = (long long)(signed char)rec[hdr];
  for (unsigned i = 1; i < size; i++) v = (v << 8) | rec[hdr + i];
  *out = v;
  return 0;
}

static Pgno rootpage(sqlite3 *db, const char *name) {
  sqlite3_stmt *s = 0;
  Pgno r = 0;
  if (sqlite3_prepare_v2(db, "SELECT rootpage FROM sqlite_schema WHERE name = ?1", -1, &s, 0))
    return 0;
  sqlite3_bind_text(s, 1, name, -1, SQLITE_STATIC);
  if (sqlite3_step(s) == SQLITE_ROW) r = (Pgno)sqlite3_column_int64(s, 0);
  sqlite3_finalize(s);
  return r;
}

static int columns_match(sqlite3 *db, const char *sql, const char *want) {
  sqlite3_stmt *s = 0;
  char got[512];
  size_t n = 0;
  got[0] = 0;
  if (sqlite3_prepare_v2(db, sql, -1, &s, 0)) return 0;
  while (sqlite3_step(s) == SQLITE_ROW) {
    const char *c = (const char *)sqlite3_column_text(s, 0);
    n += (size_t)snprintf(got + n, sizeof got - n, "%s%s", n ? "," : "", c ? c : "");
    if (n >= sizeof got) break;
  }
  sqlite3_finalize(s);
  return strcmp(got, want) == 0;
}

static KeyInfo *feed_keyinfo(sqlite3 *db) {
  KeyInfo *k = sqlite3KeyInfoAlloc(db, 2, 1);
  if (!k) return 0;
  for (int i = 0; i < 3; i++) k->aColl[i] = db->pDfltColl;
  k->aSortFlags[0] = KEYINFO_ORDER_DESC;
  k->aSortFlags[1] = KEYINFO_ORDER_DESC;
  return k;
}

static sqlite3_stmt *prep(sqlite3 *db, const char *sql) {
  sqlite3_stmt *s = 0;
  if (sqlite3_prepare_v3(db, sql, -1, SQLITE_PREPARE_PERSISTENT, &s, 0)) return 0;
  return s;
}

/* 诊断输出的统一出口。C 里没有 std::format，所以格式串仍是 printf 风格（由 -Wformat 检查）；
 * 但输出本身可以交给 C++ 侧，让所有日志走同一个目的地。 */
static void (*g_log)(const char *, size_t);
void dbx_set_logger(void (*cb)(const char *, size_t)) { g_log = cb; }

static void shim_log(const char *fmt, ...) {
  char buf[256];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  if (n < 0) return;
  if (n > (int)sizeof buf - 1) n = (int)sizeof buf - 1;
  if (g_log) {
    g_log(buf, (size_t)n);
  } else {
    fwrite(buf, 1, (size_t)n, stderr);
    fputc(10, stderr);
  }
}

static void close_cursors(struct dbx *h) {
  if (!h->in_tx) return;
  /* sqlite3BtreeCursor prepends to BtShared.pCursor; close newest first.
   * Only the live author prefix is linked. With the old fixed 36 cursors,
   * forward removal searched 630 predecessors among our own cursors. */
  for (int i = h->acur_open; i-- > 0;) sqlite3BtreeCloseCursor(h->acur[i]);
  h->acur_open = 0;
  for (int i = 3; i >= 0; i--) sqlite3BtreeCloseCursor(h->cur[i]);
  h->in_tx = 0;
}

void dbx_close(dbx *h) {
  if (!h) return;
  if (!h->db) {
    sqlite3_free(h);
    return;
  }
  if (h->in_tx) {
    step_reset(h->st_rollback);
    close_cursors(h);
  }
  sqlite3_finalize(h->st_begin);
  sqlite3_finalize(h->st_commit);
  sqlite3_finalize(h->st_rollback);
  sqlite3_finalize(h->st_post);
  sqlite3_finalize(h->st_like);
  sqlite3_finalize(h->st_health);
  if (h->ki_feed) sqlite3KeyInfoUnref(h->ki_feed);
  if (h->ki_likes) sqlite3KeyInfoUnref(h->ki_likes);
  for (int i = 0; i < 4; i++) sqlite3_free(h->cur[i]);
  for (int i = 0; i < 32; i++) sqlite3_free(h->acur[i]);
  if (h->rec) sqlite3_free(h->rec);
  if (h->ckdb) sqlite3_close(h->ckdb);
  sqlite3_free(h->wal_path);
  sqlite3_close(h->db);
  sqlite3_free(h);
}

/* ---- WAL write coalescing ------------------------------------------------------------
 * SQLite writes a transaction's frames one after another, each as two calls (the 24-byte frame
 * header, then the page: walWriteOneFrame), so a 6-frame commit is ~13 pwrites. This is the VFS
 * shim over unix-excl that c-iouring-pavlyhalim #245 uses (same code, renamed): writes that
 * continue exactly where the previous write on that file ended are buffered, and the buffer is
 * written with one pwrite when the commit frame's page arrives, so a commit is one system call.
 * Every other call flushes first and then goes straight through, so what reaches the kernel and
 * its order are unchanged; the commit frame is in the kernel before SQLite updates the wal-index
 * and before COMMIT returns. Readers find frames only through the wal-index, so a buffered frame
 * of an uncommitted transaction is invisible to them.
 * Measured on #245 at 120k users: pwrites per request 0.24 -> 0.095.
 */
#define WAL_FRAME_HDR 24
#define WAL_BUF_CAP 0x1ffff /* the unix VFS passes at most 17 bits of a write's length */
#define VFS_NAME "tdsc-wal"

struct wfile {
  sqlite3_file base; /* must be first */
  sqlite3_file *real;
  int is_wal;
  int commit;              /* the buffer ends with a commit frame's header: write it after the page */
  int len;                 /* bytes in buf */
  sqlite3_int64 off;       /* file offset of buf[0] */
  sqlite3_int64 last_end;  /* where the previous write on this file ended */
  unsigned char *buf;
};
static sqlite3_vfs *vfs_real;
static int vfs_state; /* 0 = not tried, 1 = registered, -1 = failed */

static int wf_flush(struct wfile *f) {
  if (!f->len) return SQLITE_OK;
  int n = f->len;
  f->len = 0;
  return f->real->pMethods->xWrite(f->real, f->buf, n, f->off);
}
#define WF(p) ((struct wfile *)(p))
#define WF_FLUSH(p) do { int rc_ = wf_flush(WF(p)); if (rc_ != SQLITE_OK) return rc_; } while (0)

static int wf_close(sqlite3_file *p) {
  struct wfile *f = WF(p);
  int rc = wf_flush(f);
  int rc2 = f->real->pMethods ? f->real->pMethods->xClose(f->real) : SQLITE_OK;
  sqlite3_free(f->buf);
  f->buf = NULL;
  return rc != SQLITE_OK ? rc : rc2;
}
static int wf_read(sqlite3_file *p, void *b, int n, sqlite3_int64 off) {
  WF_FLUSH(p);
  return WF(p)->real->pMethods->xRead(WF(p)->real, b, n, off);
}
static int wf_write(sqlite3_file *p, const void *b, int n, sqlite3_int64 off) {
  struct wfile *f = WF(p);
  if (!f->is_wal) return f->real->pMethods->xWrite(f->real, b, n, off);
  int append = off == f->last_end;
  f->last_end = off + n;
  if (f->len + n > WAL_BUF_CAP) WF_FLUSH(p);
  if (!append || n > WAL_BUF_CAP || (!f->buf && !(f->buf = sqlite3_malloc(WAL_BUF_CAP)))) {
    WF_FLUSH(p);
    f->commit = 0;
    return f->real->pMethods->xWrite(f->real, b, n, off);
  }
  if (!f->len) f->off = off;
  memcpy(f->buf + f->len, b, (size_t)n);
  f->len += n;
  if (n == WAL_FRAME_HDR) { /* bytes 4-7: the database size after a commit, 0 on other frames */
    const unsigned char *h = b;
    f->commit = (h[4] | h[5] | h[6] | h[7]) != 0;
    return SQLITE_OK;
  }
  if (f->commit) {
    f->commit = 0;
    return wf_flush(f);
  }
  return SQLITE_OK;
}
static int wf_truncate(sqlite3_file *p, sqlite3_int64 size) {
  WF_FLUSH(p);
  return WF(p)->real->pMethods->xTruncate(WF(p)->real, size);
}
static int wf_sync(sqlite3_file *p, int flags) {
  WF_FLUSH(p);
  return WF(p)->real->pMethods->xSync(WF(p)->real, flags);
}
static int wf_filesize(sqlite3_file *p, sqlite3_int64 *size) {
  WF_FLUSH(p);
  return WF(p)->real->pMethods->xFileSize(WF(p)->real, size);
}
static int wf_lock(sqlite3_file *p, int l) {
  WF_FLUSH(p);
  return WF(p)->real->pMethods->xLock(WF(p)->real, l);
}
static int wf_unlock(sqlite3_file *p, int l) {
  WF_FLUSH(p);
  return WF(p)->real->pMethods->xUnlock(WF(p)->real, l);
}
static int wf_check_reserved(sqlite3_file *p, int *out) {
  return WF(p)->real->pMethods->xCheckReservedLock(WF(p)->real, out);
}
static int wf_file_control(sqlite3_file *p, int op, void *arg) {
  WF_FLUSH(p);
  return WF(p)->real->pMethods->xFileControl(WF(p)->real, op, arg);
}
static int wf_sector_size(sqlite3_file *p) { return WF(p)->real->pMethods->xSectorSize(WF(p)->real); }
static int wf_device_chars(sqlite3_file *p) {
  return WF(p)->real->pMethods->xDeviceCharacteristics(WF(p)->real);
}
static int wf_shm_map(sqlite3_file *p, int pg, int sz, int extend, void volatile **out) {
  return WF(p)->real->pMethods->xShmMap(WF(p)->real, pg, sz, extend, out);
}
static int wf_shm_lock(sqlite3_file *p, int off, int n, int flags) {
  return WF(p)->real->pMethods->xShmLock(WF(p)->real, off, n, flags);
}
static void wf_shm_barrier(sqlite3_file *p) { WF(p)->real->pMethods->xShmBarrier(WF(p)->real); }
static int wf_shm_unmap(sqlite3_file *p, int del) { return WF(p)->real->pMethods->xShmUnmap(WF(p)->real, del); }
static int wf_fetch(sqlite3_file *p, sqlite3_int64 off, int n, void **pp) {
  WF_FLUSH(p);
  return WF(p)->real->pMethods->xFetch(WF(p)->real, off, n, pp);
}
static int wf_unfetch(sqlite3_file *p, sqlite3_int64 off, void *pg) {
  return WF(p)->real->pMethods->xUnfetch(WF(p)->real, off, pg);
}

static const sqlite3_io_methods wf_methods = {
    3,           wf_close,         wf_read,     wf_write,         wf_truncate,    wf_sync,
    wf_filesize, wf_lock,          wf_unlock,   wf_check_reserved, wf_file_control, wf_sector_size,
    wf_device_chars, wf_shm_map,   wf_shm_lock, wf_shm_barrier,   wf_shm_unmap,   wf_fetch,
    wf_unfetch};

#define WF_REAL_OFFSET ((sizeof(struct wfile) + 7) & ~(size_t)7)

static int wv_open(sqlite3_vfs *vfs, sqlite3_filename name, sqlite3_file *p, int flags,
                   int *out_flags) {
  (void)vfs;
  struct wfile *f = WF(p);
  memset(f, 0, sizeof *f);
  f->last_end = -1;
  f->real = (sqlite3_file *)((char *)p + WF_REAL_OFFSET);
  int rc = vfs_real->xOpen(vfs_real, name, f->real, flags, out_flags);
  if (f->real->pMethods == NULL) return rc; /* the open failed: SQLite will not call xClose */
  f->is_wal = (flags & SQLITE_OPEN_WAL) != 0;
  if (f->real->pMethods->iVersion < 3) { /* unix-excl is version 3; anything else is not expected */
    f->real->pMethods->xClose(f->real);
    return SQLITE_CANTOPEN;
  }
  p->pMethods = &wf_methods;
  return rc;
}
static int wv_delete(sqlite3_vfs *v, const char *z, int sync) { (void)v; return vfs_real->xDelete(vfs_real, z, sync); }
static int wv_access(sqlite3_vfs *v, const char *z, int flags, int *out) {
  (void)v;
  return vfs_real->xAccess(vfs_real, z, flags, out);
}
static int wv_full_pathname(sqlite3_vfs *v, const char *z, int n, char *out) {
  (void)v;
  return vfs_real->xFullPathname(vfs_real, z, n, out);
}
static void *wv_dlopen(sqlite3_vfs *v, const char *z) { (void)v; return vfs_real->xDlOpen(vfs_real, z); }
static void wv_dlerror(sqlite3_vfs *v, int n, char *z) { (void)v; vfs_real->xDlError(vfs_real, n, z); }
static void (*wv_dlsym(sqlite3_vfs *v, void *h, const char *z))(void) {
  (void)v;
  return vfs_real->xDlSym(vfs_real, h, z);
}
static void wv_dlclose(sqlite3_vfs *v, void *h) { (void)v; vfs_real->xDlClose(vfs_real, h); }
static int wv_randomness(sqlite3_vfs *v, int n, char *z) { (void)v; return vfs_real->xRandomness(vfs_real, n, z); }
static int wv_sleep(sqlite3_vfs *v, int us) { (void)v; return vfs_real->xSleep(vfs_real, us); }
static int wv_current_time(sqlite3_vfs *v, double *t) { (void)v; return vfs_real->xCurrentTime(vfs_real, t); }
static int wv_last_error(sqlite3_vfs *v, int n, char *z) { (void)v; return vfs_real->xGetLastError(vfs_real, n, z); }
static int wv_current_time64(sqlite3_vfs *v, sqlite3_int64 *t) {
  (void)v;
  return vfs_real->xCurrentTimeInt64(vfs_real, t);
}

/* 0 when the shim is registered (the caller should open with VFS_NAME), -1 to stay on unix-excl */
static int vfs_install(void) {
  if (vfs_state) return vfs_state > 0 ? 0 : -1;
  vfs_state = -1;
  vfs_real = sqlite3_vfs_find("unix-excl");
  if (!vfs_real || vfs_real->iVersion < 2) return -1;
  static sqlite3_vfs v;
  memset(&v, 0, sizeof v);
  v.iVersion = 2;
  v.szOsFile = (int)(WF_REAL_OFFSET + (size_t)vfs_real->szOsFile);
  v.mxPathname = vfs_real->mxPathname;
  v.zName = VFS_NAME;
  v.xOpen = wv_open;
  v.xDelete = wv_delete;
  v.xAccess = wv_access;
  v.xFullPathname = wv_full_pathname;
  v.xDlOpen = wv_dlopen;
  v.xDlError = wv_dlerror;
  v.xDlSym = wv_dlsym;
  v.xDlClose = wv_dlclose;
  v.xRandomness = wv_randomness;
  v.xSleep = wv_sleep;
  v.xCurrentTime = wv_current_time;
  v.xGetLastError = wv_last_error;
  v.xCurrentTimeInt64 = wv_current_time64;
  if (sqlite3_vfs_register(&v, 0) != SQLITE_OK) return -1;
  vfs_state = 1;
  return 0;
}


/* ---- page cache: skip pcache1's full-table scan on commit ------------------------------
 * SQLite's default cache behind its documented plugin interface (SQLITE_CONFIG_PCACHE2), with
 * one decision changed: when a commit asks it to drop the pages past the end of the file
 * (xTruncate) and no such page exists, nothing is scanned.
 *
 * Why: pcache1 remembers the largest page number it ever held and never lowers it.  A B-tree page
 * split (balance_nonroot) briefly renames a page to the lock-byte page's number and back, so from
 * then on every commit's truncate looks as if pages past the end of a 250 MB file might exist and
 * pcache1 walks its whole hash table to find none (c-iouring-pavlyhalim #245 measured ~350 us,
 * ~30 times a second under load).
 *
 * The wrapper sees every key that enters the cache (xFetch with create, xRekey) and keeps the
 * largest one, not counting pages parked at the lock-byte page number, which it counts
 * separately.  If nothing is parked and the largest key is below the limit, no page at or past
 * the limit can exist, so there is nothing to drop.  Otherwise it calls pcache1's truncate as
 * usual.  Pages that leave the cache only make the record an overestimate, which is safe.
 */
#define LOCK_BYTE_OFFSET 0x40000000u /* PENDING_BYTE in the file format */

struct wcache {
  sqlite3_pcache *base;
  unsigned max_key;   /* largest key ever entered, excluding the parked ones */
  unsigned lock_page; /* the lock-byte page's number for this page size */
  unsigned n_parked;  /* pages currently renamed to lock_page */
};
static sqlite3_pcache_methods2 pcache_base;

static int wc_init(void *arg) { (void)arg; return pcache_base.xInit(pcache_base.pArg); }
static void wc_shutdown(void *arg) { (void)arg; pcache_base.xShutdown(pcache_base.pArg); }
static sqlite3_pcache *wc_create(int szPage, int szExtra, int bPurgeable) {
  struct wcache *w = (struct wcache *)sqlite3_malloc(sizeof *w);
  if (!w) return NULL;
  w->base = pcache_base.xCreate(szPage, szExtra, bPurgeable);
  if (!w->base) { sqlite3_free(w); return NULL; }
  w->max_key = 0;
  w->lock_page = LOCK_BYTE_OFFSET / (unsigned)szPage + 1;
  w->n_parked = 0;
  return (sqlite3_pcache *)w;
}
static void wc_cachesize(sqlite3_pcache *p, int n) { pcache_base.xCachesize(((struct wcache *)p)->base, n); }
static int wc_pagecount(sqlite3_pcache *p) { return pcache_base.xPagecount(((struct wcache *)p)->base); }
static sqlite3_pcache_page *wc_fetch(sqlite3_pcache *p, unsigned key, int create) {
  struct wcache *w = (struct wcache *)p;
  sqlite3_pcache_page *pg = pcache_base.xFetch(w->base, key, create);
  if (pg && create) {
    if (key == w->lock_page) w->n_parked++;
    else if (key > w->max_key) w->max_key = key;
  }
  return pg;
}
static void wc_unpin(sqlite3_pcache *p, sqlite3_pcache_page *pg, int discard) {
  pcache_base.xUnpin(((struct wcache *)p)->base, pg, discard);
}
static void wc_rekey(sqlite3_pcache *p, sqlite3_pcache_page *pg, unsigned old_key, unsigned new_key) {
  struct wcache *w = (struct wcache *)p;
  pcache_base.xRekey(w->base, pg, old_key, new_key);
  if (old_key == w->lock_page && w->n_parked) w->n_parked--;
  if (new_key == w->lock_page) w->n_parked++;
  else if (new_key > w->max_key) w->max_key = new_key;
}
static void wc_truncate(sqlite3_pcache *p, unsigned limit) {
  struct wcache *w = (struct wcache *)p;
  if (w->n_parked == 0 && w->max_key < limit) return;
  pcache_base.xTruncate(w->base, limit);
  if (limit > 0 && w->max_key >= limit) w->max_key = limit - 1;
  if (w->lock_page >= limit) w->n_parked = 0;
}
static void wc_destroy(sqlite3_pcache *p) {
  struct wcache *w = (struct wcache *)p;
  pcache_base.xDestroy(w->base);
  sqlite3_free(w);
}
static void wc_shrink(sqlite3_pcache *p) { pcache_base.xShrink(((struct wcache *)p)->base); }

/* Must run before sqlite3_initialize(); -1 (and the default cache) if SQLite is already up. */
static int pcache_install(void) {
  if (sqlite3_config(SQLITE_CONFIG_GETPCACHE2, &pcache_base) != SQLITE_OK) return -1;
  static sqlite3_pcache_methods2 m;
  m = pcache_base;
  m.pArg = NULL;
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
  return sqlite3_config(SQLITE_CONFIG_PCACHE2, &m) == SQLITE_OK ? 0 : -1;
}

dbx *dbx_open(const char *path, char *err, int n) {
  pcache_install(); /* before sqlite3_initialize; a failure just leaves the default cache */
  if (sqlite3_initialize()) {
    snprintf(err, (size_t)n, "sqlite init failed");
    return 0;
  }
  struct dbx *h = (struct dbx *)sqlite3_malloc((int)sizeof *h);
  if (!h) {
    snprintf(err, (size_t)n, "out of memory");
    return 0;
  }
  memset(h, 0, sizeof *h);

  const char *vfs = (getenv("WAL_COALESCE") && strcmp(getenv("WAL_COALESCE"), "0") == 0)
                        ? "unix-excl"
                        : (vfs_install() == 0 ? VFS_NAME : "unix-excl");
  if (sqlite3_open_v2(path, &h->db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, vfs)) {
    fail(h->db, err, n, "open");
    dbx_close(h);
    return 0;
  }

  h->wal_path = sqlite3_mprintf("%s-wal", path);
  /* Soft watermark, not a hard disk bound: a small fixed cap keeps the WAL and its dirty pages
   * out of the 2 GB box's memory budget. The 512 MiB default let the WAL reach 517 MiB under a
   * sustained write storm, which is the memory the official runs peak at (98622cf 1,256 MB,
   * 235k) while the 16 MiB-gate run (89861f2, 290k) stayed at 853 MB. CK_LIMIT_MB and
   * CK_HOLD_MS are explicit tuning controls, never workload detection. */
  struct statvfs space;
  uint64_t limit = 32ULL * 1024 * 1024;
  if (statvfs(path, &space) == 0) {
    uint64_t half = (uint64_t)space.f_bavail * space.f_frsize / 2;
    if (half < limit) limit = half;
  }
  const char *le = getenv("CK_LIMIT_MB");
  long long mb = le ? atoll(le) : 0;
  if (mb >= 1 && mb <= 4096) limit = (uint64_t)mb * 1024 * 1024;
  h->ck_limit_frames = limit > 32 ? (long long)((limit - 32) / 4120) : 1;
  if (h->ck_limit_frames < 1) h->ck_limit_frames = 1;
  /* 250 ms matches the 89861f2 (290,000) / kensac #264 hold cap. The hold is only a
   * bounded pause for the near-limit tail; a longer cap delays every hold write
   * without making the backfill finish any sooner. */
  const char *he = getenv("CK_HOLD_MS");
  long long ms = he ? atoll(he) : 250;
  if (ms < 0 || ms > 1000) ms = 250;
  h->ck_hold_ns = ms * 1000000;
  shim_log("checkpoint soft watermark=%lld frames, hold=%lld ms", h->ck_limit_frames, ms);
  static const char *pragmas[] = {
      "PRAGMA journal_mode = WAL", "PRAGMA synchronous = NORMAL",
      "PRAGMA temp_store = MEMORY", "PRAGMA cache_size = -65536",
      "PRAGMA mmap_size = 0", "PRAGMA wal_autocheckpoint = 0",
      "SELECT count(*) FROM sqlite_schema",
  };
  for (size_t i = 0; i < sizeof pragmas / sizeof pragmas[0]; i++) {
    if (sqlite3_exec(h->db, pragmas[i], 0, 0, 0)) {
      fail(h->db, err, n, "pragmas");
      dbx_close(h);
      return 0;
    }
  }
  sqlite3_wal_hook(h->db, wal_cb, h);

  static const char *checks[][2] = {
      {"SELECT name FROM pragma_table_info('posts')", "id,user_id,body,created_at"},
      {"SELECT name FROM pragma_table_info('users')", "id,username,created_at"},
      {"SELECT name FROM pragma_index_info('posts_created_at_id_idx')", "created_at,id"},
      {"SELECT name FROM pragma_index_info('likes_post_id_idx')", "post_id"},
      {"SELECT desc FROM pragma_index_xinfo('likes_post_id_idx') WHERE key", "0"},
      {"SELECT desc FROM pragma_index_xinfo('posts_created_at_id_idx') WHERE key", "1,1"},
  };
  for (size_t i = 0; i < sizeof checks / sizeof checks[0]; i++) {
    if (!columns_match(h->db, checks[i][0], checks[i][1])) {
      snprintf(err, (size_t)n, "unexpected schema");
      dbx_close(h);
      return 0;
    }
  }
  if (ENC(h->db) != SQLITE_UTF8) {
    snprintf(err, (size_t)n, "database is not UTF-8");
    dbx_close(h);
    return 0;
  }

  h->root[DBX_POSTS] = rootpage(h->db, "posts");
  h->root[DBX_USERS] = rootpage(h->db, "users");
  h->root[DBX_FEED_IDX] = rootpage(h->db, "posts_created_at_id_idx");
  h->root[DBX_LIKES_IDX] = rootpage(h->db, "likes_post_id_idx");
  if (!h->root[0] || !h->root[1] || !h->root[2] || !h->root[3]) {
    fail(h->db, err, n, "root pages");
    dbx_close(h);
    return 0;
  }
  h->ki_feed = feed_keyinfo(h->db);
  h->ki_likes = sqlite3KeyInfoAlloc(h->db, 1, 1);
  if (h->ki_likes) {
    for (int i = 0; i < 2; i++) h->ki_likes->aColl[i] = h->db->pDfltColl;
  }
  if (!h->ki_feed || !h->ki_likes) {
    fail(h->db, err, n, "keyinfo");
    dbx_close(h);
    return 0;
  }

  h->st_begin = prep(h->db, "BEGIN");
  h->st_commit = prep(h->db, "COMMIT");
  h->st_rollback = prep(h->db, "ROLLBACK");
  /* 显式绑定 created_at，不再让 SQLite 求值列默认值里的 strftime()，也不再走 RETURNING：
   * 每插入一条都要跑一遍 strftime 求值加一次 RETURNING 取值（fsharp-uring-delneg #437 同样
   * 自己算时间戳并用 sqlite3_last_insert_rowid 拿 id）。 */
  h->st_post = prep(h->db,
                    "INSERT INTO posts (user_id, body, created_at) VALUES (?1, ?2, ?3)");
  h->st_like = prep(h->db,
                    "INSERT INTO likes (user_id, post_id) VALUES (?1, ?2) ON CONFLICT DO NOTHING");
  h->st_health = prep(h->db, "SELECT 1");
  if (!h->st_begin || !h->st_commit || !h->st_rollback || !h->st_post || !h->st_like ||
      !h->st_health) {
    fail(h->db, err, n, "prepare");
    dbx_close(h);
    return 0;
  }

  if (sqlite3_open_v2(path, &h->ckdb, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, vfs)) {
    fail(h->db, err, n, "checkpoint connection");
    dbx_close(h);
    return 0;
  }
  sqlite3_exec(h->ckdb, "SELECT * FROM sqlite_schema", 0, 0, 0);
  h->bt = h->db->aDb[0].pBt;
  for (int i = 0; i < 4; i++) {
    h->cur[i] = (BtCursor *)sqlite3_malloc(sqlite3BtreeCursorSize());
    if (!h->cur[i]) {
      fail(h->db, err, n, "cursor");
      dbx_close(h);
      return 0;
    }
  }
  for (int i = 0; i < 32; i++) {
    h->acur[i] = (BtCursor *)sqlite3_malloc(sqlite3BtreeCursorSize());
    if (!h->acur[i]) {
      fail(h->db, err, n, "author cursor");
      dbx_close(h);
      return 0;
    }
  }
  return h;
}

int dbx_begin(dbx *h) {
  if (h->broken) return -1;
  if (h->in_tx) {
    if (!sqlite3_get_autocommit(h->db)) return 0;
    h->in_tx = 0;
    h->broken = 1;
    return -1;
  }
  int rc = step_reset(h->st_begin);
  if (rc != SQLITE_DONE) {
    shim_log("db begin failed: %s (%d)", sqlite3_errmsg(h->db), rc);
    return -1;
  }
  if (sqlite3BtreeBeginTrans(h->bt, 0, 0) != SQLITE_OK) {
    shim_log("btree begin failed: %s", sqlite3_errmsg(h->db));
    step_reset(h->st_rollback);
    return -1;
  }
  for (int i = 0; i < 4; i++) {
    sqlite3BtreeCursorZero(h->cur[i]);
    KeyInfo *ki = (i == DBX_FEED_IDX) ? h->ki_feed : (i == DBX_LIKES_IDX ? h->ki_likes : 0);
    if (sqlite3BtreeCursor(h->bt, h->root[i], 0, ki, h->cur[i]) != SQLITE_OK) {
      for (int j = 0; j < i; j++) sqlite3BtreeCloseCursor(h->cur[j]);
      step_reset(h->st_rollback);
      return -1;
    }
  }
  h->acur_open = 0;
  h->in_tx = 1;
  return 0;
}

int dbx_commit(dbx *h) {
  if (h->broken) {
    h->broken = 0;
    if (h->in_tx) {
      close_cursors(h);
      if (!sqlite3_get_autocommit(h->db)) step_reset(h->st_rollback);
    }
    return -1;
  }
  if (!h->in_tx) return 0;
  close_cursors(h);
  int rc = step_reset(h->st_commit);
  if (rc != SQLITE_DONE) {
    int ec = sqlite3_errcode(h->db);
    if (ec == SQLITE_BUSY || ec == SQLITE_LOCKED) {
      for (int i = 0; i < 3; i++) {
        usleep(1000);
        rc = step_reset(h->st_commit);
        if (rc == SQLITE_DONE) break;
        ec = sqlite3_errcode(h->db);
      }
    }
    if (rc != SQLITE_DONE) {
      shim_log("db commit failed: rc=%d err=%s (%d)", rc, sqlite3_errmsg(h->db), ec);
      step_reset(h->st_rollback);
      return -1;
    }
  }
  return 0;
}

/* ---- checkpoint state machine ---------------------------------------------------------
 * Normal checkpoints never hold writes. Near a logical WAL soft watermark, and only when a
 * completed pass leaves <= 2,000 frames, hold writes for one bounded tail pass (delneg #437).
 * Every held pass closes its read transaction. File length is a retained high-water allocation,
 * not logical mxFrame. Timeout/error release the gate and impose a cooldown; no loop-side I/O.
 * Default bulk trigger is 4,096 frames (16 MiB), the value the merged 290,000 row (89861f2)
 * ran with and the one kensac #264 documents: four shorter backfills instead of one 64 MiB
 * backfill measured 10.8% more requests/s and 11% lower p99 on the local mixed load, and kept
 * the WAL file at 39 MiB instead of 517 MiB under a pure write storm.
 */
static int ck_gate_frames(void) {
  static int cached = -1;
  if (cached < 0) {
    const char *e = getenv("CK_GATE");
    int v = e ? atoi(e) : 0;
    cached = (v >= 256) ? v : 4096;
  }
  return cached;
}
/* 影子帧数超过这里只说明后台线程长期追不上：仅用于计数与升级派发，事件循环不再拷贝。 */
#define CK_FORCE_FRAMES 131072
#define CK_TAIL_FRAMES 64
#define CK_HOLD_NS 400000000LL /* 失败后的退避间隔；不是挂写上限 */
enum { CK_IDLE = 0, CK_BULK, CK_BULK_DONE, CK_TAIL, CK_TAIL_DONE };

/* 一次 PASSIVE：能拷多少拷多少，从不等读者。返回 0 = 全部拷完，1 = 还有，-1 = 出错。 */
static int ck_pass(struct dbx *h, int *nlog, int *ndone) {
  *nlog = -1;
  *ndone = -1;
  int rc = sqlite3_wal_checkpoint_v2(h->ckdb, "main", SQLITE_CHECKPOINT_PASSIVE, nlog, ndone);
  if (rc != SQLITE_OK) {
    shim_log("checkpoint failed: %s (%d)", sqlite3_errmsg(h->ckdb), rc);
    return -1;
  }
  /* SQLite uses negative counts when the WAL result is unavailable. */
  if (*nlog < 0 || *ndone < 0) return -1;
  return *ndone >= *nlog ? 0 : 1;
}

static uint64_t ck_now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void ck_atomic_max(_Atomic uint64_t *target, uint64_t value) {
  uint64_t old = atomic_load_explicit(target, memory_order_relaxed);
  while (old < value &&
         !atomic_compare_exchange_weak_explicit(target, &old, value, memory_order_relaxed,
                                                memory_order_relaxed)) {}
}

static void ck_record_stage(struct dbx *h, int tail, uint64_t elapsed, int nlog, int ndone,
                            int error) {
  uint64_t backlog = nlog >= 0 && ndone >= 0 && nlog > ndone ? (uint64_t)(nlog - ndone) : 0;
  _Atomic uint64_t *calls = tail ? &h->ck_tail_calls : &h->ck_bulk_calls;
  _Atomic uint64_t *errors = tail ? &h->ck_tail_errors : &h->ck_bulk_errors;
  _Atomic uint64_t *max_ns = tail ? &h->ck_tail_max_ns : &h->ck_bulk_max_ns;
  _Atomic uint64_t *max_backlog = tail ? &h->ck_tail_max_backlog : &h->ck_bulk_max_backlog;
  atomic_fetch_add_explicit(calls, 1, memory_order_relaxed);
  if (error) atomic_fetch_add_explicit(errors, 1, memory_order_relaxed);
  ck_atomic_max(max_ns, elapsed);
  ck_atomic_max(max_backlog, backlog);
}

/* 拷之前对整段日志做 readahead 试过一版（c-iouring-jowinjestine #404 的做法）：本地成对 A/B
 * 里它让吞吐从 9.9k 掉到 8.9k——日志的帧本来就在页缓存里，readahead 走一遍 16 MB 的范围只是
 * 白白占掉主循环的时间，所以去掉。 */

/* DONE handshakes and every held pass release the main read transaction. */
int dbx_ck_needs_boundary(dbx *h) {
  int st = atomic_load_explicit(&h->ck_state, memory_order_acquire);
  if (st == CK_BULK_DONE || atomic_load_explicit(&h->gate_held, memory_order_relaxed)) return 1;
  /* TAIL 拷完时主循环可能还开着 TAIL 开始前那个读事务：那个读锁会让下一次写无法回绕
   * WAL，而影子计数已经归零，闸门此后按偏小的数字触发。所以这里也要求先提交一次，
   * 等 autocommit 成立后再归零。 */
  if (st == CK_TAIL_DONE && atomic_load_explicit(&h->ck_full, memory_order_relaxed) &&
      h->ck_snapshot_total == atomic_load_explicit(&h->wal_frames_total, memory_order_relaxed))
    return 1;
  return 0;
}

/* 由事件循环每个 pass 调一次。返回非 0 表示状态刚刚切到「有活干」，要唤醒检查点线程。 */
int dbx_ck_kick(dbx *h) {
  int st = atomic_load_explicit(&h->ck_state, memory_order_acquire);
  switch (st) {
    case CK_IDLE: {
      if (mono_ns() < h->ck_retry_after) break;
      int frames = atomic_load_explicit(&h->wal_frames, memory_order_relaxed);
      if (frames >= CK_FORCE_FRAMES) {
        /* 后台长期追不上（读者一直挡着帧，或者磁盘太慢）：只记账并派发 BULK。原实现在这里
         * 同步 PASSIVE、失败后每 400 ms 重来，等于在 1 vCPU 上周期性地把主循环按几百毫秒，
         * 比它想避免的挂写更伤 p99；拷贝必须留在后台线程。 */
        ++h->ck_force_calls;
        atomic_store_explicit(&h->ck_state, CK_BULK, memory_order_release);
        return 1;
      }
      if (frames >= ck_gate_frames()) {
        atomic_store_explicit(&h->ck_state, CK_BULK, memory_order_release);
        return 1;
      }
      break;
    }
    case CK_BULK_DONE:
      /* A window transaction can pin the exact read mark needed by TAIL.
       * The loop first commits/flushed responses, then retries this transition. */
      if (!sqlite3_get_autocommit(h->db)) break;
      if (h->ck_error) {
        h->ck_retry_after = mono_ns() + CK_HOLD_NS;
        atomic_store_explicit(&h->ck_state, CK_IDLE, memory_order_release);
        break;
      }
      if (atomic_load_explicit(&h->ck_full, memory_order_relaxed) &&
          h->ck_snapshot_total == atomic_load_explicit(&h->wal_frames_total, memory_order_relaxed)) {
        atomic_store_explicit(&h->wal_frames, 0, memory_order_relaxed);
        ++h->ck_resets;
        atomic_store_explicit(&h->ck_state, CK_IDLE, memory_order_release);
        break;
      }
      /* Near-limit only: do not pause writes to copy a large backlog. Logical mxFrame,
       * rather than allocated file size or resettable scheduler estimate, selects the gate. */
      if (h->ck_hold_ns > 0 && mono_ns() >= h->ck_hold_retry &&
          atomic_load_explicit(&h->wal_frames_seen, memory_order_relaxed) >= h->ck_limit_frames &&
          h->ck_nlog >= 0 && h->ck_ndone >= 0 &&
          atomic_load_explicit(&h->wal_frames_seen, memory_order_relaxed) >= h->ck_nlog &&
          atomic_load_explicit(&h->wal_frames_seen, memory_order_relaxed) - h->ck_ndone <= 2000) {
        atomic_store_explicit(&h->gate_since, mono_ns(), memory_order_relaxed);
        atomic_store_explicit(&h->gate_held, 1, memory_order_relaxed);
        ++h->ck_hold_calls;
      }
      atomic_store_explicit(&h->ck_state, CK_TAIL, memory_order_release);
      return 1;
    case CK_TAIL_DONE: {
      /* full describes a checkpoint snapshot, not the live WAL after timeout. */
      const int settled =
          atomic_load_explicit(&h->ck_full, memory_order_relaxed) &&
          h->ck_snapshot_total == atomic_load_explicit(&h->wal_frames_total, memory_order_relaxed);
      if (!settled) {
        if (atomic_exchange_explicit(&h->gate_held, 0, memory_order_relaxed))
          h->ck_hold_retry = mono_ns() + CK_HOLD_NS;
        h->ck_retry_after = mono_ns() + CK_HOLD_NS;
        atomic_store_explicit(&h->ck_state, CK_IDLE, memory_order_release);
        break;
      }
      /* 拷完还不够：主循环可能还开着 TAIL 之前那个读事务，它会挡住 WAL 回绕。needs_boundary
       * 已经返回真，等本轮提交（autocommit）之后再归零，下一次 begin 才取 READ_LOCK(0)。 */
      if (!sqlite3_get_autocommit(h->db)) break;
      if (atomic_exchange_explicit(&h->gate_held, 0, memory_order_relaxed))
        h->ck_hold_retry = mono_ns() + CK_HOLD_NS;
      atomic_store_explicit(&h->wal_frames, 0, memory_order_relaxed);
      ++h->ck_resets;
      atomic_store_explicit(&h->ck_state, CK_IDLE, memory_order_release);
      break;
    }
    default:
      break;
  }
  return 0;
}

/* 线程侧：这一阶段有活干吗。 */
int dbx_ck_wants(dbx *h, int tail) {
  int st = atomic_load_explicit(&h->ck_state, memory_order_acquire);
  return st == (tail ? CK_TAIL : CK_BULK);
}

/* 线程侧：做这一阶段的拷贝，然后把状态推到 *_DONE（由循环接手推进）。 */
void dbx_ck_run(dbx *h, int tail) {
  int nlog = 0, ndone = 0;
  h->ck_error = 0;
  if (tail) {
    h->ck_snapshot_total = atomic_load_explicit(&h->wal_frames_total, memory_order_relaxed);
    uint64_t started = ck_now_ns();
    int r = ck_pass(h, &nlog, &ndone);
    ck_record_stage(h, 1, ck_now_ns() - started, nlog, ndone, r < 0);
    h->ck_error = r < 0;
    h->ck_nlog = nlog; h->ck_ndone = ndone;
    if (r != 0) atomic_fetch_add_explicit(&h->ck_tail_incomplete, 1, memory_order_relaxed);
    atomic_store_explicit(&h->ck_full, r == 0, memory_order_relaxed);
    atomic_store_explicit(&h->ck_state, CK_TAIL_DONE, memory_order_release);
    return;
  }
  int full = 0;
  int last = -1;
  uint64_t started = ck_now_ns();
  for (int i = 0; i < 8; i++) {
    h->ck_snapshot_total = atomic_load_explicit(&h->wal_frames_total, memory_order_relaxed);
    int r = ck_pass(h, &nlog, &ndone);
    if (r < 0) { h->ck_error = 1; break; }
    if (r == 0) {
      full = 1;
      break;
    }
    if (nlog - ndone <= CK_TAIL_FRAMES) break;
    if (ndone == last) break; /* 这一轮没有进展（读者挡住），留给尾段 */
    last = ndone;
    usleep(200);
  }
  h->ck_nlog = nlog; h->ck_ndone = ndone;
  ck_record_stage(h, 0, ck_now_ns() - started, nlog, ndone, h->ck_error);
  atomic_store_explicit(&h->ck_full, full, memory_order_relaxed);
  atomic_store_explicit(&h->ck_state, CK_BULK_DONE, memory_order_release);
}

/* Scheduler frame estimate used for background priority selection. */
long long dbx_wal_frames_now(dbx *h) {
  return atomic_load_explicit(&h->wal_frames, memory_order_relaxed);
}

int dbx_writes_held(dbx *h) {
  if (!atomic_load_explicit(&h->gate_held, memory_order_relaxed)) return 0;
  if (mono_ns() - atomic_load_explicit(&h->gate_since, memory_order_relaxed) >= h->ck_hold_ns) {
    atomic_store_explicit(&h->gate_held, 0, memory_order_relaxed);
    ++h->ck_hold_timeouts;
    h->ck_hold_retry = mono_ns() + CK_HOLD_NS;
    return 0;
  }
  return 1;
}

dbx_checkpoint_stats dbx_ck_stats(dbx *h) {
  return (dbx_checkpoint_stats){
    .state = atomic_load_explicit(&h->ck_state, memory_order_acquire),
    .wal_frames = atomic_load_explicit(&h->wal_frames, memory_order_relaxed),
    .held = atomic_load_explicit(&h->gate_held, memory_order_relaxed),
    .force_calls = h->ck_force_calls,
    .force_max_ns = h->ck_force_max_ns,
    .tail_incomplete = atomic_load_explicit(&h->ck_tail_incomplete, memory_order_relaxed),
    .hold_timeouts = h->ck_hold_timeouts,
    .resets = h->ck_resets,
    .bulk_calls = atomic_load_explicit(&h->ck_bulk_calls, memory_order_relaxed),
    .bulk_errors = atomic_load_explicit(&h->ck_bulk_errors, memory_order_relaxed),
    .bulk_max_ns = atomic_load_explicit(&h->ck_bulk_max_ns, memory_order_relaxed),
    .bulk_max_backlog = atomic_load_explicit(&h->ck_bulk_max_backlog, memory_order_relaxed),
    .tail_calls = atomic_load_explicit(&h->ck_tail_calls, memory_order_relaxed),
    .tail_errors = atomic_load_explicit(&h->ck_tail_errors, memory_order_relaxed),
    .tail_max_ns = atomic_load_explicit(&h->ck_tail_max_ns, memory_order_relaxed),
    .tail_max_backlog = atomic_load_explicit(&h->ck_tail_max_backlog, memory_order_relaxed),
    .logical_frames = atomic_load_explicit(&h->wal_frames_seen, memory_order_relaxed),
    .hold_calls = h->ck_hold_calls, .rewinds = h->ck_rewinds,
    .limit_frames = h->ck_limit_frames,
  };
}

long long dbx_wal_frames_total(dbx *h) {
  return atomic_load_explicit(&h->wal_frames_total, memory_order_relaxed);
}

/* 真实 WAL 文件大小。影子计数归零后可能与磁盘上的日志脱钩，STATS 用这个值核对。 */
long long dbx_wal_bytes(dbx *h) {
  struct stat st;
  if (!h->wal_path || stat(h->wal_path, &st) != 0) return -1;
  return (long long)st.st_size;
}

/* The author lookups go through the users table cursor: one TableMoveto per id.  A batched
 * page-walk version (one descent for all 20 ids, shared pages, interpolated binary search) was
 * measured at 183 ns/id against 285 ns/id here, but it read B-tree pages through SQLite's
 * internal page functions (getAndInitPage/findCell/xParseCell), which is outside the
 * "B-tree cursor reads are fine" ruling; this version only uses the cursor API. */
int dbx_users_seek_many(dbx *h, const long long *ids, int n, unsigned char *buf, unsigned *lens) {
  if (n <= 0 || n > 32 || !h->in_tx) return -1;
  while (h->acur_open < n) {
    BtCursor *c = h->acur[h->acur_open];
    sqlite3BtreeCursorZero(c);
    if (sqlite3BtreeCursor(h->bt, h->root[DBX_USERS], 0, 0, c) != SQLITE_OK) return -1;
    ++h->acur_open;
  }
  for (int i = 0; i < n; i++) {
    lens[i] = 0;
    int res = 0;
    BtCursor *c = h->acur[i];
    if (sqlite3BtreeTableMoveto(c, (i64)ids[i], 0, &res) != SQLITE_OK) return -1;
    if (res != 0 || sqlite3BtreeEof(c)) continue;
    u32 total = sqlite3BtreePayloadSize(c);
    if (total == 0 || total > 256) continue;
    u32 amt = 0;
    const void *p = sqlite3BtreePayloadFetch(c, &amt);
    if (p && amt == total) {
      memcpy(buf + (size_t)i * 256, p, total);
      lens[i] = total;
    } else if (sqlite3BtreePayload(c, 0, total, buf + (size_t)i * 256) == SQLITE_OK) {
      lens[i] = total;
    }
  }
  return 0;
}

int dbx_health(dbx *h, char *err, int n) {
  int rc = sqlite3_step(h->st_health);
  int ok = rc == SQLITE_ROW && sqlite3_column_int(h->st_health, 0) == 1;
  sqlite3_reset(h->st_health);
  if (!ok) {
    snprintf(err, (size_t)n, "%s", sqlite3_errmsg(h->db));
    return -1;
  }
  return 0;
}

int dbx_first(dbx *h, int c) {
  int empty = 1;
  if (sqlite3BtreeFirst(h->cur[c], &empty) != SQLITE_OK) return -1;
  return empty ? 0 : 1;
}

int dbx_last(dbx *h, int c) {
  int empty = 1;
  if (sqlite3BtreeLast(h->cur[c], &empty) != SQLITE_OK) return -1;
  return empty ? 0 : 1;
}

int dbx_prev(dbx *h, int c) {
  int rc = sqlite3BtreePrevious(h->cur[c], 0);
  if (rc == SQLITE_OK) return 1;
  return rc == SQLITE_DONE ? 0 : -1;
}

int dbx_next(dbx *h, int c) {
  int rc = sqlite3BtreeNext(h->cur[c], 0);
  if (rc == SQLITE_OK) return 1;
  return rc == SQLITE_DONE ? 0 : -1;
}

int dbx_seek(dbx *h, int c, long long rowid) {
  int res = 0;
  if (sqlite3BtreeTableMoveto(h->cur[c], (i64)rowid, 0, &res) != SQLITE_OK) return -1;
  return res == 0;
}

long long dbx_key(dbx *h, int c) {
  return (long long)sqlite3BtreeIntegerKey(h->cur[c]);
}

int dbx_seek_ge_table(dbx *h, int c, long long key) {
  int res = 0;
  if (sqlite3BtreeTableMoveto(h->cur[c], (i64)key, 0, &res) != SQLITE_OK) return -1;
  if (sqlite3BtreeEof(h->cur[c])) return 0;
  if (res < 0) {
    int rc = sqlite3BtreeNext(h->cur[c], 0);
    if (rc == SQLITE_DONE) return 0;
    if (rc != SQLITE_OK) return -1;
  }
  return 1;
}

int dbx_seek_ge(dbx *h, int c, long long key) {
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
  if (sqlite3BtreeIndexMoveto(h->cur[c], &r, &res) != SQLITE_OK) return -1;
  if (sqlite3BtreeEof(h->cur[c])) return 0;
  if (res < 0) {
    int rc = sqlite3BtreeNext(h->cur[c], 0);
    if (rc == SQLITE_DONE) return 0;
    if (rc != SQLITE_OK) return -1;
  }
  return 1;
}

const unsigned char *dbx_record(dbx *h, int c, unsigned *len) {
  u32 total = sqlite3BtreePayloadSize(h->cur[c]);
  if (total == 0) {
    *len = 0;
    return (const unsigned char *)"";
  }
  u32 amt = 0;
  const void *direct = sqlite3BtreePayloadFetch(h->cur[c], &amt);
  if (direct && amt == total) {
    *len = total;
    return (const unsigned char *)direct;
  }
  if (total > h->rec_cap) {
    sqlite3_free(h->rec);
    h->rec_cap = total + 4096;
    h->rec = (unsigned char *)sqlite3_malloc((int)h->rec_cap);
    if (!h->rec) {
      h->rec_cap = 0;
      return 0;
    }
  }
  if (sqlite3BtreePayload(h->cur[c], 0, total, h->rec) != SQLITE_OK) return 0;
  *len = total;
  return h->rec;
}

long long dbx_likes(dbx *h, long long post_id) {
  /* The single-id page walk avoids a payload fetch and BtreeNext per like.
   * A shape/overflow fallback re-seeks below; sparse many() only calls back
   * here for n > 1, so this cannot recurse through its single-id path. */
  unsigned fast_count = 0;
  int fast = dbx_likes_many(h, &post_id, 1, &fast_count);
  if (fast < 0) return -1;
  if (fast == 0) return (long long)fast_count;
  int r = dbx_seek_ge(h, DBX_LIKES_IDX, post_id);
  if (r <= 0) return r;
  long long count = 0;
  while (r == 1) {
    unsigned len = 0;
    const unsigned char *p = dbx_record(h, DBX_LIKES_IDX, &len);
    if (!p) return -1;
    long long pid = 0;
    if (first_int(p, len, &pid)) return -1;
    if (pid > post_id) break;
    if (pid == post_id) count++;
    r = dbx_next(h, DBX_LIKES_IDX);
  }
  return r < 0 ? -1 : count;
}

/* Count the likes of up to n posts in one walk of likes_post_id_idx.
 *
 * The rows are decoded from the page the cursor already holds instead of one dbx_record() +
 * first_int() + dbx_next() round trip per row (87 rows on an average feed).  This is the shape
 * rust-iouring-kensac #264 uses for the same walk (their td_count_likes): read cells out of
 * c->pPage, write c->ix to where the read stopped, and let sqlite3BtreeNext() move the cursor on
 * - the cursor keeps owning the page, so no page is acquired or released here.  Anything that
 * does not fit the one-byte-size / small-integer assumptions returns 1, and the caller falls back
 * to a seek per post.
 *
 * Returns 0 on success, 1 when the caller must fall back, -1 on a SQLite error. */
/* 解一个 like 索引 cell 的第一列（post_id）。返回 0 成功，1 表示这个 cell 不符合
 * 「单字节长度 + 两列小整数」的假设（调用方随即退回逐行 seek）。 */
static int like_cell_id(MemPage *pg, int i, long long *out) {
  const unsigned char *cell = findCell(pg, i) + pg->childPtrSize;
  unsigned len = cell[0];
  const unsigned char *p = cell + 1;
  if (len >= 0x80 || len < 3 || p + len > pg->aDataEnd) return 1;
  unsigned hdr = p[0], t = p[1];
  if (hdr > len || hdr < 2 || t >= 0x80) return 1;
  long long v;
  if (t >= 1 && t <= 6) {
    static const unsigned char sz[7] = {0, 1, 2, 3, 4, 6, 8};
    unsigned k = sz[t];
    if (hdr + k > len) return 1;
    const unsigned char *q = p + hdr;
    v = (signed char)q[0];
    for (unsigned b = 1; b < k; b++) v = v << 8 | q[b];
  } else if (t == 8 || t == 9) {
    v = (long long)t - 8;
  } else {
    return 1;
  }
  *out = v;
  return 0;
}

int dbx_likes_many(dbx *h, const long long *ids, int n, unsigned *counts) {
  if (n <= 0) return 0;
  memset(counts, 0, sizeof(unsigned) * (size_t)n);
  /* Keep dense feeds on one page walk; bound unrelated cells on sparse feeds.
   * The budget scales with the number of requested ids, not the whole id range. */
  if (n > 1 && (unsigned long long)ids[n - 1] - (unsigned long long)ids[0] > 10ULL * (unsigned)n) {
    for (int k = 0; k < n; ++k) {
      long long count = dbx_likes(h, ids[k]);
      if (count < 0) return -1;
      if ((unsigned long long)count > 0xffffffffULL) return 1;
      counts[k] = (unsigned)count;
    }
    return 0;
  }
  int r = dbx_seek_ge(h, DBX_LIKES_IDX, ids[0]);
  if (r <= 0) return r < 0 ? -1 : 0;
  BtCursor *c = h->cur[DBX_LIKES_IDX];
  const long long hi = ids[n - 1];
  int j = 0;
  for (;;) {
    MemPage *pg = c->pPage;
    int i = c->ix, last = pg->leaf ? pg->nCell : i + 1; /* interior: just this entry */
    int have_next = 0;
    long long next_value = 0;
    while (i < last) {
      long long v = next_value;
      if (!have_next && like_cell_id(pg, i, &v)) return 1;
      if (v > hi) return 0;
      while (j < n && ids[j] < v) j++;
      if (j == n) return 0;
      /* Equal keys form a contiguous run in this ordered index. Gallop to
       * bracket its end, then bisect. Singleton runs retain constant work;
       * k equal cells need O(log k) decodes instead of k. Never cross a page
       * or skip an interior separator (interior last == i + 1). */
      int equal = i, upper = last;
      for (int step = 1; step < last - i; step *= 2) {
        long long probe;
        if (like_cell_id(pg, i + step, &probe)) return 1;
        if (probe != v) { upper = i + step; next_value = probe; break; }
        equal = i + step;
      }
      int lower = equal + 1;
      while (lower < upper) {
        int mid = lower + (upper - lower) / 2;
        long long probe;
        if (like_cell_id(pg, mid, &probe)) return 1;
        if (probe == v) lower = mid + 1;
        else { upper = mid; next_value = probe; }
      }
      have_next = lower < last;
      unsigned run = (unsigned)(lower - i);
      if (ids[j] == v) {
        if (run > (unsigned)-1 - counts[j]) return 1;
        counts[j] += run;
      }
      i = lower;
    }
    c->ix = (u16)(last - 1);
    int rc = sqlite3BtreeNext(c, 0);
    if (rc == SQLITE_DONE) return 0;
    if (rc != SQLITE_OK) return -1;
  }
}

static void check_tx(struct dbx *h) {
  if (h->in_tx && sqlite3_get_autocommit(h->db)) {
    h->in_tx = 0;
    h->broken = 1;
  }
}

/* 与列默认值同格式：strftime('%Y-%m-%dT%H:%M:%fZ','now') → YYYY-MM-DDTHH:MM:SS.SSSZ */
static int format_now(char *out) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  struct tm tmv;
  gmtime_r(&ts.tv_sec, &tmv);
  int n = snprintf(out, 32, "%04d-%02d-%02dT%02d:%02d:%02d.%03ldZ", tmv.tm_year + 1900,
                   tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec,
                   ts.tv_nsec / 1000000L);
  return n;
}

int dbx_insert_post(dbx *h, long long uid, const char *body, int len, long long *id, char *created,
                    int *clen) {
  *clen = format_now(created);
  if (*clen <= 0 || *clen > 31) return -1;
  sqlite3_bind_int64(h->st_post, 1, uid);
  sqlite3_bind_text(h->st_post, 2, body, len, SQLITE_STATIC);
  sqlite3_bind_text(h->st_post, 3, created, *clen, SQLITE_STATIC);
  int rc = sqlite3_step(h->st_post);
  if (rc != SQLITE_DONE) {
    sqlite3_reset(h->st_post);
    sqlite3_clear_bindings(h->st_post);
    check_tx(h);
    return -1;
  }
  *id = sqlite3_last_insert_rowid(h->db);
  sqlite3_reset(h->st_post);
  sqlite3_clear_bindings(h->st_post);
  return 0;
}

int dbx_insert_like(dbx *h, long long uid, long long pid) {
  sqlite3_bind_int64(h->st_like, 1, uid);
  sqlite3_bind_int64(h->st_like, 2, pid);
  int rc = step_reset(h->st_like);
  if (rc != SQLITE_DONE) {
    check_tx(h);
    return -1;
  }
  return sqlite3_changes(h->db) > 0;
}
