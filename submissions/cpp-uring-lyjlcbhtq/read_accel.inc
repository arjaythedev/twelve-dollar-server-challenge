/*
** Include after the unmodified SQLite 3.55.0 amalgamation. This file uses
** SQLite's internal interfaces, so a version change needs a fresh review.
** Only schema metadata lives beyond one call. SQLite owns all page access,
** transaction state, cursor initialization, movement and destruction.
**
** Design credit for direct index reads and grouping likes by post id:
** https://github.com/arjaythedev/twelve-dollar-server-challenge/blob/main/submissions/rust-iouring-kensac/README.md#L23-L41
** Record format: https://www.sqlite.org/fileformat2.html#record_format
*/
#include "read_api.h"

#if SQLITE_VERSION_NUMBER != 3055000
#error "Review the Winnow read accelerator against this SQLite version"
#endif

enum { WN_POSTS, WN_USERS, WN_LIKES, WN_TIME, WN_TREES, WN_LIMIT = 20 };

struct WinnowPlan {
    sqlite3 *db;
    Btree *tree;
    u32 cookie;
    Pgno root[WN_TREES];
    KeyInfo *key[WN_TREES];
};

/* Check physical column order and affinity before interpreting records. */
static int wn_table(Table *t, int pk, int n, const char *const names[],
                    const char types[]){
    int i;
    if (!t || !IsOrdinaryTable(t) || !HasRowid(t) || t->tnum < 2 ||
        (t->tabFlags & TF_HasGenerated) || t->iPKey != pk || t->nCol != n)
        return 0;
    for (i = 0; i < n; ++i) {
        const Column *c = &t->aCol[i];
        if (strcmp(c->zCnName, names[i]) || c->affinity != types[i] ||
            (i != pk && !c->notNull)) return 0;
    }
    return 1;
}

/* Both expected indexes are non-unique binary keys with a rowid suffix. */
static int wn_index(Index *idx, Table *owner, int first, int n, int desc){
    int i;
    if (!idx || idx->pTable != owner || idx->tnum < 2 || idx->pPartIdxWhere ||
        IsUniqueIndex(idx) ||
        idx->nKeyCol != n || idx->nColumn != n + 1 ||
        idx->aiColumn[0] != first || idx->aiColumn[n] != XN_ROWID ||
        (n == 2 && idx->aiColumn[1] != owner->iPKey)) return 0;
    for (i = 0; i <= n; ++i) {
        if (sqlite3StrICmp(idx->azColl[i], "BINARY") ||
            idx->aSortOrder[i] != (i < n ? desc : 0)) return 0;
    }
    return 1;
}

static KeyInfo *wn_key(sqlite3 *db, Index *idx){
    /* sqlite3KeyInfoAlloc initializes all collations to binary. */
    KeyInfo *k = sqlite3KeyInfoAlloc(db, idx->nColumn, 0);
    if (k) memcpy(k->aSortFlags, idx->aSortOrder, idx->nColumn);
    return k;
}

/* The plan belongs to this connection and must be freed before closing it. */
void winnow_free(WinnowPlan *p){
    if (p) {
        sqlite3_mutex_enter(p->db->mutex);
        sqlite3KeyInfoUnref(p->key[WN_TIME]);
        sqlite3KeyInfoUnref(p->key[WN_LIKES]);
        sqlite3_mutex_leave(p->db->mutex);
        sqlite3_free(p);
    }
}

WinnowPlan *winnow_plan(sqlite3 *db){
    static const char *const post_names[] = {"id", "user_id", "body", "created_at"};
    static const char *const user_names[] = {"id", "username", "created_at"};
    static const char *const like_names[] = {"user_id", "post_id", "created_at"};
    static const char post_types[] = {SQLITE_AFF_INTEGER, SQLITE_AFF_INTEGER,
                                      SQLITE_AFF_TEXT, SQLITE_AFF_TEXT};
    WinnowPlan *p = NULL;
    Table *posts, *users, *likes;
    Index *timeline, *counts;
    Btree *tree;
    /* Load the schema even if the caller has yet to prepare a query. */
    if (!db || sqlite3_table_column_metadata(db, "main", "posts", "id",
                                             NULL, NULL, NULL, NULL, NULL))
        return NULL;
    sqlite3_mutex_enter(db->mutex);
    sqlite3BtreeEnterAll(db);
    tree = db->aDb[0].pBt;
    if (!tree || sqlite3BtreeSharable(tree) || ENC(db) != SQLITE_UTF8) goto done;
    posts = sqlite3FindTable(db, "posts", "main");
    users = sqlite3FindTable(db, "users", "main");
    likes = sqlite3FindTable(db, "likes", "main");
    timeline = sqlite3FindIndex(db, "posts_created_at_id_idx", "main");
    counts = sqlite3FindIndex(db, "likes_post_id_idx", "main");
    if (!wn_table(posts, 0, 4, post_names, post_types) ||
        !wn_table(users, 0, 3, user_names, post_types + 1) ||
        !wn_table(likes, -1, 3, like_names, post_types) ||
        !wn_index(timeline, posts, 3, 2, 1) ||
        !wn_index(counts, likes, 1, 1, 0)) goto done;

    p = (WinnowPlan *)sqlite3_malloc(sizeof(*p));
    if (!p) goto done;
    p->db = db;
    p->tree = tree;
    p->cookie = (u32)db->aDb[0].pSchema->schema_cookie;
    p->root[WN_POSTS] = posts->tnum;
    p->root[WN_USERS] = users->tnum;
    p->root[WN_LIKES] = counts->tnum;
    p->root[WN_TIME] = timeline->tnum;
    p->key[WN_POSTS] = p->key[WN_USERS] = NULL;
    p->key[WN_LIKES] = wn_key(db, counts);
    p->key[WN_TIME] = wn_key(db, timeline);
    if (!p->key[WN_LIKES] || !p->key[WN_TIME]) {
        winnow_free(p);
        p = NULL;
        (void)sqlite3ApiExit(db, SQLITE_NOMEM);
    }
done:
    sqlite3BtreeLeaveAll(db);
    sqlite3_mutex_leave(db->mutex);
    return p;
}

typedef struct {
    const u8 *field, *limit;  /* Serial types in the record header */
    const u8 *data, *end;     /* Corresponding bytes in the payload */
} WnRecord;

typedef struct {
    const u8 *ptr;
    int len;
} WnText;

/* The next B-tree call can invalidate this record. Request only the bytes
** SQLite can supply directly. SQL handles overflow and uncommon formats. */
static inline int wn_record(BtCursor *c, WnRecord *r){
    u32 local, total = sqlite3BtreePayloadSize(c);
    const u8 *a = sqlite3BtreePayloadFetch(c, &local);
    if (!a || total != local || total < 2 ||
        a[0] < 2 || a[0] >= 128 || a[0] > total) return 0;
    r->field = a + 1;
    r->limit = r->data = a + a[0];
    r->end = a + total;
    return 1;
}

static inline int wn_end(const WnRecord *r){
    return r->field == r->limit && r->data == r->end;
}

/* The two INTEGER PRIMARY KEY aliases occupy a NULL header slot. */
static inline int wn_table_record(BtCursor *c, WnRecord *r){
    return wn_record(c, r) && *r->field++ == 0;
}

static inline int wn_int(WnRecord *r, i64 *value){
    u32 type, len;
    Mem v;
    if (r->field == r->limit) return 0;
    type = *r->field++;
    if (type < 1 || type > 9 || type == 7) return 0;
    len = sqlite3VdbeSerialTypeLen(type);
    if (len > (u32)(r->end - r->data)) return 0;
    sqlite3VdbeSerialGet(r->data, type, &v);
    *value = v.u.i;
    r->data += len;
    return 1;
}

static inline int wn_text(WnRecord *r, WnText *s){
    u32 type, len;
    if (r->field == r->limit) return 0;
    type = *r->field++;
    /* Two varint bytes cover even 500 four-byte UTF-8 characters. */
    if (type >= 128) {
        if (type == 128 || r->field == r->limit || *r->field >= 128) return 0;
        type = ((type & 127) << 7) | *r->field++;
    }
    if (type < 13 || !(type & 1)) return 0;
    len = sqlite3VdbeSerialTypeLen(type);
    if (len > (u32)(r->end - r->data)) return 0;
    s->ptr = r->data;
    s->len = (int)len;
    r->data += len;
    return 1;
}

typedef struct {
    i64 id, likes;
} WnItem;

/* The index already orders by (created_at DESC, id DESC). The explicit
** id and SQLite's rowid suffix must agree. Keep this display order intact. */
static int wn_latest(BtCursor *timeline, WnItem items[], int *n){
    int empty, rc = sqlite3BtreeFirst(timeline, &empty);
    *n = 0;
    if (rc || empty) return rc;
    for (;;) {
        WnRecord r;
        WnText timestamp;
        i64 id, rowid;
        if (!wn_record(timeline, &r) || !wn_text(&r, &timestamp) ||
            !wn_int(&r, &id) || !wn_int(&r, &rowid) || id != rowid ||
            !wn_end(&r)) return SQLITE_MISMATCH;
        items[*n].id = id;
        items[*n].likes = 0;
        if (++*n == WN_LIMIT) return SQLITE_OK;
        rc = sqlite3BtreeNext(timeline, 0);
        if (rc) return rc == SQLITE_DONE ? SQLITE_OK : rc;
    }
}

/* SeekGE on the post_id prefix. Treat equal prefixes as greater than the
** probe, so no possible value of the hidden rowid can be skipped. */
static int wn_lower_bound(BtCursor *c, KeyInfo *key, i64 id){
    UnpackedRecord probe = {0};
    Mem value;
    int cmp, rc;
    sqlite3VdbeMemInit(&value, key->db, MEM_Int);
    value.u.i = id;
    probe.aMem = &value;
    probe.pKeyInfo = key;
    probe.nField = 1;
    probe.default_rc = 1;
    rc = sqlite3BtreeIndexMoveto(c, &probe, &cmp);
    if (rc) return rc;
    if (probe.errCode) return probe.errCode;
    return cmp < 0 ? sqlite3BtreeNext(c, 0) : SQLITE_OK;
}

/* Merge a sorted permutation of the wanted ids with the likes index. One
** seek suffices for a run of adjacent keys. Seek again only on landing on
** an unwanted key in a gap, so even a large gap costs one extra entry. */
static int wn_counts(BtCursor *c, KeyInfo *key, WnItem items[], int n){
    int order[WN_LIMIT], i, j, k = 0;
    /* Reversed input is often already sorted. */
    for (i = n - 1; i >= 0; --i) {
        j = n - 1 - i;
        while (j && items[order[j - 1]].id > items[i].id) {
            order[j] = order[j - 1];
            --j;
        }
        if (j && items[order[j - 1]].id == items[i].id) return SQLITE_MISMATCH;
        order[j] = i;
    }
    while (k < n) {
        i64 target = items[order[k]].id;
        int rc = wn_lower_bound(c, key, target);
        while (rc == SQLITE_OK) {
            WnRecord r;
            i64 id, rowid;
            if (!wn_record(c, &r) || !wn_int(&r, &id) || !wn_int(&r, &rowid) ||
                !wn_end(&r) || id < target) return SQLITE_MISMATCH;
            while (target < id) {
                if (++k == n) return SQLITE_OK;
                target = items[order[k]].id;
            }
            if (id < target) break;
            ++items[order[k]].likes;
            rc = sqlite3BtreeNext(c, 0);
        }
        if (rc) return rc == SQLITE_DONE ? SQLITE_OK : rc;
    }
    return SQLITE_OK;
}

static int wn_emit(BtCursor *posts, BtCursor *users, const WnItem *item,
                   void *out, WinnowPost row){
    WnRecord r;
    WnText body, created, author, joined;
    i64 uid;
    int cmp, rc;
    u8 text[2048]; /* 500 UTF-8 code points plus a 24-byte timestamp */
    if (!wn_table_record(posts, &r) || !wn_int(&r, &uid) ||
        !wn_text(&r, &body) || !wn_text(&r, &created) || !wn_end(&r))
        return SQLITE_MISMATCH;

    /* Body and timestamp are contiguous. Preserve both before the users
    ** seek, which can invalidate the pointer returned by PayloadFetch. */
    if ((size_t)(body.len + created.len) > sizeof(text)) return SQLITE_TOOBIG;
    memcpy(text, body.ptr, (size_t)(body.len + created.len));
    rc = sqlite3BtreeTableMoveto(users, uid, 0, &cmp);
    if (rc) return rc;
    if (cmp) return SQLITE_NOTFOUND;
    if (!wn_table_record(users, &r) || !wn_text(&r, &author) ||
        !wn_text(&r, &joined) || !wn_end(&r)) return SQLITE_MISMATCH;

    /* The callback consumes all bytes now, without re-entering SQLite. */
    row(out, item->id, text, body.len, text + body.len, created.len,
        author.ptr, author.len, item->likes);
    return SQLITE_OK;
}

static int wn_read_rows(BtCursor cursors[], KeyInfo *likes_key, i64 id,
                        void *out, WinnowPost row){
    WnItem items[WN_LIMIT];
    BtCursor *posts = &cursors[WN_POSTS];
    int i, rc, cmp, n;
    if (id) {
        rc = sqlite3BtreeTableMoveto(posts, id, 0, &cmp);
        if (rc || cmp) return rc;  /* A missing single post is a valid result. */
        items[0].id = id;
        items[0].likes = 0;
        n = 1;
    } else {
        rc = wn_latest(&cursors[WN_TIME], items, &n);
        if (rc || !n) return rc;
    }
    rc = wn_counts(&cursors[WN_LIKES], likes_key, items, n);
    if (rc) return rc;
    for (i = 0; i < n; ++i) {
        if (!id) {
            i64 want = items[i].id;
            /* Descending adjacent ids can use a leaf step. Never assume
            ** that creation order and rowid order agree in general. */
            if (i && want < items[i - 1].id && want + 1 == items[i - 1].id) {
                rc = sqlite3BtreePrevious(posts, 0);
                if (rc) return rc;
                if (sqlite3BtreeIntegerKey(posts) != want) return SQLITE_NOTFOUND;
            } else {
                rc = sqlite3BtreeTableMoveto(posts, want, 0, &cmp);
                if (rc) return rc;
                if (cmp) return SQLITE_NOTFOUND;
            }
        }
        rc = wn_emit(posts, &cursors[WN_USERS], &items[i], out, row);
        if (rc) return rc;
    }
    return SQLITE_OK;
}

int winnow_read(WinnowPlan *p, sqlite3_int64 id, void *out, WinnowPost row){
    BtCursor cursors[WN_TREES];
    int needed = id ? WN_TIME : WN_TREES;  /* Single post skips the time index. */
    int opened = 0, rc = SQLITE_SCHEMA;
    u32 cookie;
    sqlite3 *db;
    if (!p || !row) return SQLITE_MISUSE;
    db = p->db;
    sqlite3_mutex_enter(db->mutex);
    if (db->aDb[0].pBt != p->tree ||
        sqlite3BtreeTxnState(p->tree) == SQLITE_TXN_NONE) goto unlock;
    sqlite3BtreeEnter(p->tree);
    sqlite3BtreeGetMeta(p->tree, BTREE_SCHEMA_VERSION, &cookie);
    if (cookie != p->cookie) goto close_all;

    for (; opened < needed; ++opened) {
        BtCursor *c = &cursors[opened];
        sqlite3BtreeCursorZero(c);
        rc = sqlite3BtreeCursor(p->tree, p->root[opened], 0, p->key[opened], c);
        if (rc) goto close_all;
    }
    rc = wn_read_rows(cursors, p->key[WN_LIKES], id, out, row);
close_all:
    while (opened) {
        int close_rc = sqlite3BtreeCloseCursor(&cursors[--opened]);
        if (!rc) rc = close_rc;
    }
    sqlite3BtreeLeave(p->tree);
unlock:
    rc = sqlite3ApiExit(db, rc);
    sqlite3_mutex_leave(db->mutex);
    return rc;
}
