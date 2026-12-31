/* SQLite's amalgamation, unmodified, with the few functions Zane calls. It is
   included rather than linked so that the B-tree layer below the SQL engine,
   which is private to the file, can be called. */
#define _GNU_SOURCE
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#include "sqlite3.c"
#pragma clang diagnostic pop

#include "binding.h"

#include <pthread.h>
#include <sys/resource.h>
#include <sys/syscall.h>

#define MAX_STATEMENTS 32
#define MAX_TREES 32
#define MAX_COUNTS 512
#define COPIER_NICE 10

typedef struct {
	BtCursor *cursor;
	KeyInfo *order; /* for an index */
	Pgno root;
	bool open;
	/* Where the last search of `tree_first` and of `tree_count` ended, a page
	   each, so that the same one, in the same read transaction, starts there. */
	Pgno first, leaf;
	int64_t low;
	u16 start;
} tree;

struct sqlite_place {
	char problem[256];
};
sqlite_place sqlite_here;

struct database {
	sqlite3 *db, *copier;
	Btree *btree;
	char *path;
	sqlite3_stmt *statements[MAX_STATEMENTS];
	sqlite3_stmt *begin, *commit, *rollback;
	int statement_count, tree_count;
	tree trees[MAX_TREES];
	bool reading;
	uint8_t *gathered;
	uint32_t gathered_size, gathered_room;
	bool taken;
	int64_t counts_from;
	uint32_t counts[MAX_COUNTS];
	int frames; /* read and written atomically */
	pthread_mutex_t lock;
	pthread_cond_t wake;
	bool wanted, last;
	bool copying; /* read and written atomically */
};

static zane_bytes text(const char *t) { return (zane_bytes){(const uint8_t *)t, strlen(t)}; }

static int log_grew(void *d, sqlite3 *db, const char *name, int frames) {
	(void)db;
	(void)name;
	__atomic_store_n(&((database *)d)->frames, frames, __ATOMIC_RELAXED);
	return SQLITE_OK;
}

void database_free(database *d) {
	/* The copier runs as long as the program, so a database it serves stays
	   open until then. */
	if (d->copier) return;
	sqlite3_finalize(d->begin);
	sqlite3_finalize(d->commit);
	sqlite3_finalize(d->rollback);
	for (int i = 0; i < d->statement_count; i++) sqlite3_finalize(d->statements[i]);
	for (int i = 0; i < d->tree_count; i++) {
		sqlite3_free(d->trees[i].cursor);
		sqlite3KeyInfoUnref(d->trees[i].order);
	}
	sqlite3_close(d->db);
	free(d->path);
	free(d->gathered);
	free(d);
}

static sqlite3_stmt *prepare(database *d, const char *sql, int size) {
	sqlite3_stmt *s = NULL;
	if (sqlite3_prepare_v3(d->db, sql, size, SQLITE_PREPARE_PERSISTENT, &s, NULL) != SQLITE_OK) return NULL;
	return s;
}

database *sqlite_open_database(sqlite_place *s, const char *path, int64_t cache_kib) {
	database *d = calloc(1, sizeof *d);
	if (!d) return NULL;
	char pragmas[512];
	/* Pages stay in SQLite's own cache, where one keeps its parsed header and
	   is found without a look at the log; a mapped page costs both each time. */
	snprintf(pragmas, sizeof pragmas,
	         "PRAGMA journal_mode = WAL; PRAGMA synchronous = NORMAL; PRAGMA temp_store = MEMORY; PRAGMA mmap_size = 0;"
	         "PRAGMA wal_autocheckpoint = 0; PRAGMA busy_timeout = 2000; PRAGMA cache_size = -%lld; SELECT count(*) FROM sqlite_schema;",
	         (long long)cache_kib);
	d->path = strdup(path);
	pthread_mutex_init(&d->lock, NULL);
	pthread_cond_init(&d->wake, NULL);
	/* `unix-excl` keeps other processes out, which leaves the log's index in
	   this process's memory and takes no file lock for each transaction. */
	if (d->path && sqlite3_initialize() == SQLITE_OK &&
	    sqlite3_open_v2(path, &d->db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, "unix-excl") == SQLITE_OK &&
	    sqlite3_exec(d->db, pragmas, NULL, NULL, NULL) == SQLITE_OK && ENC(d->db) == SQLITE_UTF8) {
		d->btree = d->db->aDb[0].pBt;
		d->begin = prepare(d, "BEGIN", -1);
		d->commit = prepare(d, "COMMIT", -1);
		d->rollback = prepare(d, "ROLLBACK", -1);
		sqlite3_wal_hook(d->db, log_grew, d);
		if (d->begin && d->commit && d->rollback) return d;
	}
	snprintf(s->problem, sizeof s->problem, "%s", d->db ? sqlite3_errmsg(d->db) : "out of memory");
	database_free(d);
	return NULL;
}
zane_bytes sqlite_problem(const sqlite_place *s) { return text(s->problem); }
zane_bytes database_problem(const database *d) { return text(sqlite3_errmsg(d->db)); }

/* ---- Statements ---- */

int64_t database_prepare(database *d, zane_bytes sql) {
	if (d->statement_count == MAX_STATEMENTS) return -1;
	sqlite3_stmt *s = prepare(d, (const char *)sql.data, (int)sql.size);
	if (!s) return -1;
	d->statements[d->statement_count] = s;
	return d->statement_count++;
}

static sqlite3_stmt *statement(const database *d, int64_t at) {
	if (at < 0 || at >= d->statement_count) abort();
	return d->statements[at];
}

void statement_bind_number(database *d, int64_t s, int64_t at, int64_t value) { sqlite3_bind_int64(statement(d, s), (int)at, value); }
void statement_bind_text(database *d, int64_t s, int64_t at, zane_bytes t) {
	/* A copy: the bytes are only lent for this call. */
	sqlite3_bind_text(statement(d, s), (int)at, t.data ? (const char *)t.data : "", (int)t.size, SQLITE_TRANSIENT);
}
int32_t statement_step(database *d, int64_t s) {
	int rc = sqlite3_step(statement(d, s));
	return rc == SQLITE_ROW ? 1 : rc == SQLITE_DONE ? 0 : -1;
}
void statement_reset(database *d, int64_t s) { sqlite3_reset(statement(d, s)); }
int64_t statement_number(const database *d, int64_t s, int64_t column) { return sqlite3_column_int64(statement(d, s), (int)column - 1); }
zane_bytes statement_text(const database *d, int64_t s, int64_t column) {
	const uint8_t *t = sqlite3_column_text(statement(d, s), (int)column - 1);
	return (zane_bytes){t, t ? (size_t)sqlite3_column_bytes(statement(d, s), (int)column - 1) : 0};
}
int64_t database_changes(const database *d) { return sqlite3_changes(d->db); }
bool database_in_transaction(const database *d) { return !sqlite3_get_autocommit(d->db); }

/* ---- Trees ---- */

int64_t database_tree(database *d, zane_bytes name, int64_t keys, bool descending) {
	if (d->tree_count == MAX_TREES || keys < 0 || keys > 8) return -1;
	tree *t = &d->trees[d->tree_count];
	sqlite3_stmt *s = prepare(d, "SELECT rootpage FROM sqlite_schema WHERE name = ?1", -1);
	if (!s) return -1;
	sqlite3_bind_text(s, 1, (const char *)name.data, (int)name.size, SQLITE_STATIC);
	t->root = sqlite3_step(s) == SQLITE_ROW ? (Pgno)sqlite3_column_int64(s, 0) : 0;
	sqlite3_finalize(s);
	if (!t->root) return -1;
	if (keys) {
		/* The last key of every index is the row's number, ascending. */
		t->order = sqlite3KeyInfoAlloc(d->db, (int)keys, 1);
		if (!t->order) return -1;
		for (int i = 0; i <= keys; i++) t->order->aColl[i] = d->db->pDfltColl;
		for (int i = 0; i < keys; i++) t->order->aSortFlags[i] = descending ? KEYINFO_ORDER_DESC : 0;
	}
	t->cursor = sqlite3_malloc(sqlite3BtreeCursorSize());
	if (!t->cursor) return -1;
	return d->tree_count++;
}

/* A tree's cursor, which its first use in a read transaction opens. NULL when
   that fails. */
static BtCursor *cursor(database *d, int64_t at) {
	if (at < 0 || at >= d->tree_count || !d->reading) abort();
	tree *t = &d->trees[at];
	if (t->open) return t->cursor;
	sqlite3BtreeCursorZero(t->cursor);
	t->first = t->leaf = 0;
	t->open = sqlite3BtreeCursor(d->btree, t->root, 0, t->order, t->cursor) == SQLITE_OK;
	return t->open ? t->cursor : NULL;
}

/* Moves to entry `i` of the page the cursor is on. */
static void step_to(BtCursor *c, int i) {
	c->ix = (u16)i;
	c->info.nSize = 0;
	c->curFlags &= (u8) ~(BTCF_AtLast | BTCF_ValidOvfl | BTCF_ValidNKey);
}

static bool run(sqlite3_stmt *s) {
	int rc = sqlite3_step(s);
	sqlite3_reset(s);
	return rc == SQLITE_DONE;
}

static void close_trees(database *d) {
	for (int i = d->tree_count - 1; i >= 0; i--)
		if (d->trees[i].open) sqlite3BtreeCloseCursor(d->trees[i].cursor);
	for (int i = 0; i < d->tree_count; i++) d->trees[i].open = false;
}

bool database_begin_read(database *d) {
	if (d->reading) return true;
	if (!run(d->begin)) return false;
	bool good = sqlite3BtreeBeginTrans(d->btree, 0, NULL) == SQLITE_OK;
	d->reading = good;
	if (!good) run(d->rollback);
	return good;
}
bool database_end_read(database *d) {
	if (!d->reading) return true;
	d->reading = false;
	close_trees(d);
	if (run(d->commit)) return true;
	run(d->rollback);
	return false;
}

/* The key of a cell of a table's leaf. A cell starts with the size of its
   record and the key, both in at most nine bytes, and SQLite keeps some zeros
   behind every page. */
static int64_t leaf_key(const MemPage *page, int i) {
	const uint8_t *cell = findCell(page, i);
	while (*cell++ & 0x80 && cell < page->aDataEnd) {
	}
	return (int64_t)sqlite3VarintValue(cell);
}

/* Moves within the current leaf to `row` where its rows are numbered without
   gaps, as in tables whose rows are never deleted. */
static bool land(BtCursor *c, int64_t row) {
	const MemPage *page = c->pPage;
	int count = page->nCell;
	if (!page->intKeyLeaf || !count) return false;
	int64_t ahead = row - leaf_key(page, 0);
	if (ahead < 0 || ahead >= count || leaf_key(page, (int)ahead) != row) return false;
	step_to(c, (int)ahead);
	c->info.nKey = row;
	c->curFlags |= BTCF_ValidNKey;
	return true;
}

int32_t tree_seek(database *d, int64_t at, int64_t row) {
	BtCursor *c = cursor(d, at);
	if (!c || c->pKeyInfo) return -1;
	/* Two shortcuts before SQLite's own search: the row is on the leaf the
	   cursor is on, or in its place on the leaf it belongs to. */
	if (c->eState == CURSOR_VALID && land(c, row)) return 1;
	int rc = moveToRoot(c);
	if (rc != SQLITE_OK) return rc == SQLITE_EMPTY ? 0 : -1;
	while (!c->pPage->leaf) {
		MemPage *page = c->pPage;
		int low = 0;
		for (int left = page->nCell; left > 0;) {
			int half = left / 2;
			if ((int64_t)sqlite3VarintValue(findCell(page, low + half) + 4) < row) {
				low += half + 1;
				left -= half + 1;
			} else {
				left = half;
			}
		}
		c->ix = (u16)low;
		if (moveToChild(c, get4byte(low < page->nCell ? findCell(page, low) : &page->aData[page->hdrOffset + 8])) != SQLITE_OK) return -1;
	}
	if (land(c, row)) return 1;
	int where = 0;
	if (sqlite3BtreeTableMoveto(c, row, 0, &where) != SQLITE_OK) return -1;
	return where == 0 && c->eState == CURSOR_VALID;
}
int32_t tree_first(database *d, int64_t at) {
	int empty = 1;
	BtCursor *c = cursor(d, at);
	if (!c) return -1;
	tree *t = &d->trees[at];
	if (t->first && c->eState == CURSOR_VALID && c->pPage->pgno == t->first) {
		step_to(c, 0);
		return 1;
	}
	if (sqlite3BtreeFirst(c, &empty) != SQLITE_OK) return -1;
	t->first = empty ? 0 : c->pPage->pgno;
	return !empty;
}
int32_t tree_next(database *d, int64_t at) {
	BtCursor *c = cursor(d, at);
	int rc = c ? sqlite3BtreeNext(c, 0) : SQLITE_NOMEM;
	return rc == SQLITE_OK ? 1 : rc == SQLITE_DONE ? 0 : -1;
}

int64_t tree_row(database *d, int64_t at) {
	i64 row = 0;
	BtCursor *c = cursor(d, at);
	return c && sqlite3VdbeIdxRowid(d->db, c, &row) == SQLITE_OK ? row : 0;
}

int64_t tree_gather(database *d, int64_t at, int64_t row) {
	if (d->taken) {
		d->gathered_size = 0;
		d->taken = false;
	}
	int32_t found = tree_seek(d, at, row);
	if (found <= 0) return found;
	BtCursor *c = cursor(d, at);
	uint32_t size = sqlite3BtreePayloadSize(c), here = 0, start = d->gathered_size;
	if (size > d->gathered_room - start) {
		uint32_t room = (start + size) * 2;
		uint8_t *more = size < 1u << 28 ? realloc(d->gathered, room) : NULL;
		if (!more) return -1;
		d->gathered = more;
		d->gathered_room = room;
	}
	const uint8_t *data = sqlite3BtreePayloadFetch(c, &here);
	if (here >= size) memcpy(d->gathered + start, data, size);
	/* A long record goes on in overflow pages. */
	else if (sqlite3BtreePayload(c, 0, size, d->gathered + start) != SQLITE_OK) return -1;
	d->gathered_size += size;
	return (int64_t)start + 1;
}
zane_bytes database_gathered(database *d) {
	d->taken = true;
	return (zane_bytes){d->gathered, d->gathered_size};
}

/* The first column of an index entry, as an integer. False for an entry whose
   sizes take more than a byte or whose column holds no integer, which no index
   on an integer column of this size has. */
static bool leading_integer(const MemPage *page, const uint8_t *cell, int64_t *out) {
	static const uint8_t sizes[7] = {0, 1, 2, 3, 4, 6, 8};
	uint32_t size = cell[0];
	const uint8_t *record = cell + 1;
	if (size >= 0x80 || size < 3 || record + size > page->aDataEnd) return false;
	uint32_t head = record[0], type = record[1];
	if (head < 3 || head >= size + 1) return false;
	if (type == 8 || type == 9) {
		*out = type - 8;
		return true;
	}
	if (type < 1 || type > 6 || head + sizes[type] > size) return false;
	int64_t value = (int8_t)record[head];
	for (uint32_t i = 1; i < sizes[type]; i++) value = (int64_t)((uint64_t)value << 8 | record[head + i]);
	*out = value;
	return true;
}

/* Whether the cursor's leaf is the last of its tree. */
static bool on_last_leaf(const BtCursor *c) {
	for (int i = 0; i < c->iPage; i++)
		if (c->aiIdx[i] < c->apPage[i]->nCell) return false;
	return true;
}

bool tree_count(database *d, int64_t at, int64_t low, int64_t high) {
	BtCursor *c = cursor(d, at);
	if (!c || !c->pKeyInfo || high < low || high - low >= MAX_COUNTS) return false;
	memset(d->counts, 0, (size_t)(high - low + 1) * sizeof d->counts[0]);
	d->counts_from = low;
	tree *t = &d->trees[at];
	if (t->leaf && t->low == low && c->eState == CURSOR_VALID && c->pPage->pgno == t->leaf) {
		step_to(c, t->start);
	} else {
		Mem key = {.flags = MEM_Int, .u.i = low};
		UnpackedRecord wanted = {.pKeyInfo = c->pKeyInfo, .aMem = &key, .nField = 1, .default_rc = 1};
		int where = 0;
		if (sqlite3BtreeIndexMoveto(c, &wanted, &where) != SQLITE_OK) return false;
		if (sqlite3BtreeEof(c)) return true;
		if (where < 0) {
			int rc = sqlite3BtreeNext(c, 0);
			if (rc != SQLITE_OK) return rc == SQLITE_DONE;
		}
		t->leaf = c->pPage->pgno;
		t->low = low;
		t->start = c->ix;
	}
	for (;;) {
		/* The entries left on a leaf in one go, and one on an inner page. */
		MemPage *page = c->pPage;
		int i = c->ix, end = page->leaf ? page->nCell : i + 1;
		for (; i < end; i++) {
			int64_t value;
			if (!leading_integer(page, findCell(page, i) + page->childPtrSize, &value)) return false;
			if (value > high) return true;
			if (value >= low) d->counts[value - low]++;
		}
		step_to(c, end - 1);
		if (page->leaf && on_last_leaf(c)) return true;
		int rc = sqlite3BtreeNext(c, 0);
		if (rc != SQLITE_OK) return rc == SQLITE_DONE;
	}
}
int64_t tree_counted(const database *d, int64_t value) {
	int64_t at = value - d->counts_from;
	return at >= 0 && at < MAX_COUNTS ? d->counts[at] : 0;
}

/* ---- The log ---- */

/* Starts the log over with a write that changes nothing. The first write to a
   log that starts over flushes the log's new header, which here stalls only
   this thread. The restart waits for the read transaction that the server may
   be in, and the server holds its writes. */
static void restart_log(database *d) {
	if (sqlite3_wal_checkpoint_v2(d->copier, "main", SQLITE_CHECKPOINT_RESTART, NULL, NULL) != SQLITE_OK) return;
	sqlite3_stmt *s = NULL;
	int version = 0;
	if (sqlite3_prepare_v2(d->copier, "PRAGMA user_version", -1, &s, NULL) != SQLITE_OK) return;
	bool known = sqlite3_step(s) == SQLITE_ROW;
	if (known) version = sqlite3_column_int(s, 0);
	sqlite3_finalize(s);
	char write[64];
	snprintf(write, sizeof write, "PRAGMA user_version = %d", version);
	if (known && sqlite3_exec(d->copier, write, NULL, NULL, NULL) == SQLITE_OK) __atomic_store_n(&d->frames, 1, __ATOMIC_RELAXED);
}

static void *copy_log(void *given) {
	database *d = given;
	/* At the server's own priority one pass would take the only processor for
	   its whole length. */
	setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), COPIER_NICE);
	for (;;) {
		pthread_mutex_lock(&d->lock);
		while (!d->wanted) pthread_cond_wait(&d->wake, &d->lock);
		d->wanted = false;
		bool last = d->last;
		pthread_mutex_unlock(&d->lock);
		/* A passive pass never waits for the server, nor the server for it. */
		int all = 0, done = 0;
		int rc = sqlite3_wal_checkpoint_v2(d->copier, "main", SQLITE_CHECKPOINT_PASSIVE, &all, &done);
		if (last && rc == SQLITE_OK && all == done) restart_log(d);
		__atomic_store_n(&d->copying, false, __ATOMIC_RELEASE);
	}
	return NULL;
}

bool log_start_copier(database *d) {
	pthread_t thread;
	pthread_attr_t attributes;
	if (sqlite3_open_v2(d->path, &d->copier, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, "unix-excl") != SQLITE_OK ||
	    /* A connection opens the log at its first read. */
	    sqlite3_exec(d->copier, "PRAGMA synchronous = NORMAL; PRAGMA wal_autocheckpoint = 0; PRAGMA cache_size = 16; PRAGMA busy_timeout = 100; SELECT count(*) FROM sqlite_schema",
	                 NULL, NULL, NULL) != SQLITE_OK) {
		sqlite3_close(d->copier);
		d->copier = NULL;
		return false;
	}
	pthread_attr_init(&attributes);
	pthread_attr_setstacksize(&attributes, 512 << 10);
	pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
	bool started = pthread_create(&thread, &attributes, copy_log, d) == 0;
	pthread_attr_destroy(&attributes);
	return started;
}
void log_copy(database *d, bool last) {
	pthread_mutex_lock(&d->lock);
	__atomic_store_n(&d->copying, true, __ATOMIC_RELAXED);
	d->wanted = true;
	d->last = last;
	pthread_cond_signal(&d->wake);
	pthread_mutex_unlock(&d->lock);
}
bool log_copying(const database *d) { return __atomic_load_n(&d->copying, __ATOMIC_ACQUIRE); }
int64_t log_frames(const database *d) { return __atomic_load_n(&d->frames, __ATOMIC_RELAXED); }

/* Read from the log's shared index, since a connection's own copy of the
   header is as old as its last transaction. */
bool log_copied(const database *d) {
	Wal *log = d->btree->pBt->pPager->pWal;
	if (!log || !log->apWiData || !log->apWiData[0]) return true;
	return AtomicLoad(&walCkptInfo(log)->nBackfill) >= walIndexHdr(log)->mxFrame;
}
/* A pass on the calling thread, for when the copier falls too far behind. */
bool log_copy_here(database *d) {
	int all = 0, done = 0;
	return sqlite3_wal_checkpoint_v2(d->db, "main", SQLITE_CHECKPOINT_PASSIVE, &all, &done) == SQLITE_OK && all == done;
}
