from pathlib import Path
import subprocess
import tempfile
import sys
r=Path(__file__).resolve().parents[1]
s=(Path(sys.argv[1]) if len(sys.argv)>1 else r/'src/shim.c').read_text(encoding='utf8')
a=s.index('/* ---- checkpoint state machine');b=s.index('/* The author lookups',a)
pre=r'''#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <assert.h>
#define SQLITE_OK 0
#define SQLITE_CHECKPOINT_PASSIVE 0
typedef struct { int autocommit; } sqlite3;
typedef struct dbx { sqlite3 *db,*ckdb; _Atomic int wal_frames,ck_state,ck_full,gate_held; _Atomic long long wal_frames_total,gate_since; long long ck_snapshot_total,ck_retry_after; int ck_error; uint64_t ck_force_calls,ck_force_max_ns,ck_hold_timeouts; _Atomic uint64_t ck_tail_incomplete; } dbx;
typedef struct { int state,wal_frames,held; uint64_t force_calls,force_max_ns,tail_incomplete,hold_timeouts; } dbx_checkpoint_stats;
static long long clock_ns=1000000000LL;
static int calls,ret_rc,ret_log=100,ret_done=100;
static long long mono_ns(void){return clock_ns;}
static int sqlite3_get_autocommit(sqlite3 *db){return db->autocommit;}
static const char *sqlite3_errmsg(sqlite3 *db){return "stub";}
#define shim_log(...) ((void)0)
static void usleep(int n){}
static int sqlite3_wal_checkpoint_v2(sqlite3 *db,const char *name,int mode,int *log,int *done){calls++;*log=ret_log;*done=ret_done;return ret_rc;}
'''
tests=r'''
static dbx fresh(sqlite3 *db){dbx h={0};h.db=h.ckdb=db;h.wal_frames=20000;h.wal_frames_total=20000;return h;}
int main(void){sqlite3 db={1};dbx h=fresh(&db);
// Full result from an older snapshot must preserve the current frame count.
h.ck_state=CK_TAIL_DONE;h.ck_full=1;h.gate_held=1;h.ck_snapshot_total=19999;
dbx_ck_kick(&h);assert(h.wal_frames==20000 && h.ck_state==CK_IDLE && !h.gate_held);assert(h.ck_retry_after>clock_ns);
// Even a same-progress full result is conservative after hold timeout.
h=fresh(&db);h.ck_state=CK_TAIL_DONE;h.ck_full=1;h.ck_snapshot_total=20000;
dbx_ck_kick(&h);assert(h.wal_frames==20000 && h.ck_retry_after>clock_ns);
// Stable full tail completes normally.
h=fresh(&db);h.ck_state=CK_TAIL_DONE;h.ck_full=1;h.gate_held=1;h.ck_snapshot_total=20000;
dbx_ck_kick(&h);assert(h.wal_frames==0 && h.ck_retry_after==0);
// An open window transaction cannot enter TAIL; after commit it can.
h=fresh(&db);h.ck_state=CK_BULK_DONE;db.autocommit=0;
assert(!dbx_ck_kick(&h) && h.ck_state==CK_BULK_DONE && !h.gate_held);
db.autocommit=1;assert(dbx_ck_kick(&h) && h.ck_state==CK_TAIL && h.gate_held);
// Failed BULK does not trigger a doomed tail.
h=fresh(&db);h.ck_state=CK_BULK_DONE;h.ck_error=1;
assert(!dbx_ck_kick(&h) && h.ck_state==CK_IDLE && !h.gate_held && h.ck_retry_after>clock_ns);
// Force partial/error cannot synchronously retry on every loop pass.
h=fresh(&db);h.wal_frames=70000;ret_done=50;ret_rc=0;calls=0;
dbx_ck_kick(&h);assert(calls==1 && h.wal_frames==70000);
dbx_ck_kick(&h);assert(calls==1);
clock_ns+=CK_HOLD_NS;dbx_ck_kick(&h);assert(calls==2);
clock_ns+=CK_HOLD_NS;ret_rc=10;dbx_ck_kick(&h);assert(calls==3 && h.wal_frames==70000);
dbx_ck_kick(&h);assert(calls==3);
// Worker snapshots submitted progress and returns errors explicitly.
h=fresh(&db);h.ck_state=CK_BULK;dbx_ck_run(&h,0);assert(h.ck_state==CK_BULK_DONE && h.ck_error && h.ck_snapshot_total==20000);
puts("PASS: stale snapshot, timeout, clean completion, transaction boundary, bulk error, force partial/error backoff, worker publication");return 0;}
'''
with tempfile.TemporaryDirectory(prefix='checkpoint-state-') as tmp:
    src=Path(tmp)/'stub.c'
    exe=Path(tmp)/'stub'
    src.write_text(pre+s[a:b]+tests,encoding='utf8')
    subprocess.run(['cc','-std=c11','-Wall','-Wextra','-Wno-unused-parameter','-Wno-unused-function',str(src),'-o',str(exe)],check=True)
    subprocess.run([str(exe)],check=True)
