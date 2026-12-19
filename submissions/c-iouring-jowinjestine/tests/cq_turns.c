/* Exercise the actual CQ dispatch. Each persistent poll queues one connection
 * reference, letting the test observe order without sockets or a live DB. */
#define main submission_main
#include "../src/server.c"
#undef main
#undef NDEBUG
#include <assert.h>
#include <limits.h>

enum { TEST_RINGS = 3, SIZE = 256 };
static unsigned heads[TEST_RINGS], tails[TEST_RINGS], sq_flags[TEST_RINGS];
static struct io_uring_cqe cq[TEST_RINGS][SIZE];
static struct conn conns[TEST_RINGS][SIZE];
static uint64_t queued[TEST_RINGS * SIZE];
static unsigned observed;

static void setup(unsigned a, unsigned b, unsigned c) {
  const unsigned sizes[] = {a, b, c};
  NR = TEST_RINGS;
  rq = queued;
  rq_cap = TEST_RINGS * SIZE;
  nrq = rq_head = observed = 0;
  for (unsigned i = 0; i < NR; i++) {
    heads[i] = UINT_MAX - 29;
    tails[i] = heads[i] + sizes[i];
    R[i].conns = conns[i];
    R[i].r = (struct ring){.cq_head = &heads[i], .cq_tail = &tails[i],
                           .sq_flags = &sq_flags[i], .cqes = cq[i], .cq_mask = SIZE - 1};
    for (unsigned j = 0; j < sizes[i]; j++) {
      conns[i][j] = (struct conn){.flags = CF_OPEN | CF_POLL};
      cq[i][(heads[i] + j) & (SIZE - 1)] = (struct io_uring_cqe){
        .user_data = UD(UD_POLL, i, 0, j), .res = POLLIN, .flags = IORING_CQE_F_MORE};
    }
  }
}

static void expect(unsigned ri, unsigned first, unsigned count) {
  for (unsigned j = 0; j < count; j++) {
    assert(observed < nrq);
    assert(rq[observed++] == REF(ri, 0, first + j));
  }
}

int main(void) {
  answers_left = 16;
  setup(137, 0, 76);
  assert(reap_main() == 213 && nrq == 213);
  expect(0, 0, 64); expect(2, 0, 64); expect(0, 64, 64);
  expect(2, 64, 12); expect(0, 128, 9);
  assert(reap_main() == 0);

  setup(65, 0, 65); /* next active ring starts this burst */
  assert(reap_main() == 130 && nrq == 130);
  expect(2, 0, 64); expect(0, 0, 64); expect(2, 64, 1); expect(0, 64, 1);
  assert(split_cq_passes == 2);

  setup(71, 3, 1); /* normal ordering with enough budget */
  answers_left = 75;
  assert(reap_main() == 75 && nrq == 75);
  expect(0, 0, 71); expect(1, 0, 3); expect(2, 0, 1);

  fair_cq_reap = 0;
  setup(71, 3, 1);
  answers_left = 0;
  assert(reap_main() == 75 && nrq == 75);
  expect(0, 0, 71); expect(1, 0, 3); expect(2, 0, 1);
  assert(split_cq_passes == 2);

  setup(70, 0, 0); /* a later arrival is beyond the captured tail */
  unsigned captured_tail = tails[0] - 1;
  assert(reap_to(0, captured_tail) == 69 && nrq == 69);
  expect(0, 0, 69);
  assert(reap_main() == 1 && nrq == 70);
  expect(0, 69, 1);
  puts("CQ burst dispatch passed");
  return 0;
}
