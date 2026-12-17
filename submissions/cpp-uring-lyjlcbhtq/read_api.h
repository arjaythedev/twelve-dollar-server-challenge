#ifndef WINNOW_READ_API_H
#define WINNOW_READ_API_H
#include "sqlite3.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Optional B-tree read accelerator. All text lengths are bytes, no borrowed
   pointer survives a callback. The caller discards the whole response and
   runs standard prepared SQL on any nonzero result. */
typedef struct WinnowPlan WinnowPlan;
typedef void (*WinnowPost)(void *out, sqlite3_int64 id,
    const unsigned char *body, int body_bytes,
    const unsigned char *created_at, int created_bytes,
    const unsigned char *author, int author_bytes, sqlite3_int64 likes);
WinnowPlan *winnow_plan(sqlite3 *db);
void winnow_free(WinnowPlan *plan);
/* id = 0 for latest twenty, otherwise fetch one by id. Return SQLITE_OK
   when successful, with zero callbacks for missing data. The caller has
   a read transaction open on the same connection for the entire call. */
int winnow_read(WinnowPlan *plan, sqlite3_int64 id, void *out, WinnowPost row);

#ifdef __cplusplus
}
#endif
#endif
