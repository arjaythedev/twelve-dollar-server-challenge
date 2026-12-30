// The C half of the server: plumbing only. No HTTP, JSON, auth, routing or scheduling here.
//
//   1. io_uring set-up and entry on raw system calls. Blood fills the submission entries and
//      reads the completion entries itself; this file publishes the ring indices.
//   2. SQLite (the unmodified amalgamation, included below so its B-tree cursor functions are
//      reachable) and three connections, each used by exactly one thread:
//        reader        the event loop; never writes to the disk
//        writer        every INSERT and COMMIT, one transaction per batch the loop hands over
//        checkpointer  passive checkpoints at the lowest priority
//   3. A pass-through VFS that joins one commit's WAL frames into one write.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <linux/io_uring.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "sqlite3.c"

#define LOAD(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define STORE(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)

#ifndef IORING_SETUP_NO_SQARRAY
#define IORING_SETUP_NO_SQARRAY (1U << 16)
#endif

// ================================================================== io_uring

#define MAX_RINGS 16
#define BUF_GROUP 0

struct ring {
  int fd;
  unsigned *sq_head, *sq_tail, *sq_flags, sq_mask, sq_entries;
  unsigned *cq_head, *cq_tail, cq_mask;
  unsigned tail;       // our copy of the SQ tail, published by ring_enter
  unsigned published;  // tail as the kernel last saw it
  struct io_uring_sqe *sqes;
  struct io_uring_cqe *cqes;
  uint8_t *bufs;
  unsigned nbufs, bufsize;
  struct io_uring_buf_ring *br;  // NULL: the kernel refused it, PROVIDE_BUFFERS instead
  uint16_t br_tail;
};
static struct ring rings[MAX_RINGS];

static int sys_enter(int fd, unsigned submit, unsigned min, unsigned flags, void *arg, size_t sz) {
  long rc = syscall(__NR_io_uring_enter, fd, submit, min, flags, arg, sz);
  return rc < 0 ? -errno : (int)rc;
}
static int sys_register(int fd, unsigned op, void *arg, unsigned n) {
  long rc = syscall(__NR_io_uring_register, fd, op, arg, n);
  return rc < 0 ? -errno : (int)rc;
}

// How many sockets one ring's fixed-file table can hold: the kernel caps it at RLIMIT_NOFILE.
uint32_t tds_table_size(void) {
  struct rlimit rl;
  if (getrlimit(RLIMIT_NOFILE, &rl) != 0) return 0;
  if (rl.rlim_cur < rl.rlim_max) {
    struct rlimit up = {rl.rlim_max, rl.rlim_max};
    if (setrlimit(RLIMIT_NOFILE, &up) == 0) rl = up;
  }
  rlim_t n = rl.rlim_cur > 65535 ? 65535 : rl.rlim_cur;
  return (uint32_t)n;
}

static int enter_ring(struct ring *r, unsigned min, unsigned timeout_us, unsigned flags) {
  STORE(r->sq_tail, r->tail);
  unsigned submit = r->tail - r->published;
  // Sends complete as they are submitted. They are not what a wait is for.
  if (timeout_us) min += submit + (LOAD(r->cq_tail) - *r->cq_head);
  int rc;
  if (timeout_us) {
    struct __kernel_timespec ts = {.tv_sec = timeout_us / 1000000, .tv_nsec = (long long)(timeout_us % 1000000) * 1000};
    struct io_uring_getevents_arg arg = {.ts = (uint64_t)(uintptr_t)&ts};
    rc = sys_enter(r->fd, submit, min, flags | IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG, &arg, sizeof arg);
  } else {
    rc = sys_enter(r->fd, submit, min, flags, NULL, 0);
  }
  r->published = LOAD(r->sq_head);
  return rc;
}

// Submits what is queued on ring i. With timeout_us it also waits for `min` completions or
// until the timeout; with `harvest` it runs the ring's deferred work without waiting.
int32_t tds_enter(uint32_t i, uint32_t min, uint32_t timeout_us, uint32_t harvest) {
  struct ring *r = &rings[i];
  if (!timeout_us && r->tail == r->published) {
    if (!harvest || !(LOAD(r->sq_flags) & (IORING_SQ_TASKRUN | IORING_SQ_CQ_OVERFLOW))) return 0;
  }
  int rc = enter_ring(r, min, timeout_us, harvest ? IORING_ENTER_GETEVENTS : 0);
  // Since Linux 6.13 one entry runs only about 20 pieces of deferred work and raises the flag
  // again if there are more. Take them all in now, within reason: what stays in the kernel
  // waits without the loop knowing.
  for (int k = 0; harvest && k < 256 && LOAD(r->sq_flags) & IORING_SQ_TASKRUN; k++)
    enter_ring(r, 0, 0, IORING_ENTER_GETEVENTS);
  return rc;
}

// The address of a zeroed submission entry on ring i. When the queue is full it is submitted.
uint64_t tds_sqe(uint32_t i) {
  struct ring *r = &rings[i];
  for (int k = 0; r->tail - LOAD(r->sq_head) >= r->sq_entries; k++) {
    int rc = enter_ring(r, 0, 0, k ? IORING_ENTER_GETEVENTS : 0);
    if (k > 1000) {
      fprintf(stderr, "io_uring: ring %u takes no submissions: %s\n", i, strerror(rc < 0 ? -rc : 0));
      abort();
    }
  }
  struct io_uring_sqe *s = &r->sqes[r->tail++ & r->sq_mask];
  memset(s, 0, sizeof *s);
  return (uint64_t)(uintptr_t)s;
}

uint32_t tds_cq_ready(uint32_t i) { return LOAD(rings[i].cq_tail) - *rings[i].cq_head; }
void tds_cq_advance(uint32_t i, uint32_t n) { STORE(rings[i].cq_head, *rings[i].cq_head + n); }

// Gives receive buffer `bid` back to the kernel.
void tds_buf_return(uint32_t i, uint32_t bid) {
  struct ring *r = &rings[i];
  uint8_t *at = r->bufs + (size_t)bid * r->bufsize;
  if (r->br) {
    struct io_uring_buf *b = &r->br->bufs[r->br_tail++ & (r->nbufs - 1)];
    b->addr = (uint64_t)(uintptr_t)at;
    b->len = r->bufsize;
    b->bid = (uint16_t)bid;
    return;
  }
  struct io_uring_sqe *s = (struct io_uring_sqe *)(uintptr_t)tds_sqe(i);
  s->opcode = IORING_OP_PROVIDE_BUFFERS;
  s->flags = IOSQE_CQE_SKIP_SUCCESS;
  s->fd = 1;
  s->addr = (uint64_t)(uintptr_t)at;
  s->len = r->bufsize;
  s->off = bid;
  s->buf_group = BUF_GROUP;
}
void tds_buf_publish(uint32_t i) {
  struct ring *r = &rings[i];
  if (r->br) STORE(&r->br->tail, r->br_tail);
}

struct tds_ring_info { uint64_t cqes, bufs; uint32_t cq_mask, ring_fd; };

int32_t tds_ring_open(uint32_t i, uint32_t sq, uint32_t cq, uint32_t table, uint32_t nbufs, uint32_t bufsize,
                      struct tds_ring_info *out) {
  struct ring *r = &rings[i];
  memset(r, 0, sizeof *r);
  struct io_uring_params p;
  unsigned base = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_TASKRUN_FLAG |
                  IORING_SETUP_CQSIZE | IORING_SETUP_SUBMIT_ALL | IORING_SETUP_CLAMP;
  int fd = -1;
  for (int plain = 0; plain < 2 && fd < 0; plain++) {
    memset(&p, 0, sizeof p);
    p.flags = base | (plain ? 0 : IORING_SETUP_NO_SQARRAY);
    p.cq_entries = cq;
    fd = (int)syscall(__NR_io_uring_setup, sq, &p);
    if (fd < 0 && errno != EINVAL) return -errno;
  }
  if (fd < 0) return -errno;
  size_t sq_sz = p.sq_off.array + p.sq_entries * sizeof(unsigned);
  size_t cq_sz = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe);
  size_t sz = sq_sz > cq_sz ? sq_sz : cq_sz;
  uint8_t *m = mmap(0, sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQ_RING);
  void *e = mmap(0, p.sq_entries * sizeof(struct io_uring_sqe), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd,
                 IORING_OFF_SQES);
  if (m == MAP_FAILED || e == MAP_FAILED) return -errno;
  r->fd = fd;
  r->sq_head = (unsigned *)(m + p.sq_off.head);
  r->sq_tail = (unsigned *)(m + p.sq_off.tail);
  r->sq_flags = (unsigned *)(m + p.sq_off.flags);
  r->sq_mask = *(unsigned *)(m + p.sq_off.ring_mask);
  r->sq_entries = p.sq_entries;
  r->cq_head = (unsigned *)(m + p.cq_off.head);
  r->cq_tail = (unsigned *)(m + p.cq_off.tail);
  r->cq_mask = *(unsigned *)(m + p.cq_off.ring_mask);
  r->sqes = e;
  r->cqes = (struct io_uring_cqe *)(m + p.cq_off.cqes);
  if (!(p.flags & IORING_SETUP_NO_SQARRAY)) {
    unsigned *a = (unsigned *)(m + p.sq_off.array);
    for (unsigned k = 0; k < p.sq_entries; k++) a[k] = k;
  }

  struct io_uring_rsrc_register rr = {.nr = table, .flags = IORING_RSRC_REGISTER_SPARSE};
  int rc = sys_register(fd, IORING_REGISTER_FILES2, &rr, sizeof rr);
  if (rc < 0) return rc;

  r->nbufs = nbufs;
  r->bufsize = bufsize;
  r->bufs = mmap(0, (size_t)nbufs * bufsize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  void *br = mmap(0, nbufs * sizeof(struct io_uring_buf), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (r->bufs == MAP_FAILED || br == MAP_FAILED) return -ENOMEM;
  struct io_uring_buf_reg reg = {.ring_addr = (uint64_t)(uintptr_t)br, .ring_entries = nbufs, .bgid = BUF_GROUP};
  int ok = sys_register(fd, IORING_REGISTER_PBUF_RING, &reg, 1);
  if (ok == -EINVAL) {
    // Ubuntu's 6.8.0-136 and later check the reserved words the wrong way round:
    // https://bugs.launchpad.net/ubuntu/+source/linux/+bug/2162843
    reg.resv[0] = 1;
    ok = sys_register(fd, IORING_REGISTER_PBUF_RING, &reg, 1);
    reg.resv[0] = 0;
  }
  if (ok == 0 && !getenv("TDS_NO_PBUF_RING")) {
    r->br = br;
  } else {
    sys_register(fd, IORING_UNREGISTER_PBUF_RING, &reg, 1);
    munmap(br, nbufs * sizeof(struct io_uring_buf));
  }
  for (unsigned b = 0; b < nbufs; b++) tds_buf_return(i, b);
  tds_buf_publish(i);
  rc = enter_ring(r, 0, 0, 0);
  if (rc < 0) return rc;
  *out = (struct tds_ring_info){(uint64_t)(uintptr_t)r->cqes, (uint64_t)(uintptr_t)r->bufs, r->cq_mask, (uint32_t)fd};
  return 0;
}

int32_t tds_listen(const char *host, int32_t port, int32_t shared) {
  int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return -errno;
  int one = 1, zero = 0, err = 0;
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  if (shared) setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
  setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
  // Accepted sockets inherit these: answers leave at once, and the acknowledgement of a
  // request travels with its answer instead of in a packet of its own.
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  setsockopt(fd, IPPROTO_TCP, TCP_DEFER_ACCEPT, &one, sizeof one);
  if (inet_pton(AF_INET, host, &a.sin_addr) != 1) err = EINVAL;
  else if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 65535) < 0) err = errno;
  setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &zero, sizeof zero);
  if (err) { close(fd); return -err; }
  return fd;
}

// ================================================================== memory, time

// Zeroed memory that costs nothing until it is touched. It is never freed.
uint64_t tds_map(uint64_t n) {
  void *p = mmap(0, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (p == MAP_FAILED) {
    fprintf(stderr, "cannot map %llu bytes\n", (unsigned long long)n);
    abort();
  }
  return (uint64_t)(uintptr_t)p;
}
void tds_copy(uint64_t dst, uint64_t src, uint64_t n) { memcpy((void *)(uintptr_t)dst, (void *)(uintptr_t)src, n); }
void tds_copy_out(uint8_t *dst, uint64_t src, uint64_t n) { memcpy(dst, (void *)(uintptr_t)src, n); }
void tds_copy_in(uint64_t dst, const uint8_t *src, uint64_t n) { memcpy((void *)(uintptr_t)dst, src, n); }

int64_t tds_now_us(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}
int64_t tds_unix_s(void) {
  struct timespec t;
  clock_gettime(CLOCK_REALTIME_COARSE, &t);
  return t.tv_sec;
}

// Keeps the program's code in RAM: with no swap, the kernel's first victims near the memory
// limit are clean file pages, and this program's own code is among them.
uint64_t tds_lock_code(void) {
  FILE *f = fopen("/proc/self/maps", "re");
  if (!f) return 0;
  char line[512];
  uint64_t locked = 0;
  while (fgets(line, sizeof line, f)) {
    unsigned long lo, hi;
    char perm[8], path[256] = "";
    if (sscanf(line, "%lx-%lx %7s %*s %*s %*s %255s", &lo, &hi, perm, path) < 4) continue;
    if (path[0] == '/' && perm[1] == '-' && mlock((void *)lo, hi - lo) == 0) locked += hi - lo;
  }
  fclose(f);
  return locked;
}

// ================================================================== VFS

// Wraps SQLite's own "unix-excl": this process owns the file, so the WAL index lives on the
// heap and a transaction takes no file lock. Everything is passed through except that
//   - the writer's WAL frames are collected and written with one pwrite per commit, before
//     the write of the commit frame returns to SQLite;
//   - the page numbers the reader reads and the checkpointer writes are noted, so that pages
//     only the checkpointer touched can leave the page cache.
enum { ROLE_READER, ROLE_WRITER, ROLE_CKPT };
#define WBUF (120 * 1024)  // unixWrite masks a length to 17 bits: 128 KB would write nothing
#define HOT_BITS (1u << 20)  // pages tracked: a 4 GB database at 4 KB

struct tfile {
  sqlite3_file base;
  int role, wal;
  sqlite3_int64 at;   // file offset of wbuf[0]
  sqlite3_int64 end;  // where the furthest write since the log's last restart ended
  int n, commit;     // bytes collected; whether the open frame is a commit frame
  uint8_t *wbuf;
  // the real file follows
};
#define REAL(f) ((sqlite3_file *)((struct tfile *)(f) + 1))

static sqlite3_vfs *real_vfs;
static sqlite3_vfs role_vfs[3];
static uint8_t page_read[2][HOT_BITS / 8], page_written[HOT_BITS / 8];
static int hot_gen;

static void mark(uint8_t *map, sqlite3_int64 off) {
  uint64_t p = (uint64_t)off >> 12;
  if (p < HOT_BITS) __atomic_fetch_or(&map[p >> 3], (uint8_t)(1u << (p & 7)), __ATOMIC_RELAXED);
}

static int wflush(struct tfile *t) {
  if (!t->n) return SQLITE_OK;
  int n = t->n;
  t->n = 0;
  return REAL(t)->pMethods->xWrite(REAL(t), t->wbuf, n, t->at);
}
static int v_close(sqlite3_file *f) {
  struct tfile *t = (struct tfile *)f;
  int rc = wflush(t), rc2 = REAL(f)->pMethods->xClose(REAL(f));
  free(t->wbuf);
  t->wbuf = NULL;
  return rc ? rc : rc2;
}
static int v_read(sqlite3_file *f, void *p, int n, sqlite3_int64 off) {
  struct tfile *t = (struct tfile *)f;
  int rc = wflush(t);
  if (rc) return rc;
  if (t->role == ROLE_READER && !t->wal) {
    uint8_t *map = page_read[__atomic_load_n(&hot_gen, __ATOMIC_RELAXED) & 1];
    uint64_t pg = (uint64_t)off >> 12;
    if (pg < HOT_BITS && !(__atomic_load_n(&map[pg >> 3], __ATOMIC_RELAXED) >> (pg & 7) & 1)) mark(map, off);
  }
  return REAL(f)->pMethods->xRead(REAL(f), p, n, off);
}
static int v_write(sqlite3_file *f, const void *p, int n, sqlite3_int64 off) {
  struct tfile *t = (struct tfile *)f;
  if (!t->wbuf) {
    if (t->role == ROLE_CKPT && !t->wal) mark(page_written, off);
    return REAL(f)->pMethods->xWrite(REAL(f), p, n, off);
  }
  // Only new ground is collected. SQLite also goes back over frames it has already written (a
  // page changed again after a cache spill, and then the headers after it, which can come
  // after the commit frame), and those writes have nothing behind them to flush a buffer.
  if (off == 0) t->end = 0;
  int again = off < t->end;
  if (off + n > t->end) t->end = off + n;
  if (t->n && (again || off != t->at + t->n || t->n + n > WBUF)) {
    int rc = wflush(t);
    if (rc) return rc;
  }
  if (again || n > WBUF) return REAL(f)->pMethods->xWrite(REAL(f), p, n, off);
  if (!t->n) t->at = off;
  memcpy(t->wbuf + t->n, p, (size_t)n);
  t->n += n;
  // A frame is a 24-byte header, then its page. Bytes 4..8 of the header are the database
  // size on a commit frame and zero on any other.
  if (n == WAL_FRAME_HDRSIZE) {
    t->commit = sqlite3Get4byte((const u8 *)p + 4) != 0;
    return SQLITE_OK;
  }
  if (off != 0 && !t->commit) return SQLITE_OK;
  t->commit = 0;
  return wflush(t);
}
static int v_truncate(sqlite3_file *f, sqlite3_int64 n) {
  int rc = wflush((struct tfile *)f);
  return rc ? rc : REAL(f)->pMethods->xTruncate(REAL(f), n);
}
static int v_sync(sqlite3_file *f, int fl) {
  int rc = wflush((struct tfile *)f);
  return rc ? rc : REAL(f)->pMethods->xSync(REAL(f), fl);
}
static int v_size(sqlite3_file *f, sqlite3_int64 *n) {
  int rc = wflush((struct tfile *)f);
  return rc ? rc : REAL(f)->pMethods->xFileSize(REAL(f), n);
}
static int v_lock(sqlite3_file *f, int l) { return REAL(f)->pMethods->xLock(REAL(f), l); }
static int v_unlock(sqlite3_file *f, int l) { return REAL(f)->pMethods->xUnlock(REAL(f), l); }
static int v_reserved(sqlite3_file *f, int *o) { return REAL(f)->pMethods->xCheckReservedLock(REAL(f), o); }
static int v_control(sqlite3_file *f, int op, void *a) { return REAL(f)->pMethods->xFileControl(REAL(f), op, a); }
static int v_sector(sqlite3_file *f) { return REAL(f)->pMethods->xSectorSize(REAL(f)); }
static int v_traits(sqlite3_file *f) { return REAL(f)->pMethods->xDeviceCharacteristics(REAL(f)); }
static int v_shm_map(sqlite3_file *f, int p, int n, int x, void volatile **o) {
  return REAL(f)->pMethods->xShmMap(REAL(f), p, n, x, o);
}
static int v_shm_lock(sqlite3_file *f, int o, int n, int fl) { return REAL(f)->pMethods->xShmLock(REAL(f), o, n, fl); }
static void v_shm_barrier(sqlite3_file *f) { REAL(f)->pMethods->xShmBarrier(REAL(f)); }
static int v_shm_unmap(sqlite3_file *f, int d) { return REAL(f)->pMethods->xShmUnmap(REAL(f), d); }

static const sqlite3_io_methods methods = {
    2,        v_close,    v_read,    v_write,   v_truncate, v_sync,     v_size,        v_lock,      v_unlock,
    v_reserved, v_control, v_sector, v_traits,  v_shm_map,  v_shm_lock, v_shm_barrier, v_shm_unmap, 0, 0};

static int v_open(sqlite3_vfs *v, const char *name, sqlite3_file *f, int flags, int *out) {
  struct tfile *t = (struct tfile *)f;
  memset(t, 0, sizeof *t);
  int rc = real_vfs->xOpen(real_vfs, name, REAL(f), flags, out);
  if (rc != SQLITE_OK) return rc;
  t->base.pMethods = &methods;
  t->role = (int)(v - role_vfs);
  t->wal = (flags & SQLITE_OPEN_WAL) != 0;
  if (t->wal && t->role == ROLE_WRITER) t->wbuf = malloc(WBUF);  // without it, writes just pass through
  return SQLITE_OK;
}

static int vfs_init(void) {
  static const char *names[3] = {"tds-reader", "tds-writer", "tds-ckpt"};
  int rc = sqlite3_initialize();
  if (rc) return rc;
  real_vfs = sqlite3_vfs_find("unix-excl");
  if (!real_vfs) return SQLITE_ERROR;
  for (int i = 0; i < 3; i++) {
    role_vfs[i] = *real_vfs;
    role_vfs[i].pNext = NULL;
    role_vfs[i].zName = names[i];
    role_vfs[i].szOsFile = (int)sizeof(struct tfile) + real_vfs->szOsFile;
    role_vfs[i].xOpen = v_open;
    if ((rc = sqlite3_vfs_register(&role_vfs[i], 0))) return rc;
  }
  return SQLITE_OK;
}

// ================================================================== SQLite: the reader

static char *db_path, *wal_path;
static sqlite3 *reader;
static sqlite3_stmt *rd_begin, *rd_commit, *rd_one;
static unsigned rd_schema;

static sqlite3 *open_db(int role, int cache_kb) {
  sqlite3 *db = NULL;
  char sql[256];
  snprintf(sql, sizeof sql,
           "PRAGMA cache_size=-%d; PRAGMA mmap_size=0; PRAGMA temp_store=MEMORY; PRAGMA journal_mode=WAL;"
           "PRAGMA synchronous=NORMAL; PRAGMA wal_autocheckpoint=0; SELECT count(*) FROM sqlite_schema;",
           cache_kb);
  char *err = NULL;
  if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READWRITE, role_vfs[role].zName) != SQLITE_OK ||
      sqlite3_exec(db, sql, 0, 0, &err) != SQLITE_OK) {
    fprintf(stderr, "sqlite: %s\n", err ? err : db ? sqlite3_errmsg(db) : "cannot open");
    sqlite3_close(db);
    return NULL;
  }
  sqlite3_busy_timeout(db, 1000);
  return db;
}
static sqlite3_stmt *prep(sqlite3 *db, const char *sql) {
  sqlite3_stmt *s = NULL;
  if (sqlite3_prepare_v3(db, sql, -1, SQLITE_PREPARE_PERSISTENT, &s, NULL) != SQLITE_OK)
    fprintf(stderr, "sqlite: %s: %s\n", sqlite3_errmsg(db), sql);
  return s;
}
static int run(sqlite3_stmt *s) {
  int rc = sqlite3_step(s);
  sqlite3_reset(s);
  return rc;
}

int32_t tds_reader_open(const char *path, int32_t cache_kb) {
  db_path = strdup(path);
  if (!db_path || asprintf(&wal_path, "%s-wal", path) < 0) return SQLITE_NOMEM;
  int rc = vfs_init();
  if (rc) return rc;
  reader = open_db(ROLE_READER, cache_kb);
  if (!reader) return SQLITE_CANTOPEN;
  rd_begin = prep(reader, "BEGIN");
  rd_commit = prep(reader, "COMMIT");
  rd_one = prep(reader, "SELECT 1");
  return rd_begin && rd_commit && rd_one ? 0 : SQLITE_ERROR;
}

// The root page of a table or index if its definition is the one the read plans expect.
int32_t tds_root(const char *name, const char *expect) {
  int root = 0;
  sqlite3_stmt *s = prep(reader, "SELECT rootpage, sql FROM sqlite_schema WHERE name = ?");
  if (!s) return 0;
  sqlite3_bind_text(s, 1, name, -1, SQLITE_STATIC);
  if (sqlite3_step(s) == SQLITE_ROW) {
    const char *a = (const char *)sqlite3_column_text(s, 1), *b = expect;
    while (a && *a) {  // compare without white space
      while (*a == ' ' || *a == '\n' || *a == '\t' || *a == '\r') a++;
      while (*b == ' ') b++;
      if (!*a || *a != *b) break;
      a++, b++;
    }
    while (*b == ' ') b++;
    if (a && !*a && !*b) root = sqlite3_column_int(s, 0);
  }
  sqlite3_finalize(s);
  return root;
}

int32_t tds_health(void) { return run(rd_one) == SQLITE_ROW; }

static Btree *rd_bt(void) { return reader->aDb[0].pBt; }

// Opens a read transaction, which is one snapshot of the database. Fails with SQLITE_SCHEMA
// if the schema is not the one the roots were read from.
int32_t tds_read_begin(void) {
  if (run(rd_begin) != SQLITE_DONE) return SQLITE_ERROR;
  int rc = sqlite3BtreeBeginTrans(rd_bt(), 0, NULL);
  if (rc == SQLITE_OK) {
    u32 cookie = 0;
    sqlite3BtreeGetMeta(rd_bt(), BTREE_SCHEMA_VERSION, &cookie);
    if (!rd_schema) rd_schema = cookie;
    if (cookie != rd_schema) rc = SQLITE_SCHEMA;
  }
  if (rc) run(rd_commit);
  return rc;
}
int32_t tds_read_end(void) { return run(rd_commit) == SQLITE_DONE ? 0 : SQLITE_ERROR; }

struct cur {
  BtCursor *c;
  KeyInfo *ki;
  UnpackedRecord *key;
  int root, open;
};

// A cursor object, opened once per read transaction. nkey is the index's key columns, 0 for
// a table.
uint64_t tds_cursor_new(int32_t root, int32_t nkey) {
  struct cur *k = calloc(1, sizeof *k);
  if (!k || !(k->c = aligned_alloc(64, (sqlite3BtreeCursorSize() + 63) & ~63))) return 0;
  k->root = root;
  if (nkey) {
    k->ki = sqlite3KeyInfoAlloc(reader, nkey, 1);
    if (!k->ki || !(k->key = sqlite3VdbeAllocUnpackedRecord(k->ki))) return 0;
    k->key->nField = 1;
    k->key->default_rc = 1;  // stop before the first entry with an equal key
    memset(k->key->aMem, 0, sizeof(Mem) * (size_t)(nkey + 1));
    k->key->aMem[0].db = reader;
    k->key->aMem[0].flags = MEM_Null;
  }
  return (uint64_t)(uintptr_t)k;
}
#define CUR(h) ((struct cur *)(uintptr_t)(h))
int32_t tds_cursor_open(uint64_t h) {
  struct cur *k = CUR(h);
  sqlite3BtreeCursorZero(k->c);
  int rc = sqlite3BtreeCursor(rd_bt(), (Pgno)k->root, 0, k->ki, k->c);
  k->open = rc == SQLITE_OK;
  return rc;
}
void tds_cursor_close(uint64_t h) {
  if (CUR(h)->open) sqlite3BtreeCloseCursor(CUR(h)->c);
  CUR(h)->open = 0;
}

// Every step returns 0 on an entry, 1 past the end (or, for tds_seek, no such row) and 2 on
// an error.
static int step_rc(int rc) { return rc == SQLITE_OK ? 0 : rc == SQLITE_DONE ? 1 : 2; }
int32_t tds_first(uint64_t h) {
  int empty = 0, rc = sqlite3BtreeFirst(CUR(h)->c, &empty);
  return rc ? 2 : empty ? 1 : 0;
}
int32_t tds_last(uint64_t h) {
  int empty = 0, rc = sqlite3BtreeLast(CUR(h)->c, &empty);
  return rc ? 2 : empty ? 1 : 0;
}
int32_t tds_next(uint64_t h) { return step_rc(sqlite3BtreeNext(CUR(h)->c, 0)); }
int32_t tds_prev(uint64_t h) { return step_rc(sqlite3BtreePrevious(CUR(h)->c, 0)); }
int32_t tds_seek(uint64_t h, int64_t rowid) {
  int at = 0, rc = sqlite3BtreeTableMoveto(CUR(h)->c, rowid, 0, &at);
  return rc ? 2 : at ? 1 : 0;
}
// The first entry whose first key column is at least `key`.
int32_t tds_seek_ge(uint64_t h, int64_t key) {
  struct cur *k = CUR(h);
  int at = 0;
  sqlite3VdbeMemSetInt64(&k->key->aMem[0], key);
  int rc = sqlite3BtreeIndexMoveto(k->c, k->key, &at);
  if (rc) return 2;
  if (at >= 0 && !sqlite3BtreeEof(k->c)) return 0;
  return at < 0 ? step_rc(sqlite3BtreeNext(k->c, 0)) : 1;
}
int64_t tds_rowid(uint64_t h) { return sqlite3BtreeIntegerKey(CUR(h)->c); }

// The record under the cursor. Usually SQLite's own page memory; a record that spills onto
// overflow pages is put together in `scratch`. Returns 0 on an error.
uint64_t tds_record(uint64_t h, uint64_t scratch, uint32_t scratch_len, uint32_t *len) {
  BtCursor *c = CUR(h)->c;
  u32 here = 0;
  *len = sqlite3BtreePayloadSize(c);
  const void *p = sqlite3BtreePayloadFetch(c, &here);
  if (here >= *len) return (uint64_t)(uintptr_t)p;
  if (*len > scratch_len || sqlite3BtreePayload(c, 0, *len, (void *)(uintptr_t)scratch)) return 0;
  return scratch;
}

// ================================================================== SQLite: the writer

// One write the loop has authenticated and validated. Text is at `text`: the body.
struct op {
  uint64_t text;
  int64_t user, post;  // post: the liked post, or the new post's id on return
  uint32_t text_len, name_len;
  uint32_t kind, result;
  uint8_t created[24];
  uint32_t conn, close;  // the loop's own
};
enum { OP_LIKE = 1, OP_CREATE = 2 };
enum { R_FAILED = 0, R_NEW = 1, R_ALREADY = 2, R_MISSING = 3 };

static struct {
  sqlite3 *db;
  sqlite3_stmt *begin, *commit, *rollback, *like, *exists, *create;
  struct op *ops;
  uint32_t n;
  uint32_t state;  // 0 idle, 1 handed over, 2 finished
  int efd;
  uint32_t restart_frames;
  sqlite3_int64 kicked;
  int wal_fd;
  uint64_t commits, restarts;
} wr;
static uint32_t ck_poke;

static void futex_wait(uint32_t *p, uint32_t v, int ms) {
  struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
  syscall(SYS_futex, p, FUTEX_WAIT_PRIVATE, v, ms ? &ts : NULL, NULL, 0);
}
static void futex_wake(uint32_t *p) { syscall(SYS_futex, p, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0); }

static void wal_state(sqlite3 *db, uint32_t *frames, uint32_t *done) {
  Wal *w = db->aDb[0].pBt->pBt->pPager->pWal;
  *frames = *done = 0;
  if (!w || !w->apWiData || !w->apWiData[0]) return;
  *frames = walIndexHdr(w)->mxFrame;
  *done = walCkptInfo(w)->nBackfill;
}

static uint32_t do_like(struct op *o) {
  sqlite3_bind_int64(wr.like, 1, o->user);
  sqlite3_bind_int64(wr.like, 2, o->post);
  if (run(wr.like) != SQLITE_DONE) return R_FAILED;
  if (sqlite3_changes(wr.db) == 1) return R_NEW;
  sqlite3_bind_int64(wr.exists, 1, o->post);
  int rc = run(wr.exists);
  return rc == SQLITE_ROW ? R_ALREADY : rc == SQLITE_DONE ? R_MISSING : R_FAILED;
}
static uint32_t do_create(struct op *o) {
  uint32_t r = R_FAILED;
  sqlite3_bind_int64(wr.create, 1, o->user);
  sqlite3_bind_text(wr.create, 2, (const char *)(uintptr_t)o->text, (int)o->text_len, SQLITE_STATIC);
  if (sqlite3_step(wr.create) == SQLITE_ROW) {
    const void *t = sqlite3_column_text(wr.create, 1);
    if (t && sqlite3_column_bytes(wr.create, 1) == (int)sizeof o->created) {
      o->post = sqlite3_column_int64(wr.create, 0);
      memcpy(o->created, t, sizeof o->created);
      if (sqlite3_step(wr.create) == SQLITE_DONE) r = R_NEW;
    }
  }
  sqlite3_reset(wr.create);
  return r;
}

static void wr_batch(void) {
  int ok = run(wr.begin) == SQLITE_DONE;
  for (uint32_t i = 0; i < wr.n; i++) {
    struct op *o = &wr.ops[i];
    // A disk or memory error can make SQLite roll the transaction back by itself; a write
    // after that would commit on its own, so nothing more is attempted.
    ok = ok && !sqlite3_get_autocommit(wr.db);
    o->result = !ok ? R_FAILED : o->kind == OP_LIKE ? do_like(o) : do_create(o);
  }
  if (ok && sqlite3_get_autocommit(wr.db)) ok = 0;
  if (ok) ok = run(wr.commit) == SQLITE_DONE;
  if (!ok) {
    fprintf(stderr, "write batch failed: %s\n", sqlite3_errmsg(wr.db));
    if (!sqlite3_get_autocommit(wr.db)) run(wr.rollback);
    for (uint32_t i = 0; i < wr.n; i++) wr.ops[i].result = R_FAILED;
  }
  wr.commits++;
}

// After the answers have been released: starts write-back of new WAL bytes so they never
// pile up as dirty memory, and wakes the checkpointer when it has fallen behind.
static void wr_tidy(void) {
  uint32_t frames, done;
  wal_state(wr.db, &frames, &done);
  sqlite3_int64 end = WAL_HDRSIZE + (sqlite3_int64)frames * (4096 + WAL_FRAME_HDRSIZE);
  if (end < wr.kicked) wr.kicked = 0, wr.restarts++;
  if (wr.wal_fd >= 0 && end - wr.kicked >= 2 << 20) {
    sync_file_range(wr.wal_fd, wr.kicked, end - wr.kicked, SYNC_FILE_RANGE_WRITE);
    wr.kicked = end;
  }
  if (frames - done >= 4000) {
    STORE(&ck_poke, 1);
    futex_wake(&ck_poke);
  }
}

static void *wr_main(void *arg) {
  (void)arg;
  for (;;) {
    for (uint32_t s; (s = LOAD(&wr.state)) != 1;) futex_wait(&wr.state, s, 0);
    wr_batch();
    STORE(&wr.state, 2);
    uint64_t one = 1;
    if (write(wr.efd, &one, sizeof one) < 0) {}
    wr_tidy();
  }
  return NULL;
}

// SQLite starts the log over by itself when a transaction begins with every frame
// checkpointed and no snapshot that needs one. That never happens under steady writes, so
// once the log is long the loop holds its next batch until this says 2. Only valid while the
// writer is idle.
//   0  the log is short, or the checkpointer still has much to do: carry on
//   1  long, and all but a few frames are checkpointed: worth waiting for the rest
//   2  long, and all of it is checkpointed: close the snapshot and write
int32_t tds_log_state(void) {
  uint32_t frames, done;
  wal_state(reader, &frames, &done);
  if (frames < wr.restart_frames) return 0;
  if (done >= frames) return 2;
  STORE(&ck_poke, 1);
  futex_wake(&ck_poke);
  return frames - done < 1500;
}

// Hands a batch to the writer thread, which must be idle.
void tds_write_start(uint64_t ops, uint32_t n) {
  wr.ops = (struct op *)(uintptr_t)ops;
  wr.n = n;
  STORE(&wr.state, 1);
  futex_wake(&wr.state);
}
// True once, when the batch has been committed (or has failed) and its results can be read.
int32_t tds_write_done(void) {
  if (LOAD(&wr.state) != 2) return 0;
  STORE(&wr.state, 0);
  return 1;
}

// ================================================================== SQLite: checkpoints

// Drops from the page cache the pages this pass wrote to the database file and the loop has
// not read lately. Only this server's own database file is touched.
static void drop_cold(int fd) {
  int gen = __atomic_fetch_add(&hot_gen, 1, __ATOMIC_RELAXED);
  uint8_t *cur = page_read[gen & 1], *old = page_read[(gen + 1) & 1];
  for (uint32_t i = 0; i < HOT_BITS / 8; i += 8) {
    uint64_t w, a, b;
    memcpy(&w, page_written + i, 8);
    memcpy(&a, cur + i, 8);
    memcpy(&b, old + i, 8);
    if (w) memset(page_written + i, 0, 8);
    for (w &= ~(a | b); w; w &= w - 1)
      posix_fadvise(fd, ((off_t)i * 8 + __builtin_ctzll(w)) << 12, 4096, POSIX_FADV_DONTNEED);
  }
  // `old` becomes the current map: forget it, so a page stays hot for one to two passes.
  for (uint32_t i = 0; i < HOT_BITS / 8; i += 8) {
    uint64_t v;
    memcpy(&v, old + i, 8);
    if (v) memset(old + i, 0, 8);
  }
}

static void *ck_main(void *arg) {
  sqlite3 *db = arg;
  setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 19);
  int dfd = open(db_path, O_RDONLY | O_CLOEXEC), wfd = open(wal_path, O_RDONLY | O_CLOEXEC);
  uint32_t dropped = 0;
  for (;;) {
    futex_wait(&ck_poke, 0, 1000);
    STORE(&ck_poke, 0);
    uint32_t frames, done;
    wal_state(db, &frames, &done);
    if (done < dropped) dropped = 0;
    if (done >= frames) continue;
    int log = 0, ck = 0;
    if (sqlite3_wal_checkpoint_v2(db, NULL, SQLITE_CHECKPOINT_PASSIVE, &log, &ck) != SQLITE_OK || ck <= 0) continue;
    drop_cold(dfd);
    if ((uint32_t)ck > dropped) {
      off_t sz = 4096 + WAL_FRAME_HDRSIZE, from = WAL_HDRSIZE + dropped * sz;
      posix_fadvise(wfd, from, ((uint32_t)ck - dropped) * sz, POSIX_FADV_DONTNEED);
      dropped = (uint32_t)ck;
    }
  }
  return NULL;
}

// Reading a file normally updates its access time, which starts a file-system journal
// transaction and can wait behind the checkpointer's fsync. The loop must not wait there.
static void no_atime(void) {
  for (int fd = 3; fd < 256; fd++) {
    char link[32], path[4096];
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, path, sizeof path - 1);
    if (n <= 0) continue;
    path[n] = 0;
    if (strstr(path, "/") && (strcmp(path, db_path) == 0 || strcmp(path, wal_path) == 0)) {
      int fl = fcntl(fd, F_GETFL);
      if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NOATIME);
    }
  }
}

// Opens the writer and checkpointer connections and starts their threads. Returns the
// eventfd that is signalled when a batch finishes, or a negative number.
int32_t tds_writer_start(int32_t cache_kb, uint32_t restart_frames) {
  wr.db = open_db(ROLE_WRITER, cache_kb);
  sqlite3 *ck = open_db(ROLE_CKPT, 256);
  if (!wr.db || !ck) return -1;
  wr.restart_frames = restart_frames;
  sqlite3_exec(wr.db, "PRAGMA foreign_keys=ON", 0, 0, 0);
  wr.begin = prep(wr.db, "BEGIN IMMEDIATE");
  wr.commit = prep(wr.db, "COMMIT");
  wr.rollback = prep(wr.db, "ROLLBACK");
  wr.like = prep(wr.db, "INSERT INTO likes (user_id, post_id) SELECT ?1, id FROM posts WHERE id = ?2"
                        " ON CONFLICT (user_id, post_id) DO NOTHING");
  wr.exists = prep(wr.db, "SELECT 1 FROM posts WHERE id = ?");
  wr.create = prep(wr.db, "INSERT INTO posts (user_id, body) VALUES (?, ?) RETURNING id, created_at");
  if (!wr.begin || !wr.commit || !wr.rollback || !wr.like || !wr.exists || !wr.create) return -1;
  // Read the two indexes that inserts hit at random places into SQLite's own cache now.
  sqlite3_exec(wr.db, "SELECT count(*) FROM posts INDEXED BY posts_user_id_idx WHERE user_id > 0;"
                      "SELECT count(*) FROM likes INDEXED BY sqlite_autoindex_likes_1 WHERE user_id > 0", 0, 0, 0);
  int fd = open(db_path, O_RDONLY | O_CLOEXEC);
  if (fd >= 0) { posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED); close(fd); }
  // Every answer needs user names. Have them in the page cache before the first request.
  sqlite3_exec(ck, "SELECT sum(length(username)) FROM users NOT INDEXED", 0, 0, 0);
  wr.wal_fd = open(wal_path, O_RDWR | O_CLOEXEC);
  wr.efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (wr.efd < 0) return -1;
  no_atime();
  pthread_t t;
  pthread_attr_t a;
  pthread_attr_init(&a);
  pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
  pthread_attr_setstacksize(&a, 512 * 1024);
  if (pthread_create(&t, &a, wr_main, NULL) || pthread_create(&t, &a, ck_main, ck)) return -1;
  return wr.efd;
}
void tds_efd_clear(void) {
  uint64_t v;
  if (read(wr.efd, &v, sizeof v) < 0) {}
}
void tds_stats(uint64_t *out) {
  uint32_t f, d;
  wal_state(reader, &f, &d);
  out[0] = wr.commits; out[1] = wr.restarts; out[2] = f; out[3] = d;
}
