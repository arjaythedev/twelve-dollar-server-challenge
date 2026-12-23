#define _GNU_SOURCE
#include "row.h"
#include "sqlite3.c"
// All cursor state belongs to one transaction. No row survives a lookup.
enum { TOP, POSTS, USERS, LIKES };
static BtCursor cur[4];
static KeyInfo *keys[4];
static int roots[4], opened;
static Btree *tree;

int layout(sqlite3 *db) {
  tree = db->aDb[0].pBt;
  const char *names[] = {"posts_created_at_id_idx", "posts", "users",
                         "likes_post_id_idx"};
  for (int i = 0; i < 4; i++) {
    sqlite3_stmt *s;
    if (sqlite3_prepare_v2(
            db, "SELECT rootpage FROM sqlite_schema WHERE name=?", -1, &s, 0))
      return 0;
    sqlite3_bind_text(s, 1, names[i], -1, SQLITE_STATIC);
    if (sqlite3_step(s) == SQLITE_ROW)
      roots[i] = sqlite3_column_int(s, 0);
    sqlite3_finalize(s);
    if (!roots[i])
      return 0;
    if (i == TOP || i == LIKES) {
      int n = i == TOP ? 2 : 1;
      KeyInfo *k = keys[i] = sqlite3KeyInfoAlloc(db, n, 1);
      if (!k)
        return 0;
      for (int j = 0; j <= n; j++) {
        k->aColl[j] = db->pDfltColl;
        k->aSortFlags[j] = (i == TOP && j < n);
      }
    }
  }
  return 1;
}
void release_reads(void) {
  while (opened)
    sqlite3BtreeCloseCursor(&cur[--opened]);
}
// Decode just the integer and text columns used by this schema. Keep
// pointers into the current SQLite page only until the row is emitted.
typedef struct {
  i64 value;
  const char *z;
  int n;
} Field;
static inline __attribute__((always_inline)) int fields(int table, int n,
                                                        Field *v) {
  u32 size;
  const u8 *p = sqlite3BtreePayloadFetch(&cur[table], &size);
  if (!p || !size || *p > size || *p > 127)
    return 0;
  const u8 *end = p + size, *data = p + *p, *header = data;
  p++;
  for (int i = 0; i < n; i++) {
    if (p >= header)
      return 0;
    u32 t = *p++;
    if (t >= 128) {
      if (p >= header || *p >= 128)
        return 0;
      t = ((t & 127) << 7) | *p++;
    }
    u32 len = sqlite3VdbeSerialTypeLen(t);
    if (len > end - data)
      return 0;
    int text = (table == TOP && i == 0) || (table == POSTS && i >= 2) ||
               (table == USERS && i == 1);
    if (text != (t >= 13 && (t & 1)))
      return 0;
    if (t >= 13 && (t & 1)) {
      v[i].z = (const char *)data;
      v[i].n = len;
    } else if (t >= 1 && t <= 6) {
      u64 x = (u64) - (data[0] >> 7);
      for (unsigned j = 0; j < len; j++)
        x = (x << 8) | data[j];
      v[i].value = (i64)x;
    } else if (t == 8 || t == 9)
      v[i].value = t - 8;
    else if (t != 0 || i != 0 || (table != POSTS && table != USERS))
      return 0;
    data += len;
  }
  return 1;
}
static int seek(int table, i64 id) {
  int cmp;
  return !sqlite3BtreeTableMoveto(cur + table, id, 0, &cmp) && !cmp;
}
// Map a compact id interval directly to output positions. Gaps cost no seeks.
int lookup(int64_t id, void *output, void (*emit)(void *, Row *)) {
  if (!opened) {
    if (sqlite3BtreeBeginTrans(tree, 0, 0))
      return 0;
    for (; opened < 4; opened++) {
      sqlite3BtreeCursorZero(cur + opened);
      if (sqlite3BtreeCursor(tree, roots[opened], 0, keys[opened],
                             cur + opened)) {
        release_reads();
        return 0;
      }
    }
  }
  Row rows[20];
  int count = 1;
  rows[0].id = id;
  Field v[4], a[2];
  if (!id) {
    int empty;
    if (sqlite3BtreeFirst(cur + TOP, &empty) || empty)
      return 0;
    count = 0;
    while (count < 20) {
      if (!fields(TOP, 2, v))
        return 0;
      rows[count++].id = v[1].value;
      if (count == 20)
        break;
      int rc = sqlite3BtreeNext(cur + TOP, 0);
      if (rc == SQLITE_DONE)
        break;
      if (rc)
        return 0;
    }
  }
  i64 lo = rows[0].id, hi = lo;
  for (int i = 0; i < count; i++) {
    lo = MIN(lo, rows[i].id);
    hi = MAX(hi, rows[i].id);
  }
  if (lo <= 0 || hi - lo >= 512)
    return 0;
  unsigned char slot[512];
  memset(slot, 255, hi - lo + 1);
  for (int i = 0; i < count; i++) {
    slot[rows[i].id - lo] = i;
    rows[i].likes = 0;
  }
  Mem m = {.u.i = lo, .flags = MEM_Int};
  UnpackedRecord key = {
      .pKeyInfo = keys[LIKES], .aMem = &m, .nField = 1, .default_rc = 1};
  int cmp, rc = sqlite3BtreeIndexMoveto(cur + LIKES, &key, &cmp);
  if (!rc && cmp < 0)
    rc = sqlite3BtreeNext(cur + LIKES, 0);
  while (!rc && !sqlite3BtreeEof(cur + LIKES)) {
    if (!fields(LIKES, 1, v))
      return 0;
    i64 x = v[0].value;
    if (x > hi)
      break;
    if (x >= lo && slot[x - lo] != 255)
      rows[slot[x - lo]].likes++;
    rc = sqlite3BtreeNext(cur + LIKES, 0);
  }
  if (rc && rc != SQLITE_DONE)
    return 0;
  for (int i = 0; i < count; i++) {
    Row *r = rows + i;
    if (i && rows[i - 1].id == r->id + 1) {
      if (sqlite3BtreePrevious(cur + POSTS, 0) ||
          sqlite3BtreeIntegerKey(cur + POSTS) != r->id)
        return 0;
    } else if (!seek(POSTS, r->id))
      return 0;
    if (!fields(POSTS, 4, v) || !seek(USERS, v[1].value) ||
        !fields(USERS, 2, a))
      return 0;
    r->body = v[2].z;
    r->nb = v[2].n;
    r->date = v[3].z;
    r->nd = v[3].n;
    r->author = a[1].z;
    r->na = a[1].n;
    emit(output, r);
  }
  return 1;
}
