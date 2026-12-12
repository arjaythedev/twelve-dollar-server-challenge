/* Run only on a disposable seed copy. Compare every optimized read with SQL
 * on the same transaction, including sparse/large ids and writes between reads. */
#define main challenge_server_main
#include "../src/server.c"
#undef main

static unsigned comparisons;
static void compare_read(struct db *d, i64 id) {
  static uint8_t fast[RESP_MAX], sql[RESP_MAX];
  struct ob a, b;
  ob_init(&a, fast, sizeof fast);
  ob_init(&b, sql, sizeof sql);
  int ra = id ? db_post(d, &a, id) : db_feed(d, &a);
  int open = d->bt.open;
  d->bt.open = 0;
  int rb = id ? db_post(d, &b, id) : db_feed(d, &b);
  d->bt.open = open;
  if (ra != rb || a.err || b.err || a.n != b.n || memcmp(fast, sql, a.n)) {
    fprintf(stderr, "read parity failed at id=%lld (%d/%d, %zu/%zu bytes)\n", (long long)id, ra, rb, a.n, b.n);
    exit(1);
  }
  comparisons++;
}
int main(int argc, char **argv) {
  if (argc != 2) { fputs("usage: read-parity DISPOSABLE-SEED-COPY\n", stderr); return 2; }
  sqlite3 *fixture;
  sqlite3_initialize();
  if (sqlite3_open(argv[1], &fixture) != SQLITE_OK) return 1;
  if (db_exec(fixture,
      "INSERT INTO users(id,username) VALUES(9000000000000001,'sparse-one'),(9223372036854775700,'large-id');"
      "INSERT INTO posts(id,user_id,body,created_at) VALUES"
      "(9000000000000001,9000000000000001,'sparse post','2099-01-01T00:00:00.000Z'),"
      "(9000000000000003,9223372036854775700,'large author','2099-01-01T00:00:00.001Z');") != SQLITE_OK) return 1;
  sqlite3_close(fixture);
  /* db_open installs its PCACHE2 wrapper before initializing SQLite. */
  if (sqlite3_shutdown() != SQLITE_OK) return 1;
  struct db d;
  if (db_open(&d, argv[1], 64000)) return 1;
  for (unsigned batch = 0; batch < 60; batch++) {
    if (db_begin_write(&d)) return 1;
    for (unsigned i = 0; i < 20; i++) {
      compare_read(&d, 0);
      compare_read(&d, 1 + (batch * 7919u + i * 997u) % 500000u);
      compare_read(&d, 9000000000000001LL);
      compare_read(&d, 9000000000000002LL); /* missing sparse id */
      compare_read(&d, 9000000000000003LL);
    }
    i64 id; uint8_t stamp[64]; uint32_t stamp_n;
    if (db_insert_post(&d, 1, (const uint8_t *)"new post", 8, &id, stamp, &stamp_n)) return 1;
    if (db_insert_like(&d, 1 + batch, id) < 0) return 1;
    compare_read(&d, id);
    compare_read(&d, 0);
    if (db_commit(&d)) return 1;
    db_tick(&d);
  }
  printf("read parity OK: %u comparisons across 60 write transactions\n", comparisons);
  return 0;
}
