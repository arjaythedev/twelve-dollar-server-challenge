/*
 * btreedb: one SQLite connection for ordinary SQL plus direct B-tree reads of a fixed
 * "read plan". Free threaded CPython 3.15 only.
 *
 * The read path ports techniques from entries of the $12 server challenge
 * (https://github.com/arjaythedev/twelve-dollar-server-challenge, MIT license):
 *   - python-alphaapi-amogus-gggy (btree.c): the private SQLite B-tree API (cursor setup,
 *     TableMoveto, IndexMoveto with default_rc=1, PayloadFetch), the record decoder, the
 *     JSON escaping table, and walking consecutive post ids with Previous.
 *   - python-pypy-iouring-kiwamizamurai (PyPy, #284), whose plan came from c-iouring-pavlyhalim
 *     (#245): walk posts_created_at_id_idx for the newest ids, count likes with one range scan
 *     over likes_post_id_idx, fall back to SQL on any record that is not shaped as expected.
 *   - rust-iouring-kensac (#264): range scan only when the ids are close together and a seek per
 *     post otherwise, no mmap with a larger page cache, pinning the schema before decoding.
 * What is new here is only the packaging: one connection that also runs the writes, a read
 * plan as data (challenge_plan.h), and a check of the schema cookie on every read.
 *
 * Nothing is cached across calls except the plan: root pages and the exact schema text, which
 * are revalidated against the database's schema cookie at the start of every read.
 */
#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include "sqlite3.c"

#define MAX_COLUMNS 8
#define MAX_FEED_ROWS 32
#define MAX_SPAN 4096
#define CACHE_SLOTS 16

typedef struct {
    const char *name;
    const char *sql;
} Pinned;

/* A short constant piece of output. The text is padded to LIT_MAX bytes so that it can be
   copied with two fixed size moves instead of a call to memcpy. */
#define LIT_MAX 16
typedef struct {
    char text[LIT_MAX];
    unsigned char len;
} Lit;
#define LIT(s) {.text = s, .len = sizeof(s) - 1}

typedef enum { FROM_ROWID, FROM_ROW_TEXT, FROM_JOINED_TEXT, FROM_LIKE_COUNT } Source;

typedef struct {
    Lit prefix;
    Source source;
    int column;
} JsonField;

typedef struct {
    const char *feed_sql;
    const char *one_sql;
    const Pinned *pins;
    int npins;
    const char *row_table;
    const char *join_table;
    const char *newest_index;
    const char *likes_index;
    int newest_index_fields;
    int newest_index_id_column;
    int join_column;
    int feed_rows;
    int narrow_span;
    const JsonField *fields;
    int nfields;
    Lit object_end;
    Lit feed_open;
    Lit feed_close;
    Lit one_open;
    Lit one_close;
} ReadPlan;

#include "challenge_plan.h"

enum { C_ROW, C_JOIN, C_LIKES, C_NEWEST, C_COUNT };
enum { TX_BEGIN, TX_COMMIT, TX_ROLLBACK, TX_COUNT };
enum { PLAN_UNKNOWN, PLAN_READY, PLAN_REJECTED };

typedef struct {
    PyObject_HEAD
    PyMutex lock;
    sqlite3 *db;
    Btree *tree;
    const ReadPlan *plan;
    int plan_state;
    u32 cookie;
    Pgno roots[C_COUNT];
    BtCursor *cursor[C_COUNT];
    KeyInfo *key[C_COUNT];
    int row_columns;
    int join_columns;
    sqlite3_stmt *feed_stmt;
    sqlite3_stmt *one_stmt;
    sqlite3_stmt *tx_stmt[TX_COUNT];
    PyObject *cache_key[CACHE_SLOTS];
    sqlite3_stmt *cache_stmt[CACHE_SLOTS];
    int cache_next;
    unsigned long long n_btree;
    unsigned long long n_fallback;
    unsigned long long n_resolved;
} Conn;

static PyObject *Error;
static PyObject *IntegrityError;
static PyTypeObject *ConnType;

/* ---------- output buffer ---------- */

typedef struct {
    char *data;
    size_t len, cap;
    int failed;
    char stack[16384];
} Out;

static void out_init(Out *o) {
    o->data = o->stack;
    o->len = 0;
    o->cap = sizeof o->stack;
    o->failed = 0;
}

static void out_free(Out *o) {
    if (o->data != o->stack) PyMem_RawFree(o->data);
}

static char *out_grow(Out *o, size_t n) {
    size_t cap = o->cap * 2;
    while (cap < o->len + n) cap *= 2;
    char *grown = PyMem_RawMalloc(cap);
    if (!grown) {
        o->failed = 1;
        return NULL;
    }
    memcpy(grown, o->data, o->len);
    if (o->data != o->stack) PyMem_RawFree(o->data);
    o->data = grown;
    o->cap = cap;
    return o->data + o->len;
}

/* Room for n more bytes, or NULL after an allocation failure. The common case is inline. */
static inline char *out_room(Out *o, size_t n) {
    if (__builtin_expect(o->len + n <= o->cap, 1)) return o->data + o->len;
    return out_grow(o, n);
}

static inline void out_bytes(Out *o, const void *p, size_t n) {
    char *dst = out_room(o, n);
    if (dst) {
        memcpy(dst, p, n);
        o->len += n;
    }
}

static inline void out_char(Out *o, char c) { out_bytes(o, &c, 1); }

static inline void out_lit(Out *o, const Lit *l) {
    char *dst = out_room(o, LIT_MAX);
    if (dst) {
        memcpy(dst, l->text, LIT_MAX);
        o->len += l->len;
    }
}

static const char DIGIT_PAIRS[] =
    "00010203040506070809101112131415161718192021222324252627282930313233343536373839"
    "40414243444546474849505152535455565758596061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";

/* Decimal text of value. Digits are made right to left in a scratch area, then moved with
   one fixed size copy (a variable size memcpy would be a call). */
static inline void out_i64(Out *o, i64 value) {
    char *dst = out_room(o, 24);
    if (!dst) return;
    u64 v = value < 0 ? 0 - (u64)value : (u64)value;
    if (v < 10 && value >= 0) {
        dst[0] = (char)('0' + v);
        o->len += 1;
        return;
    }
    char scratch[48];
    char *end = scratch + 24, *p = end;
    while (v >= 100) {
        u64 q = v / 100;
        p -= 2;
        memcpy(p, DIGIT_PAIRS + 2 * (v - q * 100), 2);
        v = q;
    }
    if (v >= 10) {
        p -= 2;
        memcpy(p, DIGIT_PAIRS + 2 * v, 2);
    } else {
        *--p = (char)('0' + v);
    }
    if (value < 0) *--p = '-';
    memcpy(dst, p, 24);
    o->len += (size_t)(end - p);
}

/* ---------- records ---------- */

typedef struct {
    u32 type;
    const u8 *data;
    u32 length;
} Field;

static inline int get_varint(const u8 **p, const u8 *end, u64 *value) {
    if (*p < end && **p < 128) {
        *value = *(*p)++;
        return 1;
    }
    u64 result = 0;
    for (int i = 0; i < 9 && *p < end; i++) {
        u8 byte = *(*p)++;
        if (i == 8) {
            *value = (result << 8) | byte;
            return 1;
        }
        result = (result << 7) | (byte & 127);
        if (byte < 128) {
            *value = result;
            return 1;
        }
    }
    return 0;
}

/* Decode the first count columns of a record that lies entirely in start[0..size). Fails
   (so the caller falls back to SQL) on short records and malformed headers. */
static inline int decode_record(const u8 *start, u32 size, Field *fields, int count) {
    const u8 *header = start, *end = start + size;
    u64 header_size;
    if (!get_varint(&header, end, &header_size) || header_size > size ||
        header_size < (u64)(header - start))
        return 0;
    const u8 *header_end = start + header_size, *data = header_end;
    for (int i = 0; i < count; i++) {
        u64 type;
        if (!get_varint(&header, header_end, &type) || type > UINT32_MAX || type == 10 ||
            type == 11)
            return 0;
        u32 length = sqlite3VdbeSerialTypeLen((u32)type);
        if (length > (u64)(end - data)) return 0;
        fields[i] = (Field){(u32)type, data, length};
        data += length;
    }
    return 1;
}

/* Decode the first count columns of the table row under the cursor. Fails on overflow pages. */
static int decode(BtCursor *cursor, Field *fields, int count) {
    u32 size = sqlite3BtreePayloadSize(cursor);
    u32 available;
    const u8 *start = sqlite3BtreePayloadFetch(cursor, &available);
    if (!start || available != size) return 0;
    return decode_record(start, size, fields, count);
}

static int field_int(Field f, i64 *out) {
    if (f.type == 8 || f.type == 9) {
        *out = f.type - 8;
        return 1;
    }
    if (f.type < 1 || f.type > 6) return 0;
    u64 v = (f.data[0] & 128) ? ~(u64)0 : 0;
    for (u32 i = 0; i < f.length; i++) v = (v << 8) | f.data[i];
    *out = (i64)v;
    return 1;
}

static int is_text(Field f) { return f.type >= 13 && (f.type & 1); }

/* Walking an index reads only a few bytes of each entry, so these helpers read the entry
   straight from the page instead of parsing the whole cell. They only read the cursor and
   the page. The cursor is moved only by SQLite's own functions, and nothing in SQLite's
   structures is ever written from here. */

/* Payload of the entry under a valid index cursor, or NULL when it is not entirely on the
   page (overflow, or a size that is not a one or two byte varint). */
static inline const u8 *index_entry(BtCursor *cur, u32 *size) {
    MemPage *page = cur->pPage;
    const u8 *cell = findCell(page, cur->ix) + page->childPtrSize;
    u32 n = cell[0];
    if (n >= 128) {
        if (cell[1] >= 128) return NULL;
        n = ((n & 127) << 7) | cell[1];
        cell++;
    }
    cell++;
    if (n > page->maxLocal || n > (size_t)(page->aDataEnd - cell)) return NULL;
    *size = n;
    return cell;
}

/* The integer in column col of the index entry under the cursor. Column 0 with a one byte
   header and a plain integer type (the likes index) takes a short path. */
static int index_int(BtCursor *cur, int col, i64 *value) {
    Field f[MAX_COLUMNS];
    u32 size;
    const u8 *entry = index_entry(cur, &size);
    if (!entry) return 0;
    if (col == 0 && size >= 2 && entry[0] >= 2 && entry[0] <= size && entry[1] - 1u < 6) {
        static const u8 width[] = {0, 1, 2, 3, 4, 6, 8};
        u32 n = width[entry[1]], at = entry[0];
        if (n > size - at) return 0;
        i64 v = (i8)entry[at];
        for (u32 k = 1; k < n; k++) v = (i64)((u64)v << 8) | entry[at + k];
        *value = v;
        return 1;
    }
    return col < MAX_COLUMNS && decode_record(entry, size, f, col + 1) && field_int(f[col], value);
}

/* The row under a table cursor that is on a leaf: its rowid and payload, read straight from
   the page. NULL when the payload is not entirely on the page. */
static inline const u8 *table_row(BtCursor *cur, u32 *size, i64 *rowid) {
    MemPage *page = cur->pPage;
    const u8 *cell = findCell(page, cur->ix), *end = page->aDataEnd;
    u64 n, key;
    if (!page->leaf || !get_varint(&cell, end, &n) || !get_varint(&cell, end, &key)) return NULL;
    if (n > page->maxLocal || n > (size_t)(end - cell)) return NULL;
    *size = (u32)n;
    *rowid = (i64)key;
    return cell;
}

typedef u8 Bytes16 __attribute__((vector_size(16)));

/* True when none of the next 16 bytes needs escaping: no control character, quote or
   backslash. Generic vector code, so it becomes NEON or SSE2 without intrinsics. */
static inline int clean16(const u8 *p) {
    Bytes16 v;
    memcpy(&v, p, sizeof v);
    Bytes16 bad = (Bytes16)((v < 32) | (v == '"') | (v == '\\'));
    uint64_t halves[2];
    memcpy(halves, &bad, sizeof halves);
    return (halves[0] | halves[1]) == 0;
}

/* The same test for eight bytes. A false alarm only sends the caller to the slow path, so
   the borrow between bytes does not matter. */
static inline int clean8(const u8 *p) {
    const uint64_t ones = 0x0101010101010101ULL, high = 0x8080808080808080ULL;
    uint64_t w;
    memcpy(&w, p, 8);
    uint64_t quote = w ^ (ones * '"'), slash = w ^ (ones * '\\');
    uint64_t hit = ((w - ones * 0x20) & ~w) | ((quote - ones) & ~quote) | ((slash - ones) & ~slash);
    return (hit & high) == 0;
}

/* True when no byte of p[0..n) needs escaping. It never reads outside p[0..n): the tail is
   checked with one load that overlaps bytes already checked. */
static int all_clean(const u8 *p, size_t n) {
    if (n >= 16) {
        const u8 *last = p + n - 16;
        for (; p < last; p += 16)
            if (!clean16(p)) return 0;
        return clean16(last);
    }
    if (n >= 8) return clean8(p) && clean8(p + n - 8);
    for (size_t i = 0; i < n; i++)
        if (p[i] < 32 || p[i] == '"' || p[i] == '\\') return 0;
    return 1;
}

#define OUT_LITERAL(o, s) out_bytes(o, s, sizeof(s) - 1)

/* Same escaping as SQLite's json_object: quote, backslash and control characters only. */
static void out_json_escaped(Out *o, Field f) {
    static const char hex[] = "0123456789abcdef";
    out_char(o, '"');
    const u8 *run = f.data, *p = f.data, *end = f.data + f.length;
    for (;; p++) {
        while (end - p >= 16 && clean16(p)) p += 16;
        if (p >= end) break;
        u8 c = *p;
        if (c >= 32 && c != '"' && c != '\\') continue;
        out_bytes(o, run, (size_t)(p - run));
        run = p + 1;
        switch (c) {
        case '"': OUT_LITERAL(o, "\\\""); break;
        case '\\': OUT_LITERAL(o, "\\\\"); break;
        case '\b': OUT_LITERAL(o, "\\b"); break;
        case '\f': OUT_LITERAL(o, "\\f"); break;
        case '\n': OUT_LITERAL(o, "\\n"); break;
        case '\r': OUT_LITERAL(o, "\\r"); break;
        case '\t': OUT_LITERAL(o, "\\t"); break;
        default: {
            char esc[6] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15]};
            out_bytes(o, esc, 6);
        }
        }
    }
    out_bytes(o, run, (size_t)(end - run));
    out_char(o, '"');
}

/* Almost every string has nothing to escape: check that first, then write it in one piece. */
static void out_json_string(Out *o, Field f) {
    if (!all_clean(f.data, f.length)) {
        out_json_escaped(o, f);
        return;
    }
    char *dst = out_room(o, (size_t)f.length + 2);
    if (!dst) return;
    dst[0] = '"';
    memcpy(dst + 1, f.data, f.length);
    dst[f.length + 1] = '"';
    o->len += (size_t)f.length + 2;
}

/* ---------- read transaction and plan ---------- */

static int plan_resolve(Conn *c);

/* Begin (or join) a read transaction and open the cursors in mask. Returns 0 when the
   caller must answer with SQL. *owned says whether read_end must end the transaction. */
static int read_begin(Conn *c, int mask, int *owned) {
    for (int attempt = 0; attempt < 2; attempt++) {
        *owned = sqlite3BtreeTxnState(c->tree) == SQLITE_TXN_NONE;
        u32 cookie;
        if (sqlite3BtreeBeginTrans(c->tree, 0, (int *)&cookie) != SQLITE_OK) {
            if (*owned) sqlite3BtreeRollback(c->tree, SQLITE_OK, 0);
            return 0;
        }
        if (c->plan_state != PLAN_UNKNOWN && cookie == c->cookie) {
            if (c->plan_state != PLAN_READY) goto reject;
            break;
        }
        if (attempt == 1) goto reject;
        if (*owned && sqlite3BtreeCommit(c->tree) != SQLITE_OK) return 0;
        if (!plan_resolve(c)) return 0;
    }
    for (int i = 0; i < C_COUNT; i++) {
        if (!(mask & (1 << i))) continue;
        sqlite3BtreeCursorZero(c->cursor[i]);
        if (sqlite3BtreeCursor(c->tree, c->roots[i], 0, c->key[i], c->cursor[i]) != SQLITE_OK) {
            for (int j = 0; j < i; j++)
                if (mask & (1 << j)) sqlite3BtreeCloseCursor(c->cursor[j]);
            goto reject;
        }
    }
    return 1;
reject:
    if (*owned) sqlite3BtreeCommit(c->tree);
    return 0;
}

static int read_end(Conn *c, int mask, int owned) {
    for (int i = 0; i < C_COUNT; i++)
        if (mask & (1 << i)) sqlite3BtreeCloseCursor(c->cursor[i]);
    return !owned || sqlite3BtreeCommit(c->tree) == SQLITE_OK;
}

static int pin_index(const ReadPlan *p, const char *name) {
    for (int i = 0; i < p->npins; i++)
        if (strcmp(p->pins[i].name, name) == 0) return i;
    return -1;
}

static int plan_columns(const ReadPlan *p, Source a, Source b, int base) {
    int n = base;
    for (int i = 0; i < p->nfields; i++)
        if ((p->fields[i].source == a || p->fields[i].source == b) && p->fields[i].column + 1 > n)
            n = p->fields[i].column + 1;
    return n;
}

static u32 schema_cookie(Conn *c) {
    u32 cookie = 0;
    int owned = sqlite3BtreeTxnState(c->tree) == SQLITE_TXN_NONE;
    if (sqlite3BtreeBeginTrans(c->tree, 0, (int *)&cookie) != SQLITE_OK) return 0;
    if (owned) sqlite3BtreeCommit(c->tree);
    return cookie;
}

/* Read root pages from sqlite_schema and check that every object the plan decodes has the
   exact text the plan was written for. The cookie is read before and after, so a plan is
   never built from a mix of two schemas. Anything unexpected rejects the plan: reads then
   use SQL until the schema changes again. */
static int plan_resolve(Conn *c) {
    const ReadPlan *p = c->plan;
    u32 before = schema_cookie(c);
    sqlite3_stmt *stmt = NULL;
    Pgno roots[16] = {0};
    int found[16] = {0};
    int ok = before != 0 && p->npins <= 16 && ENC(c->db) == SQLITE_UTF8;
    if (ok && sqlite3_prepare_v2(c->db, "SELECT name, rootpage, sql FROM sqlite_schema WHERE sql IS NOT NULL",
                                 -1, &stmt, NULL) != SQLITE_OK)
        ok = 0;
    while (ok && sqlite3_step(stmt) == SQLITE_ROW) {
        const char *name = (const char *)sqlite3_column_text(stmt, 0);
        int slot = name ? pin_index(p, name) : -1;
        if (slot < 0) continue;
        const char *sql = (const char *)sqlite3_column_text(stmt, 2);
        int n = sqlite3_column_bytes(stmt, 2);
        if (!sql || (size_t)n != strlen(p->pins[slot].sql) || memcmp(sql, p->pins[slot].sql, (size_t)n))
            ok = 0;
        roots[slot] = (Pgno)sqlite3_column_int(stmt, 1);
        found[slot] = 1;
    }
    sqlite3_finalize(stmt);
    for (int i = 0; ok && i < p->npins; i++) ok = found[i] && roots[i] > 1;
    if (schema_cookie(c) != before) ok = 0;
    c->cookie = before;
    c->plan_state = PLAN_REJECTED;
    if (!ok) return before != 0;
    int role[C_COUNT] = {
        pin_index(p, p->row_table), pin_index(p, p->join_table),
        pin_index(p, p->likes_index), pin_index(p, p->newest_index),
    };
    for (int i = 0; i < C_COUNT; i++) {
        if (role[i] < 0) return 1;
        c->roots[i] = roots[role[i]];
    }
    c->plan_state = PLAN_READY;
    c->n_resolved++;
    return 1;
}

/* ---------- the plan interpreter ---------- */

/* Count entries of the likes index with lo <= post_id <= hi into counts[post_id - lo]. */
static int count_likes(Conn *c, i64 lo, i64 hi, unsigned *counts) {
    BtCursor *cur = c->cursor[C_LIKES];
    Mem key = {0};
    key.flags = MEM_Int;
    key.u.i = lo;
    UnpackedRecord probe = {0};
    probe.pKeyInfo = c->key[C_LIKES];
    probe.aMem = &key;
    probe.nField = 1;
    probe.default_rc = 1;
    int cmp, rc;
    if (sqlite3BtreeIndexMoveto(cur, &probe, &cmp) != SQLITE_OK) return 0;
    rc = cmp < 0 ? sqlite3BtreeNext(cur, 0) : SQLITE_OK;
    while (rc == SQLITE_OK && !sqlite3BtreeEof(cur)) {
        i64 id;
        if (!index_int(cur, 0, &id)) return 0;
        if (id > hi) break;
        if (id < lo) return 0;
        counts[id - lo]++;
        rc = sqlite3BtreeNext(cur, 0);
    }
    return rc == SQLITE_OK || rc == SQLITE_DONE;
}

/* Decode the first columns of the row under a table cursor, with its rowid. */
static int load_row(BtCursor *cursor, int columns, i64 *rowid, Field *fields) {
    u32 size;
    const u8 *record = table_row(cursor, &size, rowid);
    return record && decode_record(record, size, fields, columns);
}

/* Append one post object for a row already decoded from the row cursor. */
static int append_object(Conn *c, Out *o, i64 rowid, const Field *row, unsigned likes) {
    const ReadPlan *p = c->plan;
    Field joined[MAX_COLUMNS];
    i64 join_key, join_rowid;
    int cmp;
    if (!field_int(row[p->join_column], &join_key) ||
        sqlite3BtreeTableMoveto(c->cursor[C_JOIN], join_key, 0, &cmp) != SQLITE_OK || cmp ||
        !load_row(c->cursor[C_JOIN], c->join_columns, &join_rowid, joined))
        return 0;
    for (int i = 0; i < p->nfields; i++) {
        const JsonField *f = &p->fields[i];
        out_lit(o, &f->prefix);
        switch (f->source) {
        case FROM_ROWID: out_i64(o, rowid); break;
        case FROM_ROW_TEXT:
            if (!is_text(row[f->column])) return 0;
            out_json_string(o, row[f->column]);
            break;
        case FROM_JOINED_TEXT:
            if (!is_text(joined[f->column])) return 0;
            out_json_string(o, joined[f->column]);
            break;
        case FROM_LIKE_COUNT: out_i64(o, likes); break;
        }
    }
    out_lit(o, &p->object_end);
    return !o->failed;
}

static int feed_rows(Conn *c, Out *o) {
    const ReadPlan *p = c->plan;
    BtCursor *newest = c->cursor[C_NEWEST];
    i64 ids[MAX_FEED_ROWS];
    int n = 0, empty;
    if (sqlite3BtreeFirst(newest, &empty) != SQLITE_OK) return 0;
    while (!empty && n < p->feed_rows) {
        if (!index_int(newest, p->newest_index_id_column, &ids[n])) return 0;
        n++;
        int rc = sqlite3BtreeNext(newest, 0);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_OK) return 0;
    }
    unsigned counts[MAX_SPAN];
    unsigned *count_of[MAX_FEED_ROWS];
    unsigned single[MAX_FEED_ROWS] = {0};
    if (n) {
        i64 lo = ids[0], hi = ids[0];
        for (int i = 1; i < n; i++) {
            if (ids[i] < lo) lo = ids[i];
            if (ids[i] > hi) hi = ids[i];
        }
        if ((u64)(hi - lo) < (u64)p->narrow_span && p->narrow_span <= MAX_SPAN) {
            memset(counts, 0, (size_t)(hi - lo + 1) * sizeof counts[0]);
            if (!count_likes(c, lo, hi, counts)) return 0;
            for (int i = 0; i < n; i++) count_of[i] = &counts[ids[i] - lo];
        } else {
            for (int i = 0; i < n; i++) {
                if (!count_likes(c, ids[i], ids[i], &single[i])) return 0;
                count_of[i] = &single[i];
            }
        }
    }
    out_lit(o, &p->feed_open);
    BtCursor *rows = c->cursor[C_ROW];
    for (int i = 0; i < n; i++) {
        if (i) out_char(o, ',');
        Field row[MAX_COLUMNS];
        i64 rowid;
        int found = 0;
        if (i && ids[i] == ids[i - 1] - 1 && sqlite3BtreePrevious(rows, 0) == SQLITE_OK)
            found = load_row(rows, c->row_columns, &rowid, row) && rowid == ids[i];
        if (!found) {
            int cmp;
            if (sqlite3BtreeTableMoveto(rows, ids[i], 0, &cmp) != SQLITE_OK || cmp ||
                !load_row(rows, c->row_columns, &rowid, row) || rowid != ids[i])
                return 0;
        }
        if (!append_object(c, o, rowid, row, *count_of[i])) return 0;
    }
    out_lit(o, &p->feed_close);
    return !o->failed;
}

/* Returns 1 with a result in o, 2 when the post does not exist, 0 to fall back. */
static int one_row(Conn *c, i64 id, Out *o) {
    const ReadPlan *p = c->plan;
    int cmp;
    if (sqlite3BtreeTableMoveto(c->cursor[C_ROW], id, 0, &cmp) != SQLITE_OK) return 0;
    if (cmp) return 2;
    unsigned likes = 0;
    if (!count_likes(c, id, id, &likes)) return 0;
    Field row[MAX_COLUMNS];
    i64 rowid;
    if (!load_row(c->cursor[C_ROW], c->row_columns, &rowid, row)) return 0;
    out_lit(o, &p->one_open);
    if (!append_object(c, o, rowid, row, likes)) return 0;
    out_lit(o, &p->one_close);
    return !o->failed;
}

/* ---------- SQL ---------- */

static PyObject *raise_sqlite(Conn *c, int rc) {
    PyObject *type = (rc & 0xff) == SQLITE_CONSTRAINT ? IntegrityError : Error;
    PyErr_SetString(type, sqlite3_errmsg(c->db));
    return NULL;
}

static int conn_check(Conn *c) {
    if (!c->db) {
        PyErr_SetString(Error, "connection is closed");
        return 0;
    }
    return 1;
}

static PyObject *column_value(sqlite3_stmt *stmt, int i) {
    switch (sqlite3_column_type(stmt, i)) {
    case SQLITE_INTEGER: return PyLong_FromLongLong(sqlite3_column_int64(stmt, i));
    case SQLITE_FLOAT: return PyFloat_FromDouble(sqlite3_column_double(stmt, i));
    case SQLITE_TEXT:
        return PyBytes_FromStringAndSize((const char *)sqlite3_column_text(stmt, i),
                                         sqlite3_column_bytes(stmt, i));
    case SQLITE_BLOB:
        return PyBytes_FromStringAndSize(sqlite3_column_blob(stmt, i), sqlite3_column_bytes(stmt, i));
    default: Py_RETURN_NONE;
    }
}

static int bind_params(sqlite3_stmt *stmt, PyObject *params) {
    for (Py_ssize_t i = 0; i < PyTuple_GET_SIZE(params); i++) {
        PyObject *arg = PyTuple_GET_ITEM(params, i);
        int rc;
        if (arg == Py_None) {
            rc = sqlite3_bind_null(stmt, (int)i + 1);
        } else if (PyLong_Check(arg)) {
            long long v = PyLong_AsLongLong(arg);
            if (v == -1 && PyErr_Occurred()) return -1;
            rc = sqlite3_bind_int64(stmt, (int)i + 1, v);
        } else if (PyFloat_Check(arg)) {
            rc = sqlite3_bind_double(stmt, (int)i + 1, PyFloat_AS_DOUBLE(arg));
        } else if (PyUnicode_Check(arg)) {
            Py_ssize_t n;
            const char *text = PyUnicode_AsUTF8AndSize(arg, &n);
            if (!text) return -1;
            rc = sqlite3_bind_text64(stmt, (int)i + 1, text, (sqlite3_uint64)n, SQLITE_STATIC, SQLITE_UTF8);
        } else if (PyBytes_Check(arg)) {
            rc = sqlite3_bind_blob64(stmt, (int)i + 1, PyBytes_AS_STRING(arg),
                                     (sqlite3_uint64)PyBytes_GET_SIZE(arg), SQLITE_STATIC);
        } else {
            PyErr_Format(PyExc_TypeError, "cannot bind %.100s", Py_TYPE(arg)->tp_name);
            return -1;
        }
        if (rc != SQLITE_OK) return rc;
    }
    return 0;
}

static sqlite3_stmt *cached_statement(Conn *c, PyObject *sql) {
    for (int i = 0; i < CACHE_SLOTS; i++)
        if (c->cache_key[i] == sql ||
            (c->cache_key[i] && PyUnicode_Compare(c->cache_key[i], sql) == 0))
            return c->cache_stmt[i];
    Py_ssize_t n;
    const char *text = PyUnicode_AsUTF8AndSize(sql, &n);
    if (!text) return NULL;
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(c->db, text, (int)n, &stmt, NULL) != SQLITE_OK || !stmt) {
        if (!stmt && sqlite3_errcode(c->db) == SQLITE_OK) PyErr_SetString(Error, "empty statement");
        else raise_sqlite(c, sqlite3_errcode(c->db));
        return NULL;
    }
    int slot = c->cache_next++ % CACHE_SLOTS;
    if (c->cache_key[slot]) {
        sqlite3_finalize(c->cache_stmt[slot]);
        Py_DECREF(c->cache_key[slot]);
    }
    c->cache_key[slot] = Py_NewRef(sql);
    c->cache_stmt[slot] = stmt;
    return stmt;
}

/* Runs a prepared statement to completion. With rows != NULL, collects every row. */
static int run_statement(Conn *c, sqlite3_stmt *stmt, PyObject *rows) {
    int rc;
    for (;;) {
        Py_BEGIN_ALLOW_THREADS
        rc = sqlite3_step(stmt);
        Py_END_ALLOW_THREADS
        if (rc != SQLITE_ROW) break;
        if (!rows) continue;
        int n = sqlite3_column_count(stmt);
        PyObject *row = PyTuple_New(n);
        if (!row) return -1;
        for (int i = 0; i < n; i++) {
            PyObject *v = column_value(stmt, i);
            if (!v) {
                Py_DECREF(row);
                return -1;
            }
            PyTuple_SET_ITEM(row, i, v);
        }
        int bad = PyList_Append(rows, row);
        Py_DECREF(row);
        if (bad) return -1;
    }
    return rc == SQLITE_DONE ? 0 : rc;
}

static PyObject *Conn_execute(Conn *c, PyObject *args) {
    PyObject *sql, *params = NULL;
    if (!PyArg_ParseTuple(args, "U|O!", &sql, &PyTuple_Type, &params)) return NULL;
    PyMutex_Lock(&c->lock);
    PyObject *rows = NULL, *result = NULL;
    if (!conn_check(c)) goto done;
    sqlite3_stmt *stmt = cached_statement(c, sql);
    if (!stmt) goto done;
    rows = PyList_New(0);
    if (!rows) goto done;
    int rc = params ? bind_params(stmt, params) : 0;
    if (rc == 0) rc = run_statement(c, stmt, rows);
    if (rc > 0) raise_sqlite(c, rc);
    sqlite3_reset(stmt);
    sqlite3_clear_bindings(stmt);
    if (rc == 0) result = Py_NewRef(rows);
done:
    Py_XDECREF(rows);
    PyMutex_Unlock(&c->lock);
    return result;
}

static PyObject *Conn_executescript(Conn *c, PyObject *sql) {
    if (!PyUnicode_Check(sql)) return PyErr_Format(PyExc_TypeError, "script must be str");
    const char *text = PyUnicode_AsUTF8(sql);
    if (!text) return NULL;
    PyMutex_Lock(&c->lock);
    PyObject *result = NULL;
    if (conn_check(c)) {
        int rc;
        Py_BEGIN_ALLOW_THREADS
        rc = sqlite3_exec(c->db, text, NULL, NULL, NULL);
        Py_END_ALLOW_THREADS
        if (rc == SQLITE_OK) result = Py_NewRef(Py_None);
        else raise_sqlite(c, rc);
    }
    PyMutex_Unlock(&c->lock);
    return result;
}

/* BEGIN, COMMIT and ROLLBACK are prepared once and reused: parsing them again for every
   write batch is a measurable part of a small write. */
static int run_tx(Conn *c, int which) {
    static const char *const sql[TX_COUNT] = {"BEGIN", "COMMIT", "ROLLBACK"};
    sqlite3_stmt *stmt = c->tx_stmt[which];
    if (!stmt) {
        int rc = sqlite3_prepare_v2(c->db, sql[which], -1, &stmt, NULL);
        if (rc != SQLITE_OK) return rc;
        c->tx_stmt[which] = stmt;
    }
    int rc;
    Py_BEGIN_ALLOW_THREADS
    rc = sqlite3_step(stmt);
    sqlite3_reset(stmt);
    Py_END_ALLOW_THREADS
    return rc == SQLITE_DONE ? SQLITE_OK : rc;
}

static PyObject *Conn_enter(Conn *c, PyObject *unused) {
    PyMutex_Lock(&c->lock);
    int rc = conn_check(c) ? run_tx(c, TX_BEGIN) : -1;
    PyMutex_Unlock(&c->lock);
    if (rc == -1) return NULL;
    if (rc != SQLITE_OK) return raise_sqlite(c, rc);
    return Py_NewRef(c);
}

static PyObject *Conn_exit(Conn *c, PyObject *args) {
    PyObject *type, *value, *tb;
    if (!PyArg_ParseTuple(args, "OOO", &type, &value, &tb)) return NULL;
    PyMutex_Lock(&c->lock);
    PyObject *result = NULL;
    if (conn_check(c)) {
        if (sqlite3_get_autocommit(c->db)) {
            result = Py_NewRef(Py_False);
        } else if (type == Py_None) {
            int rc = run_tx(c, TX_COMMIT);
            if (rc == SQLITE_OK) result = Py_NewRef(Py_False);
            else {
                raise_sqlite(c, rc);
                run_tx(c, TX_ROLLBACK);
            }
        } else {
            run_tx(c, TX_ROLLBACK);
            result = Py_NewRef(Py_False);
        }
    }
    PyMutex_Unlock(&c->lock);
    return result;
}

static PyObject *Conn_changes(Conn *c, PyObject *unused) {
    PyMutex_Lock(&c->lock);
    long long n = c->db ? sqlite3_changes64(c->db) : 0;
    PyMutex_Unlock(&c->lock);
    return PyLong_FromLongLong(n);
}

static PyObject *Conn_in_transaction(Conn *c, void *unused) {
    PyMutex_Lock(&c->lock);
    int busy = c->db && !sqlite3_get_autocommit(c->db);
    PyMutex_Unlock(&c->lock);
    return PyBool_FromLong(busy);
}

static PyObject *Conn_stats(Conn *c, PyObject *unused) {
    PyMutex_Lock(&c->lock);
    PyObject *d = Py_BuildValue("{s:K,s:K,s:K,s:s}", "btree", c->n_btree, "fallback", c->n_fallback,
                                "plans_resolved", c->n_resolved, "plan",
                                c->plan_state == PLAN_READY ? "ready"
                                : c->plan_state == PLAN_REJECTED ? "rejected" : "unknown");
    PyMutex_Unlock(&c->lock);
    return d;
}

/* The reference query: also the fallback. Returns the first column of the first row as bytes. */
static PyObject *sql_one(Conn *c, sqlite3_stmt **cache, const char *sql, long long *param) {
    if (!*cache && sqlite3_prepare_v2(c->db, sql, -1, cache, NULL) != SQLITE_OK) {
        *cache = NULL;
        return raise_sqlite(c, sqlite3_errcode(c->db));
    }
    sqlite3_stmt *stmt = *cache;
    PyObject *result = NULL;
    if (param) sqlite3_bind_int64(stmt, 1, *param);
    int rc;
    Py_BEGIN_ALLOW_THREADS
    rc = sqlite3_step(stmt);
    Py_END_ALLOW_THREADS
    if (rc == SQLITE_ROW) result = column_value(stmt, 0);
    else if (rc == SQLITE_DONE) result = Py_NewRef(Py_None);
    else raise_sqlite(c, rc);
    if (result && rc == SQLITE_ROW) {
        int r2;
        Py_BEGIN_ALLOW_THREADS
        r2 = sqlite3_step(stmt);
        Py_END_ALLOW_THREADS
        if (r2 != SQLITE_DONE && r2 != SQLITE_ROW) {
            Py_CLEAR(result);
            raise_sqlite(c, r2);
        }
    }
    sqlite3_reset(stmt);
    return result;
}

static PyObject *finish_read(Conn *c, int status, Out *o, sqlite3_stmt **cache, const char *sql,
                             long long *param) {
    PyObject *result;
    if (status == 1) {
        c->n_btree++;
        result = PyBytes_FromStringAndSize(o->data, (Py_ssize_t)o->len);
    } else if (status == 2) {
        c->n_btree++;
        result = Py_NewRef(Py_None);
    } else {
        c->n_fallback++;
        result = sql_one(c, cache, sql, param);
    }
    out_free(o);
    return result;
}

static PyObject *Conn_feed(Conn *c, PyObject *unused) {
    PyMutex_Lock(&c->lock);
    PyObject *result = NULL;
    if (conn_check(c)) {
        Out o;
        out_init(&o);
        int owned, mask = (1 << C_COUNT) - 1, status = 0;
        if (read_begin(c, mask, &owned)) {
            status = feed_rows(c, &o);
            if (!read_end(c, mask, owned)) status = 0;
        }
        result = finish_read(c, status, &o, &c->feed_stmt, c->plan->feed_sql, NULL);
    }
    PyMutex_Unlock(&c->lock);
    return result;
}

static PyObject *Conn_post(Conn *c, PyObject *arg) {
    long long id = PyLong_AsLongLong(arg);
    if (id == -1 && PyErr_Occurred()) return NULL;
    PyMutex_Lock(&c->lock);
    PyObject *result = NULL;
    if (conn_check(c)) {
        Out o;
        out_init(&o);
        int owned, mask = (1 << C_ROW) | (1 << C_JOIN) | (1 << C_LIKES), status = 0;
        if (read_begin(c, mask, &owned)) {
            status = one_row(c, id, &o);
            if (!read_end(c, mask, owned)) status = 0;
        }
        result = finish_read(c, status, &o, &c->one_stmt, c->plan->one_sql, &id);
    }
    PyMutex_Unlock(&c->lock);
    return result;
}

/* ---------- connection object ---------- */

static void release(Conn *c) {
    for (int i = 0; i < CACHE_SLOTS; i++) {
        if (c->cache_key[i]) {
            sqlite3_finalize(c->cache_stmt[i]);
            Py_CLEAR(c->cache_key[i]);
        }
    }
    sqlite3_finalize(c->feed_stmt);
    sqlite3_finalize(c->one_stmt);
    c->feed_stmt = c->one_stmt = NULL;
    for (int i = 0; i < TX_COUNT; i++) {
        sqlite3_finalize(c->tx_stmt[i]);
        c->tx_stmt[i] = NULL;
    }
    for (int i = 0; i < C_COUNT; i++) {
        sqlite3_free(c->cursor[i]);
        if (c->key[i]) sqlite3KeyInfoUnref(c->key[i]);
        c->cursor[i] = NULL;
        c->key[i] = NULL;
    }
    if (c->db) sqlite3_close(c->db);
    c->db = NULL;
}

static PyObject *Conn_close(Conn *c, PyObject *unused) {
    PyMutex_Lock(&c->lock);
    release(c);
    PyMutex_Unlock(&c->lock);
    Py_RETURN_NONE;
}

static void Conn_dealloc(Conn *c) {
    PyTypeObject *tp = Py_TYPE(c);
    release(c);
    tp->tp_free((PyObject *)c);
    Py_DECREF(tp);
}

/* A Lit longer than LIT_MAX was cut short by the compiler (and warned about). */
static int plan_lits_fit(const ReadPlan *p) {
    const Lit *lits[] = {&p->object_end, &p->feed_open, &p->feed_close, &p->one_open, &p->one_close};
    for (size_t i = 0; i < sizeof lits / sizeof lits[0]; i++)
        if (lits[i]->len > LIT_MAX) return 0;
    for (int i = 0; i < p->nfields; i++)
        if (p->fields[i].prefix.len > LIT_MAX) return 0;
    return 1;
}

static int conn_setup(Conn *c) {
    const ReadPlan *p = c->plan;
    c->tree = sqlite3DbNameToBtree(c->db, "main");
    c->row_columns = plan_columns(p, FROM_ROWID, FROM_ROW_TEXT, p->join_column + 1);
    c->join_columns = plan_columns(p, FROM_JOINED_TEXT, FROM_JOINED_TEXT, 1);
    if (!c->tree || !plan_lits_fit(p) || c->row_columns > MAX_COLUMNS || c->join_columns > MAX_COLUMNS ||
        p->feed_rows > MAX_FEED_ROWS || p->newest_index_fields > MAX_COLUMNS)
        return 0;
    int fields[C_COUNT] = {0, 0, 1, p->newest_index_fields};
    for (int i = 0; i < C_COUNT; i++) {
        c->cursor[i] = sqlite3_malloc(sqlite3BtreeCursorSize());
        if (!c->cursor[i]) return 0;
        if (fields[i]) {
            KeyInfo *k = sqlite3KeyInfoAlloc(c->db, fields[i], 1);
            if (!k) return 0;
            for (int j = 0; j < k->nAllField; j++) k->aColl[j] = c->db->pDfltColl;
            if (i == C_NEWEST)
                for (int j = 0; j < fields[i]; j++) k->aSortFlags[j] = KEYINFO_ORDER_DESC;
            c->key[i] = k;
        }
    }
    return 1;
}

static PyObject *module_connect(PyObject *module, PyObject *args) {
    const char *path;
    if (!PyArg_ParseTuple(args, "s", &path)) return NULL;
    Conn *c = PyObject_New(Conn, ConnType);
    if (!c) return NULL;
    memset((char *)c + sizeof(PyObject), 0, sizeof(Conn) - sizeof(PyObject));
    c->plan = &CHALLENGE;
    int rc = sqlite3_open_v2(path, &c->db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL);
    if (rc != SQLITE_OK) {
        PyErr_Format(Error, "cannot open database: %s", c->db ? sqlite3_errmsg(c->db) : "out of memory");
        Py_DECREF(c);
        return NULL;
    }
    sqlite3_busy_timeout(c->db, 5000);
    if (!conn_setup(c)) {
        PyErr_SetString(Error, "cannot set up B-tree cursors");
        Py_DECREF(c);
        return NULL;
    }
    return (PyObject *)c;
}

static PyMethodDef Conn_methods[] = {
    {"execute", (PyCFunction)Conn_execute, METH_VARARGS, "execute(sql, params=()) -> list of row tuples; TEXT comes back as bytes"},
    {"executescript", (PyCFunction)Conn_executescript, METH_O, "run several statements, no results"},
    {"changes", (PyCFunction)Conn_changes, METH_NOARGS, "rows changed by the last INSERT, UPDATE or DELETE"},
    {"feed", (PyCFunction)Conn_feed, METH_NOARGS, "bytes of the FEED query result"},
    {"post", (PyCFunction)Conn_post, METH_O, "bytes of the ONE query result for an id, or None"},
    {"stats", (PyCFunction)Conn_stats, METH_NOARGS, "counters for tests and measurements"},
    {"close", (PyCFunction)Conn_close, METH_NOARGS, NULL},
    {"__enter__", (PyCFunction)Conn_enter, METH_NOARGS, "BEGIN"},
    {"__exit__", (PyCFunction)Conn_exit, METH_VARARGS, "COMMIT, or ROLLBACK when an exception is passing"},
    {NULL},
};

static PyGetSetDef Conn_getset[] = {
    {"in_transaction", (getter)Conn_in_transaction, NULL, NULL, NULL},
    {NULL},
};

static PyType_Slot Conn_slots[] = {
    {Py_tp_dealloc, Conn_dealloc},
    {Py_tp_methods, Conn_methods},
    {Py_tp_getset, Conn_getset},
    {0, NULL},
};

static PyType_Spec Conn_spec = {
    "btreedb.Connection", sizeof(Conn), 0, Py_TPFLAGS_DEFAULT | Py_TPFLAGS_IMMUTABLETYPE, Conn_slots,
};

static PyMethodDef module_methods[] = {
    {"connect", module_connect, METH_VARARGS, "connect(path) -> Connection"},
    {NULL},
};

static int module_exec(PyObject *m) {
    Error = PyErr_NewException("btreedb.Error", NULL, NULL);
    IntegrityError = PyErr_NewException("btreedb.IntegrityError", Error, NULL);
    ConnType = (PyTypeObject *)PyType_FromSpec(&Conn_spec);
    if (!Error || !IntegrityError || !ConnType) return -1;
    if (PyModule_AddObjectRef(m, "Error", Error) || PyModule_AddObjectRef(m, "IntegrityError", IntegrityError) ||
        PyModule_AddObjectRef(m, "Connection", (PyObject *)ConnType) ||
        PyModule_AddStringConstant(m, "sqlite_version", sqlite3_libversion()) ||
        PyModule_AddStringConstant(m, "feed_sql", CHALLENGE.feed_sql) ||
        PyModule_AddStringConstant(m, "one_sql", CHALLENGE.one_sql))
        return -1;
    return 0;
}

static PyModuleDef_Slot module_slots[] = {
    {Py_mod_exec, module_exec},
    {Py_mod_multiple_interpreters, Py_MOD_MULTIPLE_INTERPRETERS_NOT_SUPPORTED},
    {Py_mod_gil, Py_MOD_GIL_NOT_USED},
    {0, NULL},
};

static struct PyModuleDef module_def = {
    PyModuleDef_HEAD_INIT, "btreedb", NULL, 0, module_methods, module_slots, NULL, NULL, NULL,
};

PyMODINIT_FUNC PyInit_btreedb(void) { return PyModuleDef_Init(&module_def); }
