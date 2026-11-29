#!/usr/bin/env python3
"""Exercise the real C checkpoint state machine with a stub SQLite API.

Contract under test (v2):
  * the event loop never runs a checkpoint itself, even past CK_FORCE_FRAMES;
  * a full backfill resets the gate only after the loop's read transaction is closed;
  * checkpoint state never holds writes.
"""
from pathlib import Path
import subprocess
import sys
import tempfile

shim = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[1] / 'src' / 'shim.c'
source = shim.read_text(encoding='utf-8')
body = source[source.index('#define CK_FORCE_FRAMES'):source.index('long long dbx_wal_frames_total(')]
header = (shim.parent / 'shim.h').read_text(encoding='utf-8')
stats_type = header[header.index('typedef struct dbx_checkpoint_stats {'):
                    header.index('dbx_checkpoint_stats dbx_ck_stats(')]
prefix = r'''
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define SQLITE_OK 0
#define SQLITE_IOERR 10
#define SQLITE_BUSY 5
#define SQLITE_CHECKPOINT_PASSIVE 0
#define shim_log(...) ((void)0)
static int rc, log_frames, done_frames, calls;
static int autocommit = 1;
static int ck_gate_frames(void) { return 16384; }
static long long tick;
static long long mono_ns(void) { return ++tick; }
static void usleep(unsigned n) { (void)n; }
static int sqlite3_get_autocommit(void *db) { (void)db; return autocommit; }

typedef struct dbx {
    void *db, *ckdb;
    _Atomic int wal_frames_seen;
    int ck_nlog, ck_ndone; long long ck_limit_frames, ck_hold_ns, ck_hold_retry; uint64_t ck_hold_calls, ck_rewinds;
    _Atomic int wal_frames, ck_state, ck_full, gate_held;
    _Atomic long long gate_since, wal_frames_total;
    long long ck_snapshot_total, ck_retry_after;
    int ck_error;
    uint64_t ck_force_calls, ck_force_max_ns, ck_hold_timeouts, ck_resets;
    _Atomic uint64_t ck_tail_incomplete;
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
static void test_force_dispatch(void) {
    dbx h = { .wal_frames = CK_FORCE_FRAMES, .wal_frames_total = CK_FORCE_FRAMES };
    calls = 0;
    assert(dbx_ck_kick(&h) == 1);
    assert(calls == 0 && h.ck_state == CK_BULK && h.ck_force_calls == 1);
    assert(h.wal_frames == CK_FORCE_FRAMES);
    dbx_checkpoint_stats stats = dbx_ck_stats(&h);
    assert(stats.force_calls == 1 && stats.force_max_ns == 0);
}

static void test_gate_dispatch(void) {
    dbx h = { .wal_frames = 16384, .wal_frames_total = 16384 };
    calls = 0;
    assert(dbx_ck_kick(&h) == 1);
    assert(calls == 0 && h.ck_state == CK_BULK && h.ck_force_calls == 0);
}

static void test_reset_needs_autocommit(void) {
    dbx h = { .ck_state = CK_TAIL_DONE, .ck_full = 1,
              .ck_snapshot_total = 20000, .wal_frames_total = 20000, .wal_frames = 20000 };
    autocommit = 0;
    assert(dbx_ck_needs_boundary(&h));
    dbx_ck_kick(&h);
    assert(h.ck_state == CK_TAIL_DONE && h.wal_frames == 20000 && h.ck_resets == 0);
    autocommit = 1;
    dbx_ck_kick(&h);
    assert(h.ck_state == CK_IDLE && h.wal_frames == 0 && h.ck_resets == 1);
    assert(!dbx_ck_needs_boundary(&h));
}

static void test_tail_incomplete(void) {
    dbx h = { .ck_state = CK_TAIL };
    log_frames = 200;
    done_frames = 100;
    rc = SQLITE_OK;
    dbx_ck_run(&h, 1);
    assert(h.ck_state == CK_TAIL_DONE && h.ck_tail_incomplete == 1 && !h.ck_full);
    dbx_ck_kick(&h);
    assert(h.ck_state == CK_IDLE && h.ck_retry_after > tick - 1 && h.wal_frames == 0);
}

static void test_never_holds_writes(void) {
    dbx h = { 0 };
    h.ck_state = CK_IDLE;
    assert(dbx_writes_held(&h) == 0);
    h.ck_state = CK_TAIL;
    assert(dbx_writes_held(&h) == 0);
    dbx_checkpoint_stats stats = dbx_ck_stats(&h);
    assert(stats.held == 0 && stats.hold_timeouts == 0);
}

int main(void) {
    test_force_dispatch();
    test_gate_dispatch();
    test_reset_needs_autocommit();
    test_tail_incomplete();
    test_never_holds_writes();
    puts("PASS: force only dispatches, gate dispatch, autocommit-gated reset, incomplete tail backoff, no write hold");
}
'''
with tempfile.TemporaryDirectory(prefix='checkpoint-force-') as tmp:
    filename = Path(tmp) / 'check.c'
    binary = Path(tmp) / 'check'
    filename.write_text(prefix + stats_type + body + checks, encoding='utf-8')
    subprocess.run(['gcc', '-std=c11', '-O2', str(filename), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
