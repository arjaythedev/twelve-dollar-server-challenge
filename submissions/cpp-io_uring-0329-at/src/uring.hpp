#pragma once
// Raw io_uring wrapper: raw syscalls, single issuer + DEFER_TASKRUN on every ring,
// kernel-mapped provided-buffer rings, direct-descriptor accepts and split-phase submits.

#include <cerrno>
#include <cstring>

#include "arch.hpp"

#ifndef IORING_SETUP_NO_SQARRAY
#define IORING_SETUP_NO_SQARRAY (1U << 16)
#endif
#ifndef IORING_ENTER_REGISTERED_RING
#define IORING_ENTER_REGISTERED_RING (1U << 4)
#endif
#ifndef IORING_ENTER_EXT_ARG
#define IORING_ENTER_EXT_ARG (1U << 3)
#endif
#ifndef IORING_RSRC_REGISTER_SPARSE
#define IORING_RSRC_REGISTER_SPARSE (1U << 0)
#endif

namespace td {

struct ZeroTs { int64_t tv_sec = 0, tv_nsec = 0; };

class Ring {
 public:
  int fd = -1;
  unsigned enter_fd = 0;
  unsigned enter_flags = 0;
  unsigned sq_entries = 0, cq_entries = 0;
  unsigned nslots = 0;
  bool defer_taskrun = false;
  bool no_sqarray = false;

  unsigned *sq_head = nullptr, *sq_tail = nullptr, *sq_mask = nullptr, *sq_flags = nullptr,
           *sq_array = nullptr;
  unsigned *cq_head = nullptr, *cq_tail = nullptr, *cq_mask = nullptr, *cq_overflow = nullptr;
  struct io_uring_cqe* cqes = nullptr;
  struct io_uring_sqe* sqes = nullptr;
  unsigned sq_local = 0, sq_pushed = 0, sq_head_cached = 0;

  void* ring_mem = nullptr;
  size_t ring_mem_sz = 0;
  size_t sqes_mem_sz = 0;

  struct io_uring_buf_ring* br = nullptr;
  size_t br_mem_sz = 0;
  uint8_t* bufs = nullptr;
  size_t bufs_mem_sz = 0;
  uint16_t br_tail = 0;
  uint32_t br_entries = 0, br_mask = 0;
  uint32_t buf_size = 0;

  // Returns 0 on success, negative errno on failure.
  int init(unsigned sq_try, unsigned cq_try, unsigned nslots_in, unsigned nbufs, unsigned bufsz,
           bool use_defer, bool prefault_bufs) {
    struct io_uring_params p {};
    const unsigned base = IORING_SETUP_CQSIZE | IORING_SETUP_SUBMIT_ALL | IORING_SETUP_COOP_TASKRUN |
                          IORING_SETUP_TASKRUN_FLAG | IORING_SETUP_SINGLE_ISSUER;
    const unsigned defer_flag = use_defer ? IORING_SETUP_DEFER_TASKRUN : 0u;
    unsigned cq = cq_try;
    for (;;) {
      std::memset(&p, 0, sizeof p);
      p.cq_entries = cq;
      p.flags = base | defer_flag | IORING_SETUP_NO_SQARRAY;
      int r = static_cast<int>(::syscall(SYS_io_uring_setup, sq_try, &p));
      if (r == -EINVAL) {
        std::memset(&p, 0, sizeof p);
        p.cq_entries = cq;
        p.flags = base | defer_flag;
        r = static_cast<int>(::syscall(SYS_io_uring_setup, sq_try, &p));
      }
      if (r >= 0) { fd = r; break; }
      if (r == -ENOMEM) {
        cq >>= 1;
        if (cq < 2048) return r;
        if (sq_try > 512) sq_try >>= 1;
        continue;
      }
      return r;
    }
    if ((p.features & IORING_FEAT_SINGLE_MMAP) == 0 || (p.features & IORING_FEAT_EXT_ARG) == 0) {
      ::close(fd); fd = -1;
      return -EINVAL;
    }
    defer_taskrun = (p.flags & IORING_SETUP_DEFER_TASKRUN) != 0;
    no_sqarray = (p.flags & IORING_SETUP_NO_SQARRAY) != 0;
    sq_entries = p.sq_entries;
    cq_entries = p.cq_entries;
    enter_fd = static_cast<unsigned>(fd);
    enter_flags = 0;

    // Register our own ring fd so enters skip the per-call file refcount.
    {
      struct io_uring_rsrc_update upd {};
      upd.offset = 0xFFFFFFFFu;
      upd.data = static_cast<uint64_t>(fd);
      long rc = ::syscall(SYS_io_uring_register, fd, IORING_REGISTER_RING_FDS, &upd, 1);
      if (rc == 1) {
        enter_fd = upd.offset;
        enter_flags = IORING_ENTER_REGISTERED_RING;
      }
    }

    const size_t sq_sz = static_cast<size_t>(p.sq_off.array) + static_cast<size_t>(p.sq_entries) * 4;
    const size_t cq_sz = static_cast<size_t>(p.cq_off.cqes) + static_cast<size_t>(p.cq_entries) * 16;
    ring_mem_sz = sq_sz > cq_sz ? sq_sz : cq_sz;
    void* rm = ::mmap(nullptr, ring_mem_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd,
                      IORING_OFF_SQ_RING);
    if (rm == MAP_FAILED) { destroy(); return -ENOMEM; }
    ring_mem = rm;
    sqes_mem_sz = static_cast<size_t>(p.sq_entries) * 64;
    void* sm = ::mmap(nullptr, sqes_mem_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd,
                      IORING_OFF_SQES);
    if (sm == MAP_FAILED) { destroy(); return -ENOMEM; }
    sqes = static_cast<struct io_uring_sqe*>(sm);
    auto* rb = static_cast<uint8_t*>(ring_mem);
    sq_head = reinterpret_cast<unsigned*>(rb + p.sq_off.head);
    sq_tail = reinterpret_cast<unsigned*>(rb + p.sq_off.tail);
    sq_mask = reinterpret_cast<unsigned*>(rb + p.sq_off.ring_mask);
    sq_flags = reinterpret_cast<unsigned*>(rb + p.sq_off.flags);
    if (!no_sqarray) sq_array = reinterpret_cast<unsigned*>(rb + p.sq_off.array);
    cq_head = reinterpret_cast<unsigned*>(rb + p.cq_off.head);
    cq_tail = reinterpret_cast<unsigned*>(rb + p.cq_off.tail);
    cq_mask = reinterpret_cast<unsigned*>(rb + p.cq_off.ring_mask);
    cq_overflow = reinterpret_cast<unsigned*>(rb + p.cq_off.overflow);
    cqes = reinterpret_cast<struct io_uring_cqe*>(rb + p.cq_off.cqes);
    sq_local = sq_pushed = sq_head_cached = *sq_tail;
    if (!no_sqarray) {
      for (unsigned i = 0; i < sq_entries; i++) sq_array[i] = i;
    }

    // Sparse direct-descriptor table; shrink on EMFILE/ENOMEM until it fits.
    unsigned ns = nslots_in;
    for (;;) {
      struct io_uring_rsrc_register rr {};
      rr.nr = ns;
      rr.flags = IORING_RSRC_REGISTER_SPARSE;
      long rc = ::syscall(SYS_io_uring_register, fd, IORING_REGISTER_FILES2, &rr, sizeof(rr));
      if (rc == 0) break;
      if (ns <= 1024) { destroy(); return static_cast<int>(rc); }
      ns >>= 1;
    }
    nslots = ns;

    // Cap io-wq worker creation (we rely on non-blocking ops only).
    {
      unsigned vals[2] = {1, 1};
      ::syscall(SYS_io_uring_register, fd, IORING_REGISTER_IOWQ_MAX_WORKERS, vals, 2);
    }

    buf_size = bufsz;
    bufs_mem_sz = static_cast<size_t>(nbufs) * bufsz;
    void* bm = mmap_anon(bufs_mem_sz);
    if (!bm) { destroy(); return -ENOMEM; }
    bufs = static_cast<uint8_t*>(bm);
    if (prefault_bufs) prefault(bufs, bufs_mem_sz);
    if (!register_pbuf(nbufs, true)) { destroy(); return -ENOMEM; }
    br_entries = nbufs;
    br_mask = nbufs - 1;
    br_tail = 0;
    for (uint32_t i = 0; i < nbufs; i++) buf_add(static_cast<uint16_t>(i));
    buf_publish();
    return 0;
  }

  void destroy() {
    if (br) { ::munmap(br, br_mem_sz); br = nullptr; }
    if (bufs) { ::munmap(bufs, bufs_mem_sz); bufs = nullptr; }
    if (sqes) { ::munmap(sqes, sqes_mem_sz); sqes = nullptr; }
    if (ring_mem) { ::munmap(ring_mem, ring_mem_sz); ring_mem = nullptr; }
    if (fd >= 0) { ::close(fd); fd = -1; }
  }

  void buf_add(uint16_t bid) {
    auto& b = br->bufs[br_tail & br_mask];
    b.addr = reinterpret_cast<uint64_t>(bufs + static_cast<size_t>(bid) * buf_size);
    b.len = buf_size;
    b.bid = bid;
    br_tail++;
  }
  void buf_publish() {
    __atomic_store_n(&br->tail, br_tail, __ATOMIC_RELEASE);
  }
  bool buf_ring_valid() const { return br != nullptr; }

  inline unsigned cq_ready() const {
    return __atomic_load_n(cq_tail, __ATOMIC_ACQUIRE) - __atomic_load_n(cq_head, __ATOMIC_RELAXED);
  }
  inline bool has_taskrun() const {
    unsigned fl = __atomic_load_n(sq_flags, __ATOMIC_ACQUIRE);
    return (fl & (IORING_SQ_TASKRUN | IORING_SQ_CQ_OVERFLOW)) != 0;
  }
  inline unsigned sq_ready() const { return sq_local - sq_pushed; }

  struct io_uring_sqe* get_sqe() {
    if (sq_entries - (sq_local - sq_head_cached) < 1) {
      if (!ensure_sqes(1)) return nullptr;
    }
    const unsigned idx = sq_local & *sq_mask;
    if (!no_sqarray) sq_array[idx] = idx;
    struct io_uring_sqe* s = &sqes[idx];
    std::memset(s, 0, sizeof *s);
    sq_local++;
    return s;
  }

  bool ensure_sqes(unsigned need) {
    sq_head_cached = __atomic_load_n(sq_head, __ATOMIC_ACQUIRE);
    int tries = 0;
    while (sq_entries - (sq_local - sq_head_cached) < need) {
      int rc = submit_only();
      sq_head_cached = __atomic_load_n(sq_head, __ATOMIC_ACQUIRE);
      if (sq_entries - (sq_local - sq_head_cached) >= need) return true;
      tries++;
      if (tries >= 16 || (rc < 0 && rc != -EINTR && rc != -EAGAIN && rc != -EBUSY)) return false;
    }
    return true;
  }

  // Submit queued SQEs without GETEVENTS (TX burst across rings).
  int submit_only() {
    const unsigned n = sq_local - sq_pushed;
    if (!n) return 0;
    __atomic_store_n(sq_tail, sq_local, __ATOMIC_RELEASE);
    unsigned flags = enter_flags;
    if ((__atomic_load_n(sq_flags, __ATOMIC_ACQUIRE) & IORING_SQ_CQ_OVERFLOW) != 0)
      flags |= IORING_ENTER_GETEVENTS;
    long rc = ::syscall(SYS_io_uring_enter, enter_fd, static_cast<long>(n), 0L,
                        static_cast<long>(flags), 0UL, 0UL);
    sq_head_cached = __atomic_load_n(sq_head, __ATOMIC_ACQUIRE);
    sq_pushed = sq_head_cached;
    return static_cast<int>(rc);
  }

  // Drain deferred task_work / CQ overflow with a zero-timeout EXT_ARG enter.
  int flush_taskrun() {
    unsigned fl = __atomic_load_n(sq_flags, __ATOMIC_ACQUIRE);
    if ((fl & (IORING_SQ_TASKRUN | IORING_SQ_CQ_OVERFLOW)) == 0) return 0;
    ZeroTs ts{};
    struct io_uring_getevents_arg arg {};
    arg.sigmask = 0;
    arg.sigmask_sz = 0;
    arg.pad = 0;
    arg.ts = reinterpret_cast<uint64_t>(&ts);
    const unsigned mc_cap = cq_entries >> 1;
    long rc = 0;
    for (int it = 0; it < 4 && (fl & (IORING_SQ_TASKRUN | IORING_SQ_CQ_OVERFLOW)); it++) {
      unsigned mc = cq_ready() + 256;
      if (mc > mc_cap) mc = mc_cap;
      long r = ::syscall(SYS_io_uring_enter, enter_fd, 0L, static_cast<long>(mc),
                         static_cast<long>(enter_flags | IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG),
                         &arg, sizeof(arg));
      if (r == -EINVAL) {
        r = ::syscall(SYS_io_uring_enter, enter_fd, 0L, 0L,
                      static_cast<long>(enter_flags | IORING_ENTER_GETEVENTS), 0UL, 0UL);
      }
      rc = r;
      fl = __atomic_load_n(sq_flags, __ATOMIC_ACQUIRE);
    }
    return static_cast<int>(rc);
  }

  // Combined submit + task_work flush for ring 0 when work awaits.
  int submit_and_flush() {
    const unsigned n = sq_local - sq_pushed;
    const bool has_tr = has_taskrun();
    if (!n) return has_tr ? flush_taskrun() : 0;
    __atomic_store_n(sq_tail, sq_local, __ATOMIC_RELEASE);
    long rc;
    if (has_tr) {
      ZeroTs ts{};
      struct io_uring_getevents_arg arg {};
      arg.ts = reinterpret_cast<uint64_t>(&ts);
      unsigned mc = cq_ready() + 256;
      const unsigned mc_cap = cq_entries >> 1;
      if (mc > mc_cap) mc = mc_cap;
      rc = ::syscall(SYS_io_uring_enter, enter_fd, static_cast<long>(n), static_cast<long>(mc),
                     static_cast<long>(enter_flags | IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG),
                     &arg, sizeof(arg));
      if (rc == -EINVAL) {
        rc = ::syscall(SYS_io_uring_enter, enter_fd, static_cast<long>(n), 0L,
                       static_cast<long>(enter_flags | IORING_ENTER_GETEVENTS), 0UL, 0UL);
      }
    } else {
      rc = ::syscall(SYS_io_uring_enter, enter_fd, static_cast<long>(n), 0L,
                     static_cast<long>(enter_flags), 0UL, 0UL);
    }
    sq_head_cached = __atomic_load_n(sq_head, __ATOMIC_ACQUIRE);
    sq_pushed = sq_head_cached;
    return static_cast<int>(rc);
  }

  // Submit queued SQEs and wait for completions (up to timeout_ns).
  int enter_wait(unsigned min_complete, int64_t timeout_ns) {
    const unsigned n = sq_local - sq_pushed;
    if (n) __atomic_store_n(sq_tail, sq_local, __ATOMIC_RELEASE);
    unsigned flags = enter_flags | IORING_ENTER_GETEVENTS;
    long rc;
    if (timeout_ns > 0) {
      int64_t ts_arr[2] = {timeout_ns / 1000000000LL, timeout_ns % 1000000000LL};
      struct io_uring_getevents_arg arg {};
      arg.ts = reinterpret_cast<uint64_t>(ts_arr);
      rc = ::syscall(SYS_io_uring_enter, enter_fd, static_cast<long>(n),
                     static_cast<long>(min_complete),
                     static_cast<long>(flags | IORING_ENTER_EXT_ARG), &arg, sizeof(arg));
      if (rc == -EINVAL) {
        rc = ::syscall(SYS_io_uring_enter, enter_fd, static_cast<long>(n), 0L,
                       static_cast<long>(flags), 0UL, 0UL);
      }
    } else {
      rc = ::syscall(SYS_io_uring_enter, enter_fd, static_cast<long>(n),
                     static_cast<long>(min_complete), static_cast<long>(flags), 0UL, 0UL);
    }
    sq_head_cached = __atomic_load_n(sq_head, __ATOMIC_ACQUIRE);
    sq_pushed = sq_head_cached;
    return static_cast<int>(rc);
  }

 private:
  bool register_pbuf(unsigned entries, bool /*prefer_mmap*/) {
    const size_t bytes = static_cast<size_t>(entries) * 16;
    struct io_uring_buf_reg reg {};
    reg.ring_addr = 0;
    reg.ring_entries = entries;
    reg.bgid = 0;
    reg.flags = IOU_PBUF_RING_MMAP;
    long rc = ::syscall(SYS_io_uring_register, fd, IORING_REGISTER_PBUF_RING, &reg, 1);
    if (rc == -EINVAL) {
      reg.resv[0] = 1;  // Ubuntu 6.8.0-136+ inverted reserved-word check (Launchpad #2162843)
      rc = ::syscall(SYS_io_uring_register, fd, IORING_REGISTER_PBUF_RING, &reg, 1);
    }
    if (rc == 0) {
      void* km = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd,
                        static_cast<off_t>(IORING_OFF_PBUF_RING));
      if (km != MAP_FAILED) {
        br = static_cast<struct io_uring_buf_ring*>(km);
        br_mem_sz = bytes;
        return true;
      }
    }
    // Fallback: user-allocated buffer ring.
    void* m = mmap_anon(bytes);
    if (!m) return false;
    std::memset(&reg, 0, sizeof reg);
    reg.ring_addr = reinterpret_cast<uint64_t>(m);
    reg.ring_entries = entries;
    reg.bgid = 0;
    rc = ::syscall(SYS_io_uring_register, fd, IORING_REGISTER_PBUF_RING, &reg, 1);
    if (rc == -EINVAL) {
      reg.resv[0] = 1;
      rc = ::syscall(SYS_io_uring_register, fd, IORING_REGISTER_PBUF_RING, &reg, 1);
    }
    if (rc < 0) { ::munmap(m, bytes); return false; }
    br = static_cast<struct io_uring_buf_ring*>(m);
    br_mem_sz = bytes;
    return true;
  }
};

}  // namespace td
