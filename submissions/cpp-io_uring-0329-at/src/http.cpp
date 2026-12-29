#include "http.hpp"

#include <cstring>

namespace td {
namespace {

constexpr size_t kMaxHead = 16 * 1024;
constexpr size_t kMaxBody = 1024 * 1024;

inline const uint8_t* trim_ws(const uint8_t* s, size_t& n) {
  while (n > 0 && (s[0] == ' ' || s[0] == '\t')) { s++; n--; }
  while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t')) n--;
  return s;
}

inline bool eq_ci(const uint8_t* a, size_t n, const char* lower) {
  size_t m = std::strlen(lower);
  if (n != m) return false;
  for (size_t i = 0; i < n; i++) {
    uint8_t c = a[i];
    if (c >= 'A' && c <= 'Z') c = static_cast<uint8_t>(c + 32);
    if (c != static_cast<uint8_t>(lower[i])) return false;
  }
  return true;
}

inline bool starts_ci(const uint8_t* a, size_t n, const char* lower) {
  size_t m = std::strlen(lower);
  if (n < m) return false;
  for (size_t i = 0; i < m; i++) {
    uint8_t c = a[i];
    if (c >= 'A' && c <= 'Z') c = static_cast<uint8_t>(c + 32);
    if (c != static_cast<uint8_t>(lower[i])) return false;
  }
  return true;
}

}  // namespace

HP http_parse(const uint8_t* buf, size_t len, HttpReq& out) {
  const auto partial = [&]() { return len > kMaxHead ? HP::Bad : HP::Partial; };
  const uint8_t* nl = static_cast<const uint8_t*>(std::memchr(buf, '\n', len));
  if (!nl) return partial();
  size_t nl_pos = static_cast<size_t>(nl - buf);
  size_t line_len = nl_pos;
  if (line_len > 0 && buf[line_len - 1] == '\r') line_len--;
  const uint8_t* line = buf;
  const uint8_t* sp1 = static_cast<const uint8_t*>(std::memchr(line, ' ', line_len));
  if (!sp1) return HP::Bad;
  size_t method_len = static_cast<size_t>(sp1 - line);
  const uint8_t* rest = sp1 + 1;
  size_t rest_len = line_len - method_len - 1;
  const uint8_t* sp2 = static_cast<const uint8_t*>(std::memchr(rest, ' ', rest_len));
  if (!sp2) return HP::Bad;
  size_t target_len = static_cast<size_t>(sp2 - rest);
  const uint8_t* version = sp2 + 1;
  size_t version_len = rest_len - target_len - 1;
  if (method_len == 0 || target_len == 0 || version_len < 7 ||
      std::memcmp(version, "HTTP/1.", 7) != 0)
    return HP::Bad;
  bool keep_alive = version_len >= 8 && version[7] == '1';
  const uint8_t* q = static_cast<const uint8_t*>(std::memchr(rest, '?', target_len));
  size_t path_len = q ? static_cast<size_t>(q - rest) : target_len;
  uint8_t method = M_OTHER;
  if (method_len == 3 && std::memcmp(line, "GET", 3) == 0) method = M_GET;
  else if (method_len == 4 && std::memcmp(line, "POST", 4) == 0) method = M_POST;

  const uint8_t* auth = nullptr;
  size_t auth_len = 0;
  bool has_auth = false;
  size_t body_len = 0;
  size_t pos = nl_pos + 1;
  for (;;) {
    if (pos >= len) return partial();
    const uint8_t* n2 =
        static_cast<const uint8_t*>(std::memchr(buf + pos, '\n', len - pos));
    if (!n2) return partial();
    size_t n = static_cast<size_t>(n2 - (buf + pos));
    const uint8_t* l = buf + pos;
    pos += n + 1;
    size_t l_len = n;
    if (l_len > 0 && l[l_len - 1] == '\r') l_len--;
    if (l_len == 0) break;
    if (pos > kMaxHead) return HP::Bad;
    const uint8_t* colon = static_cast<const uint8_t*>(std::memchr(l, ':', l_len));
    if (!colon) continue;
    size_t name_len = static_cast<size_t>(colon - l);
    const uint8_t* value = colon + 1;
    size_t value_len = l_len - name_len - 1;
    if (name_len == 13 && eq_ci(l, name_len, "authorization")) {
      auth = trim_ws(value, value_len);
      auth_len = value_len;
      has_auth = true;
    } else if (name_len == 14 && eq_ci(l, name_len, "content-length")) {
      value = trim_ws(value, value_len);
      if (value_len == 0 || value_len > 9) return HP::Bad;
      size_t v = 0;
      for (size_t i = 0; i < value_len; i++) {
        uint8_t c = value[i];
        if (c < '0' || c > '9') return HP::Bad;
        v = v * 10 + static_cast<size_t>(c - '0');
      }
      if (v > kMaxBody) return HP::Bad;
      body_len = v;
    } else if (name_len == 17 && eq_ci(l, name_len, "transfer-encoding")) {
      return HP::Bad;
    } else if (name_len == 10 && eq_ci(l, name_len, "connection")) {
      const uint8_t* v = value;
      size_t vn = value_len;
      if (vn > 0 && v[vn - 1] == '\r') vn--;
      if (starts_ci(v, vn, "close")) keep_alive = false;
      else if (starts_ci(v, vn, "keep-alive")) keep_alive = true;
    }
  }
  if (len < pos + body_len) return partial();
  out.path = rest;
  out.path_len = static_cast<uint32_t>(path_len);
  out.auth = auth;
  out.auth_len = static_cast<uint32_t>(auth_len);
  out.has_auth = has_auth;
  out.body = buf + pos;
  out.body_len = static_cast<uint32_t>(body_len);
  out.total_len = static_cast<uint32_t>(pos + body_len);
  out.method = method;
  out.keep_alive = keep_alive;
  return HP::Done;
}

}  // namespace td
