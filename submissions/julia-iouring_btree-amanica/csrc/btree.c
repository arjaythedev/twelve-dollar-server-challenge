/* The pinned SQLite amalgamation, unmodified, plus a thin read layer over its own B-tree functions.
 *
 * GET /feed, GET /posts/:id and the post-exists check before a like read SQLite's B-trees through
 * sqlite3Btree* (BeginTrans, Cursor, TableMoveto, IndexMoveto, First, Next, PayloadFetch, Payload,
 * IntegerKey, CloseCursor), skipping the SQL bytecode engine. This file only calls those functions and
 * reads the bytes they return: it writes no field of SQLite's own structures (cursors, pages, the
 * connection). It builds its own inputs for IndexMoveto (a KeyInfo from sqlite3KeyInfoAlloc and an
 * UnpackedRecord), as SQLite's own callers do. Writes, BEGIN/COMMIT and /health stay on SQL.
 *
 * Everything here runs on the event-loop thread, inside the transaction the loop opened with BEGIN (see
 * src/db.jl): jr_bt_ensure() starts the B-tree read transaction (a WAL snapshot) and opens the cursors at
 * the first B-tree read of a transaction; jr_bt_close() closes them before the loop's COMMIT or ROLLBACK.
 * The amalgamation is compiled in this translation unit, so its SQLITE_PRIVATE (static) functions are
 * reachable; the public sqlite3_* API is exported from here as before. */
#include "sqlite3.c"
#include <stdint.h>

static sqlite3 *bdb;
static Btree *bt;
static Pgno root_posts, root_users, root_feed_idx, root_likes_idx;
static KeyInfo *ki_feed, *ki_likes;

/* 0 posts, 1 users (rows go through the pools below; these for slot clashes, the tail walk and exists), 2 posts_created_at_id_idx, 3 likes_post_id_idx */
#define NCUR 4
static BtCursor *cur[NCUR];
static int cur_open;
/* Posts and their authors through 32 posts and 32 users cursors chosen by post id & 31 (ficshscript-iouring-32bitx64bit
 * #621, CUR_POST_POOL / CUR_POST_USER): the feed is the same 20 posts for every request until a new post, so in one
 * transaction each post and its author is read through the cursor that last read it, which SQLite's
 * sqlite3BtreeTableMoveto answers without a search when it is already on that row. The cursors then also stay on
 * their rows while Julia writes the JSON, so the text needs no copy. Only SQLite's cursor state carries over,
 * within the transaction; every read fetches the row from SQLite. Opened on first use, closed with the others. */
#define NUPOOL 32
static BtCursor *upool[NUPOOL], *ppool[NUPOOL];
static uint32_t upool_open, ppool_open;

/* Feed rows: text copied here (the posts cursor moves on to the next row before Julia writes the JSON).
 * Also holds a record that spills onto overflow pages (not expected with this schema: rows < 2.1 KB). */
#define ARENA (64 << 10)
#define SPAN 256            /* feed ids this close together: like counts from one index walk */
static u8 arena[ARENA];
static u32 arena_len;
static u8 spill[4096 + 2200];

/* Feed from the table's tail (JR_FEED_TAIL=on; idea: nish-std-amritk #606 FEED_TAIL, ficshscript #583
 * CUR_POSTS_TAIL): when created_at never decreases as the rowid grows, the feed's order (created_at DESC, id DESC)
 * is the rowid order, and the 20 newest posts are the table's last 20 rows. jr_bt_init checks that over the whole
 * table; jr_bt_note_post checks each new post against the row before it and turns this off for good on the first
 * that steps back (a clock set back, a post inserted with an older date). Otherwise the index walk as before. */
static int tail_ok;
static sqlite3_stmt *st_prev_ca;

typedef struct {            /* mirrored by JRow in src/db.jl */
    int64_t id, likes;
    const u8 *body, *ca, *au;
    int32_t blen, clen, alen, pad;
} jr_row;

static long bt_reads, bt_errors;
static long faults;     /* dev only (dev/btreediff.jl, jr_bt_fault): the next `faults` reads fail */

static Pgno rootpage(const char *name) {
    sqlite3_stmt *stmt;
    Pgno root = 0;
    if (sqlite3_prepare_v2(bdb, "SELECT rootpage FROM sqlite_schema WHERE name = ?1", -1, &stmt, 0)) return 0;
    sqlite3_bind_text(stmt, 1, name, -1, SQLITE_STATIC);
    if (sqlite3_step(stmt) == SQLITE_ROW) root = (Pgno)sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return root;
}

/* The record decoders below assume this exact layout: refuse to start on anything else. */
static int layout(const char *sql, const char *want) {
    sqlite3_stmt *stmt;
    char got[512];
    size_t used = 0;
    got[0] = 0;
    if (sqlite3_prepare_v2(bdb, sql, -1, &stmt, 0)) return 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *col = (const char *)sqlite3_column_text(stmt, 0);
        used += snprintf(got + used, sizeof got - used, "%s%s", used ? "," : "", col ? col : "");
        if (used >= sizeof got) break;
    }
    sqlite3_finalize(stmt);
    return strcmp(got, want) == 0;
}

static KeyInfo *keyinfo(int nkey, int nextra, int desc) {
    KeyInfo *info = sqlite3KeyInfoAlloc(bdb, nkey, nextra);
    if (!info) return 0;
    for (int i = 0; i < nkey + nextra; i++) info->aColl[i] = bdb->pDfltColl;
    for (int i = 0; i < nkey; i++) info->aSortFlags[i] = desc ? KEYINFO_ORDER_DESC : 0;
    return info;
}

/* 0 ok, else a message for the log. db: the event loop's connection (its schema is loaded). */
const char *jr_bt_init(sqlite3 *db) {
    bdb = db;
    static const char *checks[][2] = {
        {"SELECT name FROM pragma_table_info('posts')", "id,user_id,body,created_at"},
        {"SELECT pk FROM pragma_table_info('posts') WHERE name = 'id'", "1"},
        {"SELECT name FROM pragma_table_info('users')", "id,username,created_at"},
        {"SELECT pk FROM pragma_table_info('users') WHERE name = 'id'", "1"},
        {"SELECT name FROM pragma_index_xinfo('posts_created_at_id_idx')", "created_at,id,"},
        {"SELECT desc FROM pragma_index_xinfo('posts_created_at_id_idx') WHERE key", "1,1"},
        {"SELECT name FROM pragma_index_xinfo('likes_post_id_idx')", "post_id,"},
        {"SELECT desc FROM pragma_index_xinfo('likes_post_id_idx') WHERE key", "0"},
        {"PRAGMA encoding", "UTF-8"},
    };
    for (size_t i = 0; i < sizeof checks / sizeof checks[0]; i++)
        if (!layout(checks[i][0], checks[i][1])) return checks[i][0];
    root_posts = rootpage("posts");
    root_users = rootpage("users");
    root_feed_idx = rootpage("posts_created_at_id_idx");
    root_likes_idx = rootpage("likes_post_id_idx");
    if (!root_posts || !root_users || !root_feed_idx || !root_likes_idx) return "root pages";
    const char *ft = getenv("JR_FEED_TAIL");
    tail_ok = ft && strcmp(ft, "on") == 0 &&
        layout("SELECT count(*) FROM (SELECT created_at < lag(created_at) OVER (ORDER BY id) AS bad FROM posts) "
               "WHERE bad", "0") &&
        sqlite3_prepare_v3(db, "SELECT created_at FROM posts WHERE id < ?1 ORDER BY id DESC LIMIT 1", -1,
                           SQLITE_PREPARE_PERSISTENT, &st_prev_ca, 0) == SQLITE_OK;
    ki_feed = keyinfo(2, 1, 1);
    ki_likes = keyinfo(1, 1, 0);
    if (!ki_feed || !ki_likes) return "keyinfo";
    bt = db->aDb[0].pBt;
    for (int i = 0; i < NCUR; i++) {
        cur[i] = sqlite3_malloc(sqlite3BtreeCursorSize());
        if (!cur[i]) return "cursor alloc";
    }
    for (int i = 0; i < NUPOOL; i++) {
        upool[i] = sqlite3_malloc(sqlite3BtreeCursorSize());
        ppool[i] = sqlite3_malloc(sqlite3BtreeCursorSize());
        if (!upool[i] || !ppool[i]) return "cursor alloc";
    }
    return 0;
}

/* Closes the cursors: before the loop's COMMIT/ROLLBACK, and after a read error. */
void jr_bt_close(void) {
    if (!cur_open) return;
    for (int i = 0; i < NCUR; i++) sqlite3BtreeCloseCursor(cur[i]);
    for (int i = 0; i < NUPOOL; i++) {
        if (upool_open & (1u << i)) sqlite3BtreeCloseCursor(upool[i]);
        if (ppool_open & (1u << i)) sqlite3BtreeCloseCursor(ppool[i]);
    }
    upool_open = ppool_open = 0;
    cur_open = 0;
}

/* The pool cursor for post id (NUPOOL above), opened on first use; 0 on error. */
static BtCursor *pool_cursor(BtCursor **pool, uint32_t *open, Pgno root, i64 post_id) {
    int slot = (int)(post_id & (NUPOOL - 1));
    if (!(*open & (1u << slot))) {
        sqlite3BtreeCursorZero(pool[slot]);
        if (sqlite3BtreeCursor(bt, root, 0, 0, pool[slot]) != SQLITE_OK) return 0;
        *open |= 1u << slot;
    }
    return pool[slot];
}
static BtCursor *user_cursor(i64 post_id) { return pool_cursor(upool, &upool_open, root_users, post_id); }
static BtCursor *post_cursor(i64 post_id) { return pool_cursor(ppool, &ppool_open, root_posts, post_id); }

/* In a transaction the loop has begun (BEGIN): the B-tree read transaction and the cursors, once per
 * transaction. If the transaction already writes, BeginTrans(read) leaves it as it is. 0 ok, -1 error. */
static int ensure(void) {
    if (faults > 0) { faults--; return -1; }
    if (cur_open) return 0;
    if (sqlite3_get_autocommit(bdb)) return -1;        /* no BEGIN: COMMIT would end it under the cursors */
    if (sqlite3BtreeBeginTrans(bt, 0, 0) != SQLITE_OK) return -1;
    static const Pgno *roots[NCUR] = {&root_posts, &root_users, &root_feed_idx, &root_likes_idx};
    KeyInfo *kis[NCUR] = {0, 0, ki_feed, ki_likes};
    for (int i = 0; i < NCUR; i++) {
        sqlite3BtreeCursorZero(cur[i]);
        if (sqlite3BtreeCursor(bt, *roots[i], 0, kis[i], cur[i]) != SQLITE_OK) {
            for (int j = 0; j < i; j++) sqlite3BtreeCloseCursor(cur[j]);
            return -1;
        }
    }
    cur_open = 1;
    return 0;
}

static int fail(void) {
    bt_errors++;
    jr_bt_close();          /* the next read reopens them */
    return -1;
}

/* ---- record decoding (SQLite's record format: header of varint serial types, then the values) ---- */

static inline u32 st_size(u64 serial_type) {
    static const u8 sz[12] = {0, 1, 2, 3, 4, 6, 8, 8, 0, 0, 0, 0};
    return serial_type < 12 ? sz[serial_type] : (u32)((serial_type - 12) >> 1);
}

/* Serial types and offsets of the first ncols columns of record rec[0:len). 1 ok, 0 malformed. */
static int decode(const u8 *rec, u32 len, int ncols, u64 *types, u32 *offs) {
    u64 hdr_size;
    u32 hdr_pos = sqlite3GetVarint(rec, &hdr_size);
    if (hdr_size > len || hdr_size < (u64)hdr_pos) return 0;
    u32 off = (u32)hdr_size;
    for (int k = 0; k < ncols; k++) {
        if (hdr_pos >= hdr_size) return 0;
        hdr_pos += sqlite3GetVarint(rec + hdr_pos, &types[k]);
        offs[k] = off;
        off += st_size(types[k]);
        if (off > len || hdr_pos > hdr_size) return 0;
    }
    return 1;
}

/* Integer value of serial type serial_type at ptr. 1 ok, 0 not an integer. */
static inline int int_at(u64 serial_type, const u8 *ptr, i64 *out) {
    if (serial_type >= 1 && serial_type <= 6) {
        u32 nbytes = st_size(serial_type);
        i64 value = (i8)ptr[0];
        for (u32 j = 1; j < nbytes; j++) value = (value << 8) | ptr[j];
        *out = value;
        return 1;
    }
    if (serial_type == 8 || serial_type == 9) { *out = (i64)(serial_type - 8); return 1; }
    return 0;
}

static inline int is_text(u64 serial_type) { return serial_type >= 13 && (serial_type & 1); }

/* The current entry's record: all of it, from the page or (overflow) copied into spill. */
static const u8 *record(BtCursor *cursor, u32 *len) {
    u32 amt = 0;
    u32 total = sqlite3BtreePayloadSize(cursor);     /* first: it parses the cell that PayloadFetch then returns */
    const u8 *payload = sqlite3BtreePayloadFetch(cursor, &amt);
    if (amt >= total) { *len = total; return payload; }
    if (total > sizeof spill || sqlite3BtreePayload(cursor, 0, total, spill) != SQLITE_OK) return 0;
    *len = total;
    return spill;
}

/* Table cursor to rowid id: 1 found, 0 absent, -1 error. */
static int seek_row(BtCursor *cursor, i64 id) {
    int res = 0;
    if (sqlite3BtreeTableMoveto(cursor, id, 0, &res) != SQLITE_OK) return -1;
    return res == 0 && !sqlite3BtreeEof(cursor);
}

/* Index cursor to the first entry whose leading integer column is >= key: 1 on an entry, 0 none, -1 error. */
static int seek_ge(BtCursor *cursor, i64 key) {
    Mem mem;
    UnpackedRecord rec;
    int res = 0;
    memset(&mem, 0, sizeof mem);
    mem.flags = MEM_Int;
    mem.u.i = key;
    memset(&rec, 0, sizeof rec);
    rec.pKeyInfo = ki_likes;
    rec.aMem = &mem;
    rec.nField = 1;
    rec.default_rc = +1;      /* entries equal on the key sort after it: land next to the first of them */
    if (sqlite3BtreeIndexMoveto(cursor, &rec, &res) != SQLITE_OK) return -1;
    if (sqlite3BtreeEof(cursor)) return 0;
    if (res < 0) {          /* on the entry just before: step to the first one >= key */
        int rc = sqlite3BtreeNext(cursor, 0);
        if (rc == SQLITE_DONE) return 0;
        if (rc != SQLITE_OK) return -1;
    }
    return 1;
}

/* Likes of lo <= post_id <= hi, one walk of likes_post_id_idx (post_id, rowid): counts[post_id - lo]
 * counts the entries (counts has hi - lo + 1 zeroed slots). 0 ok, -1 error. */
static int count_likes(i64 lo, i64 hi, int64_t *counts) {
    BtCursor *cursor = cur[3];
    int found = seek_ge(cursor, lo);
    if (found <= 0) return found;
    for (;;) {
        u32 amt = 0;
        sqlite3BtreePayloadSize(cursor);                 /* parses the cell for PayloadFetch */
        const u8 *payload = sqlite3BtreePayloadFetch(cursor, &amt);
        i64 post_id;
        /* Usually a 3-byte header (both serial types one byte), all on the page. */
        if (amt >= 3 && payload[0] == 3 && payload[1] < 0x80 && payload[2] < 0x80 && 3 + st_size(payload[1]) <= amt) {
            if (!int_at(payload[1], payload + 3, &post_id)) return -1;
        } else {
            u32 len;
            u64 types[1];
            u32 offsets[1];
            const u8 *rec = record(cursor, &len);
            if (!rec || !decode(rec, len, 1, types, offsets) || !int_at(types[0], rec + offsets[0], &post_id)) return -1;
        }
        if (post_id > hi) return 0;
        if (post_id >= lo) counts[post_id - lo]++;
        int rc = sqlite3BtreeNext(cursor, 0);
        if (rc == SQLITE_DONE) return 0;
        if (rc != SQLITE_OK) return -1;
    }
}

static const u8 *keep(const u8 *src, u32 nbytes) {
    if (arena_len + nbytes > ARENA) return 0;
    u8 *dst = arena + arena_len;
    memcpy(dst, src, nbytes);
    arena_len += nbytes;
    return dst;
}

/* Post row id (posts: id = rowid, user_id, body, created_at) through posts cursor posts, and its author, into
 * *row; copy: text into the arena (else it points into the cursors' pages, valid until they move; a record
 * read into spill is copied either way). 1 found, 0 absent, 2 no such user (the SQL join drops the row),
 * -1 error. */
static int row_at(BtCursor *posts, BtCursor *users, i64 id, jr_row *row, int copy);
static int row_of(BtCursor *posts, BtCursor *users, i64 id, jr_row *row, int copy) {
    if (!posts) return -1;
    int found = seek_row(posts, id);
    if (found <= 0) return found;
    return row_at(posts, users, id, row, copy);
}

/* The same, for the row the posts cursor is on; the author through users cursor users. */
static int row_at(BtCursor *posts, BtCursor *users, i64 id, jr_row *row, int copy) {
    int found;
    u32 len;
    const u8 *post_rec = record(posts, &len);
    u64 types[4];
    u32 offsets[4];
    i64 uid;
    if (!post_rec || !decode(post_rec, len, 4, types, offsets) || !int_at(types[1], post_rec + offsets[1], &uid) || !is_text(types[2]) || !is_text(types[3]))
        return -1;
    row->id = id;
    row->blen = (int32_t)st_size(types[2]);
    row->clen = (int32_t)st_size(types[3]);
    row->body = post_rec + offsets[2];
    row->ca = post_rec + offsets[3];
    if (copy || post_rec == spill) {
        row->body = keep(row->body, row->blen);
        row->ca = keep(row->ca, row->clen);
        if (!row->body || !row->ca) return -1;
    }
    if (!users) return -1;
    found = seek_row(users, uid);
    if (found < 0) return -1;
    if (found == 0) return 2;
    const u8 *user_rec = record(users, &len);
    if (!user_rec || !decode(user_rec, len, 2, types, offsets) || !is_text(types[1])) return -1;
    row->alen = (int32_t)st_size(types[1]);
    row->au = user_rec + offsets[1];
    if ((copy || user_rec == spill) && !(row->au = keep(row->au, row->alen))) return -1;
    return 1;
}

/* GET /posts/:id: 1 found, 0 not found, -1 error. Pointers stay valid until the next jr_bt_* call. */
int jr_bt_post(int64_t id, jr_row *row) {
    if (ensure()) return fail();
    bt_reads++;
    arena_len = 0;
    int found = row_of(post_cursor(id), user_cursor(id), id, row, 0);
    if (found < 0) return fail();
    if (found != 1) return 0;   /* absent, or no such user: the SQL join finds no row either */
    row->likes = 0;
    return count_likes(id, id, &row->likes) < 0 ? fail() : 1;
}

/* Before a like: 1 the post exists, 0 not, -1 error. */
int jr_bt_exists(int64_t id) {
    if (ensure()) return fail();
    bt_reads++;
    int found = seek_row(cur[0], id);
    return found < 0 ? fail() : found;
}

/* Like counts of rows[0..nrows): one walk of likes_post_id_idx when the ids are within SPAN, else a seek each. */
static int fill_likes(jr_row *rows, int nrows) {
    i64 mn = INT64_MAX, mx = INT64_MIN;
    for (int k = 0; k < nrows; k++) {
        rows[k].likes = 0;
        if (rows[k].id < mn) mn = rows[k].id;
        if (rows[k].id > mx) mx = rows[k].id;
    }
    if (nrows > 0 && mx - mn < SPAN) {
        static int64_t cnt[SPAN];
        memset(cnt, 0, (size_t)(mx - mn + 1) * sizeof cnt[0]);
        if (count_likes(mn, mx, cnt) < 0) return -1;
        for (int k = 0; k < nrows; k++) rows[k].likes = cnt[rows[k].id - mn];
    } else {
        for (int k = 0; k < nrows; k++)
            if (count_likes(rows[k].id, rows[k].id, &rows[k].likes) < 0) return -1;
    }
    return 0;
}

/* The feed as the table's last rows, newest first (tail_ok). Same returns as jr_bt_feed. */
static int feed_tail(jr_row *rows) {
    BtCursor *cursor = cur[0];
    int empty = 1, nrows = 0;
    if (sqlite3BtreeLast(cursor, &empty) != SQLITE_OK) return fail();
    while (!empty && nrows < 20) {
        i64 id = sqlite3BtreeIntegerKey(cursor);
        int found = row_at(cursor, user_cursor(id), id, &rows[nrows], 1);
        if (found < 0) return fail();
        if (found == 2) return -2;
        nrows++;
        if (nrows == 20) break;
        int rc = sqlite3BtreePrevious(cursor, 0);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_OK) return fail();
    }
    return fill_likes(rows, nrows) < 0 ? fail() : nrows;
}

/* GET /feed: the 20 newest posts (posts_created_at_id_idx: created_at DESC, id DESC, rowid) into rows[20],
 * text copied into the arena. Returns the number of rows (fewer than 20 only when there are fewer posts),
 * -1 error, -2 a post without a user (the caller runs the SQL query, which skips it). */
int jr_bt_feed(jr_row *rows) {
    if (ensure()) return fail();
    bt_reads++;
    arena_len = 0;
    if (tail_ok) return feed_tail(rows);
    BtCursor *cursor = cur[2];
    int empty = 1, nrows = 0;
    if (sqlite3BtreeFirst(cursor, &empty) != SQLITE_OK) return fail();
    while (!empty && nrows < 20) {
        u32 len;
        u64 types[2];
        u32 offsets[2];
        i64 id;
        const u8 *rec = record(cursor, &len);
        if (!rec || !decode(rec, len, 2, types, offsets) || !int_at(types[1], rec + offsets[1], &id)) return fail();
        rows[nrows++].id = id;
        int rc = sqlite3BtreeNext(cursor, 0);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_OK) return fail();
    }
    /* Like counts: one walk of likes_post_id_idx over [min id, max id] when the ids are close together
     * (the usual case: hi, hi-1, ..., since ids and created_at both grow with each insert), else one seek
     * per post. */
    i64 mn = INT64_MAX, mx = INT64_MIN;
    for (int k = 0; k < nrows; k++) {
        rows[k].likes = 0;
        if (rows[k].id < mn) mn = rows[k].id;
        if (rows[k].id > mx) mx = rows[k].id;
    }
    if (nrows > 0 && mx - mn < SPAN) {
        static int64_t cnt[SPAN];
        memset(cnt, 0, (size_t)(mx - mn + 1) * sizeof cnt[0]);
        if (count_likes(mn, mx, cnt) < 0) return fail();
        for (int k = 0; k < nrows; k++) rows[k].likes = cnt[rows[k].id - mn];
    } else {
        for (int k = 0; k < nrows; k++)
            if (count_likes(rows[k].id, rows[k].id, &rows[k].likes) < 0) return fail();
    }
    /* Rows through the pool cursors (NUPOOL), text left in their pages. Two ids on one slot (ids 32 or more
     * apart, after deletes): the second one through cur[0] and cur[1], text copied to the arena. */
    uint32_t used = 0;
    for (int k = 0; k < nrows; k++) {
        i64 id = rows[k].id;
        int64_t likes = rows[k].likes;
        uint32_t bit = 1u << (id & (NUPOOL - 1));
        int found = (used & bit) ? row_of(cur[0], cur[1], id, &rows[k], 1)
                                 : row_of(post_cursor(id), user_cursor(id), id, &rows[k], 0);
        used |= bit;
        if (found < 0) return fail();
        if (found == 0) return fail();          /* an index entry without its row: corrupt */
        if (found == 2) return -2;
        rows[k].likes = likes;
    }
    return nrows;
}

/* After a post is inserted (its id and created_at): keeps tail_ok only while created_at does not step back. */
void jr_bt_note_post(int64_t id, const u8 *ca, int ca_len) {
    if (!tail_ok) return;
    sqlite3_bind_int64(st_prev_ca, 1, id);
    if (sqlite3_step(st_prev_ca) == SQLITE_ROW) {
        const u8 *prev_ca = sqlite3_column_text(st_prev_ca, 0);
        int prev_len = sqlite3_column_bytes(st_prev_ca, 0);
        int cmp = prev_ca ? memcmp(ca, prev_ca, (size_t)(ca_len < prev_len ? ca_len : prev_len)) : -1;
        if (cmp < 0 || (cmp == 0 && ca_len < prev_len)) tail_ok = 0;
    }
    sqlite3_reset(st_prev_ca);
}
void jr_bt_tail_off(void) { tail_ok = 0; }
int jr_bt_tail_on(void) { return tail_ok; }

long jr_bt_reads(void) { return bt_reads; }
long jr_bt_errors(void) { return bt_errors; }
void jr_bt_fault(long count) { faults = count; }
