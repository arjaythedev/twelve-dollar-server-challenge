from pathlib import Path
import subprocess
import tempfile
import sys

root = Path(__file__).resolve().parents[1]
source = (Path(sys.argv[1]) if len(sys.argv) > 1 else root / 'src/shim.c').read_text(encoding='utf8')
start = source.index('/* ---- checkpoint state machine')
end = source.index('long long dbx_wal_frames_total(', start)

prefix = r'''#define _POSIX_C_SOURCE 200809L
#include <time.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <assert.h>
#define SQLITE_OK 0
#define SQLITE_CHECKPOINT_PASSIVE 0
typedef struct { int autocommit; } sqlite3;
typedef struct dbx {
  sqlite3 *db, *ckdb;
  _Atomic int wal_frames, ck_state, ck_full, gate_held;
  _Atomic long long wal_frames_total, wal_frames_seen, gate_since;
  long long ck_snapshot_total, ck_retry_after, ck_limit_frames, ck_hold_ns, ck_hold_retry;
  int ck_error, ck_nlog, ck_ndone;
  uint64_t ck_force_calls, ck_force_max_ns, ck_hold_timeouts, ck_resets, ck_hold_calls, ck_rewinds;
  _Atomic uint64_t ck_tail_incomplete;
  _Atomic uint64_t ck_bulk_calls, ck_bulk_errors, ck_bulk_max_ns, ck_bulk_max_backlog;
  _Atomic uint64_t ck_tail_calls, ck_tail_errors, ck_tail_max_ns, ck_tail_max_backlog;
  char *wal_path;
} dbx;
typedef struct {
  int state, wal_frames, held;
  uint64_t force_calls, force_max_ns, tail_incomplete, hold_timeouts, resets;
  long long logical_frames, limit_frames;
  uint64_t hold_calls, rewinds;
  uint64_t bulk_calls, bulk_errors, bulk_max_ns, bulk_max_backlog;
  uint64_t tail_calls, tail_errors, tail_max_ns, tail_max_backlog;
} dbx_checkpoint_stats;
static long long clock_ns = 1000000000LL;
static int calls, ret_rc, ret_log = 100, ret_done = 100;
static long long mono_ns(void) { return clock_ns; }
static int sqlite3_get_autocommit(sqlite3 *db) { return db->autocommit; }
static const char *sqlite3_errmsg(sqlite3 *db) { (void)db; return "stub"; }
#define shim_log(...) ((void)0)
static void usleep(unsigned n) { (void)n; }
static int sqlite3_wal_checkpoint_v2(sqlite3 *db, const char *name, int mode, int *log, int *done) {
  (void)db; (void)name; (void)mode; ++calls; *log = ret_log; *done = ret_done; return ret_rc;
}
'''
tests = r'''
static dbx fresh(sqlite3 *db) {
  dbx h = {0}; h.db = h.ckdb = db; h.wal_frames = 4096;
  h.wal_frames_total = 20000; h.wal_frames_seen = 20000; h.ck_limit_frames = 16384;
  h.ck_hold_ns = CK_HOLD_NS; h.ck_nlog = 100; h.ck_ndone = 100; return h;
}
int main(void) {
  sqlite3 db = {1}; dbx h = fresh(&db);
  assert(dbx_ck_kick(&h) == 1 && calls == 0 && h.ck_state == CK_BULK);
  ret_rc = SQLITE_OK; ret_log = 100; ret_done = 100;
  dbx_ck_run(&h, 0); h.ck_full = 1;
  dbx_checkpoint_stats stats = dbx_ck_stats(&h);
  assert(stats.state == CK_BULK_DONE && stats.bulk_calls == 1 && stats.bulk_errors == 0);
  assert(stats.bulk_max_backlog == 0 && stats.force_calls == 0);
  h.ck_state = CK_BULK_DONE; h.ck_full = 0; h.ck_snapshot_total = 20000; h.ck_nlog = 20000; h.ck_ndone = 19000;
  assert(dbx_ck_kick(&h) == 1 && h.ck_state == CK_TAIL && h.gate_held);
  h.ck_state = CK_TAIL_DONE; h.ck_full = 1; h.ck_snapshot_total = 20000;
  assert(dbx_ck_needs_boundary(&h));
  dbx_ck_run(&h, 1);
  stats = dbx_ck_stats(&h);
  assert(stats.tail_calls == 1 && stats.tail_errors == 0);
  puts("PASS: force dispatch stays off-loop; bulk/tail checkpoint metrics recorded");
  return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='checkpoint-state-') as tmp:
    src = Path(tmp) / 'stub.c'
    exe = Path(tmp) / 'stub'
    src.write_text(prefix + source[start:end] + tests, encoding='utf8')
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Wno-unused-parameter', '-Wno-unused-function', str(src), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
