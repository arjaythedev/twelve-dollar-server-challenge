#pragma once
// Shared low-level definitions for the rewritten C++23 io_uring server.

#include <arpa/inet.h>
#include <fcntl.h>
#include <linux/io_uring.h>
#include <malloc.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace td {

inline uint64_t now_ns() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

inline void realtime(int64_t& sec, int64_t& nsec) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  sec = ts.tv_sec;
  nsec = ts.tv_nsec;
}

inline long env_long(const char* name, long def) {
  const char* v = std::getenv(name);
  if (!v || !v[0]) return def;
  char* end = nullptr;
  long x = std::strtol(v, &end, 10);
  return end && end != v ? x : def;
}

inline int env_int(const char* name, int def) { return static_cast<int>(env_long(name, def)); }

inline void* mmap_anon(size_t sz) {
  void* p = ::mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return p == MAP_FAILED ? nullptr : p;
}

// 2 MiB aligned anonymous mapping for transparent huge page collapse.
inline void* mmap_anon_2m(size_t sz) {
  if (sz == 0) sz = 4096;
  size_t round = (sz + 2097151ULL) & ~2097151ULL;
  size_t want = round + 2097152ULL;
  void* raw = ::mmap(nullptr, want, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (raw == MAP_FAILED) return nullptr;
  uintptr_t a = reinterpret_cast<uintptr_t>(raw);
  uintptr_t aligned = (a + 2097151ULL) & ~2097151ULL;
  if (aligned != a) ::munmap(raw, aligned - a);
  size_t tail = (a + want) - (aligned + round);
  if (tail) ::munmap(reinterpret_cast<void*>(aligned + round), tail);
  return reinterpret_cast<void*>(aligned);
}

inline void prefault(void* p, size_t n) {
  if (!p || !n) return;
  ::madvise(p, n, MADV_HUGEPAGE);
  ::madvise(p, n, MADV_POPULATE_READ);
}

inline void thp_collapse(void* p, size_t n) {
#ifdef MADV_COLLAPSE
  ::madvise(p, n, MADV_COLLAPSE);
#else
  (void)p; (void)n;
#endif
}

// Format unix time as the SQLite strftime('%Y-%m-%dT%H:%M:%fZ','now') representation.
// Writes exactly 24 bytes: YYYY-MM-DDTHH:MM:SS.mmmZ
inline void format_utc24(int64_t sec, int64_t nsec, char out[24]) {
  int64_t ms_total = sec * 1000 + nsec / 1000000;
  int64_t days = ms_total / 86400000;
  int64_t rem = ms_total % 86400000;
  if (rem < 0) { rem += 86400000; days -= 1; }
  int hh = static_cast<int>(rem / 3600000); rem %= 3600000;
  int mi = static_cast<int>(rem / 60000); rem %= 60000;
  int ss = static_cast<int>(rem / 1000);
  int ms = static_cast<int>(rem % 1000);
  // civil_from_days (Howard Hinnant)
  int64_t z = days + 719468;
  int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  uint64_t doe = static_cast<uint64_t>(z - era * 146097);
  uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  int64_t y = static_cast<int64_t>(yoe) + era * 400;
  uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  uint64_t mp = (5 * doy + 2) / 153;
  unsigned d = static_cast<unsigned>(doy - (153 * mp + 2) / 5 + 1);
  unsigned m = static_cast<unsigned>(mp < 10 ? mp + 3 : mp - 9);
  y += (m <= 2);
  auto w2 = [&](char* p, unsigned v) { p[0] = static_cast<char>('0' + v / 10); p[1] = static_cast<char>('0' + v % 10); };
  w2(out, static_cast<unsigned>(y / 100)); w2(out + 2, static_cast<unsigned>(y % 100));
  out[4] = '-'; w2(out + 5, m); out[7] = '-'; w2(out + 8, d); out[10] = 'T';
  w2(out + 11, static_cast<unsigned>(hh)); out[13] = ':';
  w2(out + 14, static_cast<unsigned>(mi)); out[16] = ':';
  w2(out + 17, static_cast<unsigned>(ss)); out[19] = '.';
  out[20] = static_cast<char>('0' + ms / 100); out[21] = static_cast<char>('0' + (ms / 10) % 10);
  out[22] = static_cast<char>('0' + ms % 10); out[23] = 'Z';
}

// ---------------- Connection record (32 bytes, half a cache line) ----------------
inline constexpr uint16_t CF_ALIVE       = 1u << 0;
inline constexpr uint16_t CF_CLOSING     = 1u << 1;
inline constexpr uint16_t CF_CLOSE_AFTER = 1u << 2;
inline constexpr uint16_t CF_SEND_BUSY   = 1u << 3;
inline constexpr uint16_t CF_PEER_EOF    = 1u << 4;
inline constexpr uint16_t CF_READ_QUEUED = 1u << 5;
inline constexpr uint16_t CF_IN_READY    = 1u << 6;
inline constexpr uint16_t CF_IN_HELD     = 1u << 7;
inline constexpr uint16_t CF_STAGED      = 1u << 8;
inline constexpr uint16_t CF_READ_INFLIGHT = 1u << 9;

struct Conn {
  uint8_t* part;            // raw bytes of an incomplete / deferred request
  const uint8_t* send_ptr;  // bytes currently being sent (arena or static)
  uint32_t gen;
  int32_t part_len;
  uint32_t send_len_arena;  // low 24 bits length, high 8 bits arena id (int8, -1 = static)
  uint16_t part_cap;        // bytes
  uint16_t flags;
};
static_assert(sizeof(Conn) == 32, "Conn must stay 32 bytes");

inline uint32_t pack_send_len(uint32_t len, int arena) {
  return (len & 0x00FFFFFFu) | (static_cast<uint32_t>(static_cast<uint8_t>(static_cast<int8_t>(arena))) << 24);
}
inline uint32_t send_len_of(uint32_t packed) { return packed & 0x00FFFFFFu; }
inline int send_arena_of(uint32_t packed) { return static_cast<int8_t>(static_cast<uint8_t>(packed >> 24)); }

struct RqEntry { uint32_t slot, gen; };

// Ready request descriptor queued under overload (24 bytes, zero raw-byte copies for reads).
inline constexpr uint8_t RREQ_PART_FALLBACK = 0;
inline constexpr uint8_t RREQ_FEED          = 1;
inline constexpr uint8_t RREQ_GET_POST      = 2;
inline constexpr uint8_t RREQ_HEALTH        = 3;
inline constexpr uint8_t RREQ_ERR           = 4;  // aux = error id
struct ReadyReq {
  int64_t post_id;
  uint32_t slot;
  uint32_t gen;
  uint32_t queued_at_ms;
  uint8_t ring;
  uint8_t kind;
  uint8_t flags;  // bit0 keep_alive
  uint8_t aux;
};
static_assert(sizeof(ReadyReq) == 24, "ReadyReq must stay 24 bytes");

// Pre-validated write waiting for the write window (44 -> 48 bytes).
inline constexpr uint8_t WROUTE_LIKE = 0;
inline constexpr uint8_t WROUTE_CREATE = 1;
struct HeldWrite {
  int64_t uid;
  int64_t post_id;
  uint32_t slot;
  uint32_t gen;
  uint32_t body_off;
  uint32_t uname_off;
  uint32_t queued_at_ms;
  uint16_t body_len;
  uint16_t uname_len;
  uint8_t ring;
  uint8_t route;
  uint8_t flags;  // bit0 keep_alive
  uint8_t pad;
};
static_assert(sizeof(HeldWrite) <= 48, "HeldWrite size");

// Response staged until the pass transaction commits (24 bytes).
inline constexpr uint8_t SRF_CLOSE_AFTER = 1;
inline constexpr uint8_t SRF_TOUCHED_DB  = 2;
struct StagedResp {
  const uint8_t* ptr;
  int32_t len;
  uint32_t slot;
  uint32_t gen;
  int16_t arena_id;
  uint8_t ring;
  uint8_t flags;
};
static_assert(sizeof(StagedResp) == 24, "StagedResp size");

// Output arena (1 MiB mmap region, bump allocated, refcounted per response).
struct Arena {
  uint8_t* buf;
  int64_t pos;
  int32_t refs;
  bool in_use;
};

}  // namespace td
