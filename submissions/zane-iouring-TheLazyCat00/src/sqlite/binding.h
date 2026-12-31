#include <stdbool.h>
#include <zane_ffi.h>

/* The program's reach to SQLite databases. */
typedef struct sqlite_place sqlite_place;
extern sqlite_place sqlite_here;

/* A database this process alone has open. Its statements and trees are
   numbered in the order they were prepared, from 0. */
typedef struct database database;

/* NULL when the database cannot be opened; `sqlite_problem` then says why. */
database *sqlite_open_database(sqlite_place *s, const char *path, int64_t cache_kib);
zane_bytes sqlite_problem(const sqlite_place *s);
void database_free(database *d);
zane_bytes database_problem(const database *d);

/* SQL statements. */
int64_t database_prepare(database *d, zane_bytes sql); /* -1 when SQLite refuses the text */
void statement_bind_number(database *d, int64_t statement, int64_t at, int64_t value);
void statement_bind_text(database *d, int64_t statement, int64_t at, zane_bytes text);
int32_t statement_step(database *d, int64_t statement); /* 1 a row, 0 done, -1 failed */
void statement_reset(database *d, int64_t statement);
int64_t statement_number(const database *d, int64_t statement, int64_t column);
zane_bytes statement_text(const database *d, int64_t statement, int64_t column);
int64_t database_changes(const database *d);
bool database_in_transaction(const database *d);

/* The B-trees that hold tables and indexes. `keys` is 0 for a table and an
   index's number of columns otherwise, which `descending` orders all of. */
int64_t database_tree(database *d, zane_bytes name, int64_t keys, bool descending); /* -1 when there is none */
bool database_begin_read(database *d);
bool database_end_read(database *d);
int32_t tree_seek(database *d, int64_t tree, int64_t row); /* 1 found, 0 absent, -1 failed; so for the next two */
int32_t tree_first(database *d, int64_t tree);
int32_t tree_next(database *d, int64_t tree);
/* The number of the row that the current entry of an index stands for. */
int64_t tree_row(database *d, int64_t tree); /* 0 when reading fails */
/* Adds the record of a row of a table to those gathered since the last
   `database_gathered`, and gives the position of its first byte among them,
   from 1. 0 when there is no such row, -1 when reading fails. */
int64_t tree_gather(database *d, int64_t tree, int64_t row);
zane_bytes database_gathered(database *d);
/* Counts the entries of an index for each value from `low` to `high` of its
   first column, at most 512 values. */
bool tree_count(database *d, int64_t tree, int64_t low, int64_t high);
int64_t tree_counted(const database *d, int64_t value);

/* The write-ahead log. A thread of low priority copies it into the database,
   and a write that begins once all of it is copied starts it over. */
bool log_start_copier(database *d);
/* `last` when no write comes until the pass ends, so that it can also start
   the log over. */
void log_copy(database *d, bool last);
bool log_copying(const database *d);
int64_t log_frames(const database *d);
bool log_copied(const database *d);
bool log_copy_here(database *d);
