#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "out.hpp"
#include "shim.h"

namespace td {

struct PostView {
  int64_t id = 0;
  uint64_t likes = 0;
  const uint8_t* body = nullptr;
  uint32_t blen = 0;
  const uint8_t* created = nullptr;
  uint32_t clen = 0;
  const uint8_t* author = nullptr;
  uint32_t alen = 0;
};

class Db {
 public:
  dbx* h = nullptr;

  bool open(const char* path, std::string& err);
  void close();
  int ensure_read() { return dbx_ensure_read(h); }

  /* Feed fast path: returns 1 with rows filled and a worst-case arena reserve in need; 0 = use SQL. */
  int feed_prepare(PostView rows[20], int& nrows, uint32_t& need);
  void feed_emit(Out& o, const PostView* rows, int nrows);
  int feed_sql(std::vector<uint8_t>& out, uint32_t& len);

  /* Single post fast path: DBX_FOUND with need; DBX_MISSING; DBX_ERR -> use SQL. */
  int post_prepare(int64_t id, PostView& v, uint32_t& need);
  void post_emit(Out& o, const PostView& v);
  int post_sql(int64_t id, std::vector<uint8_t>& out, uint32_t& len);

  bool health(std::string& err);
  int post_exists(int64_t id) { return dbx_post_exists(h, id); }
  void phase2_begin() { dbx_phase2_begin(h); }
  int64_t insert_post(int64_t uid, const uint8_t* body, int blen, const char ts[24]) {
    return dbx_insert_post(h, uid, body, blen, ts);
  }
  int insert_like(int64_t uid, int64_t pid, const char ts[24]) {
    return dbx_insert_like(h, uid, pid, ts);
  }
  int end_pass(bool force) { return dbx_end_pass(h, force ? 1 : 0); }

 private:
  std::vector<uint8_t> scratch_;
};

}  // namespace td
