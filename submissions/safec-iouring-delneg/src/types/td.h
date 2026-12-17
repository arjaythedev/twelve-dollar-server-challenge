/* The trust boundary: everything the checked Safe C code calls in the trusted C layer (src/trusted/).
**
** This is a Safe C "types file" (#pragma clang safe_c types): the declarations below are believed by the checker,
** like a .d.ts file, so this header is the one place to audit what the unchecked code promises. Nothing that crosses
** it is a raw pointer the checked side keeps:
**  - rings, listeners, SQLite connections and cursors are named by small integers;
**  - received bytes and SQLite records are copied into buffers the checked side owns (the copy is a few hundred
**    bytes per request);
**  - a response buffer moves into the ring layer with its send (ur_send takes ownership) and comes back with the
**    send's completion (ur_sent), so the kernel never reads memory the checked side can still free or change.
** Each function's comment is its contract. */
#pragma once
#pragma clang safe_c types

#include <stdint.h>
#include <stddef.h>

/* A response buffer: bytes p[start .. end) are the wire bytes. Owned by the checked side, except between ur_send and
** the ur_sent that gives it back. */
struct obuf {
    uint8_t *_Owned _Nullable __counted_by(cap) p;
    uint32_t cap;
    uint32_t start;
    uint32_t end;
    struct obuf *_Owned _Nullable next;   /* free-list link while pooled */
};

/* A completion, copied out of the ring (no pointers). */
struct cqe {
    uint64_t ud;
    int32_t res;
    uint32_t flags;
};

/* ------------------------------------------------------------------ io_uring (trusted/uring.c)
** Ring k (0 .. 15) is driven by the one loop thread. Every call is non-blocking except ur_enter's wait. */

/* Creates ring k with `slots` fixed-file slots and a provided-buffer ring of nbufs x bufsz bytes (group 0).
** Returns 0, or a negative errno. Rings are created in order 0, 1, 2, ... */
int ur_init(int k, uint32_t slots, uint32_t nbufs, uint32_t bufsz, uint32_t cq_entries);
/* How the provided buffers were registered: 1 buffer ring, 2 buffer ring on the resv[0]=1 retry, 0 legacy. */
int ur_buf_mode(int k);
/* Submits ring k's queued entries; waits for `wait` completions (0: none), with a timeout when timeout_ns > 0.
** Returns io_uring_enter's result, or -errno. */
int ur_enter(int k, uint32_t wait, int64_t timeout_ns);
/* Entering ring k would do something: entries queued, kernel task work flagged, or completions posted. */
int ur_has_work(int k);
uint32_t ur_cq_ready(int k);
/* Completions the kernel dropped (CQ overflow). */
uint32_t ur_cq_dropped(int k);
/* Copies up to n completions into out and frees them in the CQ. Returns how many. */
uint32_t ur_reap(int k, struct cqe *__counted_by(n) out, uint32_t n);
/* Makes buffers given back by ur_take visible to the kernel (one store). */
void ur_publish(int k);

/* Multishot accept of listener fd `lfd` into ring k's fixed-file table. */
void ur_accept(int k, int lfd, uint64_t ud);
/* Cancels the request whose user_data is `target`; its own completion is skipped on success. */
void ur_cancel(int k, uint64_t target, uint64_t ud);
/* Multishot receive on fixed-file slot `slot` with buffers from group 0. */
void ur_recv(int k, uint32_t slot, uint64_t ud);
/* Closes slot: a SHUTDOWN hard-linked first when a receive is armed (it ends the receive and sends the FIN; its
** completion is skipped on success and carries ud_shutdown otherwise), then CLOSE with ud_close. */
void ur_close(int k, uint32_t slot, int shutdown_first, uint64_t ud_shutdown, uint64_t ud_close);
/* An 8-byte read of an eventfd into the ring layer's own sink. */
void ur_read_efd(int k, int fd, uint64_t ud);

/* Copies `len` received bytes of buffer `bid` into dst (len <= cap and len <= the buffer size, else nothing is copied
** and the result is 0) and gives the buffer back to the kernel. Returns the bytes copied. */
uint32_t ur_take(int k, uint32_t bid, uint32_t len, uint8_t *__counted_by(cap) dst, uint32_t cap);
/* Gives buffer bid back without reading it. */
void ur_recycle(int k, uint32_t bid);

/* Sends b->p[b->start .. b->end) on slot. The ring layer owns b until the send's completion; ur_sent gives it back.
** One send per slot at a time. */
void ur_send(int k, uint32_t slot, struct obuf *_Owned b, uint64_t ud);
/* After the completion of slot's send: the buffer, back to the caller (null if none is held). */
struct obuf *_Owned _Nullable ur_sent(int k, uint32_t slot);

/* ------------------------------------------------------------------ OS (trusted/os.c) */

/* Raises RLIMIT_NOFILE's soft limit to the hard one; returns the soft limit now. */
uint64_t os_raise_nofile(void);
/* `count` SO_REUSEPORT listeners on host:port (TCP_NODELAY; TCP_DEFER_ACCEPT when defer > 0; TCP_QUICKACK off
** when quickack is 0). Writes their fds to fds[0 .. count) and returns count, or -1 (message printed). */
int os_listen(const char *host _Noescape, int port, int count, int defer, int quickack, int *__counted_by(cap) fds, int cap);
/* An integer environment variable >= 0, or dflt. */
int64_t os_env_int(const char *name _Noescape, int64_t dflt);
/* Milliseconds of CLOCK_MONOTONIC. */
uint64_t os_ms(void);
/* Microseconds of CLOCK_MONOTONIC. */
uint64_t os_us(void);
/* Seconds since the epoch. */
int64_t os_unix(void);
/* "YYYY-MM-DDTHH:MM:SS.mmmZ", UTC now (the schema's created_at default format). */
void os_timestamp(uint8_t *__counted_by(24) out);
/* Locks the binary's code and read-only data in RAM, up to RLIMIT_MEMLOCK (best effort). */
void os_lock_code(void);
void os_usleep(uint32_t us);
/* Bytes free on the filesystem holding `path` (-1 unknown). */
int64_t os_free_bytes(const char *path _Noescape);
/* Writes a line to stderr. */
void os_log(const char *msg _Noescape);
void os_log_int(const char *msg _Noescape, int64_t v);

/* ------------------------------------------------------------------ SQLite (trusted/db.c)
** One connection, used by the loop thread only, plus a checkpoint thread with its own connection. */

/* Opens SQLITE_PATH-style `path`: WAL, synchronous=NORMAL, the unix-excl VFS (with the one-pwrite-per-commit WAL
** shim when walbuf), page cache of cache_kb, prepared statements; warms the write indexes when warm. Then sets up the
** B-tree reads when btree (returns 1 if they are usable). Returns -1 on failure (message printed). */
int db_open(const char *path _Noescape, int cache_kb, int warm, int btree, int walbuf, int pcache);
/* The pass's transaction. db_begin: 1 if a transaction is open (a carried one, or a new BEGIN). */
int db_begin(void);
/* Ends a pass that wrote nothing: the transaction stays open, cursors and all, for the next pass. */
void db_keep(void);
int db_carrying(void);
/* COMMIT (cursors closed first); 1 committed. */
int db_commit(void);
/* ROLLBACK if a transaction is open (cursors closed first). */
void db_rollback(void);
/* SELECT 1: 1 ok. */
int db_health(void);
/* The last error message (a string literal-like static copy). */
const char *_Static db_errmsg(void);
/* WAL frames after the last commit (WAL hook). */
int db_wal_frames(void);

/* INSERT INTO posts: the new id, or -1. ts is created_at. */
int64_t db_create(int64_t uid, const uint8_t *__counted_by(n) body, uint32_t n, const uint8_t *__counted_by(24) ts);
/* INSERT INTO likes ... ON CONFLICT DO NOTHING: 1 new like, 0 already liked, 2 no such post, -1 error. */
int db_like(int64_t uid, int64_t pid, const uint8_t *__counted_by(24) ts);

/* B-tree reads, inside the pass's transaction (db_begin). Each checks the schema cookie. */
/* Starts a read: 0 ok, -1 not usable now (use SQL). */
int db_read_begin(void);
/* The feed's ids, newest first (posts_created_at_id_idx), and each one's like count (likes_post_id_idx).
** Returns how many (0 .. 20), or -1. */
int db_feed_ids(int64_t *__counted_by(20) ids, int64_t *__counted_by(20) likes);
/* Like count of post id, or -1. */
int64_t db_like_count(int64_t id);
/* Positions cursor `pos` (0 .. 19 the feed's n-th post, 20 single-post reads) of the posts table on rowid `id`, and
** copies its record into dst. Returns the record's size (> cap: nothing copied), 0 if there is no such row, -1 error. */
int32_t db_post_record(int pos, int64_t id, uint8_t *__counted_by(cap) dst, uint32_t cap);
/* The same for the users table (cursor pos as above). */
int32_t db_user_record(int pos, int64_t id, uint8_t *__counted_by(cap) dst, uint32_t cap);

/* SQL reads (the reference queries), the fallback and the self-test's reference.
** A row is written to dst as body, created_at, author back to back, their lengths in lens[0..2].
** db_sql_feed_row: first = 1 starts the query; returns 1 row, 0 done, -1 error (the query is reset at 0 / -1).
** db_sql_post: 1 row, 0 no such post, -1 error. -2: dst too small (the query is reset). */
int db_sql_feed_row(int first, int64_t *id, int64_t *likes, uint8_t *__counted_by(cap) dst, uint32_t cap,
                    uint32_t *__counted_by(3) lens);
int db_sql_post(int64_t pid, int64_t *likes, uint8_t *__counted_by(cap) dst, uint32_t cap, uint32_t *__counted_by(3) lens);
/* Up to n ids of the newest posts (for the self-test), via SQL. */
int db_sql_newest(int64_t *__counted_by(n) ids, int n);

/* ------------------------------------------------------------------ checkpoints (trusted/db.c) */

/* Starts the checkpoint thread (its own connection, opened on the first request; nice `nice`). Returns the eventfd
** it signals after each pass, or -1. */
int ck_start(const char *path _Noescape, int nice);
/* Asks for a PASSIVE checkpoint pass; sync: also fdatasync the database after it. */
void ck_request(int sync);
/* The last pass: SQLite's rc, and frames backfilled (-1 unknown). */
int ck_rc(void);
int ck_backfilled(void);
int64_t ck_wall_us(void);
