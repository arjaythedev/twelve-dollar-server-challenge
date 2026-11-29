from pathlib import Path
import subprocess
import tempfile
import sys
r = Path(__file__).resolve().parents[1]
s = (Path(sys.argv[1]) if len(sys.argv) > 1 else r / 'src/shim.c').read_text(encoding='utf8')
a = s.index('/* ---- checkpoint state machine')
b = s.index('/* The author lookups', a)
pre = r'''#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <assert.h>
#define SQLITE_OK 0
#define SQLITE_CHECKPOINT_PASSIVE 0
typedef struct { int autocommit; } sqlite3;
typedef struct dbx { sqlite3 *db,*ckdb; _Atomic int wal_frames_seen; int ck_nlog,ck_ndone; long long ck_limit_frames,ck_hold_ns,ck_hold_retry; uint64_t ck_hold_calls,ck_rewinds; _Atomic int wal_frames,ck_state,ck_full,gate_held; _Atomic long long wal_frames_total,gate_since; long long ck_snapshot_total,ck_retry_after; int ck_error; uint64_t ck_force_calls,ck_force_max_ns,ck_hold_timeouts,ck_resets; _Atomic uint64_t ck_tail_incomplete; char *wal_path; } dbx;
typedef struct { int state,wal_frames,held; long long logical_frames,limit_frames; uint64_t hold_calls,rewinds; uint64_t force_calls,force_max_ns,tail_incomplete,hold_timeouts,resets; } dbx_checkpoint_stats;
static long long clock_ns=1000000000LL;
static int calls,ret_rc,ret_log=100,ret_done=100;
static long long mono_ns(void){return clock_ns;}
static int sqlite3_get_autocommit(sqlite3 *db){return db->autocommit;}
static const char *sqlite3_errmsg(sqlite3 *db){return "stub";}
#define shim_log(...) ((void)0)
static void usleep(int n){(void)n;}
static int sqlite3_wal_checkpoint_v2(sqlite3 *db,const char *name,int mode,int *log,int *done){(void)db;(void)name;(void)mode;calls++;*log=ret_log;*done=ret_done;return ret_rc;}
'''
tests = r'''
static dbx fresh(sqlite3 *db){dbx h={0};h.db=h.ckdb=db;h.wal_frames=20000;h.wal_frames_total=20000;return h;}
int main(void){sqlite3 db={1};dbx h=fresh(&db);
// 1. Stale full snapshot: keep the estimate and back off.
h=fresh(&db);h.ck_state=CK_TAIL_DONE;h.ck_full=1;h.ck_snapshot_total=19999;
dbx_ck_kick(&h);assert(h.wal_frames==20000 && h.ck_state==CK_IDLE && h.ck_retry_after>clock_ns && h.ck_resets==0);
// 2. Clean full tail with no open transaction: reset immediately and count it.
h=fresh(&db);h.ck_state=CK_TAIL_DONE;h.ck_full=1;h.ck_snapshot_total=20000;
dbx_ck_kick(&h);assert(h.wal_frames==0 && h.ck_state==CK_IDLE && h.ck_resets==1 && !h.ck_retry_after);
// 2b. The BULK_DONE fast path counts its reset too.
h=fresh(&db);h.ck_state=CK_BULK_DONE;h.ck_full=1;h.ck_snapshot_total=20000;db.autocommit=1;
dbx_ck_kick(&h);assert(h.wal_frames==0 && h.ck_state==CK_IDLE && h.ck_resets==1);
// 3. An open read transaction must not be zeroed away: its read lock would block WAL recycle.
h=fresh(&db);h.ck_state=CK_TAIL_DONE;h.ck_full=1;h.ck_snapshot_total=20000;db.autocommit=0;
assert(dbx_ck_needs_boundary(&h));
dbx_ck_kick(&h);assert(h.wal_frames==20000 && h.ck_state==CK_TAIL_DONE && h.ck_resets==0);
db.autocommit=1;dbx_ck_kick(&h);assert(h.wal_frames==0 && h.ck_state==CK_IDLE && h.ck_resets==1 && !dbx_ck_needs_boundary(&h));
// 4. BULK_DONE also waits for the window transaction; then TAIL is dispatched.
h=fresh(&db);h.ck_state=CK_BULK_DONE;h.ck_full=0;db.autocommit=0;
assert(dbx_ck_needs_boundary(&h));assert(!dbx_ck_kick(&h) && h.ck_state==CK_BULK_DONE);
db.autocommit=1;assert(dbx_ck_kick(&h) && h.ck_state==CK_TAIL);assert(!dbx_ck_needs_boundary(&h));
// 5. A failed BULK does not enter TAIL.
h=fresh(&db);h.ck_state=CK_BULK_DONE;h.ck_error=1;db.autocommit=1;
assert(!dbx_ck_kick(&h) && h.ck_state==CK_IDLE && h.ck_retry_after>clock_ns);
// 6. The force path only dispatches: no checkpoint call on the event loop.
h=fresh(&db);h.wal_frames=CK_FORCE_FRAMES;calls=0;
assert(dbx_ck_kick(&h)==1 && calls==0 && h.ck_state==CK_BULK && h.ck_force_calls==1 && h.wal_frames==CK_FORCE_FRAMES);
// 7. Normal gate dispatch is unchanged; the worker publishes its snapshot and errors.
h=fresh(&db);assert(dbx_ck_kick(&h)==1 && h.ck_state==CK_BULK && h.ck_force_calls==0);
h=fresh(&db);h.ck_state=CK_BULK;ret_rc=10;dbx_ck_run(&h,0);assert(h.ck_state==CK_BULK_DONE && h.ck_error && h.ck_snapshot_total==20000);ret_rc=0;
// 8. Normal admission is open when no near-limit gate is armed.
h=fresh(&db);h.gate_held=0;assert(dbx_writes_held(&h)==0);
// Near-limit, live residual <=2k: arm exactly one bounded tail hold.
h=fresh(&db);h.ck_state=CK_BULK_DONE;h.ck_limit_frames=10000;h.ck_hold_ns=150000000;
h.wal_frames_seen=20000;h.ck_nlog=20000;h.ck_ndone=19000;db.autocommit=1;
assert(dbx_ck_kick(&h) && h.ck_state==CK_TAIL && dbx_writes_held(&h));
assert(h.ck_hold_calls==1 && dbx_ck_needs_boundary(&h));
clock_ns+=150000000;assert(!dbx_writes_held(&h) && h.ck_hold_timeouts==1);
assert(!dbx_writes_held(&h) && h.ck_hold_timeouts==1 && h.ck_hold_retry>clock_ns);
// A stale-small tail must not hold when writes added a large live tail.
h=fresh(&db);h.ck_state=CK_BULK_DONE;h.ck_limit_frames=10000;h.ck_hold_ns=150000000;
h.wal_frames_seen=25000;h.ck_nlog=20000;h.ck_ndone=19999;
assert(dbx_ck_kick(&h) && !dbx_writes_held(&h));
// Below watermark never holds even when the tail is tiny.
h=fresh(&db);h.ck_state=CK_BULK_DONE;h.ck_limit_frames=30000;h.ck_hold_ns=150000000;
h.wal_frames_seen=20000;h.ck_nlog=20000;h.ck_ndone=19999;
assert(dbx_ck_kick(&h) && !dbx_writes_held(&h));
// Success while held keeps gate until main read boundary, then releases it.
h=fresh(&db);h.ck_state=CK_TAIL_DONE;h.ck_full=1;h.ck_snapshot_total=20000;
h.gate_held=1;h.ck_hold_ns=150000000;h.gate_since=clock_ns;db.autocommit=0;
assert(dbx_ck_needs_boundary(&h));dbx_ck_kick(&h);assert(h.gate_held && h.ck_state==CK_TAIL_DONE);
db.autocommit=1;dbx_ck_kick(&h);assert(!h.gate_held && h.ck_state==CK_IDLE && h.ck_resets==1);
// Cooldown and explicit disable suppress repeated admission holds.
h=fresh(&db);h.ck_state=CK_BULK_DONE;h.ck_limit_frames=10000;h.ck_hold_ns=150000000;
h.wal_frames_seen=20000;h.ck_nlog=20000;h.ck_ndone=19999;h.ck_hold_retry=clock_ns+1;
assert(dbx_ck_kick(&h) && !h.gate_held && h.ck_hold_calls==0);
h=fresh(&db);h.ck_state=CK_BULK_DONE;h.ck_limit_frames=10000;h.ck_hold_ns=0;
h.wal_frames_seen=20000;h.ck_nlog=20000;h.ck_ndone=19999;
assert(dbx_ck_kick(&h) && !h.gate_held);
// Failed/partial held completion releases admission and backs off.
h=fresh(&db);h.ck_state=CK_TAIL_DONE;h.ck_error=1;h.gate_held=1;
dbx_ck_kick(&h);assert(!h.gate_held && h.ck_state==CK_IDLE && h.ck_hold_retry>clock_ns);
// A full old snapshot can still require a held tail after concurrent writes.
h=fresh(&db);h.ck_state=CK_BULK_DONE;h.ck_full=1;h.ck_snapshot_total=19999;
h.ck_limit_frames=10000;h.ck_hold_ns=150000000;h.wal_frames_seen=20000;h.ck_nlog=19999;h.ck_ndone=19999;
assert(dbx_ck_kick(&h) && h.gate_held);
puts("PASS: snapshot/boundary, background-only dispatch, near-limit live-tail hold, timeout, cooldown, disabled hold and failed completion");return 0;}
'''
with tempfile.TemporaryDirectory(prefix='checkpoint-state-') as tmp:
    src = Path(tmp) / 'stub.c'
    exe = Path(tmp) / 'stub'
    src.write_text(pre + s[a:b] + tests, encoding='utf8')
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Wno-unused-parameter', '-Wno-unused-function', str(src), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
