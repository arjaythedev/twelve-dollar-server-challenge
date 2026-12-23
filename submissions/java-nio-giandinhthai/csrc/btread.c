/* Fast read path for GET /feed and GET /posts/:id.
 *
 * Reads the rows through SQLite's own B-tree cursor API (stock 3.46.1: no source patch, no writes to SQLite's private
 * fields) instead of running the SQL: the same pages are read from the same page cache, inside the same read
 * transaction, but without the bytecode engine and the json_* functions. The output is byte-identical to the SQL's;
 * anything unexpected (a row that does not decode, an oversized body) returns -1 and the caller runs the SQL instead.
 * Nothing is cached across requests: every call walks the B-trees again.
 *
 * It is compiled into libsqlite3.so in the same translation unit as the amalgamation (the B-tree functions are
 * `static` there), which is also why it is built by build.sh from the pinned sqlite3.c.
 */
#include "sqlite3.c"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  sqlite3 *db; Btree *bt;
  Pgno rPosts, rUsers, rLikesIdx, rPostsIdx;
  KeyInfo *kiPostsIdx, *kiLikesIdx;
  BtCursor *cPostsIdx, *cPosts, *cUsers, *cLikes;
  UnpackedRecord *probe;
  int ok;
  int posValid; i64 lastUid;   /* per request: cPosts / cUsers sit on a row we may reuse */
} BT;
static BT g;

/* ---- record decoding ---- */
static int serialLen(u32 t){
  static const u8 L[10] = {0,1,2,3,4,6,8,8,0,0};
  if (t < 10) return L[t];
  return (int)((t - 12) / 2);
}
typedef struct { const u8 *p; int n; i64 i; int t; } Fld;
/* Splits record rec[0..len) into up to maxf fields. Returns number of fields or -1. */
static int split(const u8 *rec, int len, Fld *f, int maxf){
  u32 hs; int h = getVarint32(rec, hs); if ((int)hs > len) return -1;
  int off = (int)hs, n = 0;
  while (h < (int)hs && n < maxf) {
    u32 t; h += getVarint32(rec + h, t);
    int l = serialLen(t);
    if (off + l > len) return -1;
    f[n].t = (int)t; f[n].p = rec + off; f[n].n = l; f[n].i = 0;
    if (t >= 1 && t <= 6) { i64 v = (rec[off] & 0x80) ? -1 : 0; for (int k = 0; k < l; k++) v = (v << 8) | rec[off + k]; f[n].i = v; }
    else if (t == 8) f[n].i = 0; else if (t == 9) f[n].i = 1;
    off += l; n++;
  }
  return n;
}
static int isText(const Fld *f){ return f->t >= 13 && (f->t & 1); }

static u8 scratch[4][8192];
/* Pointer to the cursor's whole payload (copied when it spills to overflow pages). */
static const u8 *payload(BtCursor *c, int slot, u32 *n){
  u32 sz = sqlite3BtreePayloadSize(c), amt = 0;
  const u8 *p = sqlite3BtreePayloadFetch(c, &amt);
  *n = sz;
  if (amt >= sz) return p;
  if (sz > sizeof scratch[0]) return 0;
  if (sqlite3BtreePayload(c, 0, sz, scratch[slot]) != SQLITE_OK) return 0;
  return scratch[slot];
}

/* ---- JSON output ---- */
typedef struct { char *p; int n, cap; int bad; } Out;
static void put(Out *o, const char *s, int l){ if (o->n + l > o->cap) { o->bad = 1; return; } memcpy(o->p + o->n, s, l); o->n += l; }
static void putS(Out *o, const char *s){ put(o, s, (int)strlen(s)); }
static void putInt(Out *o, i64 v){ char b[24]; int l = 0; u64 u = v < 0 ? -(u64)v : (u64)v; char t[24]; int k = 0;
  do { t[k++] = (char)('0' + u % 10); u /= 10; } while (u);
  if (v < 0) b[l++] = '-'; while (k) b[l++] = t[--k]; put(o, b, l); }
static u8 SPECIAL[256];
static void initSpecial(void){ for (int i = 0; i < 32; i++) SPECIAL[i] = 1; SPECIAL['"'] = 1; SPECIAL['\\'] = 1; }
static void putStr(Out *o, const u8 *s, int l){
  static const char hex[] = "0123456789abcdef";
  if (o->n + 2 + l > o->cap) { o->bad = 1; return; }
  o->p[o->n++] = '"';
  int run = 0;
  for (int i = 0; i <= l; i++) {
    int c = i < l ? s[i] : 0x20;      /* sentinel flushes the last run */
    if (i < l && !SPECIAL[c]) continue;
    if (i > run) put(o, (const char*)s + run, i - run);
    if (i == l) break;
    if (c == '"') putS(o, "\\\""); else if (c == '\\') putS(o, "\\\\");
    else if (c == '\b') putS(o, "\\b"); else if (c == '\f') putS(o, "\\f"); else if (c == '\n') putS(o, "\\n");
    else if (c == '\r') putS(o, "\\r"); else if (c == '\t') putS(o, "\\t");
    else { char u[6] = {'\\','u','0','0', hex[(c >> 4) & 15], hex[c & 15]}; put(o, u, 6); }
    run = i + 1;
  }
  if (o->n + 1 > o->cap) { o->bad = 1; return; }
  o->p[o->n++] = '"';
}

/* ---- setup ---- */
static BtCursor *newCursor(void){ BtCursor *c = malloc(sqlite3BtreeCursorSize()); return c; }
int bt_init(sqlite3 *db){
  memset(&g, 0, sizeof g); initSpecial();
  g.db = db; g.bt = db->aDb[0].pBt;
  sqlite3_stmt *s;
  if (sqlite3_prepare_v2(db, "SELECT name, rootpage FROM sqlite_master WHERE type IN ('table','index')", -1, &s, 0)) return -1;
  while (sqlite3_step(s) == SQLITE_ROW) {
    const char *nm = (const char*)sqlite3_column_text(s, 0); int rp = sqlite3_column_int(s, 1);
    if (!strcmp(nm, "posts")) g.rPosts = rp; else if (!strcmp(nm, "users")) g.rUsers = rp;
    else if (!strcmp(nm, "likes_post_id_idx")) g.rLikesIdx = rp; else if (!strcmp(nm, "posts_created_at_id_idx")) g.rPostsIdx = rp;
  }
  sqlite3_finalize(s);
  if (!g.rPosts || !g.rUsers || !g.rLikesIdx || !g.rPostsIdx) return -2;
  g.kiPostsIdx = sqlite3KeyInfoAlloc(db, 3, 0); g.kiLikesIdx = sqlite3KeyInfoAlloc(db, 2, 0);
  if (!g.kiPostsIdx || !g.kiLikesIdx) return -3;
  g.cPostsIdx = newCursor(); g.cPosts = newCursor(); g.cUsers = newCursor(); g.cLikes = newCursor();
  g.probe = sqlite3VdbeAllocUnpackedRecord(g.kiLikesIdx);
  if (!g.probe) return -4;
  g.probe->nField = 1; g.probe->default_rc = 1;
  g.probe->aMem[0].flags = MEM_Int; g.probe->aMem[0].db = db; g.probe->aMem[0].enc = ENC(db); g.probe->aMem[0].szMalloc = 0;
  g.ok = 1;
  return 0;
}

static int openC(BtCursor *c, Pgno root, KeyInfo *ki){
  sqlite3BtreeCursorZero(c);
  return sqlite3BtreeCursor(g.bt, root, 0, ki, c);
}

static i64 countLikes(i64 postId){
  BtCursor *c = g.cLikes; int res = 0; i64 n = 0;
  g.probe->aMem[0].u.i = postId;
  if (sqlite3BtreeIndexMoveto(c, g.probe, &res) != SQLITE_OK) return -1;
  if (res < 0) { int rc = sqlite3BtreeNext(c, 0); if (rc == SQLITE_DONE) return 0; if (rc) return -1; }
  for (;;) {
    u32 len; const u8 *p = payload(c, 3, &len); if (!p) return -1;
    Fld f[2]; if (split(p, (int)len, f, 2) < 1) return -1;
    if (f[0].i != postId) break;
    n++;
    int rc = sqlite3BtreeNext(c, 0); if (rc == SQLITE_DONE) break; if (rc) return -1;
  }
  return n;
}

/* Writes one post object. Returns 0, or -1 when anything looks unexpected (caller falls back to SQL). */
static int emitPost(Out *o, i64 id){
  int res = 0, hit = 0;
  if (g.posValid) {          /* feed posts come newest first, ids are usually consecutive: the previous row is the next post */
    int rc = sqlite3BtreePrevious(g.cPosts, 0);
    if (rc == SQLITE_OK && sqlite3BtreeIntegerKey(g.cPosts) == id) hit = 1;
    else if (rc != SQLITE_OK && rc != SQLITE_DONE) return -1;
  }
  if (!hit && (sqlite3BtreeTableMoveto(g.cPosts, id, 0, &res) != SQLITE_OK || res != 0)) return -1;
  u32 len; const u8 *p = payload(g.cPosts, 1, &len); if (!p) return -1;
  Fld f[4]; if (split(p, (int)len, f, 4) < 4) return -1;      /* id(null), user_id, body, created_at */
  if (!isText(&f[2]) || !isText(&f[3])) return -1;
  i64 uid = f[1].i;
  /* copy: the next cursor move may reuse the page */
  const char *body = (const char*)f[2].p, *created = (const char*)f[3].p;      /* cPosts stays on this row until the next post */
  int bl = f[2].n, cl = f[3].n;
  if (!(g.lastUid == uid && uid > 0)) {
    if (sqlite3BtreeTableMoveto(g.cUsers, uid, 0, &res) != SQLITE_OK || res != 0) { g.lastUid = 0; return -1; }
    g.lastUid = uid;
  }
  const u8 *q = payload(g.cUsers, 2, &len); if (!q) return -1;
  Fld u[3]; if (split(q, (int)len, u, 3) < 2 || !isText(&u[1])) return -1;     /* id(null), username, created_at */
  i64 lc = countLikes(id); if (lc < 0) return -1;
  putS(o, "{\"id\":"); putInt(o, id);
  putS(o, ",\"body\":"); putStr(o, (const u8*)body, bl);
  putS(o, ",\"created_at\":"); putStr(o, (const u8*)created, cl);
  putS(o, ",\"author\":"); putStr(o, u[1].p, u[1].n);
  putS(o, ",\"like_count\":"); putInt(o, lc); putS(o, "}");
  return o->bad ? -1 : 0;
}

static void closeAll(void){
  sqlite3BtreeCloseCursor(g.cPostsIdx); sqlite3BtreeCloseCursor(g.cPosts);
  sqlite3BtreeCloseCursor(g.cUsers); sqlite3BtreeCloseCursor(g.cLikes);
}
static int openAll(void){
  g.posValid = 0; g.lastUid = 0;
  if (sqlite3BtreeBeginTrans(g.bt, 0, 0) != SQLITE_OK) return -1;
  if (openC(g.cPosts, g.rPosts, 0) || openC(g.cUsers, g.rUsers, 0)) return -1;
  if (openC(g.cLikes, g.rLikesIdx, g.kiLikesIdx) || openC(g.cPostsIdx, g.rPostsIdx, g.kiPostsIdx)) return -1;
  return 0;
}

/* GET /feed body into out. Returns length or -1 (use the SQL path). */
int bt_feed(char *out, int cap){
  if (!g.ok || openAll()) return -1;
  Out o = {out, 0, cap, 0}; int rc = 0, res = 0, n = 0;
  putS(&o, "{\"posts\":[");
  if (sqlite3BtreeFirst(g.cPostsIdx, &res) != SQLITE_OK) rc = -1;
  while (!rc && !res && n < 20) {
    u32 len; const u8 *p = payload(g.cPostsIdx, 0, &len); if (!p) { rc = -1; break; }
    Fld f[4]; int k = split(p, (int)len, f, 4); if (k < 3) { rc = -1; break; }
    i64 id = f[k - 1].i;                                         /* last column of an index entry is the rowid */
    if (n) putS(&o, ",");
    if (emitPost(&o, id)) { rc = -1; break; }
    g.posValid = 1;
    n++;
    int r2 = sqlite3BtreeNext(g.cPostsIdx, 0);
    if (r2 == SQLITE_DONE) break; if (r2) { rc = -1; break; }
  }
  putS(&o, "]}");
  closeAll();
  return (rc || o.bad) ? -1 : o.n;
}

/* GET /posts/:id body ({"post":{...}}). Returns length, 0 when there is no such post, -1 for the SQL path. */
int bt_post(long long id, char *out, int cap){
  if (!g.ok || openAll()) return -1;
  Out o = {out, 0, cap, 0}; int rc;
  int res = 0;
  if (sqlite3BtreeTableMoveto(g.cPosts, id, 0, &res) != SQLITE_OK) { closeAll(); return -1; }
  if (res != 0) { closeAll(); return 0; }
  putS(&o, "{\"post\":");
  rc = emitPost(&o, id);
  putS(&o, "}");
  closeAll();
  return (rc || o.bad) ? -1 : o.n;
}

void bt_end(void){ sqlite3BtreeCommit(g.bt); }
