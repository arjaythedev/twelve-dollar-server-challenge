#!/usr/bin/env python3
"""Exercise the real C checkpoint return handling with a stub SQLite API."""
from pathlib import Path
import subprocess
import sys
import tempfile

shim = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[1] / 'src/shim.c'
source = shim.read_text(encoding='utf-8')
body = source[source.index('#define CK_FORCE_FRAMES'):source.index('long long dbx_wal_frames_total(')]
header = (shim.parent / 'shim.h').read_text(encoding='utf-8')
stats_type = header[header.index('typedef struct dbx_checkpoint_stats {'):
                    header.index('dbx_checkpoint_stats dbx_ck_stats(')]
prefix = r'''
#define _POSIX_C_SOURCE 200809L
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <time.h>

#define SQLITE_OK 0
#define SQLITE_IOERR 10
#define SQLITE_BUSY 5
#define SQLITE_CHECKPOINT_PASSIVE 0
#define shim_log(...) ((void)0)
static int rc, log_frames, done_frames, calls;
static int ck_gate_frames(void) { return 16384; }
static long long tick;
static long long mono_ns(void) { return ++tick; }
static void usleep(unsigned n) { (void)n; }
static int sqlite3_get_autocommit(void *db) { (void)db; return 1; }
typedef struct dbx dbx;
static void ck_record_stage(dbx *,int,uint64_t,int,int,int);
typedef struct dbx {
    void *db, *ckdb;
    _Atomic int wal_frames, ck_state, ck_full, gate_held;
    _Atomic long long wal_frames_seen;
    _Atomic long long gate_since, wal_frames_total;
    long long ck_snapshot_total, ck_retry_after;
    int ck_error;
    uint64_t ck_force_calls, ck_force_max_ns, ck_hold_timeouts;
    _Atomic uint64_t ck_tail_incomplete;
    uint64_t ck_resets;
    int ck_nlog, ck_ndone;
    long long ck_limit_frames, ck_hold_ns, ck_hold_retry;
    uint64_t ck_hold_calls, ck_rewinds;
    _Atomic uint64_t ck_bulk_calls, ck_bulk_errors, ck_bulk_max_ns, ck_bulk_max_backlog;
    _Atomic uint64_t ck_tail_calls, ck_tail_errors, ck_tail_max_ns, ck_tail_max_backlog;
} dbx;
static int sqlite3_wal_checkpoint_v2(void *db, const char *name, int mode, int *log, int *done) {
    (void)db;
    assert(strcmp(name, "main") == 0 && mode == SQLITE_CHECKPOINT_PASSIVE);
    ++calls;
    *log = log_frames;
    *done = done_frames;
    return rc;
}
'''
checks = r'''
static void test_background_force_dispatch(void) {
    dbx h = { .wal_frames = CK_FORCE_FRAMES };
    calls = 0;
    assert(dbx_ck_kick(&h) == 1 && calls == 0);
    assert(h.ck_state == CK_BULK && h.ck_force_calls == 1);
    dbx_ck_run(&h, 0);
    dbx_checkpoint_stats stats = dbx_ck_stats(&h);
    assert(stats.state == CK_BULK_DONE && stats.force_calls == 1);
    assert(stats.bulk_calls == 1 && stats.bulk_errors == 0);
}

static void test_tail_timeout_and_metrics(void) {
    dbx h = { .ck_state = CK_TAIL, .gate_held = 1, .gate_since = tick, .ck_hold_ns = CK_HOLD_NS };
    assert(dbx_writes_held(&h));
    tick += CK_HOLD_NS;
    assert(!dbx_writes_held(&h) && !dbx_writes_held(&h));
    dbx_checkpoint_stats stats = dbx_ck_stats(&h);
    assert(stats.state == CK_TAIL && stats.hold_timeouts == 1 && !stats.held);
    log_frames = CK_TAIL_FRAMES * 2;
    done_frames = CK_TAIL_FRAMES;
    dbx_ck_run(&h, 1);
    stats = dbx_ck_stats(&h);
    assert(stats.state == CK_TAIL_DONE && stats.tail_incomplete == 1);
    assert(stats.tail_calls == 1 && stats.tail_max_backlog == CK_TAIL_FRAMES);
}

int main(void) {
    test_background_force_dispatch();
    test_tail_timeout_and_metrics();
}
'''
with tempfile.TemporaryDirectory(prefix='checkpoint-force-') as tmp:
    filename = Path(tmp) / 'check.c'
    binary = Path(tmp) / 'check'
    filename.write_text(prefix + stats_type + body + checks, encoding='utf-8')
    subprocess.run(['gcc', '-std=c11', '-O2', str(filename), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print('PASS: force threshold dispatches background work; tail hold timeout is bounded')
