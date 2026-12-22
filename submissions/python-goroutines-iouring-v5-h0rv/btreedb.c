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
 * Instruction count work (see the README): output goes through inline appends of fixed size
 * pieces; index entries and table rows are read straight from the page instead of through the
 * cursor's cell cache; the likes walk reads a leaf page in one loop; row seeks use an
 * interpolation search inside each page; BEGIN and COMMIT are prepared once.
 *
 * This is the "strict" source. Every cursor position comes from a sqlite3Btree* function
 * (TableMoveto, IndexMoveto, First, Last, Next, Previous), and no SQLite structure is assigned to: not a
 * BtCursor, not a MemPage, not even the KeyInfo (it is used as sqlite3KeyInfoAlloc made it). The
 * only SQLite-typed memory this file fills in is the key record (Mem, UnpackedRecord) that it
 * owns and passes to sqlite3BtreeIndexMoveto. The feed's authors are
 * found with a few private functions that only read pages (getAndInitPage, releasePageNotNull,
 * findCell, findCellPastPtr, get4byte, sqlite3PagerRef). The check_strict_api.sh script fails the
 * build on any other private function in its deny list.
 *   default build: besides the calls, the entry under a positioned cursor is read straight from
 *     the cursor's page (BtCursor.pPage and .ix, MemPage.aData, .aCellIdx, .nCell, .maskPage,
 *     .maxLocal, .aDataEnd, .leaf, .childPtrSize; BtCursor.iPage, .aiIdx and .apPage for the test
 *     that the cursor is on the last leaf). These are reads only.
 *   -DBT_PURE: nothing of SQLite's structures is read at all. A payload comes from
 *     sqlite3BtreePayloadSize and sqlite3BtreePayloadFetch, a rowid from sqlite3BtreeIntegerKey.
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

static inline u32 serial_len(u32 type) {
    static const u8 fixed[12] = {0, 1, 2, 3, 4, 6, 8, 8, 0, 0, 0, 0};
    return type < 12 ? fixed[type] : (type - 12) >> 1;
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
        u32 length = serial_len((u32)type);
        if (length > (u64)(end - data)) return 0;
        fields[i] = (Field){(u32)type, data, length};
        data += length;
    }
    return 1;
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

#ifndef BT_PURE
/* Walking an index reads only a few bytes of each entry, so these helpers read the entry
   straight from the cursor's page instead of through sqlite3BtreePayloadFetch, which parses
   the cell for every step. They only read SQLite's structures; the cursor is moved by SQLite's
   own functions. */

/* Cell i of a page: the page's own layout (a big endian offset array), read without SQLite's
   macros. */
static inline const u8 *page_cell(const MemPage *page, u32 i) {
    const u8 *slot = page->aCellIdx + 2 * i;
    return page->aData + (page->maskPage & (u32)((slot[0] << 8) | slot[1]));
}

/* Payload of the entry under a valid index cursor, or NULL when it is not entirely on the
   page (overflow, or a size that is not a one or two byte varint). */
static inline const u8 *index_entry(MemPage *page, int ix, u32 *size) {
    const u8 *cell = page_cell(page, (u32)ix) + page->childPtrSize;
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
#endif

/* The integer in column col of an index entry. Entries whose header is short (one byte
   serial types, as in both indexes of the plan) are read without decoding the columns before
   col into Fields; anything else goes through decode_record. */
static inline int entry_int(const u8 *entry, u32 size, int col, i64 *value) {
    u32 header = entry[0];
    if (size >= 2 && header <= size && header < 128 && (u32)col + 1 < header) {
        static const u8 small[12] = {0, 1, 2, 3, 4, 6, 8, 8, 0, 0, 0, 0};
        static const u8 width[] = {0, 1, 2, 3, 4, 6, 8};
        u32 at = header;
        int i = 0;
        for (; i < col; i++) {
            u32 t = entry[1 + i];
            if (t >= 128 || t == 10 || t == 11) goto general;
            at += t < 12 ? small[t] : (t - 12) >> 1;
        }
        u32 t = entry[1 + col];
        if (t - 1u >= 6) goto general;
        if (width[t] > size - at || at > size) return 0;
        i64 v = (i8)entry[at];
        for (u32 k = 1; k < width[t]; k++) v = (i64)((u64)v << 8) | entry[at + k];
        *value = v;
        return 1;
    }
general:;
    Field f[MAX_COLUMNS];
    return col < MAX_COLUMNS && decode_record(entry, size, f, col + 1) && field_int(f[col], value);
}

#ifndef BT_PURE
static int index_int(MemPage *page, int ix, int col, i64 *value) {
    u32 size;
    const u8 *entry = index_entry(page, ix, &size);
    return entry && entry_int(entry, size, col, value);
}
#else
/* The payload under a valid cursor, from sqlite3BtreePayloadSize and sqlite3BtreePayloadFetch,
   or NULL when part of it lies on an overflow page. Valid until the cursor moves. */
static inline const u8 *cursor_payload(BtCursor *cur, u32 *size) {
    u32 total = sqlite3BtreePayloadSize(cur), local = 0;
    const u8 *p = sqlite3BtreePayloadFetch(cur, &local);
    if (!p || local != total) return NULL;
    *size = total;
    return p;
}
#endif

/* A varint without bounds checks: the caller has made sure 9 bytes can be read. */
static inline u64 varint9(const u8 **pp) {
    const u8 *p = *pp;
    u64 v = 0;
    for (int i = 0; i < 8; i++) {
        u8 b = *p++;
        v = (v << 7) | (b & 127);
        if (b < 128) {
            *pp = p;
            return v;
        }
    }
    *pp = p + 1;
    return (v << 8) | *p;
}

#ifndef BT_PURE
/* Cell ix of a table leaf: its rowid and payload, read straight from the page. NULL when the payload is not entirely on the page. */
static inline const u8 *table_row(MemPage *page, int ix, u32 *size, i64 *rowid) {
    const u8 *cell = page_cell(page, (u32)ix), *end = page->aDataEnd;
    u64 n, key;
    if (!page->leaf || !get_varint(&cell, end, &n) || !get_varint(&cell, end, &key)) return NULL;
    if (n > page->maxLocal || n > (size_t)(end - cell)) return NULL;
    *size = (u32)n;
    *rowid = (i64)key;
    return cell;
}
#endif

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

static int db_is_utf8(sqlite3 *db) {
    sqlite3_stmt *stmt = NULL;
    int ok = 0;
    if (sqlite3_prepare_v2(db, "PRAGMA encoding", -1, &stmt, NULL) != SQLITE_OK) return 0;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *text = (const char *)sqlite3_column_text(stmt, 0);
        ok = text && strcmp(text, "UTF-8") == 0;
    }
    sqlite3_finalize(stmt);
    return ok;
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
    int ok = before != 0 && p->npins <= 16 && db_is_utf8(c->db);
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

enum { RUN_DONE, RUN_MORE, RUN_FAIL };

#ifndef BT_PURE
/* True when the cursor is on the last leaf of its b-tree, so that no entry follows the
   leaf's last cell: on every level above, the cursor's path takes the right-most child. */
static int rightmost_leaf(const BtCursor *cur) {
    for (int level = 0; level < cur->iPage; level++)
        if (cur->aiIdx[level] != cur->apPage[level]->nCell) return 0;
    return 1;
}

/* count_likes for the entries of the leaf page under the cursor, from the cursor on. The
   page fields are read once instead of once per entry. The cursor is not moved. On RUN_MORE
   every cell from the cursor on has been counted and *left is how many there were. */
static int count_run(BtCursor *cur, i64 lo, i64 hi, unsigned *counts, u32 *left) {
    MemPage *page = cur->pPage;
    const u32 ncell = page->nCell, max_local = page->maxLocal;
    const u8 *const data = page->aData, *const cells = page->aCellIdx, *const data_end = page->aDataEnd;
    const u32 mask = page->maskPage;
    for (u32 ix = cur->ix; ix < ncell; ix++) {
        const u8 *slot = cells + 2 * ix;
        const u8 *cell = data + (mask & (u32)((slot[0] << 8) | slot[1]));
        u32 size = cell[0];
        if (size >= 128) return RUN_FAIL;
        cell++;
        i64 id;
        if (size > max_local || size > (size_t)(data_end - cell) || !entry_int(cell, size, 0, &id))
            return RUN_FAIL;
        if (id > hi) return RUN_DONE;
        if (id < lo) return RUN_FAIL;
        counts[id - lo]++;
    }
    *left = ncell - cur->ix;
    return RUN_MORE;
}
#endif

/* Count entries of the likes index with lo <= post_id <= hi into counts[post_id - lo]. With
   near_end set, the cursor first goes to the last entry: SQLite then starts the search on that
   page when the key is on it, which skips the walk from the root. New posts have the highest
   ids, so this is the usual case for the feed. It costs one more descent when the key is not
   on the last page, so it is not used for many scattered ids. */
static int count_likes(Conn *c, i64 lo, i64 hi, unsigned *counts, int near_end) {
    BtCursor *cur = c->cursor[C_LIKES];
    Mem key = {0};
    key.flags = MEM_Int;
    key.u.i = lo;
    UnpackedRecord probe = {0};
    probe.pKeyInfo = c->key[C_LIKES];
    probe.aMem = &key;
    probe.nField = 1;
    probe.default_rc = 1;
    int cmp, rc, empty;
    if (near_end && sqlite3BtreeLast(cur, &empty) != SQLITE_OK) return 0;
    if (sqlite3BtreeIndexMoveto(cur, &probe, &cmp) != SQLITE_OK) return 0;
    rc = cmp < 0 ? sqlite3BtreeNext(cur, 0) : SQLITE_OK;
#ifdef BT_PURE
    while (rc == SQLITE_OK && !sqlite3BtreeEof(cur)) {
        u32 size;
        i64 id;
        const u8 *entry = cursor_payload(cur, &size);
        if (!entry || !entry_int(entry, size, 0, &id)) return 0;
        if (id > hi) break;
        if (id < lo) return 0;
        counts[id - lo]++;
        rc = sqlite3BtreeNext(cur, 0);
    }
#else
    while (rc == SQLITE_OK && !sqlite3BtreeEof(cur)) {
        if (cur->pPage->leaf) {
            u32 left;
            int run = count_run(cur, lo, hi, counts, &left);
            if (run == RUN_DONE) break;
            if (run == RUN_FAIL) return 0;
            if (rightmost_leaf(cur)) return 1;
            for (rc = SQLITE_OK; rc == SQLITE_OK && left > 1; left--) rc = sqlite3BtreeNext(cur, 0);
            if (rc != SQLITE_OK) return 0;
        } else {
            i64 id;
            if (!index_int(cur->pPage, cur->ix, 0, &id)) return 0;
            if (id > hi) break;
            if (id < lo) return 0;
            counts[id - lo]++;
        }
        rc = sqlite3BtreeNext(cur, 0);
    }
#endif
    return rc == SQLITE_OK || rc == SQLITE_DONE;
}

/* Decode the first columns of the row under a table cursor that TableMoveto or Previous has
   just positioned on a row, with its rowid. */
static int load_row(BtCursor *cursor, int columns, i64 *rowid, Field *fields) {
    u32 size;
#ifdef BT_PURE
    const u8 *record = cursor_payload(cursor, &size);
    if (record) *rowid = sqlite3BtreeIntegerKey(cursor);
#else
    const u8 *record = table_row(cursor->pPage, cursor->ix, &size, rowid);
#endif
    return record && decode_record(record, size, fields, columns);
}

/* Move a table cursor onto the row with this rowid: 1 found, 0 no such row, -1 error.
   bias is sqlite3BtreeTableMoveto's biasRight. */
static int seek_row(BtCursor *cursor, i64 rowid, int bias) {
    int cmp;
    if (sqlite3BtreeTableMoveto(cursor, rowid, bias, &cmp) != SQLITE_OK) return -1;
    return cmp == 0;
}

#ifndef BT_PURE
/* ---------- finding many rows at once ---------- */

/* Where find_rows found each key. The leaves stay held until release_rows, so bytes read
   from them stay valid. */
typedef struct {
    MemPage *held[MAX_FEED_ROWS];
    int nheld;
    MemPage *page[MAX_FEED_ROWS];
    int ix[MAX_FEED_ROWS];
} Found;

static void release_pages(MemPage **pages, int n) {
    for (int i = 0; i < n; i++) releasePageNotNull(pages[i]);
}

/* The rowid of a cell on a table page. SQLite keeps enough bytes after a page for a varint
   that starts on it. */
static inline i64 page_key(MemPage *page, int ix) {
    const u8 *cell = findCellPastPtr(page, ix);
    if (page->leaf)
        while (*cell++ & 0x80)
            if (cell >= page->aDataEnd) return INT64_MAX;
    return (i64)varint9(&cell);
}

/* The first cell whose rowid is not below key, or nCell. Rowids are dense, so the search
   starts where a line through the page's first and last rowid puts the key. */
static int first_at_least(MemPage *page, i64 key, i64 first, i64 last, double cells_per_key) {
    if (key <= first) return 0;
    if (key > last) return page->nCell;
    int lo = 1, hi = page->nCell - 1;
    int at = (int)((double)((u64)key - (u64)first) * cells_per_key);
    for (int probe = 0; lo < hi; probe++) {
        if (at < lo) at = lo;
        if (at >= hi) at = hi - 1;
        if (page_key(page, at) >= key) hi = at;
        else lo = at + 1;
        at = probe >= 2 ? lo + (hi - lo) / 2 : hi == at ? at - 1 : at + 1;
    }
    return lo;
}

static inline double slope(MemPage *page, i64 first, i64 last) {
    return last > first ? (page->nCell - 1) / (double)((u64)last - (u64)first) : 0;
}

/* Find n rows of one table by rowid, level by level, so that a page several keys share is
   fetched once. It makes the pager calls sqlite3BtreeTableMoveto makes and only reads pages.
   Returns 0 with nothing held when the table cannot be read this way. The method is from
   c-iouring-pavlyhalim #245 and c-iouring-jowinjestine #486. */
static int find_rows(Conn *c, int table, const i64 *keys, int n, Found *hit) {
    BtShared *shared = c->cursor[table]->pBt;
    Pgno next[MAX_FEED_ROWS];
    /* The parent's key before each key's page. Every rowid on the page is larger. */
    i64 below[MAX_FEED_ROWS];
    u8 bounded[MAX_FEED_ROWS] = {0};
    for (int i = 0; i < n; i++) next[i] = c->roots[table];
    for (int depth = 0; depth < BTCURSOR_MAX_DEPTH; depth++) {
        MemPage *pages[MAX_FEED_ROWS];
        Pgno numbers[MAX_FEED_ROWS];
        u8 of[MAX_FEED_ROWS];
        int count = 0, leaves = 0;
        for (int i = 0; i < n; i++) {
            int k = 0;
            while (k < count && numbers[k] != next[i]) k++;
            if (k == count) {
                MemPage *page = NULL;
                if (getAndInitPage(shared, next[i], &page, PAGER_GET_READONLY) != SQLITE_OK) {
                    release_pages(pages, count);
                    return 0;
                }
                numbers[count] = next[i];
                pages[count++] = page;
                leaves += page->leaf;
                if (!page->intKey || !page->nCell || page->nOverflow) {
                    release_pages(pages, count);
                    return 0;
                }
            }
            of[i] = (u8)k;
        }
        if (leaves == count) {
            for (int i = 0; i < n; i++) {
                MemPage *page = pages[of[i]];
                /* Without a gap in the rowids the row is in this cell. Its rowid proves it. */
                u64 guess = bounded[i] ? (u64)keys[i] - (u64)below[i] - 1 : page->nCell;
                int ix = (int)guess;
                if (guess >= page->nCell || page_key(page, ix) != keys[i]) {
                    i64 first = page_key(page, 0), last = page_key(page, page->nCell - 1);
                    ix = first_at_least(page, keys[i], first, last, slope(page, first, last));
                    if (ix >= page->nCell || page_key(page, ix) != keys[i]) page = NULL;
                }
                hit->page[i] = page;
                hit->ix[i] = ix;
            }
            memcpy(hit->held, pages, (size_t)count * sizeof *pages);
            hit->nheld = count;
            return 1;
        }
        i64 first[MAX_FEED_ROWS], last[MAX_FEED_ROWS];
        double cells_per_key[MAX_FEED_ROWS];
        for (int k = 0; !leaves && k < count; k++) {
            first[k] = page_key(pages[k], 0);
            last[k] = page_key(pages[k], pages[k]->nCell - 1);
            cells_per_key[k] = slope(pages[k], first[k], last[k]);
        }
        for (int i = 0; !leaves && i < n; i++) {
            int k = of[i];
            MemPage *page = pages[k];
            int ix = first_at_least(page, keys[i], first[k], last[k], cells_per_key[k]);
            next[i] = get4byte(ix < page->nCell ? findCell(page, ix) : page->aData + page->hdrOffset + 8);
            if (ix > 0) {
                below[i] = page_key(page, ix - 1);
                bounded[i] = 1;
            }
        }
        release_pages(pages, count);
        if (leaves) return 0;
    }
    return 0;
}
#endif

static int write_object(Conn *c, Out *o, i64 rowid, const Field *row, const Field *joined, unsigned likes) {
    const ReadPlan *p = c->plan;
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

/* Append one post object for a row already decoded from the row cursor. The author is found
   with the join cursor; the row cursor is not touched, so row's bytes stay valid. */
static int append_object(Conn *c, Out *o, i64 rowid, const Field *row, unsigned likes) {
    Field joined[MAX_COLUMNS];
    i64 join_key, join_rowid;
    BtCursor *join = c->cursor[C_JOIN];
    return field_int(row[c->plan->join_column], &join_key) && seek_row(join, join_key, 0) == 1 &&
           load_row(join, c->join_columns, &join_rowid, joined) &&
           write_object(c, o, rowid, row, joined, likes);
}

static int feed_rows(Conn *c, Out *o) {
    const ReadPlan *p = c->plan;
    BtCursor *newest = c->cursor[C_NEWEST];
    i64 ids[MAX_FEED_ROWS];
    int n = 0, empty;
    if (sqlite3BtreeFirst(newest, &empty) != SQLITE_OK) return 0;
#ifdef BT_PURE
    while (!empty && n < p->feed_rows) {
        u32 size;
        const u8 *entry = cursor_payload(newest, &size);
        if (!entry || !entry_int(entry, size, p->newest_index_id_column, &ids[n])) return 0;
        if (++n >= p->feed_rows) break;
        int rc = sqlite3BtreeNext(newest, 0);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_OK) return 0;
    }
#else
    while (!empty && n < p->feed_rows) {
        MemPage *page = newest->pPage;
        int batch = 1, rc = SQLITE_OK;
        if (page->leaf) {
            batch = page->nCell - newest->ix;
            if (batch > p->feed_rows - n) batch = p->feed_rows - n;
        }
        for (int k = 0; k < batch; k++)
            if (!index_int(page, newest->ix + k, p->newest_index_id_column, &ids[n + k])) return 0;
        n += batch;
        if (n >= p->feed_rows) break;
        for (int k = 0; k < batch && rc == SQLITE_OK; k++) rc = sqlite3BtreeNext(newest, 0);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_OK) return 0;
    }
#endif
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
            if (!count_likes(c, lo, hi, counts, 1)) return 0;
            for (int i = 0; i < n; i++) count_of[i] = &counts[ids[i] - lo];
        } else {
            for (int i = 0; i < n; i++) {
                if (!count_likes(c, ids[i], ids[i], &single[i], 0)) return 0;
                count_of[i] = &single[i];
            }
        }
    }
    out_lit(o, &p->feed_open);
    BtCursor *rows = c->cursor[C_ROW];
#ifdef BT_PURE
    for (int i = 0; i < n; i++) {
        if (i) out_char(o, ',');
        Field row[MAX_COLUMNS];
        i64 rowid;
        int ok = 0;
        if (i && ids[i - 1] > INT64_MIN && ids[i] == ids[i - 1] - 1 &&
            sqlite3BtreePrevious(rows, 0) == SQLITE_OK)
            ok = load_row(rows, c->row_columns, &rowid, row) && rowid == ids[i];
        if (!ok && (seek_row(rows, ids[i], 1) != 1 ||
                    !load_row(rows, c->row_columns, &rowid, row) || rowid != ids[i])) return 0;
        if (!append_object(c, o, rowid, row, *count_of[i])) return 0;
    }
#else
    Field row[MAX_FEED_ROWS][MAX_COLUMNS], author[MAX_COLUMNS];
    i64 authors[MAX_FEED_ROWS];
    MemPage *posts[MAX_FEED_ROWS];
    int nposts = 0, page_ix = 0, ok = 1;
    for (int i = 0; ok && i < n; i++) {
        u32 size;
        i64 rowid;
        const u8 *record = NULL;
        /* Try the cell before the last one, but trust only the exact id from the ordering
           index. A gap in the ids is fine; a page boundary or different ordering needs a
           fresh seek. */
        if (page_ix > 0 && ids[i] < ids[i - 1]) {
            record = table_row(rows->pPage, --page_ix, &size, &rowid);
            if (record && rowid != ids[i]) record = NULL;
        }
        if (!record && seek_row(rows, ids[i], 1) == 1) {
            page_ix = rows->ix;
            record = table_row(rows->pPage, page_ix, &size, &rowid);
            /* The cursor lets go of this leaf when it moves on, and row points into it. */
            sqlite3PagerRef(rows->pPage->pDbPage);
            posts[nposts++] = rows->pPage;
        }
        ok = record && rowid == ids[i] && decode_record(record, size, row[i], c->row_columns) &&
             field_int(row[i][p->join_column], &authors[i]);
    }
    Found users;
    if (ok && n && (ok = find_rows(c, C_JOIN, authors, n, &users))) {
        for (int i = 0; ok && i < n; i++) {
            u32 size;
            i64 rowid;
            const u8 *record = users.page[i] ? table_row(users.page[i], users.ix[i], &size, &rowid) : NULL;
            if (i) out_char(o, ',');
            ok = record && decode_record(record, size, author, c->join_columns) &&
                 write_object(c, o, ids[i], row[i], author, *count_of[i]);
        }
        release_pages(users.held, users.nheld);
    }
    release_pages(posts, nposts);
    if (!ok) return 0;
#endif
    out_lit(o, &p->feed_close);
    return !o->failed;
}

/* Returns 1 with a result in o, 2 when the post does not exist, 0 to fall back. */
static int one_row(Conn *c, i64 id, Out *o) {
    const ReadPlan *p = c->plan;
    BtCursor *rows = c->cursor[C_ROW];
    int found = seek_row(rows, id, 1);
    if (found <= 0) return found == 0 ? 2 : 0;
    unsigned likes = 0;
    Field row[MAX_COLUMNS];
    i64 rowid;
    if (!count_likes(c, id, id, &likes, 1) || !load_row(rows, c->row_columns, &rowid, row)) return 0;
    out_lit(o, &p->one_open);
    int ok = append_object(c, o, rowid, row, likes);
    out_lit(o, &p->one_close);
    return ok && !o->failed;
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
            /* Used as allocated (collation NULL, sort flags 0): the only key ever compared is an
               integer, and the newest index is only walked with First and Next. */
            KeyInfo *k = sqlite3KeyInfoAlloc(c->db, fields[i], 1);
            if (!k) return 0;
            c->key[i] = k;
        }
    }
    return 1;
}

static PyObject *module_connect(PyObject *module, PyObject *args) {
    const char *path, *vfs = NULL;
    if (!PyArg_ParseTuple(args, "s|z", &path, &vfs)) return NULL;
    Conn *c = PyObject_New(Conn, ConnType);
    if (!c) return NULL;
    memset((char *)c + sizeof(PyObject), 0, sizeof(Conn) - sizeof(PyObject));
    c->plan = &CHALLENGE;
    int rc = sqlite3_open_v2(path, &c->db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, vfs);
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
