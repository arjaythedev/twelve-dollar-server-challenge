// Rewritten single-threaded C++23 HTTP/1.1 server over raw io_uring and SQLite B-tree cursors.
#include <liburing.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

#include "json.hpp"
#include "jwt.hpp"

#include "src/arch.hpp"
#include "src/db.hpp"
#include "src/http.hpp"
#include "src/out.hpp"
#include "src/shim.h"
#include "src/uring.hpp"

namespace {

using namespace td;

enum : uint8_t {
  OP_ACCEPT = 1,
  OP_RECVM = 2,
  OP_RECV1 = 3,
  OP_SEND = 4,
  OP_SHUTDOWN = 5,
  OP_CLOSE = 6,
  OP_CKEFD = 7,
};

constexpr int MAX_RINGS = 12;
constexpr int MAX_ARENAS = 127;
constexpr int MAX_FREE_ARENAS = 4;
constexpr uint32_t ARENA_SIZE = 1u << 20;
constexpr int MAX_STAGED = 960;
constexpr uint32_t MAX_QUEUE_CAP = 524288;
constexpr uint32_t MAX_QUEUE_MASK = MAX_QUEUE_CAP - 1;
constexpr uint32_t HELD_Q_CAP = 262144;
constexpr uint32_t HELD_Q_MASK = HELD_Q_CAP - 1;
constexpr uint32_t HELD_ARENA_CAP = 16u << 20;
constexpr uint32_t PART_MAX = 32768;
constexpr uint32_t PART_SLAB_SZ = 1024;
constexpr uint32_t PART_SLAB_CAP = 512;
constexpr uint32_t PART_SLAB_BYTES = PART_SLAB_CAP * PART_SLAB_SZ;

enum ErrId {
  E_NOT_FOUND = 0, E_INVALID_ID, E_POST_NOT_FOUND, E_MISSING_BEARER, E_INVALID_TOKEN,
  E_INVALID_PAYLOAD, E_MALFORMED_JSON, E_BODY_REQUIRED, E_BODY_TOO_LONG, E_INTERNAL,
  E_BAD_REQUEST, E_COUNT
};

struct ConstResp { const uint8_t* p; uint32_t len; };

struct RingState {
  Ring ring;
  Conn* conns = nullptr;
  size_t conns_sz = 0;
  uint32_t open_conns = 0;
  bool accept_enabled = false;
  uint16_t accept_inflight[8] = {};
  uint32_t accept_total = 0;
  RqEntry* rq = nullptr;
  uint32_t rq_cap = 0, rq_mask = 0, rq_head = 0, rq_tail = 0, rq_len = 0;
};

inline uint64_t ev(uint8_t op, uint32_t ring, uint16_t gen, uint32_t idx) {
  return static_cast<uint64_t>(op) << 56 | (static_cast<uint64_t>(ring & 0xff) << 48) |
         (static_cast<uint64_t>(gen) << 32) | idx;
}

inline bool path_eq(const HttpReq& r, const char* s) {
  size_t l = std::strlen(s);
  return r.path_len == l && std::memcmp(r.path, s, l) == 0;
}

void pin_maps(bool libc_only) {
  FILE* f = std::fopen("/proc/self/maps", "r");
  if (!f) return;
  char exe[512] = {};
  ssize_t el = ::readlink("/proc/self/exe", exe, sizeof exe - 1);
  char line[1024];
  const long ps = ::sysconf(_SC_PAGESIZE);
  while (std::fgets(line, sizeof line, f)) {
    unsigned long a = 0, b = 0;
    char perms[8] = {};
    char path[512] = {};
    int n = std::sscanf(line, "%lx-%lx %7s %*s %*s %*s %511[^\n]", &a, &b, perms, path);
    if (n < 3 || b <= a) continue;
    const bool is_exe = el > 0 && std::strstr(path, exe) != nullptr;
    const bool is_libc = std::strstr(path, "libc.so.6") != nullptr;
    if (libc_only ? !is_libc : !(is_exe || is_libc)) continue;
    size_t len = b - a;
    unsigned char vec[256];
    for (size_t off = 0; off < len;) {
      size_t chunk = std::min(len - off, static_cast<size_t>(ps) * 256);
      size_t np = chunk / static_cast<size_t>(ps);
      if (np && ::mincore(reinterpret_cast<void*>(a + off), chunk, vec) == 0) {
        size_t i = 0;
        while (i < np) {
          if (vec[i] & 1) {
            size_t j = i;
            while (j < np && (vec[j] & 1)) j++;
            ::mlock(reinterpret_cast<void*>(a + off + i * ps), (j - i) * static_cast<size_t>(ps));
            i = j;
          } else {
            i++;
          }
        }
      }
      off += chunk;
    }
  }
  std::fclose(f);
}

/* JSON create-body member callback */
struct BodyCtx {
  bool found;
  const uint8_t* s;
  uint32_t n;
  bool esc;
};
void body_member(void* ctx, const uint8_t* k, uint32_t klen, const app::json::Val& v) {
  auto* c = static_cast<BodyCtx*>(ctx);
  if (klen != 4 || std::memcmp(k, "body", 4) != 0) return;
  if (v.kind == app::json::Kind::Str) {
    c->found = true;
    c->s = v.s;
    c->n = v.n;
    c->esc = v.esc;
  } else {
    c->found = false;
  }
}

bool is_js_space(uint32_t c) {
  switch (c) {
    case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x20: case 0xA0: case 0x1680:
    case 0x2028: case 0x2029: case 0x202F: case 0x205F: case 0x3000: case 0xFEFF:
      return true;
    default:
      return c >= 0x2000 && c <= 0x200A;
  }
}
uint32_t utf8_decode(const uint8_t* p, size_t n, size_t& len) {
  uint8_t c = p[0];
  if (c < 0x80) { len = 1; return c; }
  if ((c & 0xE0) == 0xC0 && n >= 2) {
    len = 2;
    return (static_cast<uint32_t>(c & 0x1F) << 6) | (p[1] & 0x3F);
  }
  if ((c & 0xF0) == 0xE0 && n >= 3) {
    len = 3;
    return (static_cast<uint32_t>(c & 0x0F) << 12) | (static_cast<uint32_t>(p[1] & 0x3F) << 6) |
           (p[2] & 0x3F);
  }
  if ((c & 0xF8) == 0xF0 && n >= 4) {
    len = 4;
    return (static_cast<uint32_t>(c & 0x07) << 18) | (static_cast<uint32_t>(p[1] & 0x3F) << 12) |
           (static_cast<uint32_t>(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
  }
  len = 1;
  return 0xFFFD;
}
void trim_js(const uint8_t* s, size_t n, size_t& a, size_t& b) {
  a = 0; b = n;
  while (a < b) {
    size_t l = 0;
    uint32_t cp = utf8_decode(s + a, b - a, l);
    if (!is_js_space(cp)) break;
    a += l;
  }
  while (b > a) {
    size_t st = b - 1;
    while (st > a && (s[st] & 0xC0) == 0x80) st--;
    size_t l = 0;
    uint32_t cp = utf8_decode(s + st, b - st, l);
    if (!is_js_space(cp)) break;
    b = st;
  }
}
size_t char_count(const uint8_t* s, size_t n) {
  size_t c = 0;
  for (size_t i = 0; i < n; i++) if ((s[i] & 0xC0) != 0x80) c++;
  return c;
}

class Server {
 public:
  /* rings & listeners */
  RingState rings_[MAX_RINGS];
  int num_rings_ = 0;
  int accept_ring_ = 0;
  int listen_fds_[8] = {-1,-1,-1,-1,-1,-1,-1,-1};
  int num_listeners_ = 8;
  uint32_t slots_per_ring_ = 65535;
  int max_rings_ = MAX_RINGS;
  Db db_;
  std::unique_ptr<app::jwt::Verifier> jwt_;
  app::jwt::Claims claims_;
  std::vector<uint8_t> body_scratch_;
  std::vector<uint8_t> sql_scratch_;
  std::string health_err_;

  /* queues */
  ReadyReq* ready_q_ = nullptr;
  uint32_t ready_head_ = 0, ready_tail_ = 0, ready_len_ = 0, ready_hwm_ = 0;
  HeldWrite* held_q_ = nullptr;
  uint32_t held_head_ = 0, held_tail_ = 0, held_len_ = 0, held_hwm_ = 0;
  uint8_t* held_arena_ = nullptr;
  uint32_t held_arena_pos_ = 0, held_arena_hwm_ = 0;
  StagedResp staged_[MAX_STAGED];
  int staged_len_ = 0;

  /* arenas */
  Arena arenas_[MAX_ARENAS] = {};
  int16_t free_arenas_[MAX_ARENAS] = {};
  int free_arena_cnt_ = 0;
  int16_t cur_arena_ = -1;

  /* part slab */
  uint8_t* part_slab_ = nullptr;
  uint8_t* part_pool_[PART_SLAB_CAP] = {};
  int part_pool_cnt_ = 0;
  bool part_slab_dirty_ = false;

  /* config */
  int answers_cap_ = 192;
  int wait_us_ = 2000;
  int wait_min_ = 128;
  int mr_wait_ = 128;
  int wwin_ms_ = 12;
  int wwin_batch_ = 96;
  int wwin_max_ms_ = 0;
  int recovery_us_ = 0;
  int pre_rings_ = 6;
  uint32_t nbufs_ = 2048;
  uint32_t bufsz_ = 512;
  int rcvbuf_ = 16384;
  int sndbuf_ = 0;
  int quickack_ = 0;
  int defer_acc_ = 1;

  /* pass state */
  uint32_t answers_left_ = 0;
  uint32_t pass_write_vals_ = 0;
  bool write_allowed_ = false;
  bool pass_had_writes_ = false;
  int64_t last_commit_ns_ = 0;
  int64_t pass_sec_ = 0, pass_nsec_ = 0, last_rt_ns_ = 0;
  int64_t start_ns_ = 0;
  bool ready_fifo_ = false;
  int reap_cursor_ = 0;
  int quiet_streak_ = 2;
  bool prev_waited_ = true;
  int busy_passes_ = 0;
  uint64_t commits_ = 0, reqs_ = 0, enobufs_ = 0, cqes_sum_ = 0, pass_count_ = 0;
  int ck_efd_ = -1;
  uint64_t ck_sink_ = 0;
  bool ck_efd_armed_ = false;
  int64_t last_trim_ = 0;
  int libc_mask_ = 0;
  int last_cqes_ = 0;

  /* const error responses */
  ConstResp errs_[E_COUNT];
  uint8_t const_storage_[4096];
  size_t const_pos_ = 0;

  /* stats */
  bool stats_ = false;
  int64_t stat_at_ = 0;
  uint64_t st_passes_ = 0, st_cqes_ = 0, st_reqs_ = 0, st_commits_ = 0, st_enobufs_ = 0, st_commits_prev_ = 0;
  uint64_t st_commit_max_ns_ = 0, st_slow_passes_ = 0;

  /* ---- small helpers ---- */
  Conn* conn_at(int ridx, uint32_t slot) {
    RingState& rs = rings_[ridx];
    if (slot >= rs.ring.nslots || !rs.conns) return nullptr;
    return &rs.conns[slot];
  }

  uint8_t* emit_head(uint8_t* body_start, const char* status, uint32_t clen) {
    char tail[96];
    int tl = 0;
    static const char kct[] = "Content-Type: application/json\r\nContent-Length: ";
    std::memcpy(tail, kct, sizeof kct - 1);
    tl = static_cast<int>(sizeof kct - 1);
    char dig[12];
    int dn = 0;
    uint32_t v = clen;
    if (!v) dig[dn++] = '0';
    else { char tmp[12]; int tn = 0; while (v) { tmp[tn++] = static_cast<char>('0' + v % 10); v /= 10; } while (tn) dig[dn++] = tmp[--tn]; }
    std::memcpy(tail + tl, dig, static_cast<size_t>(dn)); tl += dn;
    std::memcpy(tail + tl, "\r\n\r\n", 4); tl += 4;
    int sl = static_cast<int>(std::strlen(status));
    uint8_t* start = body_start - sl - tl;
    std::memcpy(start, status, static_cast<size_t>(sl));
    std::memcpy(start + sl, tail, static_cast<size_t>(tl));
    return start;
  }

  void init_consts() {
    struct E { int status; const char* reason; const char* body; };
    static const E tbl[E_COUNT] = {
      {404, "Not Found", "{\"error\":\"not found\"}"},
      {400, "Bad Request", "{\"error\":\"invalid post id\"}"},
      {404, "Not Found", "{\"error\":\"post not found\"}"},
      {401, "Unauthorized", "{\"error\":\"missing bearer token\"}"},
      {401, "Unauthorized", "{\"error\":\"invalid or expired token\"}"},
      {401, "Unauthorized", "{\"error\":\"invalid token payload\"}"},
      {400, "Bad Request", "{\"error\":\"malformed JSON body\"}"},
      {400, "Bad Request", "{\"error\":\"body is required\"}"},
      {400, "Bad Request", "{\"error\":\"body must be at most 500 characters\"}"},
      {500, "Internal Server Error", "{\"error\":\"internal server error\"}"},
      {400, "Bad Request", "{\"error\":\"bad request\"}"},
    };
    for (int i = 0; i < E_COUNT; i++) {
      char status[48];
      std::snprintf(status, sizeof status, "HTTP/1.1 %d %s\r\n", tbl[i].status, tbl[i].reason);
      uint32_t blen = static_cast<uint32_t>(std::strlen(tbl[i].body));
      size_t sl = std::strlen(status);
      uint8_t* base = const_storage_ + const_pos_;
      std::memcpy(base, status, sl);
      uint8_t* body_start = base + sl + 95;
      std::memcpy(body_start, tbl[i].body, blen);
      uint8_t* start = emit_head(body_start, status, blen);
      errs_[i].p = start;
      errs_[i].len = static_cast<uint32_t>((body_start + blen) - start);
      const_pos_ += sl + 95 + blen + 4;
    }
  }

  /* ---- arenas ---- */
  int16_t arena_acquire() {
    if (free_arena_cnt_ > 0) {
      int16_t id = free_arenas_[--free_arena_cnt_];
      arenas_[id].pos = 0;
      arenas_[id].refs = 0;
      arenas_[id].in_use = true;
      return id;
    }
    for (int i = 0; i < MAX_ARENAS; i++) {
      if (!arenas_[i].in_use && !arenas_[i].buf) {
        void* m = mmap_anon(ARENA_SIZE);
        if (!m) return -1;
        arenas_[i].buf = static_cast<uint8_t*>(m);
        arenas_[i].pos = 0;
        arenas_[i].refs = 0;
        arenas_[i].in_use = true;
        return static_cast<int16_t>(i);
      }
    }
    return -1;
  }
  void arena_release(int id) {
    if (id < 0 || id >= MAX_ARENAS) return;
    Arena& a = arenas_[id];
    if (!a.in_use || a.refs <= 0) return;
    a.refs--;
    if (a.refs <= 0 && id != cur_arena_) {
      a.refs = 0;
      a.pos = 0;
      a.in_use = false;
      if (free_arena_cnt_ < MAX_FREE_ARENAS) {
        free_arenas_[free_arena_cnt_++] = static_cast<int16_t>(id);
      } else {
        if (a.buf) ::munmap(a.buf, ARENA_SIZE);
        a.buf = nullptr;
      }
    }
  }
  int16_t arena_alloc(uint32_t need, uint8_t** slot) {
    if (need > ARENA_SIZE) return -1;
    if (cur_arena_ >= 0) {
      Arena& a = arenas_[cur_arena_];
      if (static_cast<uint32_t>(ARENA_SIZE - a.pos) >= need) {
        *slot = a.buf + a.pos;
        a.pos += need;
        a.refs++;
        return cur_arena_;
      }
      if (a.refs <= 0) {
        a.pos = 0;
        *slot = a.buf;
        a.pos = need;
        a.refs++;
        return cur_arena_;
      }
      cur_arena_ = -1;
    }
    int16_t id = arena_acquire();
    if (id < 0) return -1;
    cur_arena_ = id;
    Arena& a = arenas_[id];
    *slot = a.buf;
    a.pos = need;
    a.refs++;
    return id;
  }

  /* ---- part buffers ---- */
  bool is_slab_ptr(const uint8_t* p) const {
    if (!part_slab_ || !p) return false;
    uintptr_t a = reinterpret_cast<uintptr_t>(p);
    uintptr_t b = reinterpret_cast<uintptr_t>(part_slab_);
    return a >= b && a < b + PART_SLAB_BYTES;
  }
  void part_free(Conn& c) {
    if (!c.part) return;
    if (is_slab_ptr(c.part)) {
      if (part_pool_cnt_ < PART_SLAB_CAP) part_pool_[part_pool_cnt_++] = c.part;
    } else {
      std::free(c.part);
    }
    c.part = nullptr;
    c.part_len = 0;
    c.part_cap = 0;
  }
  bool part_append(Conn& c, const uint8_t* d, size_t n) {
    if (!n) return true;
    uint32_t need = static_cast<uint32_t>(c.part_len) + static_cast<uint32_t>(n);
    if (need > PART_MAX) return false;
    if (!c.part) {
      uint32_t cap = need <= PART_SLAB_SZ ? PART_SLAB_SZ : ((need + 255u) & ~255u);
      if (cap > 65535) return false;
      uint8_t* p = nullptr;
      if (cap == PART_SLAB_SZ) {
        if (part_pool_cnt_ <= 0) return false;
        p = part_pool_[--part_pool_cnt_];
      } else {
        p = static_cast<uint8_t*>(std::malloc(cap));
        if (!p) return false;
      }
      c.part = p;
      c.part_len = 0;
      c.part_cap = static_cast<uint16_t>(cap);
    } else if (need > c.part_cap) {
      uint32_t ncap = (need + 255u) & ~255u;
      if (ncap > 65535) return false;
      uint8_t* np = static_cast<uint8_t*>(std::malloc(ncap));
      if (!np) return false;
      std::memcpy(np, c.part, static_cast<size_t>(c.part_len));
      if (is_slab_ptr(c.part)) {
        if (part_pool_cnt_ < PART_SLAB_CAP) part_pool_[part_pool_cnt_++] = c.part;
      } else {
        std::free(c.part);
      }
      c.part = np;
      c.part_cap = static_cast<uint16_t>(ncap);
    }
    std::memcpy(c.part + c.part_len, d, n);
    c.part_len += static_cast<int32_t>(n);
    return true;
  }

  /* ---- ready queue ---- */
  bool push_ready(int ridx, uint32_t slot, Conn& c, uint8_t kind, int64_t post_id, bool ka,
                  uint8_t aux, uint32_t now_ms) {
    if (ready_len_ >= MAX_QUEUE_CAP) return false;
    ReadyReq& e = ready_q_[ready_tail_ & MAX_QUEUE_MASK];
    e.post_id = post_id;
    e.slot = slot;
    e.gen = c.gen;
    e.queued_at_ms = now_ms;
    e.ring = static_cast<uint8_t>(ridx);
    e.kind = kind;
    e.flags = ka ? 1 : 0;
    e.aux = aux;
    ready_tail_++;
    ready_len_++;
    if (ready_len_ > ready_hwm_) ready_hwm_ = ready_len_;
    c.flags |= CF_IN_READY;
    return true;
  }
  void ready_skip_dead_head() {
    while (ready_len_ > 0) {
      const ReadyReq& e = ready_q_[ready_head_ & MAX_QUEUE_MASK];
      bool ok = false;
      if (e.ring < num_rings_) {
        Conn* c = conn_at(e.ring, e.slot);
        if (c && (c->flags & CF_ALIVE) && !(c->flags & CF_CLOSING) && c->gen == e.gen &&
            (c->flags & CF_IN_READY))
          ok = true;
      }
      if (ok) break;
      ready_head_++;
      ready_len_--;
    }
    if (ready_len_ == 0) { ready_head_ = 0; ready_tail_ = 0; }
  }

  /* ---- held queue ---- */
  void held_reset_if_empty() {
    if (held_len_ == 0) {
      held_head_ = 0;
      held_tail_ = 0;
      held_arena_pos_ = 0;
    }
  }
  bool held_push(const HeldWrite& hw) {
    if (held_len_ >= HELD_Q_CAP) return false;
    if (held_len_ == 0) { held_head_ = 0; held_tail_ = 0; }
    held_q_[held_tail_ & HELD_Q_MASK] = hw;
    held_tail_++;
    held_len_++;
    if (held_len_ > held_hwm_) held_hwm_ = held_len_;
    return true;
  }

  /* ---- socket arm helpers ---- */
  bool arm_send(int ridx, uint32_t slot, Conn& c) {
    auto* s = rings_[ridx].ring.get_sqe();
    if (!s) return false;
    uint32_t len = send_len_of(c.send_len_arena);
    io_uring_prep_send(s, static_cast<int>(slot), c.send_ptr, len, MSG_NOSIGNAL | MSG_WAITALL);
    s->flags |= IOSQE_FIXED_FILE;
    s->user_data = ev(OP_SEND, ridx, static_cast<uint16_t>(c.gen), slot);
    return true;
  }
  void arm_recv(int ridx, uint32_t slot, Conn& c) {
    auto* s = rings_[ridx].ring.get_sqe();
    if (!s) return;
    io_uring_prep_recv_multishot(s, static_cast<int>(slot), nullptr, 0, 0);
    s->flags |= IOSQE_FIXED_FILE | IOSQE_BUFFER_SELECT;
    s->buf_group = 0;
    s->user_data = ev(OP_RECVM, ridx, static_cast<uint16_t>(c.gen), slot);
    c.flags &= ~CF_READ_QUEUED;
  }
  bool arm_read_single(int ridx, uint32_t slot, Conn& c) {
    auto* s = rings_[ridx].ring.get_sqe();
    if (!s) return false;
    io_uring_prep_recv(s, static_cast<int>(slot), nullptr, 0, MSG_DONTWAIT);
    s->flags |= IOSQE_FIXED_FILE | IOSQE_BUFFER_SELECT;
    s->buf_group = 0;
    s->user_data = ev(OP_RECV1, ridx, static_cast<uint16_t>(c.gen), slot);
    return true;
  }
  void rq_push(RingState& rs, uint32_t slot, uint32_t gen) {
    if (rs.rq_len >= rs.rq_cap) return;
    rs.rq[rs.rq_tail & rs.rq_mask] = RqEntry{slot, gen};
    rs.rq_tail++;
    rs.rq_len++;
  }

  void close_conn(int ridx, uint32_t slot, Conn& c) {
    if (c.flags & CF_CLOSING) return;
    if (c.flags & CF_SEND_BUSY) { c.flags |= CF_CLOSE_AFTER; return; }
    if (c.flags & CF_CLOSE_AFTER) { /* proceed */ }
    c.flags |= CF_CLOSING;
    RingState& rs = rings_[ridx];
    Ring& r = rs.ring;
    if (!r.ensure_sqes(2)) {
      r.submit_only();
      if (!r.ensure_sqes(2)) return;
    }
    auto* a = r.get_sqe();
    if (a) {
      io_uring_prep_shutdown(a, static_cast<int>(slot), SHUT_RDWR);
      a->flags |= IOSQE_FIXED_FILE | IOSQE_IO_HARDLINK;
      a->user_data = ev(OP_SHUTDOWN, ridx, static_cast<uint16_t>(c.gen), slot);
    }
    auto* b = r.get_sqe();
    if (b) {
      io_uring_prep_close_direct(b, slot);
      b->user_data = ev(OP_CLOSE, ridx, static_cast<uint16_t>(c.gen), slot);
    }
  }
  void on_peer_eof(int ridx, uint32_t slot, Conn& c) {
    c.flags |= CF_PEER_EOF;
    c.flags &= ~(CF_READ_QUEUED | CF_READ_INFLIGHT);
    if (!(c.flags & (CF_SEND_BUSY | CF_STAGED | CF_IN_HELD | CF_IN_READY))) {
      c.flags |= CF_CLOSE_AFTER;
      maybe_close_idle(ridx, slot, c);
    }
  }
  void maybe_close_idle(int ridx, uint32_t slot, Conn& c) {
    if (!(c.flags & CF_CLOSE_AFTER)) return;
    if (c.flags & (CF_SEND_BUSY | CF_STAGED | CF_IN_HELD | CF_IN_READY)) return;
    part_free(c);
    close_conn(ridx, slot, c);
  }

  void conn_submit_send(int ridx, uint32_t slot, Conn& c, const uint8_t* ptr, uint32_t len,
                        int arena, bool close_after) {
    if (!(c.flags & CF_ALIVE) || (c.flags & CF_CLOSING)) {
      arena_release(arena);
      return;
    }
    if (len == 0) {
      arena_release(arena);
      if (close_after) { c.flags |= CF_CLOSE_AFTER; maybe_close_idle(ridx, slot, c); }
      return;
    }
    if (c.flags & CF_SEND_BUSY) {
      arena_release(arena);
      return;
    }
    c.send_ptr = ptr;
    c.send_len_arena = pack_send_len(len, arena);
    c.flags |= CF_SEND_BUSY;
    if (close_after) c.flags |= CF_CLOSE_AFTER;
    if (!arm_send(ridx, slot, c)) {
      arena_release(arena);
      c.send_ptr = nullptr;
      c.send_len_arena = 0;
      c.flags &= ~CF_SEND_BUSY;
      c.flags |= CF_CLOSE_AFTER;
      close_conn(ridx, slot, c);
    }
  }

  void send_const(int ridx, uint32_t slot, Conn& c, int errid, bool keep_alive) {
    conn_submit_send(ridx, slot, c, errs_[errid].p, errs_[errid].len, -1, !keep_alive);
  }
  void respond_small(int ridx, uint32_t slot, Conn& c, const char* status, const uint8_t* body,
                     uint32_t blen, bool keep_alive) {
    uint8_t* slotp = nullptr;
    int16_t aid = arena_alloc(HEAD_ROOM + blen, &slotp);
    if (aid < 0) { send_const(ridx, slot, c, E_INTERNAL, keep_alive); return; }
    std::memcpy(slotp + HEAD_ROOM, body, blen);
    Out o{slotp + HEAD_ROOM + blen, slotp + HEAD_ROOM + blen};
    uint8_t* start = emit_head(slotp + HEAD_ROOM, status, blen);
    uint32_t len = static_cast<uint32_t>((slotp + HEAD_ROOM + blen) - start);
    conn_submit_send(ridx, slot, c, start, len, aid, !keep_alive);
  }
  void finish_arena(int ridx, uint32_t slot, Conn& c, uint8_t* slotp, int16_t aid,
                    const char* status, Out& o, bool keep_alive) {
    uint32_t blen = static_cast<uint32_t>(o.p - (slotp + HEAD_ROOM));
    uint8_t* start = emit_head(slotp + HEAD_ROOM, status, blen);
    uint32_t len = static_cast<uint32_t>((slotp + HEAD_ROOM + blen) - start);
    if (aid >= 0 && aid == cur_arena_ && arenas_[aid].in_use) {
      arenas_[aid].pos = (slotp + HEAD_ROOM + blen) - arenas_[aid].buf;
    }
    conn_submit_send(ridx, slot, c, start, len, aid, !keep_alive);
  }

  /* ================= request handlers ================= */
  double now_secs() const {
    return static_cast<double>(pass_sec_) + static_cast<double>(pass_nsec_) * 1e-9;
  }
  int check_auth(const HttpReq& req) {
    auto ae = jwt_->verify(req.has_auth, req.auth, req.auth_len, now_secs(), claims_);
    switch (ae) {
      case app::jwt::AuthError::Ok: return -1;
      case app::jwt::AuthError::Missing: return E_MISSING_BEARER;
      case app::jwt::AuthError::Invalid: return E_INVALID_TOKEN;
      case app::jwt::AuthError::Payload: return E_INVALID_PAYLOAD;
    }
    return E_INVALID_TOKEN;
  }

  void serve_feed(int ridx, uint32_t slot, Conn& c, bool ka) {
    PostView rows[20];
    int nrows = 0;
    uint32_t need = 0;
    if (db_.feed_prepare(rows, nrows, need)) {
      uint8_t* slotp = nullptr;
      int16_t aid = arena_alloc(HEAD_ROOM + need, &slotp);
      if (aid < 0) { send_const(ridx, slot, c, E_INTERNAL, ka); return; }
      Out o{slotp + HEAD_ROOM, slotp + HEAD_ROOM + need};
      db_.feed_emit(o, rows, nrows);
      finish_arena(ridx, slot, c, slotp, aid, "HTTP/1.1 200 OK\r\n", o, ka);
      return;
    }
    uint32_t len = 0;
    if (!db_.feed_sql(sql_scratch_, len) || len == 0) {
      send_const(ridx, slot, c, E_INTERNAL, ka);
      return;
    }
    uint8_t* slotp = nullptr;
    int16_t aid = arena_alloc(HEAD_ROOM + len, &slotp);
    if (aid < 0) { send_const(ridx, slot, c, E_INTERNAL, ka); return; }
    std::memcpy(slotp + HEAD_ROOM, sql_scratch_.data(), len);
    Out o{slotp + HEAD_ROOM + len, slotp + HEAD_ROOM + len};
    finish_arena(ridx, slot, c, slotp, aid, "HTTP/1.1 200 OK\r\n", o, ka);
  }

  void serve_post(int ridx, uint32_t slot, Conn& c, int64_t pid, bool ka) {
    PostView v;
    uint32_t need = 0;
    int r = db_.post_prepare(pid, v, need);
    if (r == DBX_FOUND) {
      uint8_t* slotp = nullptr;
      int16_t aid = arena_alloc(HEAD_ROOM + need, &slotp);
      if (aid < 0) { send_const(ridx, slot, c, E_INTERNAL, ka); return; }
      Out o{slotp + HEAD_ROOM, slotp + HEAD_ROOM + need};
      db_.post_emit(o, v);
      finish_arena(ridx, slot, c, slotp, aid, "HTTP/1.1 200 OK\r\n", o, ka);
      return;
    }
    if (r == DBX_MISSING) { send_const(ridx, slot, c, E_POST_NOT_FOUND, ka); return; }
    uint32_t len = 0;
    int sr = db_.post_sql(pid, sql_scratch_, len);
    if (sr == DBX_FOUND && len > 0) {
      uint8_t* slotp = nullptr;
      int16_t aid = arena_alloc(HEAD_ROOM + len, &slotp);
      if (aid < 0) { send_const(ridx, slot, c, E_INTERNAL, ka); return; }
      std::memcpy(slotp + HEAD_ROOM, sql_scratch_.data(), len);
      Out o{slotp + HEAD_ROOM + len, slotp + HEAD_ROOM + len};
      finish_arena(ridx, slot, c, slotp, aid, "HTTP/1.1 200 OK\r\n", o, ka);
      return;
    }
    if (sr == DBX_MISSING) { send_const(ridx, slot, c, E_POST_NOT_FOUND, ka); return; }
    send_const(ridx, slot, c, E_INTERNAL, ka);
  }

  void serve_health(int ridx, uint32_t slot, Conn& c, bool ka) {
    if (db_.health(health_err_)) {
      char tmp[128];
      Out o{reinterpret_cast<uint8_t*>(tmp), reinterpret_cast<uint8_t*>(tmp) + sizeof tmp};
      o.lit("{\"status\":\"ok\",\"db\":\"ok\",\"uptime_s\":");
      uint64_t up = static_cast<uint64_t>((now_ns() - static_cast<uint64_t>(start_ns_)) / 1000000000ULL);
      o.u64(up);
      o.byte('}');
      respond_small(ridx, slot, c, "HTTP/1.1 200 OK\r\n", reinterpret_cast<const uint8_t*>(tmp),
                    static_cast<uint32_t>(o.p - reinterpret_cast<uint8_t*>(tmp)), ka);
      return;
    }
    size_t el = health_err_.size();
    uint32_t need = 96 + static_cast<uint32_t>(app::json::escaped_size(
                             reinterpret_cast<const uint8_t*>(health_err_.data()), el));
    uint8_t* slotp = nullptr;
    int16_t aid = arena_alloc(HEAD_ROOM + need, &slotp);
    if (aid < 0) { send_const(ridx, slot, c, E_INTERNAL, ka); return; }
    Out o{slotp + HEAD_ROOM, slotp + HEAD_ROOM + need};
    o.lit("{\"status\":\"degraded\",\"db\":\"unreachable\",\"error\":\"");
    o.esc(reinterpret_cast<const uint8_t*>(health_err_.data()), el);
    o.lit("\"}");
    finish_arena(ridx, slot, c, slotp, aid, "HTTP/1.1 503 Service Unavailable\r\n", o, ka);
  }

  void error_or_ready(int ridx, uint32_t slot, Conn& c, int errid, bool ka, uint32_t now_ms) {
    if (answers_left_ > 0) {
      answers_left_--;
      send_const(ridx, slot, c, errid, ka);
    } else if (!push_ready(ridx, slot, c, RREQ_ERR, 0, ka, static_cast<uint8_t>(errid), now_ms)) {
      close_conn(ridx, slot, c);
    }
  }

  void validate_create(int ridx, uint32_t slot, Conn& c, const HttpReq& req, uint32_t now_ms) {
    int ae = check_auth(req);
    if (ae >= 0) { send_const(ridx, slot, c, ae, req.keep_alive); return; }
    BodyCtx ctx{false, nullptr, 0, false};
    int parsed = app::json::parse_object(req.body, req.body_len, body_member, &ctx);
    if (parsed == app::json::kParseBad) { send_const(ridx, slot, c, E_MALFORMED_JSON, req.keep_alive); return; }
    if (parsed == app::json::kParseOther || !ctx.found) {
      send_const(ridx, slot, c, E_BODY_REQUIRED, req.keep_alive);
      return;
    }
    const uint8_t* text;
    uint32_t tlen;
    if (ctx.esc) {
      body_scratch_.clear();
      app::json::unescape(ctx.s, ctx.n, body_scratch_);
      text = body_scratch_.data();
      tlen = static_cast<uint32_t>(body_scratch_.size());
    } else {
      text = ctx.s;
      tlen = ctx.n;
    }
    size_t a = 0, b = 0;
    trim_js(text, tlen, a, b);
    const size_t t = b - a;
    if (t == 0) { send_const(ridx, slot, c, E_BODY_REQUIRED, req.keep_alive); return; }
    if (t > 500 && char_count(text + a, t) > 500) {
      send_const(ridx, slot, c, E_BODY_TOO_LONG, req.keep_alive);
      return;
    }
    uint32_t blen = static_cast<uint32_t>(t);
    uint32_t ulen = static_cast<uint32_t>(claims_.username.size());
    if (blen > 2048 || ulen > 1024 || held_arena_pos_ + blen + ulen > HELD_ARENA_CAP) {
      send_const(ridx, slot, c, E_INTERNAL, req.keep_alive);
      return;
    }
    HeldWrite hw{};
    hw.uid = claims_.user_id;
    hw.post_id = 0;
    hw.slot = slot;
    hw.gen = c.gen;
    hw.body_off = held_arena_pos_;
    std::memcpy(held_arena_ + held_arena_pos_, text + a, blen);
    held_arena_pos_ += blen;
    hw.uname_off = held_arena_pos_;
    if (ulen) std::memcpy(held_arena_ + held_arena_pos_, claims_.username.data(), ulen);
    held_arena_pos_ += ulen;
    hw.body_len = static_cast<uint16_t>(blen);
    hw.uname_len = static_cast<uint16_t>(ulen);
    hw.queued_at_ms = now_ms;
    hw.ring = static_cast<uint8_t>(ridx);
    hw.route = WROUTE_CREATE;
    hw.flags = req.keep_alive ? 1 : 0;
    if (held_arena_pos_ > held_arena_hwm_) held_arena_hwm_ = held_arena_pos_;
    if (!held_push(hw)) { send_const(ridx, slot, c, E_INTERNAL, req.keep_alive); return; }
    c.flags |= CF_IN_HELD;
  }

  void validate_like(int ridx, uint32_t slot, Conn& c, const HttpReq& req, const uint8_t* idstr,
                     uint32_t idl, uint32_t now_ms) {
    int ae = check_auth(req);
    if (ae >= 0) { send_const(ridx, slot, c, ae, req.keep_alive); return; }
    int64_t id = 0;
    if (!app::jwt::parse_positive(idstr, idl, id)) {
      send_const(ridx, slot, c, E_INVALID_ID, req.keep_alive);
      return;
    }
    int ex = db_.post_exists(id);
    if (ex < 0) { send_const(ridx, slot, c, E_INTERNAL, req.keep_alive); return; }
    if (ex == 0) { send_const(ridx, slot, c, E_POST_NOT_FOUND, req.keep_alive); return; }
    HeldWrite hw{};
    hw.uid = claims_.user_id;
    hw.post_id = id;
    hw.slot = slot;
    hw.gen = c.gen;
    hw.queued_at_ms = now_ms;
    hw.ring = static_cast<uint8_t>(ridx);
    hw.route = WROUTE_LIKE;
    hw.flags = req.keep_alive ? 1 : 0;
    if (!held_push(hw)) { send_const(ridx, slot, c, E_INTERNAL, req.keep_alive); return; }
    c.flags |= CF_IN_HELD;
  }

  /* Returns false only when a write must be deferred raw (validation cap reached). */
  bool handle_single(int ridx, uint32_t slot, Conn& c, const uint8_t* data, const HttpReq& req,
                     uint32_t now_ms) {
    (void)data;
    const uint8_t* path = req.path;
    uint32_t pl = req.path_len;
    bool ka = req.keep_alive;
    if (req.method == M_GET) {
      if (path_eq(req, "/feed")) {
        if (answers_left_ > 0) {
          answers_left_--;
          serve_feed(ridx, slot, c, ka);
        } else if (!push_ready(ridx, slot, c, RREQ_FEED, 0, ka, 0, now_ms)) {
          close_conn(ridx, slot, c);
        }
        return true;
      }
      if (pl >= 7 && std::memcmp(path, "/posts/", 7) == 0) {
        const uint8_t* rest = path + 7;
        uint32_t rl = pl - 7;
        if (std::memchr(rest, '/', rl)) { error_or_ready(ridx, slot, c, E_NOT_FOUND, ka, now_ms); return true; }
        int64_t id = 0;
        if (!app::jwt::parse_positive(rest, rl, id)) {
          error_or_ready(ridx, slot, c, E_INVALID_ID, ka, now_ms);
          return true;
        }
        if (answers_left_ > 0) {
          answers_left_--;
          serve_post(ridx, slot, c, id, ka);
        } else if (!push_ready(ridx, slot, c, RREQ_GET_POST, id, ka, 0, now_ms)) {
          close_conn(ridx, slot, c);
        }
        return true;
      }
      if (path_eq(req, "/health")) {
        if (answers_left_ > 0) {
          answers_left_--;
          serve_health(ridx, slot, c, ka);
        } else if (!push_ready(ridx, slot, c, RREQ_HEALTH, 0, ka, 0, now_ms)) {
          close_conn(ridx, slot, c);
        }
        return true;
      }
      error_or_ready(ridx, slot, c, E_NOT_FOUND, ka, now_ms);
      return true;
    }
    if (req.method == M_POST) {
      if (path_eq(req, "/posts")) {
        if (pass_write_vals_ >= 512 || held_len_ >= HELD_Q_CAP - 1) return false;
        pass_write_vals_++;
        validate_create(ridx, slot, c, req, now_ms);
        return true;
      }
      if (pl >= 7 && std::memcmp(path, "/posts/", 7) == 0) {
        const uint8_t* rest = path + 7;
        uint32_t rl = pl - 7;
        if (!(rl >= 5 && std::memcmp(rest + rl - 5, "/like", 5) == 0)) {
          send_const(ridx, slot, c, E_NOT_FOUND, ka);
          return true;
        }
        uint32_t idl = rl - 5;
        if (std::memchr(rest, '/', idl)) {
          send_const(ridx, slot, c, E_NOT_FOUND, ka);
          return true;
        }
        if (pass_write_vals_ >= 512 || held_len_ >= HELD_Q_CAP - 1) return false;
        pass_write_vals_++;
        validate_like(ridx, slot, c, req, rest, idl, now_ms);
        return true;
      }
      send_const(ridx, slot, c, E_NOT_FOUND, ka);
      return true;
    }
    send_const(ridx, slot, c, E_NOT_FOUND, ka);
    return true;
  }

  /* ---- part-buffer processing ---- */
  /* Returns: 0 partial/nothing, 1 read/error executed (answer already consumed), 2 write validated,
     3 deferred (validation cap), */
  int process_part_now(int ridx, uint32_t slot, Conn& c, uint32_t now_ms) {
    if (c.part_len <= 0 || !c.part) return 0;
    HttpReq req;
    HP pr = http_parse(c.part, static_cast<size_t>(c.part_len), req);
    if (pr == HP::Partial) return 0;
    if (pr == HP::Bad) {
      part_free(c);
      if (answers_left_ > 0) answers_left_--;
      send_const(ridx, slot, c, E_BAD_REQUEST, false);
      return 1;
    }
    uint32_t before = answers_left_;
    bool handled = handle_single(ridx, slot, c, c.part, req, now_ms);
    if (!handled) return 3;
    uint32_t used = req.total_len;
    if (used < static_cast<uint32_t>(c.part_len)) {
      std::memmove(c.part, c.part + used, static_cast<size_t>(c.part_len - static_cast<int32_t>(used)));
      c.part_len -= static_cast<int32_t>(used);
    } else {
      part_free(c);
    }
    return answers_left_ < before ? 1 : 2;
  }

  void process_buffer(int ridx, uint32_t slot, Conn& c, const uint8_t* data, size_t n,
                      uint32_t now_ms) {
    if (!(c.flags & CF_ALIVE) || (c.flags & CF_CLOSING)) return;
    if (c.flags & (CF_SEND_BUSY | CF_STAGED | CF_IN_HELD | CF_IN_READY)) {
      if (!(c.flags & CF_CLOSE_AFTER)) {
        if (!part_append(c, data, n)) {
          c.flags |= CF_CLOSE_AFTER;
          maybe_close_idle(ridx, slot, c);
        }
      }
      return;
    }
    if (c.flags & CF_CLOSE_AFTER) return;
    if (c.part_len > 0) {
      if (!part_append(c, data, n)) { c.flags |= CF_CLOSE_AFTER; c.flags |= CF_PEER_EOF; maybe_close_idle(ridx, slot, c); return; }
      if (answers_left_ > 0) {
        int r = process_part_now(ridx, slot, c, now_ms);
        if (r == 3) {
          if (!push_ready(ridx, slot, c, RREQ_PART_FALLBACK, 0, true, 0, now_ms)) close_conn(ridx, slot, c);
        } else if (r == 2 || r == 1) {
          // If conn still idle & more part bytes? (write validated marks IN_HELD; read marks send busy)
        } else if (r == 0 && c.flags & CF_PEER_EOF) {
          maybe_close_idle(ridx, slot, c);
        }
      } else if (!push_ready(ridx, slot, c, RREQ_PART_FALLBACK, 0, true, 0, now_ms)) {
        close_conn(ridx, slot, c);
      }
      return;
    }
    HttpReq req;
    HP pr = http_parse(data, n, req);
    if (pr == HP::Done) {
      bool handled = handle_single(ridx, slot, c, data, req, now_ms);
      uint32_t used = req.total_len;
      if (!handled) {
        if (!part_append(c, data, used)) {
          if (answers_left_ > 0) answers_left_--;
          send_const(ridx, slot, c, E_BAD_REQUEST, false);
          return;
        }
        if (!push_ready(ridx, slot, c, RREQ_PART_FALLBACK, 0, true, 0, now_ms)) {
          close_conn(ridx, slot, c);
          return;
        }
      }
      if (used < n && !(c.flags & CF_CLOSE_AFTER)) {
        if (!part_append(c, data + used, n - used)) {
          c.flags |= CF_CLOSE_AFTER;
          maybe_close_idle(ridx, slot, c);
        }
      }
      return;
    }
    if (pr == HP::Partial) {
      if (!part_append(c, data, n)) {
        c.flags |= CF_CLOSE_AFTER;
        maybe_close_idle(ridx, slot, c);
      }
      return;
    }
    if (answers_left_ > 0) answers_left_--;
    send_const(ridx, slot, c, E_BAD_REQUEST, false);
  }

  /* ---- ready dispatch ---- */
  bool dispatch_ready_item(const ReadyReq& e, uint32_t now_ms) {
    if (e.ring >= num_rings_) return false;
    Conn* cp = conn_at(e.ring, e.slot);
    if (!cp) return false;
    Conn& c = *cp;
    if (!(c.flags & CF_ALIVE) || (c.flags & CF_CLOSING) || c.gen != e.gen) return false;
    c.flags &= ~CF_IN_READY;
    if (e.kind == RREQ_PART_FALLBACK) {
      int r = process_part_now(e.ring, e.slot, c, now_ms);
      if (r == 3) {
        if (!push_ready(e.ring, e.slot, c, RREQ_PART_FALLBACK, 0, true, 0, now_ms))
          close_conn(e.ring, e.slot, c);
        return false;
      }
      return r == 1;
    }
    if (c.flags & (CF_SEND_BUSY | CF_STAGED | CF_IN_HELD)) return false;
    if (c.flags & CF_CLOSE_AFTER) { maybe_close_idle(e.ring, e.slot, c); return false; }
    bool ka = (e.flags & 1) != 0;
    if (answers_left_ == 0) return false;
    switch (e.kind) {
      case RREQ_FEED:
        answers_left_--;
        serve_feed(e.ring, e.slot, c, ka);
        return true;
      case RREQ_GET_POST:
        answers_left_--;
        serve_post(e.ring, e.slot, c, e.post_id, ka);
        return true;
      case RREQ_HEALTH:
        answers_left_--;
        serve_health(e.ring, e.slot, c, ka);
        return true;
      case RREQ_ERR:
        answers_left_--;
        send_const(e.ring, e.slot, c, e.aux, ka);
        return true;
      default:
        return false;
    }
  }

  void drain_ready_oldest(int limit, uint32_t now_ms) {
    int guard = 0, spins = 0;
    while (ready_len_ > 0 && answers_left_ > 0 && limit > 0 && guard++ < 8192) {
      uint32_t len_before = ready_len_;
      ReadyReq item = ready_q_[ready_head_ & MAX_QUEUE_MASK];
      ready_head_++;
      ready_len_--;
      bool did = dispatch_ready_item(item, now_ms);
      if (did) limit--;
      if (ready_len_ == len_before) { if (++spins > 32) break; } else spins = 0;
    }
    if (ready_len_ == 0) { ready_head_ = 0; ready_tail_ = 0; }
  }

  int slo_head_quota(uint32_t now_ms, int budget) {
    if (budget <= 0 || ready_len_ == 0) return 0;
    ready_skip_dead_head();
    if (ready_len_ == 0) return 0;
    const ReadyReq& h = ready_q_[ready_head_ & MAX_QUEUE_MASK];
    uint32_t age = now_ms - h.queued_at_ms;
    if (age < 35 && ready_len_ <= 1024) return budget > 1 ? budget >> 1 : 1;
    if (age >= 24000) return budget;
    if (age >= 8000) return budget > 1 ? budget >> 1 : 1;
    if (age > 950) { int t = budget >> 4; if (t < 1) t = 1; if (t > 8) t = 8; return t; }
    if (age >= 400) return budget >= 4 ? budget >> 2 : 1;
    return 0;
  }

  void drain_ready_post(uint32_t now_ms, bool head_salvaged) {
    if (ready_fifo_) {
      drain_ready_oldest(static_cast<int>(answers_left_), now_ms);
      return;
    }
    int hq = head_salvaged ? 0 : slo_head_quota(now_ms, static_cast<int>(answers_left_));
    int tail_budget = static_cast<int>(answers_left_) - hq;
    int guard = 0, spins = 0;
    while (ready_len_ > 0 && tail_budget > 0 && answers_left_ > 0 && guard++ < 8192) {
      uint32_t len_before = ready_len_;
      const ReadyReq& t = ready_q_[(ready_tail_ - 1) & MAX_QUEUE_MASK];
      uint32_t age = now_ms - t.queued_at_ms;
      if (age >= 35) break;
      ReadyReq item = t;
      ready_tail_--;
      ready_len_--;
      bool did = dispatch_ready_item(item, now_ms);
      if (did) tail_budget--;
      if (ready_len_ == len_before) { if (++spins > 32) break; } else spins = 0;
    }
    if (ready_len_ == 0) { ready_head_ = 0; ready_tail_ = 0; }
    if (hq > 0 && ready_len_ > 0 && answers_left_ > 0) drain_ready_oldest(hq, now_ms);
    int guard2 = 0, spins2 = 0;
    while (ready_len_ > 0 && answers_left_ > 0 && guard2++ < 8192) {
      uint32_t len_before = ready_len_;
      ReadyReq item = ready_q_[(ready_tail_ - 1) & MAX_QUEUE_MASK];
      ready_tail_--;
      ready_len_--;
      dispatch_ready_item(item, now_ms);
      if (ready_len_ == len_before) { if (++spins2 > 32) break; } else spins2 = 0;
    }
    if (ready_len_ == 0) { ready_head_ = 0; ready_tail_ = 0; }
  }

  /* ---- writes: phase 2 ---- */
  void stage_response(int ridx, uint32_t slot, Conn& c, const uint8_t* ptr, uint32_t len,
                      int arena, uint8_t flags) {
    if (!(c.flags & CF_ALIVE) || (c.flags & CF_CLOSING)) {
      arena_release(arena);
      return;
    }
    if (staged_len_ >= MAX_STAGED) {
      arena_release(arena);
      c.flags |= CF_CLOSE_AFTER;
      maybe_close_idle(ridx, slot, c);
      return;
    }
    c.flags |= CF_STAGED;
    staged_[staged_len_++] = StagedResp{ptr, static_cast<int32_t>(len), slot, c.gen,
                                        static_cast<int16_t>(arena), static_cast<uint8_t>(ridx), flags};
  }
  void stage_small(int ridx, uint32_t slot, Conn& c, const char* status, const uint8_t* body,
                   uint32_t blen, uint8_t flags) {
    uint8_t* slotp = nullptr;
    int16_t aid = arena_alloc(HEAD_ROOM + blen, &slotp);
    if (aid < 0) {
      stage_response(ridx, slot, c, errs_[E_INTERNAL].p, errs_[E_INTERNAL].len, -1,
                     static_cast<uint8_t>(SRF_TOUCHED_DB | SRF_CLOSE_AFTER));
      return;
    }
    std::memcpy(slotp + HEAD_ROOM, body, blen);
    uint8_t* start = emit_head(slotp + HEAD_ROOM, status, blen);
    uint32_t len = static_cast<uint32_t>((slotp + HEAD_ROOM + blen) - start);
    stage_response(ridx, slot, c, start, len, aid, flags);
  }

  void exec_held(int ridx, uint32_t slot, Conn& c, const HeldWrite& hw, const char ts[24]) {
    if (hw.route == WROUTE_LIKE) {
      int is_new = db_.insert_like(hw.uid, hw.post_id, ts);
      if (is_new < 0) {
        stage_response(ridx, slot, c, errs_[E_INTERNAL].p, errs_[E_INTERNAL].len, -1,
                       static_cast<uint8_t>(SRF_TOUCHED_DB | SRF_CLOSE_AFTER));
        return;
      }
      char tmp[128];
      Out o{reinterpret_cast<uint8_t*>(tmp), reinterpret_cast<uint8_t*>(tmp) + sizeof tmp};
      o.lit("{\"liked\":true,\"already_liked\":");
      if (is_new) o.lit("false"); else o.lit("true");
      o.lit(",\"post_id\":");
      o.i64(hw.post_id);
      o.byte('}');
      uint8_t flags = static_cast<uint8_t>(SRF_TOUCHED_DB | ((hw.flags & 1) ? 0 : SRF_CLOSE_AFTER));
      stage_small(ridx, slot, c, is_new ? "HTTP/1.1 201 Created\r\n" : "HTTP/1.1 200 OK\r\n",
                  reinterpret_cast<const uint8_t*>(tmp),
                  static_cast<uint32_t>(o.p - reinterpret_cast<uint8_t*>(tmp)), flags);
      return;
    }
    const uint8_t* body = held_arena_ + hw.body_off;
    const uint8_t* uname = held_arena_ + hw.uname_off;
    long long id = db_.insert_post(hw.uid, body, hw.body_len, ts);
    if (id < 0) {
      stage_response(ridx, slot, c, errs_[E_INTERNAL].p, errs_[E_INTERNAL].len, -1,
                     static_cast<uint8_t>(SRF_TOUCHED_DB | SRF_CLOSE_AFTER));
      return;
    }
    PostView v;
    v.id = id;
    v.likes = 0;
    v.body = body;
    v.blen = hw.body_len;
    v.created = reinterpret_cast<const uint8_t*>(ts);
    v.clen = 24;
    v.author = uname;
    v.alen = hw.uname_len;
    uint32_t need = 9 + 2 + 5 + digits_i64(v.id) + 9 + v.blen * 6u + 16 + 24 + 12 +
                    v.alen * 6u + 15 + 1;
    uint8_t* slotp = nullptr;
    int16_t aid = arena_alloc(HEAD_ROOM + need, &slotp);
    if (aid < 0) {
      stage_response(ridx, slot, c, errs_[E_INTERNAL].p, errs_[E_INTERNAL].len, -1,
                     static_cast<uint8_t>(SRF_TOUCHED_DB | SRF_CLOSE_AFTER));
      return;
    }
    Out o{slotp + HEAD_ROOM, slotp + HEAD_ROOM + need};
    db_.post_emit(o, v);
    uint32_t blen = static_cast<uint32_t>(o.p - (slotp + HEAD_ROOM));
    uint8_t* start = emit_head(slotp + HEAD_ROOM, "HTTP/1.1 201 Created\r\n", blen);
    uint32_t len = static_cast<uint32_t>((slotp + HEAD_ROOM + blen) - start);
    if (aid == cur_arena_ && arenas_[aid].in_use) {
      arenas_[aid].pos = (slotp + HEAD_ROOM + blen) - arenas_[aid].buf;
    }
    stage_response(ridx, slot, c, start, len, aid,
                   static_cast<uint8_t>(SRF_TOUCHED_DB | ((hw.flags & 1) ? 0 : SRF_CLOSE_AFTER)));
  }

  void drain_held(int64_t now_ns, const char ts[24]) {
    db_.phase2_begin();
    int budget = MAX_STAGED - 64;
    int64_t deadline = now_ns + 4000000;
    while (held_len_ > 0 && budget > 0 && staged_len_ < MAX_STAGED - 64) {
      HeldWrite hw = held_q_[held_head_ & HELD_Q_MASK];
      held_head_++;
      held_len_--;
      if (hw.ring >= num_rings_) continue;
      Conn* cp = conn_at(hw.ring, hw.slot);
      if (!cp) continue;
      Conn& c = *cp;
      if (!(c.flags & CF_ALIVE) || (c.flags & CF_CLOSING) || c.gen != hw.gen) continue;
      c.flags &= ~CF_IN_HELD;
      if (c.flags & (CF_SEND_BUSY | CF_STAGED)) continue;
      exec_held(hw.ring, hw.slot, c, hw, ts);
      budget--;
      if ((budget & 63) == 0 && td::now_ns() > deadline) break;
    }
    if (held_len_ == 0) { held_head_ = 0; held_tail_ = 0; held_arena_pos_ = 0; }
  }

  void publish_staged(bool commit_ok) {
    for (int i = 0; i < staged_len_; i++) {
      const StagedResp& st = staged_[i];
      bool touched = (st.flags & SRF_TOUCHED_DB) != 0;
      bool close_after = (st.flags & SRF_CLOSE_AFTER) != 0;
      if (st.ring >= num_rings_) { arena_release(st.arena_id); continue; }
      Conn* cp = conn_at(st.ring, st.slot);
      if (!cp) { arena_release(st.arena_id); continue; }
      Conn& c = *cp;
      if (!(c.flags & CF_ALIVE) || (c.flags & CF_CLOSING) || c.gen != st.gen) {
        arena_release(st.arena_id);
        continue;
      }
      c.flags &= ~CF_STAGED;
      if (!commit_ok && touched) {
        arena_release(st.arena_id);
        conn_submit_send(st.ring, st.slot, c, errs_[E_INTERNAL].p, errs_[E_INTERNAL].len, -1, true);
      } else {
        conn_submit_send(st.ring, st.slot, c, st.ptr, static_cast<uint32_t>(st.len), st.arena_id,
                         close_after);
      }
    }
    staged_len_ = 0;
  }

  /* ================= rings: accept / reap / read recovery ================= */
  static uint32_t acc_depth(uint32_t nslots) {
    uint32_t d = 510;
    if (nslots / 8 < d) d = nslots / 8;
    if (d < 16) d = 16;
    return d;
  }
  static uint32_t acc_margin(uint32_t nslots) { return acc_depth(nslots) + 128; }

  void arm_accepts(int ridx) {
    RingState& rs = rings_[ridx];
    if (!rs.accept_enabled) return;
    uint32_t nslots = rs.ring.nslots;
    uint32_t d = acc_depth(nslots);
    uint32_t margin = d + 128;
    if (rs.open_conns + margin >= nslots) { rs.accept_enabled = false; return; }
    uint32_t per = d / static_cast<uint32_t>(num_listeners_);
    if (per < 1) per = 1;
    for (int li = 0; li < num_listeners_; li++) {
      while (rs.accept_inflight[li] < per && rs.open_conns + rs.accept_total + 128 < nslots) {
        auto* s = rs.ring.get_sqe();
        if (!s) return;
        io_uring_prep_accept_direct(s, listen_fds_[li], nullptr, nullptr, 0, IORING_FILE_INDEX_ALLOC);
        s->user_data = ev(OP_ACCEPT, ridx, 0, static_cast<uint32_t>(li));
        rs.accept_inflight[li]++;
        rs.accept_total++;
      }
    }
  }

  void manage_accept_ring(int64_t now_ns) {
    (void)now_ns;
    if (num_rings_ == 0) return;
    RingState& rs = rings_[accept_ring_];
    uint32_t nslots = rs.ring.nslots;
    uint32_t margin = acc_margin(nslots);
    if (accept_ring_ == num_rings_ - 1 && num_rings_ < max_rings_) {
      if (rs.open_conns >= nslots - nslots / 12) add_ring();
    }
    if (rs.open_conns + margin >= nslots) {
      rs.accept_enabled = false;
      int found = -1;
      for (int i = 0; i < num_rings_; i++) {
        uint32_t ns = rings_[i].ring.nslots;
        uint32_t m2 = acc_margin(ns) * 2;
        if (rings_[i].open_conns + m2 < ns) { found = i; break; }
      }
      if (found < 0 && num_rings_ < max_rings_) {
        if (add_ring()) found = num_rings_ - 1;
      }
      if (found >= 0) {
        accept_ring_ = found;
        rings_[found].accept_enabled = true;
        arm_accepts(found);
      }
    } else if (!rs.accept_enabled && rs.open_conns + 2 * margin < nslots) {
      rs.accept_enabled = true;
      arm_accepts(accept_ring_);
    } else if (rs.accept_enabled) {
      arm_accepts(accept_ring_);
    }
  }

  void arm_ck_efd() {
    if (ck_efd_ < 0 || ck_efd_armed_ || num_rings_ == 0) return;
    auto* s = rings_[0].ring.get_sqe();
    if (!s) return;
    io_uring_prep_read(s, ck_efd_, &ck_sink_, 8, 0);
    s->user_data = ev(OP_CKEFD, 0, 0, 0);
    ck_efd_armed_ = true;
  }

  uint32_t reap_ring(int ridx, uint32_t max_cqes, uint32_t now_ms, bool& hit_cap) {
    RingState& rs = rings_[ridx];
    Ring& r = rs.ring;
    unsigned head = __atomic_load_n(r.cq_head, __ATOMIC_RELAXED);
    unsigned tail = __atomic_load_n(r.cq_tail, __ATOMIC_ACQUIRE);
    uint32_t n = 0;
    unsigned unposted = 0;
    while (head != tail && n < max_cqes) {
      const struct io_uring_cqe* cqe = &r.cqes[head & *r.cq_mask];
      const uint64_t u = cqe->user_data;
      const int res = cqe->res;
      const uint32_t flags = cqe->flags;
      head++; n++; unposted++;
      const uint8_t op = static_cast<uint8_t>(u >> 56);
      const uint16_t gen16 = static_cast<uint16_t>((u >> 32) & 0xffff);
      const uint32_t idx = static_cast<uint32_t>(u);
      switch (op) {
        case OP_ACCEPT: {
          if (idx < 8) {
            if (rs.accept_inflight[idx] > 0) rs.accept_inflight[idx]--;
            if (rs.accept_total > 0) rs.accept_total--;
          }
          if (res >= 0) {
            uint32_t slot = static_cast<uint32_t>(res);
            if (slot < r.nslots) {
              Conn& c = rs.conns[slot];
              uint32_t g = c.gen + 1;
              if (!g) g = 1;
              std::memset(&c, 0, sizeof(Conn));
              c.gen = g;
              c.flags = CF_ALIVE;
              rs.open_conns++;
              arm_recv(ridx, slot, c);
            }
          } else if (res == -ENFILE || res == -EMFILE) {
            rs.accept_enabled = false;
          }
          break;
        }
        case OP_RECVM: {
          const bool has = (flags & IORING_CQE_F_BUFFER) != 0;
          const uint16_t bid = static_cast<uint16_t>(flags >> IORING_CQE_BUFFER_SHIFT);
          Conn* cp = conn_at(ridx, idx);
          if (!cp || !(cp->flags & CF_ALIVE) || (cp->flags & CF_CLOSING) ||
              static_cast<uint16_t>(cp->gen & 0xffff) != gen16) {
            if (has) r.buf_add(bid);
            break;
          }
          Conn& c = *cp;
          if (res > 0 && has) {
            process_buffer(ridx, idx, c, r.bufs + static_cast<size_t>(bid) * r.buf_size,
                           static_cast<size_t>(res), now_ms);
            r.buf_add(bid);
            if (!(flags & IORING_CQE_F_MORE) && (c.flags & CF_ALIVE) && !(c.flags & CF_CLOSING)) {
              c.flags |= CF_READ_QUEUED;
              rq_push(rs, idx, c.gen);
            }
          } else if (res == -ENOBUFS) {
            enobufs_++;
            c.flags |= CF_READ_QUEUED;
            rq_push(rs, idx, c.gen);
          } else {
            if (has) r.buf_add(bid);
            on_peer_eof(ridx, idx, c);
          }
          break;
        }
        case OP_RECV1: {
          const bool has = (flags & IORING_CQE_F_BUFFER) != 0;
          const uint16_t bid = static_cast<uint16_t>(flags >> IORING_CQE_BUFFER_SHIFT);
          Conn* cp = conn_at(ridx, idx);
          if (!cp || !(cp->flags & CF_ALIVE) || (cp->flags & CF_CLOSING) ||
              static_cast<uint16_t>(cp->gen & 0xffff) != gen16) {
            if (has) r.buf_add(bid);
            break;
          }
          Conn& c = *cp;
          c.flags &= ~CF_READ_INFLIGHT;
          if (res > 0 && has) {
            process_buffer(ridx, idx, c, r.bufs + static_cast<size_t>(bid) * r.buf_size,
                           static_cast<size_t>(res), now_ms);
            r.buf_add(bid);
            if ((c.flags & CF_ALIVE) && !(c.flags & CF_CLOSING)) {
              if (static_cast<uint32_t>(res) == r.buf_size) {
                c.flags |= CF_READ_QUEUED;
                rq_push(rs, idx, c.gen);
              } else {
                arm_recv(ridx, idx, c);
              }
            }
          } else if (res == -EAGAIN) {
            if ((c.flags & CF_ALIVE) && !(c.flags & CF_CLOSING)) arm_recv(ridx, idx, c);
          } else if (res == -ENOBUFS) {
            enobufs_++;
            c.flags |= CF_READ_QUEUED;
            rq_push(rs, idx, c.gen);
          } else {
            if (has) r.buf_add(bid);
            on_peer_eof(ridx, idx, c);
          }
          break;
        }
        case OP_SEND: {
          Conn* cp = conn_at(ridx, idx);
          if (!cp) break;
          Conn& c = *cp;
          if (!(c.flags & CF_ALIVE) || (c.flags & CF_CLOSING) ||
              static_cast<uint16_t>(c.gen & 0xffff) != gen16 || !(c.flags & CF_SEND_BUSY))
            break;
          if (res < 0) {
            int aid = send_arena_of(c.send_len_arena);
            arena_release(aid);
            c.send_ptr = nullptr;
            c.send_len_arena = 0;
            c.flags &= ~CF_SEND_BUSY;
            c.flags |= CF_CLOSE_AFTER;
            maybe_close_idle(ridx, idx, c);
            break;
          }
          uint32_t rem = send_len_of(c.send_len_arena);
          if (static_cast<uint32_t>(res) < rem) {
            c.send_ptr += res;
            c.send_len_arena = pack_send_len(rem - static_cast<uint32_t>(res),
                                             send_arena_of(c.send_len_arena));
            if (!arm_send(ridx, idx, c)) {
              int aid = send_arena_of(c.send_len_arena);
              arena_release(aid);
              c.send_ptr = nullptr;
              c.send_len_arena = 0;
              c.flags &= ~CF_SEND_BUSY;
              c.flags |= CF_CLOSE_AFTER;
              maybe_close_idle(ridx, idx, c);
            }
          } else {
            int aid = send_arena_of(c.send_len_arena);
            arena_release(aid);
            c.send_ptr = nullptr;
            c.send_len_arena = 0;
            c.flags &= ~CF_SEND_BUSY;
            if (c.flags & CF_CLOSE_AFTER) { maybe_close_idle(ridx, idx, c); break; }
            if (c.part_len > 0 && !(c.flags & (CF_STAGED | CF_IN_HELD | CF_IN_READY))) {
              if (answers_left_ > 0) {
                int r = process_part_now(ridx, idx, c, now_ms);
                if (r == 3) {
                  if (!push_ready(ridx, idx, c, RREQ_PART_FALLBACK, 0, true, 0, now_ms))
                    close_conn(ridx, idx, c);
                }
              } else {
                if (!push_ready(ridx, idx, c, RREQ_PART_FALLBACK, 0, true, 0, now_ms))
                  close_conn(ridx, idx, c);
              }
              if ((c.flags & CF_PEER_EOF) &&
                  !(c.flags & (CF_SEND_BUSY | CF_STAGED | CF_IN_HELD | CF_IN_READY))) {
                c.flags |= CF_CLOSE_AFTER;
                maybe_close_idle(ridx, idx, c);
              }
            } else if ((c.flags & CF_PEER_EOF) && c.part_len == 0 &&
                       !(c.flags & (CF_STAGED | CF_IN_HELD | CF_IN_READY))) {
              c.flags |= CF_CLOSE_AFTER;
              maybe_close_idle(ridx, idx, c);
            }
          }
          break;
        }
        case OP_CLOSE: {
          Conn* cp = conn_at(ridx, idx);
          if (!cp) break;
          Conn& c = *cp;
          if (!(c.flags & CF_ALIVE) || !(c.flags & CF_CLOSING) ||
              static_cast<uint16_t>(c.gen & 0xffff) != gen16)
            break;
          if (c.flags & CF_SEND_BUSY) arena_release(send_arena_of(c.send_len_arena));
          part_free(c);
          uint32_t g = c.gen;
          std::memset(&c, 0, sizeof(Conn));
          c.gen = g;
          if (rs.open_conns) rs.open_conns--;
          break;
        }
        case OP_CKEFD: {
          ck_efd_armed_ = false;
          break;
        }
        default:
          break;
      }
      if ((unposted & 255u) == 0) {
        __atomic_store_n(r.cq_head, head, __ATOMIC_RELEASE);
        unposted = 0;
        r.buf_publish();
      }
    }
    if (unposted) __atomic_store_n(r.cq_head, head, __ATOMIC_RELEASE);
    r.buf_publish();
    if (rs.accept_enabled) arm_accepts(ridx);
    if (n >= max_cqes) hit_cap = true;
    return n;
  }

  bool read_rounds(uint32_t now_ms) {
    uint32_t read_budget = 16384;
    bool any_left = false;
    for (int round = 0; round < 8 && read_budget > 0; round++) {
      uint32_t issued = 0;
      for (int ri = 0; ri < num_rings_ && read_budget > 0; ri++) {
        RingState& rs = rings_[ri];
        if (rs.rq_len == 0) continue;
        uint32_t max_per = (rs.ring.br_entries * 3) / 4;
        if (max_per > 1024) max_per = 1024;
        if (max_per < 1) max_per = 1;
        uint32_t coil = 0;
        while (rs.rq_len > 0 && coil < max_per && read_budget > 0) {
          RqEntry ent = rs.rq[rs.rq_head & rs.rq_mask];
          rs.rq_head++;
          rs.rq_len--;
          Conn* cp = conn_at(ri, ent.slot);
          if (!cp) continue;
          Conn& c = *cp;
          if (!(c.flags & CF_ALIVE) || (c.flags & CF_CLOSING) || c.gen != ent.gen ||
              !(c.flags & CF_READ_QUEUED))
            continue;
          auto* s = rs.ring.get_sqe();
          if (!s) {
            if (rs.rq_len < rs.rq_cap) {
              rs.rq[rs.rq_tail & rs.rq_mask] = ent;
              rs.rq_tail++;
              rs.rq_len++;
            }
            break;
          }
          c.flags &= ~CF_READ_QUEUED;
          c.flags |= CF_READ_INFLIGHT;
          io_uring_prep_recv(s, static_cast<int>(ent.slot), nullptr, 0, MSG_DONTWAIT);
          s->flags |= IOSQE_FIXED_FILE | IOSQE_BUFFER_SELECT;
          s->buf_group = 0;
          s->user_data = ev(OP_RECV1, ri, static_cast<uint16_t>(c.gen), ent.slot);
          issued++;
          coil++;
          read_budget--;
        }
        if (rs.rq_len == 0) { rs.rq_head = 0; rs.rq_tail = 0; }
      }
      if (!issued) break;
      for (int ri = 0; ri < num_rings_; ri++) rings_[ri].ring.submit_only();
      for (int ri = 0; ri < num_rings_; ri++) rings_[ri].ring.flush_taskrun();
      uint32_t got = 0;
      bool hc = false;
      for (int ri = 0; ri < num_rings_; ri++) got += reap_ring(ri, 8192, now_ms, hc);
      for (int ri = 0; ri < num_rings_; ri++) if (rings_[ri].rq_len > 0) any_left = true;
      if (!got) break;
    }
    for (int ri = 0; ri < num_rings_; ri++) if (rings_[ri].rq_len > 0) any_left = true;
    return any_left;
  }

  /* ================= init / lifecycle ================= */
  bool add_ring() {
    if (num_rings_ >= max_rings_) return false;
    const int ridx = num_rings_;
    unsigned cq = ridx == 0 ? 32768u : 16384u;
    unsigned sq = 2048;
    unsigned slots = slots_per_ring_;
    int rc = 0;
    for (;;) {
      rc = rings_[ridx].ring.init(sq, cq, slots, nbufs_, bufsz_, true, ridx == 0);
      if (rc == 0) break;
      if (slots > 1024) {
        slots >>= 1;
        if (slots < 1024) slots = 1024;
        continue;
      }
      errlog_main("ring %d init failed rc=%d", ridx, rc);
      return false;
    }
    const uint32_t ns = rings_[ridx].ring.nslots;
    const size_t conns_sz = static_cast<size_t>(ns) * sizeof(Conn);
    void* mem = nullptr;
    if (ridx < 5 && ns == 65535) {
      const size_t map_sz = 2097152;
      mem = mmap_anon_2m(map_sz);
      if (mem) {
        ::madvise(mem, map_sz, MADV_HUGEPAGE);
        thp_collapse(mem, map_sz);
        ::madvise(mem, map_sz, MADV_POPULATE_READ);
      }
    } else {
      mem = mmap_anon(conns_sz + 64);
      if (mem && ridx == 0) prefault(mem, conns_sz + 64);
    }
    if (!mem) { rings_[ridx].ring.destroy(); return false; }
    rings_[ridx].conns = static_cast<Conn*>(mem);
    rings_[ridx].conns_sz = conns_sz;
    uint32_t cap = 1024;
    while (cap < ns) cap <<= 1;
    void* rq = mmap_anon(static_cast<size_t>(cap) * sizeof(RqEntry));
    if (!rq) { rings_[ridx].ring.destroy(); return false; }
    rings_[ridx].rq = static_cast<RqEntry*>(rq);
    rings_[ridx].rq_cap = cap;
    rings_[ridx].rq_mask = cap - 1;
    rings_[ridx].rq_head = rings_[ridx].rq_tail = rings_[ridx].rq_len = 0;
    rings_[ridx].open_conns = 0;
    rings_[ridx].accept_enabled = false;
    rings_[ridx].accept_total = 0;
    std::memset(rings_[ridx].accept_inflight, 0, sizeof rings_[ridx].accept_inflight);
    num_rings_++;
    if (ridx == 0) arm_ck_efd();
    return true;
  }

  static void errlog_main(const char* fmt, int a, int b) {
    char buf[160];
    std::snprintf(buf, sizeof buf, fmt, a, b);
    std::fputs(buf, stderr);
    std::fputc('\n', stderr);
  }

  void housekeeping(int64_t now) {
    int64_t up = now - start_ns_;
    if (!(libc_mask_ & 1) && up >= 15000000000LL) { libc_mask_ |= 1; pin_maps(true); }
    else if (!(libc_mask_ & 2) && up >= 45000000000LL) { libc_mask_ |= 2; pin_maps(true); }
    if (now - last_trim_ < 5000000000LL) return;
    last_trim_ = now;
    if (ready_len_ == 0 && ready_hwm_ > 2730 && ready_q_) {
      size_t bytes = sizeof(ReadyReq) * MAX_QUEUE_CAP;
      if (bytes > 65536) ::madvise(reinterpret_cast<uint8_t*>(ready_q_) + 65536, bytes - 65536, MADV_DONTNEED);
      ready_hwm_ = 0;
    }
    if (held_len_ == 0 && held_hwm_ > 1024 && held_q_) {
      size_t bytes = sizeof(HeldWrite) * HELD_Q_CAP;
      if (bytes > 65536) ::madvise(reinterpret_cast<uint8_t*>(held_q_) + 65536, bytes - 65536, MADV_DONTNEED);
      held_hwm_ = 0;
    }
    if (held_len_ == 0 && held_arena_hwm_ > 65536 && held_arena_) {
      ::madvise(held_arena_ + 65536, HELD_ARENA_CAP - 65536, MADV_DONTNEED);
      held_arena_hwm_ = 0;
    }
    if (part_slab_ && part_pool_cnt_ == PART_SLAB_CAP) {
      ::madvise(part_slab_, PART_SLAB_BYTES, MADV_DONTNEED);
    }
    ::malloc_trim(0);
  }

  bool init() {
    answers_cap_ = env_int("ANSWERS", 192);
    if (answers_cap_ < 16) answers_cap_ = 192;
    if (answers_cap_ > 2048) answers_cap_ = 2048;
    wait_us_ = env_int("WAIT_US", 2000);
    wait_min_ = env_int("WAIT_MIN", 128);
    mr_wait_ = env_int("MR_WAIT", 128);
    wwin_ms_ = env_int("WWIN", 12);
    wwin_batch_ = env_int("WWIN_BATCH", 96);
    wwin_max_ms_ = env_int("WWIN_MAX", 0);
    recovery_us_ = env_int("RECOVERY_US", 0);
    pre_rings_ = env_int("PRE_RINGS", 6);
    max_rings_ = env_int("MAX_RINGS", MAX_RINGS);
    if (max_rings_ < 1) max_rings_ = 1;
    if (max_rings_ > MAX_RINGS) max_rings_ = MAX_RINGS;
    nbufs_ = static_cast<uint32_t>(env_int("BUFS", 2048));
    if (nbufs_ < 64) nbufs_ = 64;
    bufsz_ = static_cast<uint32_t>(env_int("BUFSZ", 512));
    if (bufsz_ < 256) bufsz_ = 512;
    rcvbuf_ = env_int("RCVBUF", 16384);
    sndbuf_ = env_int("SNDBUF", 0);
    quickack_ = env_int("QUICKACK", 0);
    defer_acc_ = env_int("DEFER_ACC", 1);
    stats_ = env_int("STATS", 0) > 0;
    ready_fifo_ = env_int("READY_FIFO", 0) != 0;

    const char* secret = std::getenv("JWT_SECRET");
    if (!secret) secret = "";
    jwt_ = std::make_unique<app::jwt::Verifier>(reinterpret_cast<const uint8_t*>(secret),
                                                std::strlen(secret));
    start_ns_ = now_ns();
    realtime(pass_sec_, pass_nsec_);
    last_rt_ns_ = start_ns_;
    init_consts();

    ready_q_ = static_cast<ReadyReq*>(mmap_anon(sizeof(ReadyReq) * MAX_QUEUE_CAP));
    held_q_ = static_cast<HeldWrite*>(mmap_anon(sizeof(HeldWrite) * HELD_Q_CAP));
    held_arena_ = static_cast<uint8_t*>(mmap_anon(HELD_ARENA_CAP));
    part_slab_ = static_cast<uint8_t*>(mmap_anon(PART_SLAB_BYTES));
    if (!ready_q_ || !held_q_ || !held_arena_ || !part_slab_) {
      std::fputs("queue allocation failed\n", stderr);
      return false;
    }
    for (uint32_t i = 0; i < PART_SLAB_CAP; i++)
      part_pool_[i] = part_slab_ + static_cast<size_t>(i) * PART_SLAB_SZ;
    part_pool_cnt_ = PART_SLAB_CAP;
    sql_scratch_.resize(600 * 1024);
    body_scratch_.reserve(2048);

    const char* dbpath = std::getenv("SQLITE_PATH");
    if (!dbpath || !dbpath[0]) { std::fputs("SQLITE_PATH not set\n", stderr); return false; }
    std::string dberr;
    if (!db_.open(dbpath, dberr)) {
      std::fprintf(stderr, "db open failed: %s\n", dberr.c_str());
      return false;
    }
    ck_efd_ = dbx_ck_efd(db_.h);

    const char* host = std::getenv("HOST");
    if (!host || !host[0]) host = "127.0.0.1";
    int port = env_int("PORT", 3000);
    struct in_addr addr {};
    if (inet_pton(AF_INET, host, &addr) != 1) {
      std::fprintf(stderr, "HOST must be IPv4: %s\n", host);
      return false;
    }
    struct sockaddr_in a {};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<uint16_t>(port));
    a.sin_addr = addr;
    const int one = 1;
    for (int li = 0; li < num_listeners_; li++) {
      int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
      if (fd < 0) return false;
      ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
      if (::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one) < 0) {
        ::close(fd);
        return false;
      }
      ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
      if (quickack_ == 0) {
        int qa = 0;
        ::setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &qa, sizeof qa);
      }
      if (rcvbuf_ > 0) ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf_, sizeof rcvbuf_);
      if (sndbuf_ > 0) ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf_, sizeof sndbuf_);
      if (defer_acc_ > 0) {
        int da = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_DEFER_ACCEPT, &da, sizeof da);
      }
      if (::bind(fd, reinterpret_cast<struct sockaddr*>(&a), sizeof a) < 0 ||
          ::listen(fd, 65535) < 0) {
        ::close(fd);
        return false;
      }
      listen_fds_[li] = fd;
    }

    struct rlimit rl {};
    ::getrlimit(RLIMIT_NOFILE, &rl);
    if (rl.rlim_cur < rl.rlim_max) {
      rl.rlim_cur = rl.rlim_max;
      ::setrlimit(RLIMIT_NOFILE, &rl);
      ::getrlimit(RLIMIT_NOFILE, &rl);
    }
    rlim_t lim = rl.rlim_cur;
    if (lim > 65535) lim = 65535;
    if (lim < 256) lim = 256;
    slots_per_ring_ = static_cast<uint32_t>(lim);

    pin_maps(false);
    if (!add_ring()) return false;
    for (int i = 1; i < pre_rings_ && i < max_rings_; i++) {
      if (!add_ring()) break;
    }
    accept_ring_ = 0;
    if (rings_[0].accept_enabled == false) {
      rings_[0].accept_enabled = true;
      arm_accepts(0);
    }
    for (int i = 0; i < MAX_FREE_ARENAS; i++) {
      int16_t id = arena_acquire();
      if (id < 0) break;
      arenas_[id].refs = 1;
      arena_release(id);
    }
    last_trim_ = now_ns();
    stat_at_ = last_trim_;
    if (stats_) {
      std::fprintf(stderr,
                   "server up: rings=%d slots=%u bufs=%u/%u answers=%d wait=%dus wwin=%dms feed_fast=%d\n",
                   num_rings_, slots_per_ring_, nbufs_, bufsz_, answers_cap_, wait_us_, wwin_ms_,
                   dbx_feed_table_ok(db_.h));
    }
    return true;
  }

  [[noreturn]] void run() {
    int64_t now = now_ns();
    last_rt_ns_ = now;
    stat_at_ = now;
    for (;;) {
      /* Phase 0: flush deferred task_work on every ring (zero syscalls unless flagged). */
      for (int i = 0; i < num_rings_; i++) rings_[i].ring.flush_taskrun();
      now = now_ns();
      if (now - last_rt_ns_ >= 500000) {
        realtime(pass_sec_, pass_nsec_);
        last_rt_ns_ = now;
      }
      const uint32_t now_ms = static_cast<uint32_t>(static_cast<uint64_t>(now) / 1000000ULL);
      answers_left_ = static_cast<uint32_t>(answers_cap_);
      pass_write_vals_ = 0;
      pass_had_writes_ = false;
      staged_len_ = 0;
      write_allowed_ = false;

      /* Phase 1: reads */
      bool head_salvaged = false;
      if (ready_len_ > 0) {
        if (ready_fifo_) {
          drain_ready_oldest(static_cast<int>(answers_left_), now_ms);
          head_salvaged = true;
        } else {
          int hq = slo_head_quota(now_ms, static_cast<int>(answers_left_));
          if (hq > 0) {
            drain_ready_oldest(hq, now_ms);
            head_salvaged = true;
          }
        }
      }

      bool hit_cq_cap = false;
      uint32_t tot_cqes = 0;
      int active_cq = 0;
      uint32_t tot_rdy = 0;
      for (int i = 0; i < num_rings_; i++) {
        uint32_t rdy = rings_[i].ring.cq_ready();
        if (rdy) { active_cq++; tot_rdy += rdy; }
      }
      bool use_slice = active_cq > 1 && tot_rdy > answers_left_;
      int rem_cq = active_cq;
      int start_r = reap_cursor_;
      if (num_rings_ > 1) {
        reap_cursor_++;
        if (reap_cursor_ >= num_rings_) reap_cursor_ = 0;
      }
      for (int off = 0; off < num_rings_; off++) {
        int ri = start_r + off;
        if (ri >= num_rings_) ri -= num_rings_;
        if (rings_[ri].ring.cq_ready() == 0) continue;
        if (use_slice && rem_cq > 1 && answers_left_ > 0) {
          uint32_t slice = answers_left_ / static_cast<uint32_t>(rem_cq);
          if (slice < 32) slice = 32;
          if (slice > answers_left_) slice = answers_left_;
          uint32_t saved = answers_left_ - slice;
          answers_left_ = slice;
          uint32_t ci = reap_ring(ri, 4096, now_ms, hit_cq_cap);
          answers_left_ += saved;
          tot_cqes += ci;
        } else {
          tot_cqes += reap_ring(ri, 4096, now_ms, hit_cq_cap);
        }
        rem_cq--;
      }

      bool rq_left = read_rounds(now_ms);

      if (ready_len_ > 0 && answers_left_ > 0) drain_ready_post(now_ms, head_salvaged);

      /* Phase 2: writes when the write window or batch threshold is due */
      int64_t cur_ns = now_ns();
      if (!dbx_writes_held(db_.h) && held_len_ > 0) {
        uint32_t cur_ms = static_cast<uint32_t>(static_cast<uint64_t>(cur_ns) / 1000000ULL);
        const HeldWrite& h0 = held_q_[held_head_ & HELD_Q_MASK];
        uint64_t age_ms = static_cast<uint32_t>(cur_ms - h0.queued_at_ms);
        uint64_t wns = static_cast<uint64_t>(wwin_ms_) * 1000000ULL;
        bool due = (wwin_ms_ <= 0) || held_len_ >= static_cast<uint32_t>(wwin_batch_) ||
                   (static_cast<uint64_t>(cur_ns) - static_cast<uint64_t>(last_commit_ns_)) >= wns ||
                   age_ms * 1000000ULL >= wns;
        if (due) {
          realtime(pass_sec_, pass_nsec_);
          last_rt_ns_ = cur_ns;
          char ts[24];
          format_utc24(pass_sec_, pass_nsec_, ts);
          write_allowed_ = true;
          drain_held(cur_ns, ts);
          pass_had_writes_ = dbx_has_writes(db_.h) != 0;
          if (dbx_in_tx(db_.h) == 0) pass_had_writes_ = false;
        }
      }

      /* Phase 3: commit barrier + staged response publication */
      int64_t commit_start = 0;
      bool wrote_pass = pass_had_writes_;
      if (wrote_pass) commit_start = now_ns();
      bool commit_ok = db_.end_pass(wrote_pass) == 0;
      if (wrote_pass) {
        last_commit_ns_ = now_ns();
        commits_++;
        st_commits_++;
        uint64_t cd = static_cast<uint64_t>(last_commit_ns_ - commit_start);
        if (cd > st_commit_max_ns_) st_commit_max_ns_ = cd;
      }
      if (staged_len_ > 0) publish_staged(commit_ok);

      /* checkpoint + accept rollover + housekeeping */
      dbx_ck_tick(db_.h, now_ns());
      manage_accept_ring(now_ns());
      housekeeping(now_ns());
      arm_ck_efd();

      /* Step 6: split-phase TX burst on secondary rings (no GETEVENTS) */
      uint32_t other_real_cq = 0;
      bool other_taskrun = false;
      uint32_t active_rings = 1;
      bool sec_active = accept_ring_ > 0;
      for (int rj = 1; rj < num_rings_; rj++) {
        RingState& sj = rings_[rj];
        bool tr = sj.ring.has_taskrun();
        if (sj.open_conns > 0 || sj.accept_enabled || sj.ring.sq_ready() > 0 || tr) {
          sec_active = true;
          if (sj.open_conns > 0 || sj.accept_enabled) active_rings++;
          if (sj.ring.sq_ready() > 0) sj.ring.submit_only();
          uint32_t rdy = sj.ring.cq_ready();
          other_real_cq += rdy;
          if (tr || sj.ring.has_taskrun()) other_taskrun = true;
        }
      }
      RingState& rs0 = rings_[0];
      Ring& r0 = rs0.ring;
      uint32_t r0_cq_now = r0.cq_ready();

      if (tot_cqes >= 16) quiet_streak_ = 0;
      else if (prev_waited_ && quiet_streak_ < 2) quiet_streak_++;
      bool active_load = quiet_streak_ < 2;
      int64_t end_now = now_ns();
      uint64_t wns0 = static_cast<uint64_t>(wwin_ms_) * 1000000ULL;
      bool next_write_ready = !dbx_writes_held(db_.h) && held_len_ > 0 &&
          ((wwin_ms_ <= 0) || held_len_ >= static_cast<uint32_t>(wwin_batch_) ||
           (static_cast<uint64_t>(end_now) - static_cast<uint64_t>(last_commit_ns_)) >= wns0);
      uint32_t pending_real = other_real_cq + r0_cq_now;
      bool cq_wake = (!active_load && (pending_real > 0 || other_taskrun)) ||
                     pending_real >= static_cast<uint32_t>(mr_wait_);
      bool more_work = ready_len_ > 0 || next_write_ready || rq_left || hit_cq_cap || cq_wake;

      if (more_work) {
        r0.submit_and_flush();
        prev_waited_ = false;
        if (dbx_ck_should_yield(db_.h, end_now)) ::usleep(200);
      } else if (held_len_ > 0 && !dbx_writes_held(db_.h)) {
        uint64_t rem = wns0;
        if (static_cast<uint64_t>(end_now) >= static_cast<uint64_t>(last_commit_ns_)) {
          uint64_t elapsed = static_cast<uint64_t>(end_now) - static_cast<uint64_t>(last_commit_ns_);
          rem = elapsed < wns0 ? wns0 - elapsed : wns0;
        }
        uint64_t waitns = static_cast<uint64_t>(wait_us_) * 1000ULL;
        if ((sec_active || active_load) && rem > waitns) rem = waitns;
        if (rem < 100000ULL) rem = 100000ULL;
        if (rem > wns0) rem = wns0;
        uint32_t min_c = r0_cq_now + 1;
        if (active_load) {
          uint32_t scaled = static_cast<uint32_t>(wait_min_) / active_rings;
          if (scaled < 24) scaled = 24;
          if (rs0.open_conns > 0 && scaled > rs0.open_conns) scaled = rs0.open_conns;
          min_c = r0_cq_now + scaled;
          uint32_t cap = r0.cq_entries >> 2;
          if (min_c > cap) min_c = cap;
          if (min_c < r0_cq_now + 1) min_c = r0_cq_now + 1;
        }
        r0.enter_wait(min_c, static_cast<int64_t>(rem));
        prev_waited_ = true;
      } else if (active_load) {
        uint32_t scaled = static_cast<uint32_t>(wait_min_) / active_rings;
        if (scaled < 24) scaled = 24;
        if (rs0.open_conns > 0 && scaled > rs0.open_conns) scaled = rs0.open_conns;
        uint32_t mc = r0_cq_now + scaled;
        uint32_t cap = r0.cq_entries >> 2;
        if (mc > cap) mc = cap;
        if (mc < r0_cq_now + 1) mc = r0_cq_now + 1;
        r0.enter_wait(mc, static_cast<int64_t>(wait_us_) * 1000LL);
        prev_waited_ = true;
      } else {
        r0.enter_wait(r0_cq_now + 1, 1000000);
        prev_waited_ = true;
      }

      pass_count_++;
      cqes_sum_ += tot_cqes;
      st_passes_++;
      st_cqes_ += tot_cqes;
      if (stats_ && now - stat_at_ >= 1000000000LL) {
        char ckbuf[256];
        dbx_ck_stats(db_.h, ckbuf, sizeof ckbuf);
        std::fprintf(stderr,
                     "stats: pass=%llu cqes=%llu enobufs=%llu ready=%u oldest=%ums held=%u commits=%llu commitmax=%.2fms rings=%d open=%u ck{%.0f} %s\n",
                     (unsigned long long)st_passes_, (unsigned long long)st_cqes_,
                     (unsigned long long)st_enobufs_, ready_len_,
                     ready_len_ ? static_cast<unsigned>((now_ms - ready_q_[ready_head_ & MAX_QUEUE_MASK].queued_at_ms)) : 0u,
                     held_len_, (unsigned long long)st_commits_, st_commit_max_ns_ / 1e6, num_rings_,
                     rings_[0].open_conns, 0.0, ckbuf);
        st_passes_ = st_cqes_ = st_enobufs_ = st_commits_ = 0;
        st_commit_max_ns_ = 0;
        stat_at_ = now;
      }
    }
  }
};

void on_term(int) { std::exit(0); }

}  // namespace

int main() {
  ::mallopt(M_ARENA_MAX, 1);
  ::signal(SIGPIPE, SIG_IGN);
  ::signal(SIGTERM, on_term);
  ::signal(SIGINT, on_term);
  auto* srv = new Server();
  if (!srv->init()) return 1;
  srv->run();
}
