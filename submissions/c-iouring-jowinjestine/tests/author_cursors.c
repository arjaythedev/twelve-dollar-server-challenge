/* Compare optimized and SQL responses in the same transaction. The Python
 * driver supplies a private database copy to this program. */
#define main challenge_server_main
#include "../src/server.c"
#undef main
#undef NDEBUG
#include <assert.h>

static unsigned comparisons;
static void check_read(struct db *d, i64 post_id) {
  static uint8_t fast[RESP_MAX], sql[RESP_MAX];
  struct ob a, b;
  ob_init(&a, fast, sizeof fast);
  ob_init(&b, sql, sizeof sql);
  assert(d->bt.open);
  int ra = post_id ? db_post(d, &a, post_id) : db_feed(d, &a);
  d->bt.open = 0;
  int rb = post_id ? db_post(d, &b, post_id) : db_feed(d, &b);
  d->bt.open = 1;
  assert(ra >= 0 && ra == rb && !a.err && !b.err);
  assert(a.n == b.n && !memcmp(fast, sql, a.n));
  comparisons++;
}

static void check_rows(struct db *d) {
  check_read(d, 0);
  check_read(d, 700001);
  check_read(d, 700033); /* same cursor slot, different user */
  check_read(d, 700065); /* same slot, username on an overflow page */
  check_read(d, 700001);
  check_read(d, 700002); /* absent */
  if (d->bt.use_author_slots) assert(d->bt.n_author_open > 0);
  else assert(d->bt.n_author_open == 0);
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--bench"))
    return challenge_server_main(argc, argv);
  if (argc != 2) return 2;
  struct db d;
  assert(db_open(&d, argv[1], 49152) == 0);
  assert(db_begin_write(&d) == 0);
  assert(db_exec(d.c,
      "INSERT INTO users(id,username) VALUES"
      "(700001,'author-A'), (700002,'author-B'), (700003,printf('%05000d',7));"
      "INSERT INTO posts(id,user_id,body,created_at) VALUES"
      "(700001,700001,'one','2099-01-01'), (700033,700002,'two','2099-01-01'),"
      "(700065,700003,'three','2099-01-01');") == SQLITE_OK);
  check_rows(&d);
  assert(db_commit(&d) == 0 && d.bt.n_author_open == 0 && !d.bt.author_open_mask);

  assert(db_begin_write(&d) == 0);
  check_rows(&d);
  assert(db_exec(d.c, "UPDATE users SET username='author-A2' WHERE id=700001;"
                      "UPDATE posts SET user_id=700001 WHERE id=700033;") == SQLITE_OK);
  check_rows(&d);
  d.broken = 1; /* exercise the normal close-before-rollback path */
  assert(db_commit(&d) == -1 && d.bt.n_author_open == 0 && !d.bt.author_open_mask);
  assert(db_begin_write(&d) == 0);
  check_rows(&d);
  i64 id;
  uint8_t stamp[64];
  uint32_t stamp_n;
  assert(db_insert_post(&d, 700002, (const uint8_t *)"new", 3, &id, stamp, &stamp_n) == 0);
  assert(db_insert_like(&d, 700001, id) == 1);
  check_read(&d, id);
  check_read(&d, 0);
  assert(db_commit(&d) == 0 && d.bt.n_author_open == 0 && !d.bt.author_open_mask);
  printf("author parity: %u comparisons passed (slots=%d)\n", comparisons, d.bt.use_author_slots);
  return 0;
}
