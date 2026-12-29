#pragma once
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct dbx dbx;

struct dbx_post {
  long long id;
  long long uid;
  const unsigned char* body;
  unsigned blen;
  const unsigned char* created;
  unsigned clen;
};

enum { DBX_FOUND = 1, DBX_MISSING = 0, DBX_ERR = -1 };

dbx* dbx_open(const char* path, char* err, int errcap);
void dbx_close(dbx* h);

/* transaction state */
int dbx_ensure_read(dbx* h);
int dbx_has_writes(dbx* h);
int dbx_end_pass(dbx* h, int force);
int dbx_in_tx(dbx* h);
int dbx_feed_table_ok(dbx* h);
int dbx_health(dbx* h, char* err, int errcap);
int dbx_post_exists(dbx* h, long long pid);

/* cursor-based fast reads (caller writes JSON before the next cursor move) */
struct dbx_feed_row {
  long long id;
  long long uid;
  unsigned long long likes;
  const unsigned char* body;
  unsigned blen;
  const unsigned char* created;
  unsigned clen;
  const unsigned char* author;
  unsigned alen;
};
int dbx_feed_fetch(dbx* h, struct dbx_feed_row out[20]);
int dbx_feed_hi(dbx* h, long long* hi);
int dbx_feed_likes(dbx* h, long long lo, long long hi, unsigned long long* tally, int span);
int dbx_post_slot(dbx* h, long long pid, int slot, struct dbx_post* out);
int dbx_user_slot(dbx* h, long long uid, int slot, const unsigned char** name, unsigned* len);
int dbx_likes_post(dbx* h, long long pid, int slot, unsigned long long* count);
int dbx_post_fast(dbx* h, long long pid, struct dbx_post* out, const unsigned char** auth,
                  unsigned* alen, unsigned long long* likes);

/* SQL fallbacks (close manual cursors first) */
int dbx_sql_post(dbx* h, long long pid, struct dbx_post* out, const unsigned char** auth,
                 unsigned* alen, unsigned long long* likes);
void dbx_sql_post_end(dbx* h);
int dbx_sql_feed_begin(dbx* h);
int dbx_sql_feed_next(dbx* h, struct dbx_post* out, const unsigned char** auth, unsigned* alen,
                      unsigned long long* likes);
void dbx_sql_feed_end(dbx* h);

/* phase 2 writes */
void dbx_phase2_begin(dbx* h);
long long dbx_insert_post(dbx* h, long long uid, const unsigned char* body, int blen,
                          const char created24[24]);
int dbx_insert_like(dbx* h, long long uid, long long pid, const char created24[24]);

/* checkpoint / WAL */
void dbx_ck_tick(dbx* h, long long now_ns);
int dbx_writes_held(dbx* h);
int dbx_ck_should_yield(dbx* h, long long now_ns);
int dbx_ck_efd(dbx* h);
long long dbx_ck_frames(dbx* h);
void dbx_ck_stats(dbx* h, char* buf, int cap);

#ifdef __cplusplus
}
#endif
