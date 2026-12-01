#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include "sqlite3.c"

#define READER_CAPSULE "challenge.btree"
#define CURSORS 4
#define FEED_COUNT 20
#define SQL_CACHE 16

enum { POSTS, USERS, LIKES, RECENT };

#define NEED_POSTS  (1 << POSTS)
#define NEED_USERS  (1 << USERS)
#define NEED_LIKES  (1 << LIKES)
#define NEED_RECENT (1 << RECENT)

typedef struct {
    sqlite3 *db;
    Btree *tree;
    BtCursor *cursor[CURSORS];
    KeyInfo *key[CURSORS];
    int root[CURSORS];
    sqlite3_stmt *statements[SQL_CACHE];
} Reader;

typedef struct {
    u64 type;
    const u8 *data;
    u32 length;
} Field;

typedef struct {
    char *data;     /* sqlite3_malloc'd; NULL for empty result */
    int length;
    int valid;      /* 1 = result present (may be empty), 0 = error/missing */
} RawResult;

static void free_reader(Reader *reader) {
    for (int i = 0; i < SQL_CACHE; i++) sqlite3_finalize(reader->statements[i]);
    for (int i = 0; i < CURSORS; i++) {
        if (reader->key[i]) sqlite3KeyInfoUnref(reader->key[i]);
        sqlite3_free(reader->cursor[i]);
    }
    sqlite3_close(reader->db);
    sqlite3_free(reader);
}

static void destroy_reader(PyObject *capsule) {
    free_reader(PyCapsule_GetPointer(capsule, READER_CAPSULE));
}

static PyObject *open_reader(PyObject *self, PyObject *path) {
    const char *filename = PyUnicode_AsUTF8(path);
    if (!filename) return NULL;
    Reader *reader = sqlite3_malloc64(sizeof(*reader));
    if (!reader) return PyErr_NoMemory();
    memset(reader, 0, sizeof(*reader));
    sqlite3_stmt *lookup = NULL;
    int rc = sqlite3_open_v2(filename, &reader->db, SQLITE_OPEN_READWRITE, NULL);
    if (rc != SQLITE_OK) goto fail;
    rc = sqlite3_exec(reader->db, "PRAGMA mmap_size=268435456; PRAGMA cache_size=-16384",
                      NULL, NULL, NULL);
    if (rc != SQLITE_OK) goto fail;
    rc = sqlite3_prepare_v2(reader->db,
        "SELECT rootpage FROM sqlite_schema WHERE name=? AND rootpage>0", -1, &lookup, NULL);
    if (rc != SQLITE_OK) goto fail;

    const char *names[] = {"posts", "users", "likes_post_id_idx", "posts_created_at_id_idx"};
    for (int i = 0; i < CURSORS; i++) {
        sqlite3_bind_text(lookup, 1, names[i], -1, SQLITE_STATIC);
        if (sqlite3_step(lookup) != SQLITE_ROW) goto fail;
        reader->root[i] = sqlite3_column_int(lookup, 0);
        sqlite3_reset(lookup);
        reader->cursor[i] = sqlite3_malloc(sqlite3BtreeCursorSize());
        if (!reader->cursor[i]) goto fail;
    }
    if (ENC(reader->db) != SQLITE_UTF8) goto fail;

    reader->tree = sqlite3DbNameToBtree(reader->db, "main");
    reader->key[LIKES] = sqlite3KeyInfoAlloc(reader->db, 1, 1);
    reader->key[RECENT] = sqlite3KeyInfoAlloc(reader->db, 2, 1);
    if (!reader->tree || !reader->key[LIKES] || !reader->key[RECENT]) goto fail;
    for (int i = LIKES; i <= RECENT; i++) {
        KeyInfo *key = reader->key[i];
        for (int j = 0; j < key->nAllField; j++) key->aColl[j] = reader->db->pDfltColl;
        if (i == RECENT) key->aSortFlags[0] = key->aSortFlags[1] = KEYINFO_ORDER_DESC;
    }
    sqlite3_finalize(lookup);
    PyObject *capsule = PyCapsule_New(reader, READER_CAPSULE, destroy_reader);
    if (!capsule) free_reader(reader);
    return capsule;

fail:
    sqlite3_finalize(lookup);
    free_reader(reader);
    PyErr_SetString(PyExc_RuntimeError, "Could not initialize SQLite B-tree reader");
    return NULL;
}

static PyObject *parse_positive_id(PyObject *self, PyObject *value) {
    if (!PyUnicode_Check(value)) Py_RETURN_NONE;
    Py_ssize_t length;
    const char *text = PyUnicode_AsUTF8AndSize(value, &length);
    if (!text) return NULL;
    if (!length) Py_RETURN_NONE;
    u64 number = 0;
    int nonzero = 0;
    for (Py_ssize_t i = 0; i < length; i++) {
        unsigned char digit = (unsigned char)text[i];
        if (digit < '0' || digit > '9') Py_RETURN_NONE;
        digit -= '0';
        if (!nonzero && digit == 0) continue;
        nonzero = 1;
        if (number > ((u64)INT64_MAX - digit) / 10) Py_RETURN_NONE;
        number = number * 10 + digit;
    }
    if (!nonzero) Py_RETURN_NONE;
    return PyLong_FromUnsignedLongLong(number);
}

static PyObject *execute_statement(Reader *reader, const char *sql, PyObject *params) {
    sqlite3_stmt *stmt = NULL;
    int slot = 0;
    while (slot < SQL_CACHE && reader->statements[slot]) {
        if (strcmp(sql, sqlite3_sql(reader->statements[slot])) == 0) {
            stmt = reader->statements[slot];
            break;
        }
        slot++;
    }
    if (!stmt) {
        if (sqlite3_prepare_v2(reader->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
            PyErr_SetString(PyExc_RuntimeError, sqlite3_errmsg(reader->db));
            return NULL;
        }
        if (slot < SQL_CACHE) reader->statements[slot] = stmt;
    }

    PyObject *rows = PyList_New(0);
    PyObject *result = NULL;
    if (!rows) goto cleanup;
    for (Py_ssize_t i = 0; i < PyTuple_GET_SIZE(params); i++) {
        PyObject *arg = PyTuple_GET_ITEM(params, i);
        int rc;
        if (PyLong_Check(arg)) {
            long long value = PyLong_AsLongLong(arg);
            if (PyErr_Occurred()) goto cleanup;
            rc = sqlite3_bind_int64(stmt, i + 1, value);
        } else {
            Py_ssize_t length;
            const char *text = PyUnicode_AsUTF8AndSize(arg, &length);
            if (!text) goto cleanup;
            rc = sqlite3_bind_text64(stmt, i + 1, text, length, SQLITE_STATIC, SQLITE_UTF8);
        }
        if (rc != SQLITE_OK) goto sql_error;
    }

    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        int columns = sqlite3_column_count(stmt);
        PyObject *row = PyTuple_New(columns);
        if (!row) goto cleanup;
        for (int i = 0; i < columns; i++) {
            PyObject *value;
            switch (sqlite3_column_type(stmt, i)) {
                case SQLITE_INTEGER:
                    value = PyLong_FromLongLong(sqlite3_column_int64(stmt, i)); break;
                case SQLITE_TEXT:
                    value = PyUnicode_FromStringAndSize((const char *)sqlite3_column_text(stmt, i),
                                                       sqlite3_column_bytes(stmt, i)); break;
                case SQLITE_BLOB:
                    value = PyBytes_FromStringAndSize(sqlite3_column_blob(stmt, i),
                                                     sqlite3_column_bytes(stmt, i)); break;
                default:
                    value = Py_NewRef(Py_None); break;
            }
            if (!value) {
                Py_DECREF(row);
                goto cleanup;
            }
            PyTuple_SET_ITEM(row, i, value);
        }
        int appended = PyList_Append(rows, row);
        Py_DECREF(row);
        if (appended < 0) goto cleanup;
    }
    if (rc != SQLITE_DONE) goto sql_error;
    result = Py_BuildValue("OL", rows, (long long)sqlite3_changes64(reader->db));
    goto cleanup;

sql_error:
    PyErr_SetString(PyExc_RuntimeError, sqlite3_errmsg(reader->db));
cleanup:
    Py_XDECREF(rows);
    sqlite3_reset(stmt);
    sqlite3_clear_bindings(stmt);
    if (slot == SQL_CACHE) sqlite3_finalize(stmt);
    return result;
}

static PyObject *execute_sql(PyObject *self, PyObject *args) {
    PyObject *capsule, *params;
    const char *sql;
    if (!PyArg_ParseTuple(args, "OsO!", &capsule, &sql, &PyTuple_Type, &params)) return NULL;
    Reader *reader = PyCapsule_GetPointer(capsule, READER_CAPSULE);
    if (!reader) return NULL;
    return execute_statement(reader, sql, params);
}

static int varint(const u8 **p, const u8 *end, u64 *value) {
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

static int record(BtCursor *cursor, Field *fields, int count) {
    u32 size_on_disk = sqlite3BtreePayloadSize(cursor);
    u32 available;
    const u8 *start = sqlite3BtreePayloadFetch(cursor, &available);
    if (!start || available != size_on_disk) return 0;
    const u8 *header = start;
    const u8 *end = start + available;
    u64 size;
    if (!varint(&header, end, &size) || size > available || size < (u64)(header - start))
        return 0;
    const u8 *data = start + size;
    const u8 *header_end = data;
    for (int i = 0; i < count; i++) {
        u64 type;
        if (!varint(&header, header_end, &type) || type > UINT32_MAX) return 0;
        u32 length = sqlite3VdbeSerialTypeLen((u32)type);
        if (length > (u64)(end - data)) return 0;
        fields[i] = (Field){type, data, length};
        data += length;
    }
    return 1;
}

static int positive_integer(Field field, i64 *out) {
    if (field.type == 9) {
        *out = 1;
        return 1;
    }
    if (field.type < 1 || field.type > 6 || (field.data[0] & 128)) return 0;
    u64 value = 0;
    for (u32 i = 0; i < field.length; i++) value = (value << 8) | field.data[i];
    *out = (i64)value;
    return value != 0;
}

static int append_text(sqlite3_str *out, Field field) {
    if (field.type < 13 || !(field.type & 1)) return 0;
    sqlite3_str_appendchar(out, 1, '"');
    const u8 *start = field.data;
    for (u32 i = 0; i < field.length; i++) {
        u8 ch = field.data[i];
        if (ch >= 32 && ch != '"' && ch != '\\') continue;
        const u8 *here = field.data + i;
        sqlite3_str_append(out, (const char *)start, (int)(here - start));
        switch (ch) {
            case '"': sqlite3_str_appendall(out, "\\\""); break;
            case '\\': sqlite3_str_appendall(out, "\\\\"); break;
            case '\b': sqlite3_str_appendall(out, "\\b"); break;
            case '\f': sqlite3_str_appendall(out, "\\f"); break;
            case '\n': sqlite3_str_appendall(out, "\\n"); break;
            case '\r': sqlite3_str_appendall(out, "\\r"); break;
            case '\t': sqlite3_str_appendall(out, "\\t"); break;
            default: sqlite3_str_appendf(out, "\\u%04x", (unsigned)ch); break;
        }
        start = here + 1;
    }
    sqlite3_str_append(out, (const char *)start, (int)(field.data + field.length - start));
    sqlite3_str_appendchar(out, 1, '"');
    return 1;
}

static int append_post(Reader *reader, sqlite3_str *out, i64 id, unsigned count,
                       int positioned) {
    int comparison;
    Field post[4], user[2];
    i64 author;
    BtCursor *posts = reader->cursor[POSTS], *users = reader->cursor[USERS];
    if ((!positioned && (sqlite3BtreeTableMoveto(posts, id, 0, &comparison) || comparison)) ||
        !record(posts, post, 4) || post[0].type != 0 ||
        !positive_integer(post[1], &author) ||
        sqlite3BtreeTableMoveto(users, author, 0, &comparison) || comparison ||
        !record(users, user, 2) || user[0].type != 0)
        return 0;

    sqlite3_str_appendf(out, "{\"id\":%lld,\"body\":", id);
    if (!append_text(out, post[2])) return 0;
    sqlite3_str_appendall(out, ",\"created_at\":");
    if (!append_text(out, post[3])) return 0;
    sqlite3_str_appendall(out, ",\"author\":");
    if (!append_text(out, user[1])) return 0;
    sqlite3_str_appendf(out, ",\"like_count\":%u}", count);
    return 1;
}

static int count_likes(Reader *reader, i64 first, i64 last, unsigned *counts) {
    BtCursor *cursor = reader->cursor[LIKES];
    Mem key = {0};
    key.flags = MEM_Int;
    key.u.i = first;
    UnpackedRecord input = {0};
    input.pKeyInfo = reader->key[LIKES];
    input.aMem = &key;
    input.nField = 1;
    input.default_rc = 1;
    int comparison;
    if (sqlite3BtreeIndexMoveto(cursor, &input, &comparison)) return 0;
    int rc = comparison < 0 ? sqlite3BtreeNext(cursor, 0) : SQLITE_OK;
    while (rc == SQLITE_OK && !sqlite3BtreeEof(cursor)) {
        Field field;
        i64 id;
        if (!record(cursor, &field, 1) || !positive_integer(field, &id) || id < first)
            return 0;
        if (id > last) break;
        counts[id - first]++;
        rc = sqlite3BtreeNext(cursor, 0);
    }
    return rc == SQLITE_OK || rc == SQLITE_DONE;
}

typedef struct {
    i64 id;
    int start, length;
} FeedPost;

typedef struct {
    FeedPost posts[FEED_COUNT];
    int count;
} FeedOffsets;

static int feed_json(Reader *reader, sqlite3_str *out,
                     const unsigned *shared_counts, i64 shared_first, i64 shared_last,
                     FeedOffsets *offsets) {
    BtCursor *cursor = reader->cursor[RECENT];
    i64 ids[FEED_COUNT];
    i64 first = INT64_MAX, last = 0;
    int empty, n = 0;
    if (sqlite3BtreeFirst(cursor, &empty)) return 0;
    if (!empty) {
        for (;;) {
            Field fields[2];
            i64 id;
            if (!record(cursor, fields, 2) || !positive_integer(fields[1], &id)) return 0;
            ids[n++] = id;
            if (id < first) first = id;
            if (id > last) last = id;
            if (n == FEED_COUNT) break;
            int rc = sqlite3BtreeNext(cursor, 0);
            if (rc == SQLITE_DONE) break;
            if (rc != SQLITE_OK) return 0;
        }
    }
    unsigned local_counts[256] = {0};
    const unsigned *counts = local_counts;
    if (n) {
        if (shared_counts && shared_first <= first && shared_last >= last) {
            counts = shared_counts + (first - shared_first);
        } else if (last - first >= 256 || !count_likes(reader, first, last, local_counts)) {
            return 0;
        }
    }
    sqlite3_str_appendall(out, "{\"posts\":[");
    BtCursor *posts = reader->cursor[POSTS];
    for (int i = 0; i < n; i++) {
        if (i) sqlite3_str_appendchar(out, 1, ',');
        int start = offsets ? sqlite3_str_length(out) : 0;
        int positioned = i && ids[i] == ids[i - 1] - 1
            && sqlite3BtreePrevious(posts, 0) == SQLITE_OK
            && sqlite3BtreeIntegerKey(posts) == ids[i];
        if (!append_post(reader, out, ids[i], counts[ids[i] - first], positioned)) return 0;
        if (offsets) offsets->posts[i] = (FeedPost){ids[i], start, sqlite3_str_length(out) - start};
    }
    sqlite3_str_appendall(out, "]}");
    if (offsets) offsets->count = n;
    return 1;
}

/* Build a single-post or feed response without touching any Python object.
   Ownership of out->data (if any) passes to the caller, to be freed with
   sqlite3_free(). Returns 1 on a valid result (which may be empty for a
   missing row), 0 on a hard read error. */
static int read_current_raw(Reader *reader, i64 id,
                            const unsigned *shared_counts, i64 shared_first, i64 shared_last,
                            FeedOffsets *offsets, RawResult *out) {
    sqlite3_str *str = sqlite3_str_new(NULL);
    int success = 0;
    if (id == 0) {
        success = feed_json(reader, str, shared_counts, shared_first, shared_last, offsets);
    } else {
        int comparison = 0;
        unsigned count = 0;
        int rc = sqlite3BtreeTableMoveto(reader->cursor[POSTS], id, 0, &comparison);
        if (rc == SQLITE_OK && comparison) {
            success = 1;
        } else if (rc == SQLITE_OK) {
            if (shared_counts && id >= shared_first && id <= shared_last) {
                count = shared_counts[id - shared_first];
                success = 1;
            } else {
                success = count_likes(reader, id, id, &count);
            }
            if (success) {
                sqlite3_str_appendall(str, "{\"post\":");
                success = append_post(reader, str, id, count, 1);
                sqlite3_str_appendchar(str, 1, '}');
            }
        }
    }
    int length = sqlite3_str_length(str);
    int error = sqlite3_str_errcode(str);
    char *text = sqlite3_str_finish(str);
    out->data = NULL;
    out->length = 0;
    out->valid = 0;
    if (success && error == SQLITE_OK) {
        out->data = text;
        out->length = text ? length : 0;
        out->valid = 1;
        return 1;
    }
    sqlite3_free(text);
    return 0;
}

static PyObject *read_current(Reader *reader, i64 id,
                              const unsigned *shared_counts, i64 shared_first, i64 shared_last,
                              FeedOffsets *offsets) {
    RawResult raw = {0};
    if (!read_current_raw(reader, id, shared_counts, shared_first, shared_last, offsets, &raw))
        Py_RETURN_NONE;
    PyObject *result;
    if (raw.valid) {
        if (raw.data)
            result = PyBytes_FromStringAndSize(raw.data, raw.length);
        else
            result = PyBytes_FromStringAndSize("", 0);
        sqlite3_free(raw.data);
    } else {
        result = Py_NewRef(Py_None);
    }
    return result;
}

static int begin_read(Reader *reader, int needed, int *opened) {
    *opened = 0;
    int rc = sqlite3BtreeBeginTrans(reader->tree, 0, NULL);
    if (rc != SQLITE_OK) return rc;
    int mask = 0;
    for (int i = 0; i < CURSORS; i++) {
        if (!(needed & (1 << i))) continue;
        sqlite3BtreeCursorZero(reader->cursor[i]);
        rc = sqlite3BtreeCursor(reader->tree, reader->root[i], 0,
                               reader->key[i], reader->cursor[i]);
        if (rc != SQLITE_OK) break;
        mask |= (1 << i);
    }
    *opened = mask;
    return rc;
}

static int end_read(Reader *reader, int opened) {
    for (int i = 0; i < CURSORS; i++) {
        if (opened & (1 << i)) sqlite3BtreeCloseCursor(reader->cursor[i]);
    }
    return sqlite3BtreeCommit(reader->tree);
}

static PyObject *read_json(PyObject *self, PyObject *args) {
    PyObject *capsule;
    long long id = 0;
    if (!PyArg_ParseTuple(args, "O|L", &capsule, &id)) return NULL;
    Reader *reader = PyCapsule_GetPointer(capsule, READER_CAPSULE);
    if (!reader) return NULL;

    int needed = NEED_POSTS | NEED_USERS | NEED_LIKES;
    if (id == 0) needed |= NEED_RECENT;

    int opened = 0;
    int rc = begin_read(reader, needed, &opened);
    if (rc != SQLITE_OK || opened != needed) {
        end_read(reader, opened);
        Py_RETURN_NONE;
    }
    PyObject *result = read_current(reader, id, NULL, 0, 0, NULL);
    rc = end_read(reader, opened);
    if (!result) return NULL;
    if (rc != SQLITE_OK) {
        Py_DECREF(result);
        Py_RETURN_NONE;
    }
    return result;
}

static PyObject *read_many(PyObject *self, PyObject *args) {
    PyObject *capsule, *items;
    if (!PyArg_ParseTuple(args, "OO", &capsule, &items)) return NULL;
    Reader *reader = PyCapsule_GetPointer(capsule, READER_CAPSULE);
    if (!reader) return NULL;
    PyObject *ids = PySequence_Fast(items, "ids must be a sequence");
    if (!ids) return NULL;
    Py_ssize_t count = PySequence_Fast_GET_SIZE(ids);
    if (count == 0) {
        Py_DECREF(ids);
        return PyList_New(0);
    }

    i64 *id_values = sqlite3_malloc64((u64)count * sizeof(i64));
    RawResult *raw = sqlite3_malloc64((u64)count * sizeof(RawResult));
    if (!id_values || !raw) {
        sqlite3_free(id_values);
        sqlite3_free(raw);
        Py_DECREF(ids);
        return PyErr_NoMemory();
    }
    memset(raw, 0, count * sizeof(RawResult));

    i64 first = INT64_MAX, last = 0;
    int has_posts = 0, has_feed = 0;
    for (Py_ssize_t i = 0; i < count; i++) {
        id_values[i] = PyLong_AsLongLong(PySequence_Fast_GET_ITEM(ids, i));
        if (PyErr_Occurred()) {
            sqlite3_free(id_values);
            sqlite3_free(raw);
            Py_DECREF(ids);
            return NULL;
        }
        if (id_values[i] > 0) {
            if (id_values[i] < first) first = id_values[i];
            if (id_values[i] > last) last = id_values[i];
            has_posts = 1;
        } else if (id_values[i] == 0) has_feed = 1;
    }
    Py_DECREF(ids);

    int needed = NEED_POSTS | NEED_USERS;
    if (has_posts || has_feed) needed |= NEED_LIKES;
    if (has_feed) needed |= NEED_RECENT;

    int failed = 0;   /* 0 = ok, 1 = transaction/read failure, 2 = OOM */

    /* Release the GIL for all B-tree and JSON-encoding work. The Rust
       event loop can keep dispatching view coroutines meanwhile. */
    Py_BEGIN_ALLOW_THREADS

    int opened = 0;
    int rc = begin_read(reader, needed, &opened);
    if (rc != SQLITE_OK || opened != needed) {
        end_read(reader, opened);
        failed = 1;
    } else {
        unsigned shared_counts[256] = {0};
        const unsigned *shared = NULL;
        if (has_posts && last - first < 256 && count_likes(reader, first, last, shared_counts))
            shared = shared_counts;

        RawResult feed_raw = {0};
        FeedOffsets offsets = { .count = 0 };
        if (has_feed) {
            if (!read_current_raw(reader, 0, shared, first, last, &offsets, &feed_raw))
                failed = 1;
        }

        if (!failed) {
            for (Py_ssize_t i = 0; i < count; i++) {
                i64 id = id_values[i];
                if (id == 0) {
                    raw[i] = feed_raw;
                    feed_raw.data = NULL;
                    feed_raw.length = 0;
                    feed_raw.valid = 0;
                    continue;
                }
                const FeedPost *match = NULL;
                if (feed_raw.valid && feed_raw.data) {
                    for (int j = 0; j < offsets.count; j++) {
                        if (offsets.posts[j].id == id) { match = &offsets.posts[j]; break; }
                    }
                }
                if (match) {
                    static const char prefix[] = "{\"post\":";
                    const int plen = 8;
                    int total = plen + match->length + 1;
                    char *buf = sqlite3_malloc(total);
                    if (!buf) { failed = 2; break; }
                    memcpy(buf, prefix, plen);
                    memcpy(buf + plen, feed_raw.data + match->start, match->length);
                    buf[plen + match->length] = '}';
                    raw[i].data = buf;
                    raw[i].length = total;
                    raw[i].valid = 1;
                } else {
                    read_current_raw(reader, id, shared, first, last, NULL, &raw[i]);
                }
            }
        }

        sqlite3_free(feed_raw.data);
        rc = end_read(reader, opened);
        if (rc != SQLITE_OK) failed = 1;
    }

    Py_END_ALLOW_THREADS

    sqlite3_free(id_values);

    if (failed) {
        for (Py_ssize_t i = 0; i < count; i++) sqlite3_free(raw[i].data);
        sqlite3_free(raw);
        if (failed == 2) return PyErr_NoMemory();
        Py_RETURN_NONE;
    }

    PyObject *results = PyList_New(count);
    if (!results) {
        for (Py_ssize_t i = 0; i < count; i++) sqlite3_free(raw[i].data);
        sqlite3_free(raw);
        return NULL;
    }
    for (Py_ssize_t i = 0; i < count; i++) {
        PyObject *value;
        if (!raw[i].valid) {
            value = Py_NewRef(Py_None);
        } else if (raw[i].data) {
            value = PyBytes_FromStringAndSize(raw[i].data, raw[i].length);
        } else {
            value = PyBytes_FromStringAndSize("", 0);
        }
        sqlite3_free(raw[i].data);
        if (!value) {
            for (Py_ssize_t j = i + 1; j < count; j++) sqlite3_free(raw[j].data);
            sqlite3_free(raw);
            Py_DECREF(results);
            return NULL;
        }
        PyList_SET_ITEM(results, i, value);
    }
    sqlite3_free(raw);
    return results;
}

static PyObject *execute_many(PyObject *self, PyObject *args) {
    PyObject *capsule, *items;
    if (!PyArg_ParseTuple(args, "OO", &capsule, &items)) return NULL;
    Reader *reader = PyCapsule_GetPointer(capsule, READER_CAPSULE);
    if (!reader) return NULL;
    PyObject *operations = PySequence_Fast(items, "operations must be a sequence");
    if (!operations) return NULL;
    Py_ssize_t count = PySequence_Fast_GET_SIZE(operations);
    PyObject *results = PyList_New(count);
    if (!results) {
        Py_DECREF(operations);
        return NULL;
    }
    char *message = NULL;
    int rc = sqlite3_exec(reader->db, "BEGIN IMMEDIATE", NULL, NULL, &message);
    if (rc != SQLITE_OK) {
        PyErr_SetString(PyExc_RuntimeError, message ? message : sqlite3_errmsg(reader->db));
        sqlite3_free(message);
        goto fail;
    }
    for (Py_ssize_t i = 0; i < count; i++) {
        PyObject *pair = PySequence_Fast(PySequence_Fast_GET_ITEM(operations, i),
                                         "each operation must contain SQL and parameters");
        if (!pair) goto rollback;
        if (PySequence_Fast_GET_SIZE(pair) != 2) {
            Py_DECREF(pair);
            PyErr_SetString(PyExc_ValueError, "each operation must contain SQL and parameters");
            goto rollback;
        }
        PyObject *sql_object = PySequence_Fast_GET_ITEM(pair, 0);
        PyObject *params = PySequence_Fast_GET_ITEM(pair, 1);
        const char *sql = PyUnicode_AsUTF8(sql_object);
        if (!sql) {
            Py_DECREF(pair);
            goto rollback;
        }
        if (!PyTuple_Check(params)) {
            Py_DECREF(pair);
            PyErr_SetString(PyExc_TypeError, "SQL parameters must be a tuple");
            goto rollback;
        }
        PyObject *result = execute_statement(reader, sql, params);
        Py_DECREF(pair);
        if (!result) goto rollback;
        PyList_SET_ITEM(results, i, result);
    }
    rc = sqlite3_exec(reader->db, "COMMIT", NULL, NULL, &message);
    if (rc != SQLITE_OK) {
        PyErr_SetString(PyExc_RuntimeError, message ? message : sqlite3_errmsg(reader->db));
        sqlite3_free(message);
        sqlite3_exec(reader->db, "ROLLBACK", NULL, NULL, NULL);
        goto fail;
    }
    Py_DECREF(operations);
    return results;

rollback:
    sqlite3_exec(reader->db, "ROLLBACK", NULL, NULL, NULL);
fail:
    Py_DECREF(operations);
    Py_DECREF(results);
    return NULL;
}

static PyMethodDef methods[] = {
    {"open", open_reader, METH_O, NULL},
    {"parse_id", parse_positive_id, METH_O, NULL},
    {"execute", execute_sql, METH_VARARGS, NULL},
    {"execute_many", execute_many, METH_VARARGS, NULL},
    {"read", read_json, METH_VARARGS, NULL},
    {"read_many", read_many, METH_VARARGS, NULL},
    {NULL, NULL, 0, NULL}
};

static struct PyModuleDef module = {
    PyModuleDef_HEAD_INIT, "_btree", NULL, -1, methods
};

PyMODINIT_FUNC PyInit__btree(void) {
    return PyModule_Create(&module);
}