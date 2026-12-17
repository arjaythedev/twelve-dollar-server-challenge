#pragma once

#include <atomic>
#include <condition_variable>
#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "buf.hpp"

#include "shim.h"

namespace app {

struct CkState {
  std::mutex mu;
  std::condition_variable cv;
  std::atomic<bool> stop{false};
  // Protected by mu; exactly one worker may own the checkpoint connection.
  int pending = -1;
  bool running = false;
  std::thread th_bulk; /* 大块拷贝，nice 19 */
  std::thread th_urgent; /* 新一轮积压较高时使用，固定 nice 10 */
  std::thread th_tail; /* 尾段拷贝，普通优先级 */
};

struct DbError {};

enum class PostLookup { Found, Missing };

class Db {
 public:
  Db() = default;
  ~Db();
  Db(Db&& other) noexcept;
  Db& operator=(Db&&) = delete;
  Db(const Db&) = delete;
  Db& operator=(const Db&) = delete;

  bool open(const char* path, std::string& err);

  bool commit();
  [[nodiscard]] long long wal_frames_total() const;
  [[nodiscard]] long long wal_bytes() const;
  [[nodiscard]] dbx_checkpoint_stats checkpoint_stats() const;
  /* feed 是否走 posts 表尾（STATS 行）。false 表示退回索引扫描 + 按 id 回表。 */
  [[nodiscard]] bool feed_from_table() const { return feed_table_ok_; }
  /* 每个 pass 调一次：推进检查点状态机，需要线程干活时唤醒它。 */
  void ck_kick();
  [[nodiscard]] bool checkpoint_needs_boundary() const;
  bool writes_held() const;
  bool health(std::string& err);

  PostLookup post(int64_t id, ByteBuf& out);
  bool post_exists(int64_t id);
  void feed(ByteBuf& out);

  int64_t insert_post(int64_t user_id, const uint8_t* body, size_t n, char created[64],
                      int& created_len);
  bool insert_like(int64_t user_id, int64_t post_id);

 private:
  struct Row {
    int64_t id;
    int64_t user_id;
    uint32_t body_off, body_len;
    uint32_t created_off, created_len;
    uint32_t author_off, author_len;
    int64_t likes;
  };

  void begin();
  void text_put(const uint8_t* p, size_t n);
  bool author(int64_t user_id, ByteBuf& out);
  int64_t count_likes(int64_t id);
  int count_likes_one(long long id);
  /* 索引顺序（created_at DESC, id DESC）与 rowid 倒序一致的校验：成立时 feed 直接从 posts
   * 表尾倒着走 20 行，省掉「先扫索引、再按 id 回表」那两趟记录解码。 */
  bool check_feed_order();
  bool feed_rows();
  void feed_json(ByteBuf& out);

  dbx* h_ = nullptr;
  std::unique_ptr<CkState> ck_;
  std::vector<Row> rows_;
  bool feed_table_ok_ = false;
  bool feed_table_checked_ = false;
  /* 表尾那篇 post 的 created_at：新帖的时间戳只要比它小，索引顺序就不再等于 id 顺序。 */
  char feed_max_created_[40] = {};
  uint32_t feed_max_len_ = 0;
  // 20 posts × (500 code points × 4 UTF-8 bytes + 24-byte timestamp +
  // up to 256 bytes of uncached author record) fit below 64 KiB.
  std::array<uint8_t, 65536> text_buf_{};
  size_t text_len_ = 0;
  std::vector<uint32_t> order_;
};

}  // namespace app
