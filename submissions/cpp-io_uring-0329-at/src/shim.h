#pragma once
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct dbx dbx;
void dbx_set_logger(void (*cb)(const char *, size_t));

enum { DBX_POSTS = 0, DBX_USERS = 1, DBX_FEED_IDX = 2, DBX_LIKES_IDX = 3 };

dbx *dbx_open(const char *path, char *err, int n);
void dbx_close(dbx *h);

int dbx_begin(dbx *h);
int dbx_commit(dbx *h);
int dbx_health(dbx *h, char *err, int n);
int dbx_users_seek_many(dbx *h, const long long *ids, int n, unsigned char *buf, unsigned *lens);
int dbx_ck_kick(dbx *h);
int dbx_ck_needs_boundary(dbx *h); /* Close the current transaction before advancing. */
int dbx_ck_wants(dbx *h, int tail);
void dbx_ck_run(dbx *h, int tail);
int dbx_writes_held(dbx *h);

typedef struct dbx_checkpoint_stats {
  int state; /* 0 idle, 1 bulk, 2 bulk done, 3 tail, 4 tail done */
  int wal_frames; /* Scheduler estimate, reset after full backfill. */
  int held;
  uint64_t force_calls, force_max_ns;
  uint64_t tail_incomplete; /* TAIL returned an error or only partially backfilled. */
  uint64_t hold_timeouts; /* Gate actually opened due to an expired deadline. */
  long long logical_frames, limit_frames;
  uint64_t hold_calls, rewinds;
  uint64_t resets; /* Full backfills that were followed by an early commit. */
  uint64_t bulk_calls, bulk_errors, bulk_max_ns, bulk_max_backlog;
  uint64_t tail_calls, tail_errors, tail_max_ns, tail_max_backlog;
} dbx_checkpoint_stats;
dbx_checkpoint_stats dbx_ck_stats(dbx *h); /* Event-loop snapshot. */
/* 当前 WAL 里的帧数（兼作闸门计数，检查点拷完会被清零）。 */
long long dbx_wal_frames_now(dbx *h);
long long dbx_wal_frames_total(dbx *h);
/* 磁盘上 -wal 的实际字节数；影子计数脱钩时用来核对。 */
long long dbx_wal_bytes(dbx *h);

int dbx_first(dbx *h, int c);
int dbx_seek(dbx *h, int c, long long rowid);
long long dbx_key(dbx *h, int c);
int dbx_seek_ge_table(dbx *h, int c, long long key);
int dbx_seek_ge(dbx *h, int c, long long key);
int dbx_next(dbx *h, int c);
int dbx_last(dbx *h, int c);
int dbx_prev(dbx *h, int c);
const unsigned char *dbx_record(dbx *h, int c, unsigned *len);

long long dbx_likes(dbx *h, long long post_id);
int dbx_likes_many(dbx *h, const long long *ids, int n, unsigned *counts);

int dbx_insert_post(dbx *h, long long uid, const char *body, int n, long long *id, char *created,
                    int *clen);
int dbx_insert_like(dbx *h, long long uid, long long pid);

#ifdef __cplusplus
}
#endif
