#include "row.h"
#include <algorithm>
#include <arpa/inet.h>
#include <charconv>
#include <cstring>
#include <ctime>
#include <emmintrin.h>
#include <jansson.h>
#include <liburing.h>
#include <memory>
#include <netinet/tcp.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/params.h>
#include <signal.h>
#include <sqlite3.h>
#include <stdexcept>
#include <string>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <unistd.h>
#include <vector>
using namespace std;
using View = string_view;
extern "C" {
int layout(sqlite3 *);
void release_reads();
int lookup(int64_t, void *, void (*)(void *, Row *));
}
static sqlite3 *db;
static EVP_MAC_CTX *signer;
static void initSigner() {
  auto mac = EVP_MAC_fetch(nullptr, "HMAC", nullptr);
  signer = EVP_MAC_CTX_new(mac);
  EVP_MAC_free(mac);
  char digest[] = "SHA256";
  OSSL_PARAM params[] = {
      OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, digest, 0),
      OSSL_PARAM_construct_end()};
  auto key = getenv("JWT_SECRET");
  if (!signer || !key ||
      !EVP_MAC_init(signer, (const unsigned char *)key, strlen(key), params))
    throw runtime_error("HMAC setup");
}
static time_t started;
static sqlite3_stmt *singlePost, *timeline, *createPost, *addLike, *health;
static void sql(const char *s) {
  if (sqlite3_exec(db, s, nullptr, nullptr, nullptr))
    throw runtime_error(sqlite3_errmsg(db));
}
static sqlite3_stmt *prepare(string s) {
  sqlite3_stmt *q;
  if (sqlite3_prepare_v2(db, s.c_str(), -1, &q, nullptr))
    throw runtime_error(sqlite3_errmsg(db));
  return q;
}
static void init() {
  if (sqlite3_open_v2(getenv("SQLITE_PATH"), &db, SQLITE_OPEN_READWRITE,
                      nullptr))
    throw runtime_error("database");
  sqlite3_busy_timeout(db, 3000);
  sql("PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL; PRAGMA "
      "cache_size=-32768; PRAGMA wal_autocheckpoint=0;");
  string base =
      "SELECT p.id,p.body,p.created_at,u.username,(SELECT count(*) FROM likes "
      "WHERE post_id=p.id) FROM posts p JOIN users u ON u.id=p.user_id ";
  timeline = prepare(base + "ORDER BY p.created_at DESC,p.id DESC LIMIT 20");
  singlePost = prepare(base + "WHERE p.id=?");
  createPost = prepare(
      "INSERT INTO posts(user_id,body) VALUES(?,?) RETURNING id,created_at");
  addLike = prepare(
      "INSERT INTO likes(user_id,post_id) SELECT ?,? WHERE EXISTS(SELECT 1 "
      "FROM posts WHERE id=?) ON CONFLICT(user_id,post_id) DO NOTHING");
  health = prepare("SELECT 1");
  if (!layout(db))
    throw runtime_error("schema");
}
static int64_t number(View s) {
  int64_t n;
  auto [p, e] = from_chars(s.data(), s.data() + s.size(), n);
  return e == errc{} && p == s.end() && n > 0 ? n : 0;
}
static void digits(string &s, int64_t n) {
  char b[24];
  s.append(b, to_chars(b, b + 24, n).ptr);
}
static void quote(string &s, View x) {
  s += '"';
  size_t start = 0;
  for (size_t i = 0; i < x.size(); i++) {
    // Skip complete blocks with no JSON metacharacters or control bytes.
    while (i + 16 <= x.size()) {
      auto v = _mm_loadu_si128((const __m128i *)(x.data() + i));
      auto low = _mm_cmpeq_epi8(_mm_min_epu8(v, _mm_set1_epi8(31)), v);
      auto special = _mm_or_si128(_mm_cmpeq_epi8(v, _mm_set1_epi8(34)),
                                  _mm_cmpeq_epi8(v, _mm_set1_epi8(92)));
      unsigned mask = _mm_movemask_epi8(_mm_or_si128(low, special));
      if (mask) {
        i += __builtin_ctz(mask);
        break;
      }
      i += 16;
    }
    if (i == x.size())
      break;
    unsigned char c = x[i];
    if (c >= 32 && c != '"' && c != '\\')
      continue;
    s.append(x.substr(start, i - start));
    start = i + 1;
    if (c >= 32) {
      s += '\\';
      s += c;
    } else {
      const char *codes = "\b\f\n\r\t";
      const char *p = c ? strchr(codes, c) : nullptr;
      if (p) {
        s += '\\';
        s += "bfnrt"[p - codes];
      } else {
        char buf[7];
        snprintf(buf, 7, "\\u%04x", c);
        s += buf;
      }
    }
  }
  s.append(x.substr(start));
  s += '"';
}
static void emit(void *out, Row *r) {
  auto &s = *static_cast<string *>(out);
  // Reserve once for ordinary strings. Escaping may grow the buffer further.
  s.reserve(s.size() + 112 + r->nb + r->nd + r->na);
  if (s.back() == '}')
    s += ',';
  s += "{\"id\":";
  digits(s, r->id);
  s += ",\"body\":";
  quote(s, View(r->body, r->nb));
  s += ",\"created_at\":";
  quote(s, View(r->date, r->nd));
  s += ",\"author\":";
  quote(s, View(r->author, r->na));
  s += ",\"like_count\":";
  digits(s, r->likes);
  s += '}';
}
static int errorBody(string &s, int code, const char *msg) {
  s = "{\"error\":\"";
  s += msg;
  s += "\"}";
  return code;
}
static const char *col(sqlite3_stmt *q, int i) {
  return (const char *)sqlite3_column_text(q, i);
}
static int readPosts(string &s, int64_t id) {
  s += id ? "{\"post\":" : "{\"posts\":[";
  auto initial = s.size();
  if (!lookup(id, &s, emit)) {
    s.resize(initial);
    auto q = id ? singlePost : timeline;
    if (id)
      sqlite3_bind_int64(q, 1, id);
    int rc;
    while ((rc = sqlite3_step(q)) == SQLITE_ROW) {
      Row r{sqlite3_column_int64(q, 0),
            sqlite3_column_int64(q, 4),
            col(q, 1),
            col(q, 2),
            col(q, 3),
            sqlite3_column_bytes(q, 1),
            sqlite3_column_bytes(q, 2),
            sqlite3_column_bytes(q, 3)};
      emit(&s, &r);
    }
    sqlite3_reset(q);
    if (rc != SQLITE_DONE)
      throw runtime_error("read");
    if (id && s.size() == initial)
      return 404;
  }
  s += id ? "}" : "]}";
  return 200;
}
using Json = unique_ptr<json_t, decltype(&json_decref)>;
static Json parse(View v) {
  return Json(
      json_loadb(v.data(), v.size(),
                 JSON_DECODE_ANY | JSON_REJECT_DUPLICATES | JSON_ALLOW_NUL,
                 nullptr),
      json_decref);
}
static string decode(View v) {
  string t(v);
  for (char &c : t) {
    if (c == '-')
      c = '+';
    else if (c == '_')
      c = '/';
    else if (!isalnum((unsigned char)c))
      return {};
  }
  size_t pad = (4 - t.size() % 4) % 4;
  if (pad > 2)
    return {};
  t.append(pad, '=');
  string out(t.size() + 4, 0);
  int n = EVP_DecodeBlock((unsigned char *)out.data(),
                          (const unsigned char *)t.data(), t.size());
  if (n < (int)pad)
    return {};
  out.resize(n - pad);
  return out;
}
static int writeRequest(string &s, View path, View auth, View payload) {
  if (!auth.starts_with("Bearer "))
    return errorBody(s, 401, "missing bearer token");
  auth.remove_prefix(7);
  auto first = auth.find('.'), last = auth.rfind('.');
  auto invalid = [&] { return errorBody(s, 401, "invalid or expired token"); };
  if (first == last || auth.size() - last != 44)
    return invalid();
  unsigned char mac[32], encoded[45];
  // Retain the key schedule only. Authenticate the full message every time.
  size_t len = 0;
  if (!EVP_MAC_init(signer, nullptr, 0, nullptr) ||
      !EVP_MAC_update(signer, (const unsigned char *)auth.data(), last) ||
      !EVP_MAC_final(signer, mac, &len, sizeof mac) || len != sizeof mac)
    return invalid();
  EVP_EncodeBlock(encoded, mac, 32);
  for (int i = 0; i < 43; i++) {
    if (encoded[i] == '+')
      encoded[i] = '-';
    if (encoded[i] == '/')
      encoded[i] = '_';
  }
  if (CRYPTO_memcmp(encoded, auth.data() + last + 1, 43))
    return invalid();
  auto header = parse(decode(auth.substr(0, first)));
  auto token = parse(decode(auth.substr(first + 1, last - first - 1)));
  auto alg = json_object_get(header.get(), "alg");
  auto exp = json_object_get(token.get(), "exp");
  if (json_string_length(alg) != 5 ||
      memcmp(json_string_value(alg), "HS256", 5) ||
      json_number_value(exp) <= time(nullptr))
    return invalid();
  auto sub = json_object_get(token.get(), "sub"),
       name = json_object_get(token.get(), "username");
  auto uid = json_is_string(sub)
                 ? number({json_string_value(sub), json_string_length(sub)})
                 : 0;
  if (!uid || !json_is_string(name))
    return errorBody(s, 401, "invalid token payload");
  release_reads();
  if (path != "/posts") {
    auto id = number(path.substr(7, path.size() - 12));
    if (!id)
      return errorBody(s, 400, "invalid post id");
    auto q = addLike;
    sqlite3_bind_int64(q, 1, uid);
    sqlite3_bind_int64(q, 2, id);
    sqlite3_bind_int64(q, 3, id);
    int rc = sqlite3_step(q);
    sqlite3_reset(q);
    if (rc != SQLITE_DONE)
      throw runtime_error("like");
    bool repeat = !sqlite3_changes(db);
    if (repeat) {
      sqlite3_bind_int64(singlePost, 1, id);
      rc = sqlite3_step(singlePost);
      sqlite3_reset(singlePost);
      if (rc == SQLITE_DONE)
        return errorBody(s, 404, "post not found");
      if (rc != SQLITE_ROW)
        throw runtime_error("post");
    }
    s = "{\"liked\":true,\"already_liked\":";
    s += repeat ? "true" : "false";
    s += ",\"post_id\":";
    digits(s, id);
    s += '}';
    return repeat ? 200 : 201;
  }
  auto obj = parse(payload);
  if (!obj)
    return errorBody(s, 400, "malformed JSON body");
  auto b = json_object_get(obj.get(), "body");
  View body = json_is_string(b)
                  ? View(json_string_value(b), json_string_length(b))
                  : View{};
  // Jansson validated UTF-8. Trim Unicode White_Space at code point boundaries.
  auto space = [](View v) {
    if (v.size() == 1)
      return !!isspace((unsigned char)v[0]);
    return v == "\u0085" || v == "\u00a0" || v == "\u1680" ||
           (v >= "\u2000" && v <= "\u200a") || v == "\u2028" || v == "\u2029" ||
           v == "\u202f" || v == "\u205f" || v == "\u3000" || v == "\ufeff";
  };
  size_t firstText = body.size(), afterText = 0;
  for (size_t i = 0; i < body.size();) {
    size_t j = i + 1;
    while (j < body.size() && (body[j] & 192) == 128)
      ++j;
    if (!space(body.substr(i, j - i))) {
      firstText = min(firstText, i);
      afterText = j;
    }
    i = j;
  }
  body = afterText ? body.substr(firstText, afterText - firstText) : View{};
  if (body.empty())
    return errorBody(s, 400, "body is required");
  if (count_if(body.begin(), body.end(),
               [](char c) { return (c & 192) != 128; }) > 500)
    return errorBody(s, 400, "body must be at most 500 characters");
  auto q = createPost;
  sqlite3_bind_int64(q, 1, uid);
  sqlite3_bind_text(q, 2, body.data(), body.size(), SQLITE_TRANSIENT);
  int rc = sqlite3_step(q);
  if (rc == SQLITE_ROW) {
    Row r{sqlite3_column_int64(q, 0),
          0,
          body.data(),
          col(q, 1),
          json_string_value(name),
          (int)body.size(),
          sqlite3_column_bytes(q, 1),
          (int)json_string_length(name)};
    s = "{\"post\":";
    emit(&s, &r);
    s += '}';
    rc = sqlite3_step(q);
  }
  sqlite3_reset(q);
  if (rc != SQLITE_DONE)
    throw runtime_error("create");
  return 201;
}
static int route(string &s, View method, View path, View auth, View payload) {
  if (method == "GET") {
    if (path == "/feed")
      return readPosts(s, 0);
    if (path.starts_with("/posts/") && path.find('/', 7) == View::npos) {
      auto id = number(path.substr(7));
      if (!id)
        return errorBody(s, 400, "invalid post id");
      if (readPosts(s, id) == 404)
        return errorBody(s, 404, "post not found");
      return 200;
    }
    if (path == "/health") {
      int rc = sqlite3_step(health);
      sqlite3_reset(health);
      if (rc != SQLITE_ROW) {
        s = R"({"status":"degraded","db":"unreachable","error":"SELECT 1 failed"})";
        return 503;
      }
      s = R"({"status":"ok","db":"ok","uptime_s":)";
      digits(s, time(nullptr) - started);
      s += '}';
      return 200;
    }
  }
  if (method == "POST" &&
      (path == "/posts" || (path.starts_with("/posts/") && path.size() >= 12 &&
                            path.ends_with("/like"))))
    return writeRequest(s, path, auth, payload);
  return errorBody(s, 404, "not found");
}
struct Stream {
  string input, output, queued;
  size_t sent = 0;
  bool finish = false;
};
static string body;
static void respond(Stream &c, int code) {
  const char *reason = code == 200   ? "200 OK"
                       : code == 201 ? "201 Created"
                       : code == 400 ? "400 Bad Request"
                       : code == 401 ? "401 Unauthorized"
                       : code == 404 ? "404 Not Found"
                       : code == 503 ? "503 Service Unavailable"
                                     : "500 Internal Server Error";
  c.output += "HTTP/1.1 ";
  c.output += reason;
  c.output += "\r\nContent-Type: application/json\r\nContent-Length: ";
  digits(c.output, body.size());
  if (c.finish)
    c.output += "\r\nConnection: close";
  c.output += "\r\n\r\n";
  c.output += body;
}
static void process(Stream &c, View data) {
  if (!c.input.empty()) {
    c.input.append(data);
    data = c.input;
  }
  while (!data.empty()) {
    size_t end = data.find("\r\n\r\n");
    if (end == View::npos) {
      if (data.size() > 16384)
        goto bad;
      break;
    }
    View line = data.substr(0, data.find("\r\n"));
    size_t a = line.find(' '), b = line.rfind(' ');
    if (a == View::npos || a == b || line.substr(b + 1) != "HTTP/1.1")
      goto bad;
    View auth;
    size_t length = 0;
    bool haveLength = false;
    for (size_t pos = line.size() + 2; pos < end;) {
      size_t next = data.find("\r\n", pos);
      auto h = data.substr(pos, next - pos);
      pos = next + 2;
      auto sep = h.find(':');
      if (!sep || sep == View::npos)
        goto bad;
      View value = h.substr(sep + 1);
      while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
        value.remove_prefix(1);
      auto is = [&](View key) {
        return sep == key.size() && !strncasecmp(h.data(), key.data(), sep);
      };
      if (is("Content-Length")) {
        auto [p, e] =
            from_chars(value.data(), value.data() + value.size(), length);
        if (haveLength || e != errc{} || p != value.end() || length > 16384)
          goto bad;
        haveLength = true;
      } else if (is("Authorization"))
        auth = value;
      else if (is("Transfer-Encoding"))
        goto bad;
      else if (is("Connection") && value.size() == 5 &&
               !strncasecmp(value.data(), "close", 5))
        c.finish = true;
    }
    if (data.size() < end + 4 + length)
      break;
    body.clear();
    auto method = line.substr(0, a), path = line.substr(a + 1, b - a - 1);
    auto id = path.starts_with("/posts/") ? number(path.substr(7)) : 0;
    if (method == "GET" && !c.finish && (path == "/feed" || id)) {
      // Reserve the length field so SQLite rows go directly into the send
      // buffer. Fill the field right-aligned with HTTP optional whitespace.
      auto offset = c.output.size();
      c.output += "HTTP/1.1 200 OK\r\nContent-Type: "
                  "application/json\r\nContent-Length:           \r\n\r\n";
      auto start = c.output.size();
      if (readPosts(c.output, id) == 200) {
        char digits[16];
        auto size =
            to_chars(digits, digits + 16, c.output.size() - start).ptr - digits;
        memcpy(c.output.data() + start - 4 - size, digits, size);
      } else {
        c.output.resize(offset);
        respond(c, errorBody(body, 404, "post not found"));
      }
    } else {
      int code = route(body, method, path, auth, data.substr(end + 4, length));
      respond(c, code);
    }
    data.remove_prefix(end + 4 + length);
    if (c.finish || c.output.size() > 1048576) {
      c.finish = true;
      return;
    }
  }
  if (c.input.empty())
    c.input.assign(data);
  else
    c.input.erase(0, c.input.size() - data.size());
  return;
bad:
  c.finish = true;
  respond(c, errorBody(body, 400, "bad request"));
}
// A multishot receive owns the read side until its terminal CQE. Output
// referenced by an in-flight SEND never moves, even with pipelined input.
constexpr unsigned N = 1024, CHUNK = 2048, WIDTH = 6;
enum Op : unsigned { Accept, Read, Write, Close, Cancel };
struct Lane {
  io_uring ring{};
  io_uring_buf_ring *pool = nullptr;
  char *bytes = nullptr;
  vector<Stream *> slots, spare;
  enum State : unsigned char { Idle, Receiving, Stopping };
  vector<State> state;
  unsigned live = 0, pending = 0;
  int listener;
  bool setup(int fd, unsigned capacity) {
    listener = fd;
    slots.resize(capacity);
    state.resize(capacity);
    io_uring_params p{};
    p.flags = IORING_SETUP_TASKRUN_FLAG | IORING_SETUP_SINGLE_ISSUER |
              IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_CQSIZE;
    p.cq_entries = 8192;
    if (io_uring_queue_init_params(4096, &ring, &p) < 0)
      return false;
    io_uring_register_ring_fd(&ring);
    if (io_uring_register_files_sparse(&ring, capacity) < 0)
      return false;
    pool = (io_uring_buf_ring *)aligned_alloc(4096, N * sizeof(io_uring_buf));
    if (!pool)
      return false;
    io_uring_buf_ring_init(pool);
    io_uring_buf_reg reg{};
    reg.ring_addr = (uintptr_t)pool;
    reg.ring_entries = N;
    reg.bgid = 1;
    int rc = io_uring_register_buf_ring(&ring, &reg, 0);
    if (rc == -EINVAL) {
      reg.resv[0] = 1;
      rc = io_uring_register_buf_ring(&ring, &reg, 0);
    }
    if (rc < 0)
      return false;
    bytes = new char[N * CHUNK];
    for (unsigned i = 0; i < N; i++)
      recycle(i);
    return true;
  }
  void recycle(unsigned i) {
    io_uring_buf_ring_add(pool, bytes + i * CHUNK, CHUNK, i, N - 1, 0);
    io_uring_buf_ring_advance(pool, 1);
  }
  void queue(Op op, unsigned fd) {
    auto q = io_uring_get_sqe(&ring);
    if (!q)
      throw runtime_error("submission queue full");
    if (op == Accept) {
      io_uring_prep_accept(q, listener, nullptr, nullptr, 0);
      q->file_index = IORING_FILE_INDEX_ALLOC;
      pending++;
    } else if (op == Close) {
      io_uring_prep_close_direct(q, fd);
    } else if (op == Read) {
      io_uring_prep_recv_multishot(q, fd, nullptr, 0, 0);
      state[fd] = Receiving;
      q->flags = IOSQE_FIXED_FILE | IOSQE_BUFFER_SELECT;
      q->buf_group = 1;
    } else if (op == Cancel) {
      state[fd] = Stopping;
      io_uring_prep_cancel64(q, (uint64_t(Read) << 32) | fd, 0);
    } else {
      auto &c = *slots[fd];
      io_uring_prep_send(q, fd, c.output.data() + c.sent,
                         c.output.size() - c.sent, MSG_NOSIGNAL);
      q->flags = IOSQE_FIXED_FILE;
    }
    q->user_data = (uint64_t(op) << 32) | fd;
  }
  void release(unsigned fd) {
    Stream *c = slots[fd];
    slots[fd] = nullptr;
    if (!c)
      return;
    if (spare.size() < 512 && c->output.capacity() < 32768 &&
        c->queued.capacity() < 32768 && c->input.capacity() < 4096) {
      c->queued.clear();
      c->output.clear();
      c->input.clear();
      c->sent = 0;
      c->finish = false;
      spare.push_back(c);
    } else
      delete c;
  }
  void complete(const io_uring_cqe &e) {
    unsigned fd = e.user_data;
    Op op = Op(e.user_data >> 32);
    int n = e.res;
    if (op == Accept) {
      --pending;
      if (n >= 0) {
        ++live;
        queue(Read, n);
      }
      return;
    }
    if (op == Close) {
      --live;
      return;
    }
    if (op == Cancel)
      return;
    Stream *&c = slots[fd];
    if (op == Read) {
      unsigned bid = e.flags >> IORING_CQE_BUFFER_SHIFT;
      bool stopping = state[fd] == Stopping;
      if (!(e.flags & IORING_CQE_F_MORE))
        state[fd] = Idle;
      if (stopping) {
        if (e.flags & IORING_CQE_F_BUFFER)
          recycle(bid);
        if (state[fd] == Idle)
          queue(Close, fd);
        return;
      }
      if (n <= 0) {
        if (e.flags & IORING_CQE_F_BUFFER)
          recycle(bid);
        if (n == -ENOBUFS || n == -EAGAIN) {
          if (state[fd] == Idle)
            queue(Read, fd);
        } else if (c && !c->output.empty())
          c->finish = true;
        else
          stop(fd);
        return;
      }
      if (!c) {
        if (spare.empty())
          c = new Stream;
        else {
          c = spare.back();
          spare.pop_back();
        }
      }
      bool sending = !c->output.empty();
      if (!c->finish) {
        // Swapping the two heap buffers keeps the submitted pointer stable.
        if (sending)
          c->output.swap(c->queued);
        process(*c, View(bytes + bid * CHUNK, n));
        if (sending)
          c->output.swap(c->queued);
      }
      recycle(bid);
      if (!sending && !c->output.empty())
        queue(Write, fd);
      if (state[fd] == Idle && !c->finish)
        queue(Read, fd);
      return;
    }
    if (n <= 0) {
      stop(fd);
      return;
    }
    c->sent += n;
    if (c->sent < c->output.size()) {
      queue(Write, fd);
      return;
    }
    c->sent = 0;
    c->output.clear();
    if (!c->queued.empty()) {
      c->output.swap(c->queued);
      queue(Write, fd);
    } else if (c->finish)
      stop(fd);
    else if (c->input.empty())
      release(fd);
  }
  void stop(unsigned fd) {
    release(fd);
    queue(state[fd] == Idle ? Close : Cancel, fd);
  }
  void arm() {
    while (pending < 96 && pending + live < slots.size())
      queue(Accept, 0);
  }
};
static Lane lanes[WIDTH];
static int listenOn() {
  int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
  setsockopt(fd, IPPROTO_TCP, TCP_DEFER_ACCEPT, &one, sizeof(one));
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(atoi(getenv("PORT")));
  if (inet_pton(AF_INET, getenv("HOST"), &a.sin_addr) != 1 ||
      bind(fd, (sockaddr *)&a, sizeof a) || listen(fd, 4096))
    throw runtime_error("listen");
  return fd;
}
// Fork before opening any SQLite connections. The helper is the only
// checkpointer. It never writes application data or enters the network loop.
static void checkpoint() {
  int ready[2];
  if (pipe(ready))
    throw runtime_error("pipe");
  auto parent = getpid();
  auto pid = fork();
  if (pid < 0)
    throw runtime_error("fork");
  if (pid) {
    close(ready[0]);
    init();
    if (write(ready[1], "r", 1) != 1)
      throw runtime_error("checkpoint startup");
    close(ready[1]);
    return;
  }
  close(ready[1]);
  prctl(PR_SET_PDEATHSIG, SIGTERM);
  char signalByte;
  if (getppid() != parent || read(ready[0], &signalByte, 1) != 1)
    _exit(0);
  if (sqlite3_open_v2(getenv("SQLITE_PATH"), &db, SQLITE_OPEN_READWRITE,
                      nullptr))
    _exit(1);
  close(ready[0]);
  sqlite3_busy_timeout(db, 3000);
  sql("PRAGMA synchronous=NORMAL");
  sql("SELECT 1 FROM sqlite_schema LIMIT 1");
  int frames = 0, written = 0;
  for (;;) {
    usleep(frames > written ? 20000 : 180000);
    // Bound WAL growth when repeated passive passes cannot catch the writer.
    int mode = frames > 8192 && frames > written ? SQLITE_CHECKPOINT_FULL
                                                 : SQLITE_CHECKPOINT_PASSIVE;
    sqlite3_wal_checkpoint_v2(db, "main", mode, &frames, &written);
  }
}
static void loop() {
  unsigned turn = 0;
  bool busy = false;
  auto begin = prepare("BEGIN IMMEDIATE");
  auto commit = prepare("COMMIT");
  auto run = [](sqlite3_stmt *stmt) {
    int rc = sqlite3_step(stmt);
    sqlite3_reset(stmt);
    if (rc != SQLITE_DONE)
      throw runtime_error(sqlite3_errmsg(db));
  };
  for (;;) {
    bool active = false;
    unsigned total = 0;
    for (unsigned i = 0; i < WIDTH; i++) {
      auto &l = lanes[(i + turn) % WIDTH];
      l.arm();
      io_uring_cqe *events[384];
      int rc = 0;
      if (i == 0 && !busy) {
        __kernel_timespec ts{0, 900000};
        io_uring_cqe *event;
        rc =
            io_uring_submit_and_wait_timeout(&l.ring, &event, 48, &ts, nullptr);
        if (rc == -ETIME)
          rc = 0;
      } else
        rc = io_uring_submit_and_wait(&l.ring, 0);
      if (rc < 0 && rc != -EINTR)
        throw runtime_error(strerror(-rc));
      unsigned count = io_uring_peek_batch_cqe(&l.ring, events, 384);
      total += count;
      for (unsigned j = 0; j < count; j++) {
        if (!active && events[j]->user_data >> 32 == Read &&
            events[j]->res > 0) {
          run(begin);
          active = true;
        }
        l.complete(*events[j]);
      }
      io_uring_cq_advance(&l.ring, count);
    }
    // No queued SEND is submitted until this transaction is durable.
    if (active) {
      release_reads();
      run(commit);
    }
    // Skip the timed wait while batches are full enough to amortize a pass.
    busy = total >= 64;
    turn = (turn + 1) % WIDTH;
  }
}
int main() {
  signal(SIGPIPE, SIG_IGN);
  started = time(nullptr);
  checkpoint();
  initSigner();
  rlimit lim{};
  getrlimit(RLIMIT_NOFILE, &lim);
  lim.rlim_cur = lim.rlim_max;
  setrlimit(RLIMIT_NOFILE, &lim);
  for (auto &l : lanes)
    if (!l.setup(listenOn(), min<rlim_t>(65535, lim.rlim_cur)))
      throw runtime_error("io_uring setup");
  loop();
}
