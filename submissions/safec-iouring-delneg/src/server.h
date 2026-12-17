/* The server's state (checked Safe C). One struct, owned by main, passed by pointer: Safe C has no mutable globals. */
#pragma once
#include "app.h"

#define MAXRINGS 16
#define MAXLISTEN 16

struct conn {
    struct obuf *_Owned _Nullable out;                 /* answers built and not sent yet (in order) */
    uint8_t *_Owned _Nullable __counted_by(in_cap) in; /* bytes of a request split across receives */
    uint32_t in_cap;
    uint32_t in_len;
    uint32_t gen;
    int32_t queued; /* requests read and not answered yet */
    int32_t held;   /* of those, in the held queue */
    uint8_t fl;
};

struct req {
    uint32_t cid, gen, ms;
    uint8_t route, err, close, held;
    int64_t id, uid;
    uint32_t name_off, name_len, body_off, body_len; /* in the arena (held: the held queue's arena) */
};

struct ringst {
    uint32_t live;
    uint32_t rq_head, rq_len; /* connections waiting for a receive to be re-armed (ENOBUFS) */
    int32_t accept_armed;
    uint8_t full, active, high;
};

/* settings: env vars, for measuring; the defaults are what start.sh runs */
struct cfg {
    uint32_t bufs, bufsz, answers, wwin, lifo, lifo_cap, lifo_min, lifo_age, one_write, wq_max, rearm_max, ck_pass;
    int64_t wal_cap, ck_hold_at, hold_rem, hold_max, hold_ms, hold_ride_ms, hold_yield_us, hold_yield_after;
    uint32_t batch_n, batch_wait_us, batch_thresh, pool_cap, pool_max, cq, stats, taskrun_flag, carry, ck_on;
};

struct srv {
    struct cfg c;
    struct hmac_key key;
    /* connections, by id = ring * slots + fixed-file slot */
    struct conn *_Owned _Nullable __counted_by(nconn) conns;
    uint32_t nconn;
    /* the batch: requests read and not answered yet, reqs[req_head .. nreq), oldest first */
    struct req *_Owned _Nullable __counted_by(req_cap) reqs;
    uint32_t req_cap, req_head, nreq;
    /* the held queue: requests waiting out a write hold, wq[wq_head .. wq_head + wq_len), oldest first */
    struct req *_Owned _Nullable __counted_by(wq_cap) wq;
    uint32_t wq_cap, wq_head, wq_len;
    /* request strings (new posts' text, token usernames) of the batch, of the held queue, and a spare */
    uint8_t *_Owned _Nullable __counted_by(arena_cap) arena;
    uint32_t arena_cap, arena_len;
    uint8_t *_Owned _Nullable __counted_by(warena_cap) warena;
    uint32_t warena_cap, warena_len;
    uint8_t *_Owned _Nullable __counted_by(harena_cap) harena;
    uint32_t harena_cap;
    /* connections with answers this pass */
    uint32_t *_Owned _Nullable __counted_by(dirty_cap) dirty;
    uint32_t dirty_cap, ndirty;
    /* re-arm queues: ring k's are rq[k * slots .. (k + 1) * slots) */
    uint32_t *_Owned _Nullable __counted_by(rq_cap) rq;
    uint32_t rq_cap;
    struct cqe *_Owned _Nullable __counted_by(cqe_cap) cqes;
    uint32_t cqe_cap;
    /* response buffers not in use */
    struct obuf *_Owned _Nullable pool;
    uint32_t npool;
    /* the SQL fallback's row buffer */
    uint8_t *_Owned _Nullable __counted_by(sql_cap) sqlbuf;
    uint32_t sql_cap;

    struct ringst R[MAXRINGS];
    int lfd[MAXLISTEN];
    int nl;
    uint32_t slots, margin, high_water, low_gap;
    int nrings, nrings_wanted;
    int use_bt;
    int ck_efd;

    uint32_t nrearm, pass_ms, last_write_ms, n_held_now;
    int64_t now, started, uptime;
    uint64_t last_utc;
    /* checkpoints */
    int ck_busy, ck_hold, ck_ride, ck_rewind;
    int64_t ck_from, ck_backfilled;
    uint64_t ck_clock;
    /* stats */
    uint64_t nobufs, acc_err, wait_errs, passes, answered, commits, commit_us, commit_max;
    int32_t last_acc_err;
    uint32_t max_batch;
    int64_t last_stats;
};

/* server.c */
void srv_config(struct srv *s);
int srv_setup(struct srv *s, uint32_t slots, int nrings);
_Noreturn void srv_run(struct srv *s);
/* the startup self-test: B-tree reads give what SQL gives, byte for byte (1 = same) */
int srv_selftest(struct srv *s);
