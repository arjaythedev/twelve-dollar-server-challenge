#include "db.hpp"

#include <cstring>

namespace td {
namespace {

inline constexpr uint32_t ESC_BOUND(size_t n) { return static_cast<uint32_t>(n * 6); }

inline uint32_t fields_need_bound(const PostView& v) {
  return 5 + digits_i64(v.id) + 9 + ESC_BOUND(v.blen) + 16 + v.clen + 12 + ESC_BOUND(v.alen) +
         15 + digits_u64(v.likes);
}

inline void emit_fields(Out& o, const PostView& v) {
  o.lit("\"id\":");
  o.i64(v.id);
  o.lit(",\"body\":\"");
  o.esc(v.body, v.blen);
  o.lit("\",\"created_at\":\"");
  o.raw(v.created, v.clen);
  o.lit("\",\"author\":\"");
  o.esc(v.author, v.alen);
  o.lit("\",\"like_count\":");
  o.u64(v.likes);
}

inline void view_from_row(const dbx_post& p, const unsigned char* auth, unsigned alen,
                          unsigned long long likes, PostView& v) {
  v.id = p.id;
  v.likes = likes;
  v.body = p.body;
  v.blen = p.blen;
  v.created = p.created;
  v.clen = p.clen;
  v.author = auth;
  v.alen = alen;
}

}  // namespace

bool Db::open(const char* path, std::string& err) {
  char buf[256] = {};
  h = dbx_open(path, buf, sizeof buf);
  if (!h) {
    err = buf;
    return false;
  }
  return true;
}

void Db::close() {
  if (h) {
    dbx_close(h);
    h = nullptr;
  }
}

int Db::feed_prepare(PostView rows[20], int& nrows, uint32_t& need) {
  nrows = 0;
  dbx_feed_row fr[20];
  if (dbx_feed_fetch(h, fr) != 0) return 0;
  uint32_t total = 12;
  for (int k = 0; k < 20; k++) {
    PostView& v = rows[k];
    v.id = fr[k].id;
    v.likes = fr[k].likes;
    v.body = fr[k].body;
    v.blen = fr[k].blen;
    v.created = fr[k].created;
    v.clen = fr[k].clen;
    v.author = fr[k].author;
    v.alen = fr[k].alen;
    if (k > 0) total += 1;
    total += 1 + fields_need_bound(v) + 1;
  }
  nrows = 20;
  need = total;
  return 1;
}

void Db::feed_emit(Out& o, const PostView* rows, int nrows) {
  o.lit("{\"posts\":[");
  for (int k = 0; k < nrows; k++) {
    if (k > 0) o.byte(',');
    o.byte('{');
    emit_fields(o, rows[k]);
    o.byte('}');
  }
  o.lit("]}");
}

int Db::feed_sql(std::vector<uint8_t>& out, uint32_t& len) {
  if (out.size() < 600 * 1024) out.resize(600 * 1024);
  const size_t cap = out.size();
  if (dbx_sql_feed_begin(h) != 0) return 0;
  Out o{out.data(), out.data() + cap};
  o.lit("{\"posts\":[");
  int n = 0;
  for (;;) {
    dbx_post p;
    const unsigned char* auth = nullptr;
    unsigned alen = 0;
    unsigned long long likes = 0;
    int r = dbx_sql_feed_next(h, &p, &auth, &alen, &likes);
    if (r < 0) { dbx_sql_feed_end(h); return 0; }
    if (r == 0) break;
    PostView v;
    view_from_row(p, auth, alen, likes, v);
    uint32_t bound = 2 + fields_need_bound(v);
    if (static_cast<size_t>(o.end - o.p) < bound + 8) { dbx_sql_feed_end(h); return 0; }
    if (n++ > 0) o.byte(',');
    o.byte('{');
    emit_fields(o, v);
    o.byte('}');
  }
  dbx_sql_feed_end(h);
  o.lit("]}");
  len = static_cast<uint32_t>(o.p - out.data());
  return 1;
}

int Db::post_prepare(int64_t id, PostView& v, uint32_t& need) {
  dbx_post p;
  const unsigned char* auth = nullptr;
  unsigned alen = 0;
  unsigned long long likes = 0;
  int r = dbx_post_fast(h, id, &p, &auth, &alen, &likes);
  if (r == DBX_MISSING) return DBX_MISSING;
  if (r != DBX_FOUND) return DBX_ERR;
  view_from_row(p, auth, alen, likes, v);
  need = 9 + fields_need_bound(v) + 2;
  return DBX_FOUND;
}

void Db::post_emit(Out& o, const PostView& v) {
  o.lit("{\"post\":{");
  emit_fields(o, v);
  o.lit("}}");
}

int Db::post_sql(int64_t id, std::vector<uint8_t>& out, uint32_t& len) {
  if (out.size() < 600 * 1024) out.resize(600 * 1024);
  size_t cap = out.size();
  dbx_post p;
  const unsigned char* auth = nullptr;
  unsigned alen = 0;
  unsigned long long likes = 0;
  int r = dbx_sql_post(h, id, &p, &auth, &alen, &likes);
  if (r == DBX_MISSING) return DBX_MISSING;
  if (r != DBX_FOUND) return DBX_ERR;
  PostView v;
  view_from_row(p, auth, alen, likes, v);
  uint32_t need = 9 + fields_need_bound(v) + 2;
  if (need + 8 > cap) { dbx_sql_post_end(h); return DBX_ERR; }
  Out o{out.data(), out.data() + cap};
  o.lit("{\"post\":{");
  emit_fields(o, v);
  o.lit("}}");
  dbx_sql_post_end(h);
  len = static_cast<uint32_t>(o.p - out.data());
  return DBX_FOUND;
}

bool Db::health(std::string& err) {
  char buf[200] = {};
  if (dbx_health(h, buf, sizeof buf) != 0) {
    err = buf;
    return false;
  }
  return true;
}

}  // namespace td
