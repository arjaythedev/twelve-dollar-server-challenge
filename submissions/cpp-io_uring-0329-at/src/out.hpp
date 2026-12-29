#pragma once
// Response body writer: bump writes into an arena slot with precomputed capacity.
#include <cstdint>
#include <cstring>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

#include "json.hpp"

namespace td {

inline constexpr uint32_t HEAD_ROOM = 128;

struct Out {
  uint8_t* p;
  uint8_t* end;

  inline void raw(const void* s, size_t n) {
    std::memcpy(p, s, n);
    p += n;
  }
  template <size_t N>
  inline void lit(const char (&s)[N]) {
    std::memcpy(p, s, N - 1);
    p += N - 1;
  }
  inline void byte(uint8_t c) { *p++ = c; }

  inline void u64(uint64_t v) {
    static constexpr char kD[] =
        "00010203040506070809101112131415161718192021222324252627282930313233343536373839"
        "40414243444546474849505152535455565758596061626364656667686970717273747576777879"
        "8081828384858687888990919293949596979899";
    if (v < 10) { *p++ = static_cast<uint8_t>('0' + v); return; }
    if (v < 100) {
      unsigned r = static_cast<unsigned>(v) * 2;
      p[0] = static_cast<uint8_t>(kD[r]); p[1] = static_cast<uint8_t>(kD[r + 1]); p += 2;
      return;
    }
    if (v < 1000000) {
      if (v < 10000) {
        unsigned a = static_cast<unsigned>(v) / 100;
        if (v < 1000) {
          *p++ = static_cast<uint8_t>('0' + a);
          unsigned r = (static_cast<unsigned>(v) - a * 100) * 2;
          p[0] = static_cast<uint8_t>(kD[r]); p[1] = static_cast<uint8_t>(kD[r + 1]); p += 2;
        } else {
          unsigned r = a * 2;
          unsigned r2 = (static_cast<unsigned>(v) - a * 100) * 2;
          p[0] = static_cast<uint8_t>(kD[r]); p[1] = static_cast<uint8_t>(kD[r + 1]);
          p[2] = static_cast<uint8_t>(kD[r2]); p[3] = static_cast<uint8_t>(kD[r2 + 1]); p += 4;
        }
        return;
      }
      unsigned u = static_cast<unsigned>(v);
      unsigned a = u / 10000;
      unsigned b = (u / 100) % 100;
      unsigned c = u % 100;
      unsigned r0 = a * 2, r1 = b * 2, r2 = c * 2;
      p[0] = static_cast<uint8_t>(kD[r0]); p[1] = static_cast<uint8_t>(kD[r0 + 1]);
      p[2] = static_cast<uint8_t>(kD[r1]); p[3] = static_cast<uint8_t>(kD[r1 + 1]);
      p[4] = static_cast<uint8_t>(kD[r2]); p[5] = static_cast<uint8_t>(kD[r2 + 1]); p += 6;
      return;
    }
    char buf[20];
    int i = 20;
    while (v >= 100) {
      uint64_t q = v / 100;
      unsigned c = static_cast<unsigned>(v - q * 100) * 2;
      buf[--i] = kD[c]; buf[--i] = kD[c + 1];
      v = q;
    }
    if (v >= 10) {
      unsigned r = static_cast<unsigned>(v) * 2;
      buf[--i] = kD[r + 1]; buf[--i] = kD[r];
    } else {
      buf[--i] = static_cast<char>('0' + v);
    }
    size_t len = static_cast<size_t>(20 - i);
    std::memcpy(p, buf + i, len);
    p += len;
  }
  inline void i64(int64_t v) {
    if (v < 0) {
      *p++ = '-';
      u64(static_cast<uint64_t>(-(v + 1)) + 1ULL);
    } else {
      u64(static_cast<uint64_t>(v));
    }
  }

  static inline void esc_byte(Out& o, uint8_t ch) {
    if (ch >= 0x20 && ch != '"' && ch != '\\') {
      *o.p++ = ch;
      return;
    }
    switch (ch) {
      case '"': o.raw("\\\"", 2); break;
      case '\\': o.raw("\\\\", 2); break;
      case '\n': o.raw("\\n", 2); break;
      case '\r': o.raw("\\r", 2); break;
      case '\t': o.raw("\\t", 2); break;
      case 8: o.raw("\\b", 2); break;
      case 12: o.raw("\\f", 2); break;
      default: {
        static constexpr char kHex[] = "0123456789abcdef";
        char e[6] = {'\\', 'u', '0', '0', kHex[ch >> 4], kHex[ch & 15]};
        o.raw(e, 6);
      }
    }
  }

  static inline uint64_t word_needs_escape(uint64_t w) {
    constexpr uint64_t ones = 0x0101010101010101ULL;
    constexpr uint64_t high = 0x8080808080808080ULL;
    uint64_t ctl = (w - ones * 0x20) & ~w;
    uint64_t q = w ^ (ones * static_cast<uint64_t>('"'));
    q = (q - ones) & ~q;
    uint64_t b = w ^ (ones * static_cast<uint64_t>('\\'));
    b = (b - ones) & ~b;
    return (ctl | q | b) & high;
  }

  inline void esc_scalar_rest(const uint8_t* s, size_t from, size_t n) {
    for (size_t j = from; j < n; j++) esc_byte(*this, s[j]);
  }

  // Writes n bytes of s with JSON escaping. Caller reserves >= 6*n + 8 bytes.
  // Clean text takes one pass: vector load -> store + mask; on the first dirty
  // byte the remaining string is escaped byte by byte.
  inline void esc(const uint8_t* s, size_t n) {
    size_t i = 0;
#if defined(__AVX512BW__)
    while (i + 64 <= n) {
      __m512i v = _mm512_loadu_si512(reinterpret_cast<const void*>(s + i));
      __mmask64 m = _mm512_cmplt_epu8_mask(v, _mm512_set1_epi8(0x1f)) |
                    _mm512_cmpeq_epi8_mask(v, _mm512_set1_epi8('"')) |
                    _mm512_cmpeq_epi8_mask(v, _mm512_set1_epi8('\\'));
      if (__builtin_expect(m != 0, 0)) { esc_scalar_rest(s, i, n); return; }
      _mm512_storeu_si512(reinterpret_cast<void*>(p), v);
      p += 64;
      i += 64;
    }
#endif
#if defined(__AVX2__)
    while (i + 32 <= n) {
      __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + i));
      __m256i ctl = _mm256_cmpeq_epi8(_mm256_min_epu8(v, _mm256_set1_epi8(0x1f)), v);
      __m256i q = _mm256_cmpeq_epi8(v, _mm256_set1_epi8('"'));
      __m256i bs = _mm256_cmpeq_epi8(v, _mm256_set1_epi8('\\'));
      uint32_t m = static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_or_si256(ctl, _mm256_or_si256(q, bs))));
      if (__builtin_expect(m != 0, 0)) { esc_scalar_rest(s, i, n); return; }
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(p), v);
      p += 32;
      i += 32;
    }
#endif
    while (i + 8 <= n) {
      uint64_t w;
      std::memcpy(&w, s + i, 8);
      if (__builtin_expect(word_needs_escape(w) != 0, 0)) { esc_scalar_rest(s, i, n); return; }
      std::memcpy(p, &w, 8);
      p += 8;
      i += 8;
    }
    if (i < n) {
      if (n >= 8) {
        uint64_t w;
        std::memcpy(&w, s + n - 8, 8);
        if (__builtin_expect(word_needs_escape(w) != 0, 0)) { esc_scalar_rest(s, i, n); return; }
        std::memcpy(p + (static_cast<ptrdiff_t>(n - i) - 8), &w, 8);
        p += n - i;
      } else {
        esc_scalar_rest(s, i, n);
      }
    }
  }
};

inline uint32_t digits_u64(uint64_t v) {
  if (v < 10) return 1;
  if (v < 100) return 2;
  if (v < 1000) return 3;
  if (v < 10000) return 4;
  if (v < 100000) return 5;
  if (v < 1000000) return 6;
  if (v < 10000000) return 7;
  if (v < 100000000) return 8;
  if (v < 1000000000) return 9;
  if (v < 10000000000ULL) return 10;
  if (v < 100000000000ULL) return 11;
  if (v < 1000000000000ULL) return 12;
  if (v < 10000000000000ULL) return 13;
  if (v < 100000000000000ULL) return 14;
  if (v < 1000000000000000ULL) return 15;
  if (v < 10000000000000000ULL) return 16;
  if (v < 100000000000000000ULL) return 17;
  if (v < 1000000000000000000ULL) return 18;
  if (v < 10000000000000000000ULL) return 19;
  return 20;
}
inline uint32_t digits_i64(int64_t v) {
  return v < 0 ? 1 + digits_u64(static_cast<uint64_t>(-(v + 1)) + 1ULL)
               : digits_u64(static_cast<uint64_t>(v));
}

}  // namespace td
