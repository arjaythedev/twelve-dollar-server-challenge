// Standalone, no network/database: g++ -std=c++20 -O2 -fno-builtin-free
// tests/buffer_pool.cpp -Wl,--wrap=free -o /tmp/buffer_pool && /tmp/buffer_pool
#include "../src/buf.hpp"
#include <cassert>
#include <cstdio>
#include <vector>

static void* watched = nullptr;
static unsigned watched_frees = 0;
extern "C" void __real_free(void*);
extern "C" void __wrap_free(void* p) {
  if (p && p == watched) ++watched_frees;
  __real_free(p);
}
static void drain(app::Pool& pool) {
  while (!pool.empty()) {
    auto* b = app::take_buf(pool);
    app::buf_release(*b);
    delete b;
  }
  assert(pool.idle_bytes() == 0);
}
static app::ByteBuf* sized(uint32_t n) {
  auto* b = new app::ByteBuf;
  app::buf_reserve(*b, n);
  return b;
}
int main() {
  using namespace app;
  Pool pool;
  preload_pool(pool);
  assert(pool.size() == 256);
  const size_t initial = pool.idle_bytes();
  assert(initial == 256 * size_t(9713));
  for (int i = 0; i < 10000; ++i) {
    auto* b = take_buf(pool);
    assert(pool.idle_bytes() == initial - b->cap);
    b->len = 23;
    give_buf(pool, b);
    assert(!b && pool.size() == 256 && pool.idle_bytes() == initial);
  }
  drain(pool);
  // A miss is not idle and must not alter the retained-byte counter.
  const auto misses = pool_misses();
  auto* b = take_buf(pool);
  assert(pool_misses() == misses + 1 && pool.idle_bytes() == 0);
  give_buf(pool, b);
  assert(pool.idle_bytes() == 9713);
  drain(pool);

  // Each 32768 request rounds to 33083. Exactly 507 fit in 16 MiB.
  std::vector<ByteBuf*> active;
  for (int i = 0; i < 508; ++i) active.push_back(sized(32768));
  for (int i = 0; i < 507; ++i) give_buf(pool, active[i]);
  assert(pool.size() == 507 && pool.idle_bytes() == 16773081);
  watched = active.back()->p;
  watched_frees = 0;
  give_buf(pool, active.back());
  assert(!active.back() && watched_frees == 1);
  watched = nullptr;
  assert(pool.size() == 507 && pool.idle_bytes() == 16773081);
  b = take_buf(pool);
  assert(pool.idle_bytes() == 16773081 - 33083);
  give_buf(pool, b);
  assert(pool.idle_bytes() == 16773081);
  drain(pool);

  // Larger than the existing per-buffer cap is freed even with budget available.
  b = sized(65536);
  assert(b->cap == 74596);
  watched = b->p;
  watched_frees = 0;
  give_buf(pool, b);
  assert(!b && watched_frees == 1 && pool.empty() && pool.idle_bytes() == 0);
  watched = nullptr;

  // Count cap remains independent of byte cap (256-byte buffers).
  for (size_t i = 0; i < kPoolCap; ++i) pool.push_back(sized(1));
  assert(pool.size() == kPoolCap && pool.idle_bytes() == kPoolCap * 256);
  b = sized(1);
  watched = b->p;
  watched_frees = 0;
  give_buf(pool, b);
  assert(!b && watched_frees == 1 && pool.size() == kPoolCap);
  watched = nullptr;
  drain(pool);
  give_buf(pool, b);  // null return is a no-op
  assert(pool.empty() && pool.idle_bytes() == 0);
  std::puts("buffer_pool OK: preload=2486528; byte_budget=16777216; retained=16773081; overflow freed; 10000 reuse cycles; count/large/null checks");
}
