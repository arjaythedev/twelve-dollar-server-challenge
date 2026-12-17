/* Startup (checked Safe C): configuration from the environment (SPEC.md's variables, plus optional tuning ones), the
** database, the checkpoint thread, the listeners, then the loop. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "server.h"

/* a copy of environment variable `name` (or dflt) in out; returns 1 if it fits */
static int env_str(const char *name, const char *dflt, char *__counted_by(cap) out, size_t cap) {
    const char *_Nullable v = getenv(name);
    int n;
    if (v && v[0]) n = snprintf(out, cap, "%s", v);
    else n = snprintf(out, cap, "%s", dflt);
    return n >= 0 && (size_t)n < cap;
}

int main(void) {
    char path[4096], host[256], secret[1024];
    if (!env_str("SQLITE_PATH", "", path, sizeof path) || !path[0]) {
        os_log("SQLITE_PATH is required");
        return 1;
    }
    env_str("HOST", "0.0.0.0", host, sizeof host);
    env_str("JWT_SECRET", "twelve-dollar-challenge", secret, sizeof secret);
    int64_t port = os_env_int("PORT", 80);

    /* The server's state lives for the life of the process: srv_run never returns, and every early exit below ends
    ** the process, so nothing is freed (exit, not return, is what ends it). */
    struct srv *s = calloc(1, sizeof(struct srv));
    if (!s) return 1;
    srv_config(s);
    size_t sl = strlen(secret);
    jwt_init(&s->key, (const uint8_t *)secret, (uint32_t)sl);

    /* Accepted sockets live in io_uring fixed-file tables, not the descriptor table. Each table may hold up to
    ** RLIMIT_NOFILE entries, so several rings lift the connection ceiling past the 65,535-descriptor limit. */
    uint64_t nofile = os_raise_nofile();
    uint32_t slots = nofile < 65535 ? (uint32_t)nofile : 65535;
    int64_t want_slots = os_env_int("SLOTS", 0); /* for testing ring rollover with small tables */
    if (want_slots >= 64 && want_slots < slots) slots = (uint32_t)want_slots;
    int64_t rings = os_env_int("RINGS", 8);
    if (rings < 1) rings = 1;
    if (rings > MAXRINGS) rings = MAXRINGS;

    int bt = db_open(path, (int)os_env_int("CACHE_KB", 64000), os_env_int("WARM", 1) == 1, os_env_int("BTREE", 1) == 1,
                     os_env_int("WALBUF", 1) == 1, os_env_int("PCACHE", 1) == 1);
    if (bt < 0) exit(1);
    s->use_bt = bt;
    s->started = os_unix();
    s->now = s->started;

    /* The most frames the WAL may hold before writes wait for a pass so that it can rewind: 4 GB of them, or half of
    ** the free space on the database's disk at startup when that is less. */
    int64_t want = os_env_int("HOLDMAX", 1048576);
    int64_t free_b = os_free_bytes(path);
    int64_t cap = free_b > 0 && free_b / 2 / 4120 < want ? free_b / 2 / 4120 : want;
    if (cap < 16384) cap = 16384;
    s->c.wal_cap = cap;
    s->c.hold_max = cap;
    s->c.ck_hold_at = os_env_int("HOLD", cap - cap / 16);

    if (srv_setup(s, slots, (int)rings) != 0) exit(1);
    if (s->use_bt) {
        s->use_bt = srv_selftest(s);
        if (!s->use_bt) os_log("B-tree reads differ from SQL: SQL for every read");
    } else os_log("B-tree reads off: SQL for every read");

    s->c.ck_on = os_env_int("CKPT_THREAD", 1) == 1;
    if (s->c.ck_on) {
        s->ck_efd = ck_start(path, (int)os_env_int("CKNICE", 19));
        if (s->ck_efd < 0) s->c.ck_on = 0;
    }
    int nl = (int)os_env_int("LISTENERS", 8);
    if (nl < 1) nl = 1;
    if (nl > MAXLISTEN) nl = MAXLISTEN;
    s->nl = os_listen(host, (int)port, nl, (int)os_env_int("DEFACC", 0), (int)os_env_int("QUICKACK", 0), s->lfd, MAXLISTEN);
    if (s->nl <= 0) exit(1);
    if (os_env_int("LOCK", 1) == 1) os_lock_code();
    os_log(s->use_bt ? "safec-uring: 1 loop thread, B-tree reads on" : "safec-uring: 1 loop thread, B-tree reads off");
    os_log_int("  port", port);
    os_log_int("  rings", s->nrings);
    os_log_int("  slots per ring", slots);
    os_log_int("  listeners", s->nl);
    os_log_int("  WAL bound (MB)", cap * 4120 >> 20);
    srv_run(s);
}
