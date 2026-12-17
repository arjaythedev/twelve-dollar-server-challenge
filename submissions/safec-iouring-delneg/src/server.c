/* The server (checked Safe C): one thread drives every io_uring ring. Multishot accept into fixed-file tables (several
** rings lift the connection ceiling past the 65,535-descriptor limit), multishot receive into provided-buffer rings,
** requests parsed as they arrive, one SQLite transaction per loop pass, and no response handed to the kernel before its
** pass's COMMIT. Ported from the author's fsharp-uring-delneg Server.fs; the policies (accept high-water marks, bounded
** re-arms, answers per pass, newest-first under backlog, the write window, held writes, checkpoint holds) are its. */
#include <stdlib.h>
#include <string.h>

#include "server.h"

/* ------------------------------------------------------------------ constants */

#define MAX_REQ 16384u
#define REC_CAP 4096u
#define UREC_CAP 1024u

/* user_data: type << 56 | gen << 32 | slot */
enum { UD_ACCEPT = 1, UD_RECV = 2, UD_SEND = 3, UD_CLOSE = 4, UD_CKPT = 6 };
#define NOGEN 0xFFFFFFu
static uint64_t mkud(uint64_t t, uint32_t slot, uint32_t gen) { return t << 56 | (uint64_t)(gen & 0xFFFFFFu) << 32 | slot; }
static uint32_t ud_type(uint64_t u) { return (uint32_t)(u >> 56); }
static uint32_t ud_gen(uint64_t u) { return (uint32_t)(u >> 32) & 0xFFFFFFu; }
static uint32_t ud_slot(uint64_t u) { return (uint32_t)u; }

enum { F_LIVE = 1, F_RECV = 2, F_SENDING = 4, F_CLOSEAFTER = 8, F_DIRTY = 16, F_REARM = 32 };
enum { R_ERR, R_HEALTH, R_FEED, R_POST, R_CREATE, R_LIKE };
enum { E_NOTFOUND, E_BADID, E_NOPOST, E_NOTOKEN, E_BADTOKEN, E_BADPAYLOAD, E_BADJSON, E_NOBODY, E_LONGBODY, E_INTERNAL };

#define CQE_F_BUFFER 1u
#define CQE_F_MORE 2u
#define ENOBUFS_ 105
#define ECANCELED_ 125

/* errors: SPEC.md's messages */
static const uint8_t ERR_NOTFOUND[21] = "{\"error\":\"not found\"}";
static const uint8_t ERR_BADID[27] = "{\"error\":\"invalid post id\"}";
static const uint8_t ERR_NOPOST[26] = "{\"error\":\"post not found\"}";
static const uint8_t ERR_NOTOKEN[32] = "{\"error\":\"missing bearer token\"}";
static const uint8_t ERR_BADTOKEN[36] = "{\"error\":\"invalid or expired token\"}";
static const uint8_t ERR_BADPAYLOAD[33] = "{\"error\":\"invalid token payload\"}";
static const uint8_t ERR_BADJSON[31] = "{\"error\":\"malformed JSON body\"}";
static const uint8_t ERR_NOBODY[28] = "{\"error\":\"body is required\"}";
static const uint8_t ERR_LONGBODY[47] = "{\"error\":\"body must be at most 500 characters\"}";
static const uint8_t ERR_INTERNAL[33] = "{\"error\":\"internal server error\"}";

static const uint8_t S200[17] = "HTTP/1.1 200 OK\r\n";
static const uint8_t S201[22] = "HTTP/1.1 201 Created\r\n";
static const uint8_t S400[26] = "HTTP/1.1 400 Bad Request\r\n";
static const uint8_t S401[27] = "HTTP/1.1 401 Unauthorized\r\n";
static const uint8_t S404[24] = "HTTP/1.1 404 Not Found\r\n";
static const uint8_t S500[36] = "HTTP/1.1 500 Internal Server Error\r\n";
static const uint8_t S503[34] = "HTTP/1.1 503 Service Unavailable\r\n";
static const uint8_t H_CTYPE[48] = "Content-Type: application/json\r\nContent-Length: ";
static const uint8_t H_END[4] = "\r\n\r\n";
static const uint8_t H_END_CLOSE[23] = "\r\nConnection: close\r\n\r\n";

static const uint8_t J_HEALTH[36] = "{\"status\":\"ok\",\"db\":\"ok\",\"uptime_s\":";
static const uint8_t J_DEGRADED[48] = "{\"status\":\"degraded\",\"db\":\"unreachable\",\"error\":";
static const uint8_t J_POST_OPEN[8] = "{\"post\":";
static const uint8_t J_FEED_OPEN[10] = "{\"posts\":[";
static const uint8_t J_FEED_CLOSE[2] = "]}";
static const uint8_t J_LIKED[30] = "{\"liked\":true,\"already_liked\":";
static const uint8_t J_TRUE[4] = "true";
static const uint8_t J_FALSE[5] = "false";
static const uint8_t J_POST_ID[11] = ",\"post_id\":";

static const uint8_t M_GET[3] = "GET", M_POST[4] = "POST";
static const uint8_t P_FEED[5] = "/feed", P_POSTS[6] = "/posts", P_HEALTH[7] = "/health", P_LIKE[5] = "/like";
static const uint8_t K_BEARER[7] = "Bearer ";
static const uint8_t H_CL[14] = "content-length", H_AUTH[13] = "authorization", H_CONN[10] = "connection",
                     H_TE[17] = "transfer-encoding";
static const uint8_t V_CLOSE[5] = "close", V_KEEPALIVE[10] = "keep-alive";

/* ------------------------------------------------------------------ small helpers */

static int eq(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t at, uint32_t len, const uint8_t *__counted_by(m) w,
              uint32_t m) {
    if (len != m || at > n || len > n - at) return 0;
    return memcmp(p + at, w, m) == 0;
}

/* ASCII case-insensitive equality of p[at .. at + len) with the lower-case word w */
static int ieq(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t at, uint32_t len, const uint8_t *__counted_by(m) w,
               uint32_t m) {
    if (len != m || at > n || len > n - at) return 0;
    for (uint32_t i = 0; i < m; i++) {
        uint8_t c = p[at + i];
        if (c >= 'A' && c <= 'Z') c = (uint8_t)(c + 32);
        if (c != w[i]) return 0;
    }
    return 1;
}

/* index of the first c in p[from .. to), or ERRV */
static uint32_t find(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t from, uint32_t to, uint8_t c) {
    if (to > n) to = n;
    for (uint32_t i = from; i < to; i++)
        if (p[i] == c) return i;
    return ERRV;
}

/* end of the head: the index after "\r\n\r\n" in p[from .. n), or ERRV */
static uint32_t head_end(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t from) {
    uint32_t i = from;
    while (n - i >= 4) {
        uint32_t r = find(p, n, i, n - 3, '\r');
        if (r == ERRV) return ERRV;
        if (p[r + 1] == '\n' && p[r + 2] == '\r' && p[r + 3] == '\n') return r + 4;
        i = r + 1;
    }
    return ERRV;
}

/* a positive decimal id of at most 18 digits in p[from .. to), or -1 */
static int64_t parse_id(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t from, uint32_t to) {
    if (to > n || from >= to || to - from > 18) return -1;
    int64_t v = 0;
    for (uint32_t i = from; i < to; i++) {
        if (p[i] < '0' || p[i] > '9') return -1;
        v = v * 10 + (p[i] - '0');
    }
    return v > 0 ? v : -1;
}

/* JavaScript's String.prototype.trim whitespace (WhiteSpace and LineTerminator) as UTF-8: the length of the one
** starting at p[i], or 0 */
static uint32_t ws_at(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t i) {
    if (i >= n) return 0;
    uint8_t c = p[i];
    if (c == ' ' || (c >= 9 && c <= 13)) return 1;
    if (c == 0xC2) return n - i >= 2 && p[i + 1] == 0xA0 ? 2 : 0;
    if (n - i < 3) return 0;
    uint8_t c1 = p[i + 1], c2 = p[i + 2];
    if (c == 0xE1) return c1 == 0x9A && c2 == 0x80 ? 3 : 0;
    if (c == 0xE2) {
        if (c1 == 0x80 && (c2 <= 0x8A || c2 == 0xA8 || c2 == 0xA9 || c2 == 0xAF)) return 3;
        return c1 == 0x81 && c2 == 0x9F ? 3 : 0;
    }
    if (c == 0xE3) return c1 == 0x80 && c2 == 0x80 ? 3 : 0;
    if (c == 0xEF) return c1 == 0xBB && c2 == 0xBF ? 3 : 0;
    return 0;
}

/* the length of the whitespace character that ends p[from .. e), or 0 */
static uint32_t ws_before(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t from, uint32_t e) {
    if (e > n || e <= from) return 0;
    uint8_t c = p[e - 1];
    if (c == ' ' || (c >= 9 && c <= 13)) return 1;
    if (c < 0x80) return 0;
    for (uint32_t k = 2; k <= 3; k++)
        if (e - from >= k && ws_at(p, e, e - k) == k) return k;
    return 0;
}

/* ------------------------------------------------------------------ response buffers */

static struct obuf *_Owned pool_take(struct srv *s) {
    struct obuf *_Owned _Nullable pb = _Take(s->pool);
    if (pb) {
        s->pool = _Take(pb->next);
        s->npool--;
        pb->start = OB_HEAD;
        pb->end = OB_HEAD;
        return pb;
    }
    struct obuf *b = calloc(1, sizeof(struct obuf));
    if (!b) abort();
    uint8_t *p = malloc(s->c.pool_cap);
    if (!p) abort();
    _Set(b->p, b->cap, p, s->c.pool_cap);
    b->start = OB_HEAD;
    b->end = OB_HEAD;
    return b;
}

static void pool_give(struct srv *s, struct obuf *_Owned b) {
    /* a buffer in use has no next; one that has goes back too */
    struct obuf *_Owned _Nullable nx = _Take(b->next);
    if (nx) pool_give(s, nx);
    if (s->npool >= s->c.pool_max || b->cap > 4 * s->c.pool_cap) {
        /* big buffers are not kept: a rare large response goes back to the allocator */
        free(_Take(b->p));
        free(b);
        return;
    }
    b->next = _Take(s->pool);
    s->pool = b;
    s->npool++;
}

static void pool_give_opt(struct srv *s, struct obuf *_Owned _Nullable b) {
    if (b) pool_give(s, b);
}

/* ------------------------------------------------------------------ connections */

static int ring_of(const struct srv *s, uint32_t cid) { return (int)(cid / s->slots); }
static uint32_t slot_of(const struct srv *s, uint32_t cid) { return cid % s->slots; }

static void arm_recv(struct srv *s, uint32_t cid) {
    if (cid >= s->nconn || !s->conns) return;
    struct conn *c = &s->conns[cid];
    ur_recv(ring_of(s, cid), slot_of(s, cid), mkud(UD_RECV, slot_of(s, cid), c->gen));
    c->fl |= F_RECV;
}

static void submit_close(struct srv *s, uint32_t cid) {
    if (cid >= s->nconn || !s->conns) return;
    struct obuf *_Owned _Nullable o = _Take(s->conns[cid].out);
    pool_give_opt(s, o);
    if (!s->conns) return;
    struct conn *c = &s->conns[cid];
    free(_Take(c->in));
    c->in_len = 0;
    uint32_t slot = slot_of(s, cid);
    ur_close(ring_of(s, cid), slot, (c->fl & F_RECV) != 0, mkud(UD_CLOSE, slot, NOGEN), mkud(UD_CLOSE, slot, c->gen));
}

/* stops using the connection: closes it now, or after the send in flight */
static void drop(struct srv *s, uint32_t cid) {
    if (cid >= s->nconn || !s->conns) return;
    struct conn *c = &s->conns[cid];
    uint8_t f = c->fl;
    if (!(f & F_LIVE)) return;
    c->fl = (uint8_t)(f & ~F_LIVE);
    if (f & F_SENDING) c->fl |= F_CLOSEAFTER;
    else submit_close(s, cid);
}

static void start_send(struct srv *s, uint32_t cid) {
    if (cid >= s->nconn || !s->conns) return;
    struct conn *c = &s->conns[cid];
    struct obuf *_Owned _Nullable b = _Take(c->out);
    if (!b) return;
    c->fl |= F_SENDING;
    uint32_t slot = slot_of(s, cid);
    ur_send(ring_of(s, cid), slot, b, mkud(UD_SEND, slot, c->gen));
}

/* ------------------------------------------------------------------ accept */

static void arm_accept(struct srv *s, int k) {
    for (int l = 0; l < s->nl && l < MAXLISTEN; l++) ur_accept(k, s->lfd[l], mkud(UD_ACCEPT, (uint32_t)k, (uint32_t)l));
    s->R[k].accept_armed = s->nl;
    s->R[k].active = 1;
}

/* A full fixed-file table makes the kernel drop the connection it just accepted (ENFILE). So accept leaves a ring at a
** high-water mark while other rings have room below theirs; the slots above the mark absorb the burst still in
** flight and are used last. */
static int accept_target(const struct srv *s) {
    for (int i = 0; i < s->nrings && i < MAXRINGS; i++)
        if (!s->R[i].full && !s->R[i].high) return i;
    for (int i = 0; i < s->nrings && i < MAXRINGS; i++)
        if (!s->R[i].full) return i;
    return -1;
}

static int accept_armed_anywhere(const struct srv *s) {
    for (int i = 0; i < s->nrings && i < MAXRINGS; i++)
        if (s->R[i].accept_armed > 0) return 1;
    return 0;
}

static void cancel_accept(struct srv *s, int k) {
    for (int l = 0; l < s->nl && l < MAXLISTEN; l++)
        ur_cancel(k, mkud(UD_ACCEPT, (uint32_t)k, (uint32_t)l), mkud(UD_CLOSE, 0, NOGEN));
}

/* ------------------------------------------------------------------ checkpoints
** The checkpoint thread runs PASSIVE checkpoints on its own connection so the loop never waits on their fsyncs. The loop
** asks for one every ck_pass new WAL frames. Under constant writes a pass never ends with the WAL fully copied, so it
** can't rewind, and writes don't wait for that: the WAL is left to grow. A reader looks up only the frames not copied
** yet, which the passes keep to about one pass's worth however long the file is. Only past ck_hold_at frames (near
** wal_cap) do passes go on back to back until one leaves at most hold_rem frames uncopied; then writes wait (reads are
** still answered) for one short pass, after which the next write rewinds the WAL. */

static void ck_arm_read(struct srv *s) { ur_read_efd(0, s->ck_efd, mkud(UD_CKPT, 0, 0)); }

static void ck_ask(struct srv *s) {
    /* near the WAL's bound the passes before the hold also sync the database, so the held pass's own sync is short */
    ck_request(s->c.hold_rem > 0 && !s->ck_hold && db_wal_frames() >= s->c.ck_hold_at);
    s->ck_busy = 1;
    s->ck_from = db_wal_frames();
}

static void ck_after_flush(struct srv *s) {
    if (!s->c.ck_on) return;
    int64_t f = db_wal_frames();
    if (f < s->ck_backfilled) s->ck_backfilled = 0; /* the WAL rewound */
    if (s->c.hold_rem > 0) {
        /* (not while a rewind is due: a pass running when the next write begins would keep it from rewinding) */
        if (!s->ck_hold && !s->ck_busy && !s->ck_rewind && (f - s->ck_backfilled >= s->c.ck_pass || f >= s->c.ck_hold_at))
            ck_ask(s);
    } else if (!s->ck_hold && f >= s->c.ck_hold_at) {
        s->ck_hold = 1;
        s->ck_clock = os_ms();
        if (!s->ck_busy) ck_ask(s);
    } else if (!s->ck_busy && f - s->ck_backfilled >= s->c.ck_pass) ck_ask(s);
}

static void ck_done(struct srv *s, int32_t res) {
    s->ck_busy = 0;
    int rode = s->ck_ride;
    s->ck_ride = 0;
    if (res == 8) {
        int rc = ck_rc();
        int bf = ck_backfilled();
        if (rc == 0 && bf >= 0) s->ck_backfilled = bf;
        int64_t frames = db_wal_frames();
        if (s->c.hold_rem > 0 && !s->ck_hold && rc == 0 && frames >= s->c.ck_hold_at) {
            /* past hold_max, hold anyway: passes aren't catching up with the writes */
            if (frames - s->ck_backfilled <= s->c.hold_rem || frames >= s->c.hold_max) {
                s->ck_hold = 1;
                s->ck_clock = os_ms();
            } else ck_ask(s); /* too much left for a short hold: one more pass with writes going on */
        }
        if (s->ck_hold) {
            if (db_wal_frames() != s->ck_from) {
                /* frames came in during the pass: one more; after a long wait it gets a full hold_ms of its own */
                if (rode) s->ck_clock = os_ms();
                ck_ask(s);
            } else {
                s->ck_hold = 0;
                s->ck_rewind = 1;
            }
        }
    }
    ck_arm_read(s);
}

/* ------------------------------------------------------------------ requests */

static uint32_t new_req(struct srv *s, uint32_t cid, int close) {
    if (s->nreq >= s->req_cap || !s->reqs) {
        if (s->reqs && s->req_head > s->req_cap / 2) {
            memmove(s->reqs, s->reqs + s->req_head, (size_t)(s->nreq - s->req_head) * sizeof(struct req));
            s->nreq -= s->req_head;
            s->req_head = 0;
        } else {
            uint32_t cap = s->req_cap ? s->req_cap * 2 : 1024;
            struct req *r = realloc(_Take(s->reqs), (size_t)cap * sizeof(struct req));
            if (!r) abort();
            _Set(s->reqs, s->req_cap, r, cap);
        }
    }
    uint32_t idx = s->nreq;
    if (!s->reqs || idx >= s->req_cap || cid >= s->nconn || !s->conns) abort();
    struct req *r = &s->reqs[idx];
    s->nreq++;
    memset(r, 0, sizeof *r);
    r->cid = cid;
    r->gen = s->conns[cid].gen;
    r->close = (uint8_t)close;
    r->route = R_ERR;
    r->err = E_NOTFOUND;
    r->ms = s->pass_ms;
    s->conns[cid].queued++;
    return idx;
}

static void arena_reserve(struct srv *s, uint32_t n) {
    if (s->arena && s->arena_cap - s->arena_len >= n) return;
    uint32_t cap = s->arena_cap * 2;
    if (cap < s->arena_len + n + 4096) cap = s->arena_len + n + 4096;
    uint8_t *a = realloc(_Take(s->arena), cap);
    if (!a) abort();
    _Set(s->arena, s->arena_cap, a, cap);
}

/* checks the bearer token; on success fills uid (and the username in the arena when want_name). 0: r is an error. */
static int authed(struct srv *s, uint32_t ri, const uint8_t *__counted_by(n) p, uint32_t n, uint32_t auth_off,
                  uint32_t auth_len, int want_name) {
    if (!s->reqs || ri >= s->req_cap) return 0;
    if (auth_off == ERRV || auth_len < 7 || !eq(p, n, auth_off, 7, K_BEARER, 7)) {
        s->reqs[ri].err = E_NOTOKEN;
        return 0;
    }
    if (auth_off > n || auth_len > n - auth_off) return 0;
    int64_t uid = 0;
    uint8_t name[4096];
    uint32_t nl = 0;
    int v = jwt_verify(&s->key, p + auth_off + 7, auth_len - 7, s->now, &uid, name, want_name ? sizeof name : 0, &nl);
    if (v != AUTH_OK) {
        if (s->reqs) s->reqs[ri].err = v == AUTH_INVALID ? E_BADTOKEN : E_BADPAYLOAD;
        return 0;
    }
    if (want_name) {
        arena_reserve(s, nl);
        if (!s->arena || !s->reqs || ri >= s->req_cap) return 0;
        memcpy(s->arena + s->arena_len, name, nl);
        s->reqs[ri].name_off = s->arena_len;
        s->reqs[ri].name_len = nl;
        s->arena_len += nl;
    }
    if (!s->reqs || ri >= s->req_cap) return 0;
    s->reqs[ri].uid = uid;
    return 1;
}

/* JavaScript's trim(), then the length in characters (code points): *st and *e are the trimmed bounds */
static uint32_t trim_count(const uint8_t *__counted_by(n) b, uint32_t n, uint32_t *st, uint32_t *e) {
    uint32_t a = 0, z = n;
    for (uint32_t w; a < z && (w = ws_at(b, z, a)) > 0;) a += w;
    for (uint32_t w; z > a && (w = ws_before(b, n, a, z)) > 0;) z -= w;
    uint32_t chars = 0;
    for (uint32_t i = a; i < z; i++)
        if ((b[i] & 0xC0) != 0x80) chars++;
    *st = a;
    *e = z;
    return chars;
}

/* POST /posts body: {"body": "..."} checked whole (it must be valid JSON), the text unescaped into the arena */
static void create_body(struct srv *s, uint32_t ri, const uint8_t *__counted_by(n) p, uint32_t n, uint32_t at,
                        uint32_t len) {
    if (at > n || len > n - at) return;
    arena_reserve(s, len + 8);
    if (!s->arena || !s->reqs || ri >= s->req_cap) return;
    uint32_t base = s->arena_len;
    int32_t blen = -1;
    int ok = json_post_body(p + at, len, s->arena + base, s->arena_cap - base, &blen);
    struct req *r = &s->reqs[ri];
    if (ok < 0) { r->err = E_BADJSON; return; }
    if (blen < 0 || (uint32_t)blen > s->arena_cap - base) { r->err = E_NOBODY; return; }
    uint32_t st = 0, e = 0;
    uint32_t chars = trim_count(s->arena + base, (uint32_t)blen, &st, &e);
    if (st == e) { r->err = E_NOBODY; return; }
    if (chars > 500) { r->err = E_LONGBODY; return; }
    r->route = R_CREATE;
    r->body_off = base + st;
    r->body_len = e - st;
    s->arena_len = base + (uint32_t)blen;
}

/* Parses the complete requests in d[0 .. n). Returns the bytes used, or ERRV to drop the connection. */
static uint32_t parse(struct srv *s, uint32_t cid, const uint8_t *__counted_by(n) d, uint32_t n) {
    uint32_t off = 0;
    for (;;) {
        if (off >= n) return off;
        uint32_t he = head_end(d, n, off);
        if (he == ERRV) return n - off > MAX_REQ ? ERRV : off;
        uint32_t le = find(d, n, off, he, '\r'); /* end of the request line */
        uint32_t sp1 = find(d, n, off, le, ' ');
        uint32_t sp2 = sp1 == ERRV ? ERRV : find(d, n, sp1 + 1, le, ' ');
        if (sp2 == ERRV) return ERRV;
        uint32_t ml = sp1 - off;
        uint32_t ps = sp1 + 1, pe = sp2;
        /* HTTP/1.0 closes unless it asks for keep-alive */
        int close = le - (sp2 + 1) == 8 && d[le - 1] == '0';
        uint32_t auth_off = ERRV, auth_len = 0, clen = 0;
        int bad = 0;
        uint32_t h = le + 2;
        uint32_t hend = he - 2;
        while (!bad && h < hend) {
            uint32_t eol = find(d, n, h, hend, '\r');
            if (eol == ERRV) { bad = 1; break; }
            uint32_t colon = find(d, n, h, eol, ':');
            if (colon != ERRV && colon > h) {
                uint32_t vs = colon + 1, ve = eol;
                while (vs < ve && (d[vs] == ' ' || d[vs] == '\t')) vs++;
                while (ve > vs && (d[ve - 1] == ' ' || d[ve - 1] == '\t')) ve--;
                uint32_t nlen = colon - h;
                if (ieq(d, n, h, nlen, H_CL, 14)) {
                    clen = 0;
                    for (uint32_t i = vs; i < ve; i++) {
                        if (d[i] < '0' || d[i] > '9') { bad = 1; break; }
                        clen = clen * 10 + (uint32_t)(d[i] - '0');
                        if (clen > MAX_REQ) { bad = 1; break; }
                    }
                } else if (ieq(d, n, h, nlen, H_AUTH, 13)) {
                    auth_off = vs;
                    auth_len = ve - vs;
                } else if (ieq(d, n, h, nlen, H_CONN, 10)) {
                    if (ieq(d, n, vs, ve - vs, V_CLOSE, 5)) close = 1;
                    else if (ieq(d, n, vs, ve - vs, V_KEEPALIVE, 10)) close = 0;
                } else if (ieq(d, n, h, nlen, H_TE, 17)) bad = 1; /* chunked bodies: out of scope */
            }
            h = eol + 2;
        }
        if (bad) return ERRV;
        uint32_t total = he - off + clen;
        if (n - off < total) return total > MAX_REQ ? ERRV : off;
        uint32_t body = he;
        /* the path without its query */
        uint32_t q = find(d, n, ps, pe, '?');
        if (q != ERRV) pe = q;
        uint32_t ri = new_req(s, cid, close);
        int get = eq(d, n, off, ml, M_GET, 3), post = eq(d, n, off, ml, M_POST, 4);
        uint32_t plen = pe - ps;
        if (!s->reqs || ri >= s->req_cap) return ERRV;
        if (get && eq(d, n, ps, plen, P_FEED, 5)) s->reqs[ri].route = R_FEED;
        else if (plen > 7 && eq(d, n, ps, 6, P_POSTS, 6) && d[ps + 6] == '/') {
            uint32_t rs = ps + 7;
            uint32_t slash = find(d, n, rs, pe, '/');
            if (get && slash == ERRV) {
                int64_t id = parse_id(d, n, rs, pe);
                if (id < 0) s->reqs[ri].err = E_BADID;
                else { s->reqs[ri].route = R_POST; s->reqs[ri].id = id; }
            } else if (post && slash != ERRV && eq(d, n, slash, pe - slash, P_LIKE, 5)) {
                /* auth first, then the id */
                if (authed(s, ri, d, n, auth_off, auth_len, 0) && s->reqs && ri < s->req_cap) {
                    int64_t id = parse_id(d, n, rs, slash);
                    if (id < 0) s->reqs[ri].err = E_BADID;
                    else { s->reqs[ri].route = R_LIKE; s->reqs[ri].id = id; }
                }
            } else s->reqs[ri].err = E_NOTFOUND;
        } else if (post && eq(d, n, ps, plen, P_POSTS, 6)) {
            if (authed(s, ri, d, n, auth_off, auth_len, 1)) create_body(s, ri, d, n, body, clen);
        } else if (get && eq(d, n, ps, plen, P_HEALTH, 7)) s->reqs[ri].route = R_HEALTH;
        else s->reqs[ri].err = E_NOTFOUND;
        off += total;
        if (close) {
            if (cid < s->nconn && s->conns) s->conns[cid].fl = (uint8_t)((s->conns[cid].fl & ~F_LIVE) | F_CLOSEAFTER);
            return off;
        }
    }
}

/* received bytes for connection cid in buffer bid of ring k */
static void on_data(struct srv *s, uint32_t cid, int k, uint32_t bid, uint32_t len) {
    if (cid >= s->nconn || !s->conns) { ur_recycle(k, bid); return; }
    struct conn *c = &s->conns[cid];
    if (c->in_len > 0) {
        /* a request split across receives: append, parse the whole */
        uint32_t need = c->in_len + len;
        if (!c->in || c->in_cap < need) {
            uint32_t ncap = c->in_cap * 2 > need ? c->in_cap * 2 : need;
            uint8_t *nb = realloc(_Take(c->in), ncap);
            if (!nb) abort();
            _Set(c->in, c->in_cap, nb, ncap);
        }
        uint32_t have = c->in_len;
        uint32_t cap = c->in_cap;
        uint8_t *buf = _Take(c->in); /* a local carries its bounds */
        if (!buf || have > cap) { free(buf); ur_recycle(k, bid); drop(s, cid); return; }
        if (ur_take(k, bid, len, buf + have, cap - have) != len) {
            free(buf);
            if (s->conns) s->conns[cid].in_len = 0;
            drop(s, cid);
            return;
        }
        uint32_t all = have + len;
        uint32_t used = parse(s, cid, buf, all);
        if (used == ERRV) { free(buf); if (s->conns) s->conns[cid].in_len = 0; drop(s, cid); return; }
        if (!s->conns) { free(buf); return; }
        c = &s->conns[cid];
        uint32_t left = all - used;
        if (left == 0) { free(buf); c->in_len = 0; return; }
        if (used > 0) memmove(buf, buf + used, left);
        free(_Take(c->in));
        _Set(c->in, c->in_cap, buf, cap);
        c->in_len = left;
        return;
    }
    uint8_t tmp[4096];
    uint32_t got = ur_take(k, bid, len, tmp, sizeof tmp);
    if (got != len) { drop(s, cid); return; }
    uint32_t used = parse(s, cid, tmp, len);
    if (used == ERRV) { drop(s, cid); return; }
    if (!s->conns) return;
    c = &s->conns[cid];
    if (used < len && (c->fl & F_LIVE)) {
        uint32_t left = len - used;
        uint32_t cap = left > 2048 ? left : 2048;
        uint8_t *b = malloc(cap);
        if (!b) abort();
        memcpy(b, tmp + used, left);
        free(_Take(c->in));
        _Set(c->in, c->in_cap, b, cap);
        c->in_len = left;
    }
}

/* ------------------------------------------------------------------ answers */

static void put_err(struct obuf *b, uint8_t e) {
    switch (e) {
    case E_NOTFOUND: ob_put(b, ERR_NOTFOUND, sizeof ERR_NOTFOUND); break;
    case E_BADID: ob_put(b, ERR_BADID, sizeof ERR_BADID); break;
    case E_NOPOST: ob_put(b, ERR_NOPOST, sizeof ERR_NOPOST); break;
    case E_NOTOKEN: ob_put(b, ERR_NOTOKEN, sizeof ERR_NOTOKEN); break;
    case E_BADTOKEN: ob_put(b, ERR_BADTOKEN, sizeof ERR_BADTOKEN); break;
    case E_BADPAYLOAD: ob_put(b, ERR_BADPAYLOAD, sizeof ERR_BADPAYLOAD); break;
    case E_BADJSON: ob_put(b, ERR_BADJSON, sizeof ERR_BADJSON); break;
    case E_NOBODY: ob_put(b, ERR_NOBODY, sizeof ERR_NOBODY); break;
    case E_LONGBODY: ob_put(b, ERR_LONGBODY, sizeof ERR_LONGBODY); break;
    default: ob_put(b, ERR_INTERNAL, sizeof ERR_INTERNAL); break;
    }
}

static int err_status(uint8_t e) {
    switch (e) {
    case E_NOTFOUND: case E_NOPOST: return 404;
    case E_BADID: case E_BADJSON: case E_NOBODY: case E_LONGBODY: return 400;
    case E_NOTOKEN: case E_BADTOKEN: case E_BADPAYLOAD: return 401;
    default: return 500;
    }
}

static void reset_body(struct obuf *b, uint32_t at) { b->end = at; }

/* /feed on the B-tree: 1 written, 0 use SQL (b reset) */
static int bt_feed(struct obuf *b) {
    if (db_read_begin() != 0) return 0;
    int64_t ids[20], likes[20];
    int n = db_feed_ids(ids, likes);
    if (n < 0) return 0;
    uint32_t start = b->end;
    ob_put(b, J_FEED_OPEN, sizeof J_FEED_OPEN);
    uint8_t rec[REC_CAP];
    uint8_t urec[UREC_CAP];
    int first = 1;
    for (int i = 0; i < n && i < 20; i++) {
        int32_t pl = db_post_record(i, ids[i], rec, REC_CAP);
        if (pl == 0) continue; /* not in the table: as the SQL join */
        if (pl < 0 || (uint32_t)pl > REC_CAP) { reset_body(b, start); return 0; }
        int64_t uid = 0;
        struct col body, ca;
        if (!rec_post(rec, (uint32_t)pl, &uid, &body, &ca)) { reset_body(b, start); return 0; }
        int32_t ul = db_user_record(i, uid, urec, UREC_CAP);
        if (ul == 0) continue; /* no such author: the SQL join drops the post */
        if (ul < 0 || (uint32_t)ul > UREC_CAP) { reset_body(b, start); return 0; }
        struct col au;
        if (!rec_user(urec, (uint32_t)ul, &au)) { reset_body(b, start); return 0; }
        if (!first) ob_byte(b, ',');
        first = 0;
        ob_post(b, ids[i], rec + body.off, body.len, rec + ca.off, ca.len, urec + au.off, au.len, likes[i]);
    }
    ob_put(b, J_FEED_CLOSE, sizeof J_FEED_CLOSE);
    return 1;
}

/* /posts/:id on the B-tree: 1 written, 0 no such post, -1 use SQL */
static int bt_post(int64_t id, struct obuf *b) {
    if (db_read_begin() != 0) return -1;
    uint8_t rec[REC_CAP];
    uint8_t urec[UREC_CAP];
    int32_t pl = db_post_record(20, id, rec, REC_CAP);
    if (pl == 0) return 0;
    if (pl < 0 || (uint32_t)pl > REC_CAP) return -1;
    int64_t uid = 0;
    struct col body, ca;
    if (!rec_post(rec, (uint32_t)pl, &uid, &body, &ca)) return -1;
    int32_t ul = db_user_record(20, uid, urec, UREC_CAP);
    if (ul == 0) return 0; /* the SQL join finds no row */
    if (ul < 0 || (uint32_t)ul > UREC_CAP) return -1;
    struct col au;
    if (!rec_user(urec, (uint32_t)ul, &au)) return -1;
    int64_t likes = db_like_count(id);
    if (likes < 0) return -1;
    ob_put(b, J_POST_OPEN, sizeof J_POST_OPEN);
    ob_post(b, id, rec + body.off, body.len, rec + ca.off, ca.len, urec + au.off, au.len, likes);
    ob_byte(b, '}');
    return 1;
}

static void sql_post_row(struct obuf *b, int64_t id, int64_t likes, const uint8_t *__counted_by(cap) row, uint32_t cap,
                         const uint32_t *__counted_by(3) lens) {
    uint32_t l0 = lens[0], l1 = lens[1], l2 = lens[2];
    if (l0 > cap || l1 > cap - l0 || l2 > cap - l0 - l1) return;
    ob_post(b, id, row, l0, row + l0, l1, row + l0 + l1, l2, likes);
}

/* /feed with SQL: 1 written, 0 error */
static int sql_feed(struct srv *s, struct obuf *b) {
    if (!s->sqlbuf) return 0;
    uint32_t start = b->end;
    ob_put(b, J_FEED_OPEN, sizeof J_FEED_OPEN);
    uint32_t lens[3] = {0, 0, 0};
    int64_t id = 0, likes = 0;
    int first = 1;
    for (int r = db_sql_feed_row(1, &id, &likes, s->sqlbuf, s->sql_cap, lens); r != 0;
         r = db_sql_feed_row(0, &id, &likes, s->sqlbuf, s->sql_cap, lens)) {
        if (r < 0 || !s->sqlbuf) { reset_body(b, start); return 0; }
        if (!first) ob_byte(b, ',');
        first = 0;
        sql_post_row(b, id, likes, s->sqlbuf, s->sql_cap, lens);
    }
    ob_put(b, J_FEED_CLOSE, sizeof J_FEED_CLOSE);
    return 1;
}

/* /posts/:id with SQL: 1 written, 0 no such post, -1 error */
static int sql_post(struct srv *s, int64_t id, struct obuf *b) {
    if (!s->sqlbuf) return -1;
    uint32_t lens[3] = {0, 0, 0};
    int64_t likes = 0;
    int r = db_sql_post(id, &likes, s->sqlbuf, s->sql_cap, lens);
    if (r <= 0) return r < 0 ? -1 : 0;
    ob_put(b, J_POST_OPEN, sizeof J_POST_OPEN);
    if (s->sqlbuf) sql_post_row(b, id, likes, s->sqlbuf, s->sql_cap, lens);
    ob_byte(b, '}');
    return 1;
}

static int feed_body(struct srv *s, struct obuf *b) { return (s->use_bt && bt_feed(b)) || sql_feed(s, b); }

static int post_body(struct srv *s, int64_t id, struct obuf *b) {
    int r = s->use_bt ? bt_post(id, b) : -1;
    return r >= 0 ? r : sql_post(s, id, b);
}

/* the body of r's answer into b; returns the HTTP status */
static int body(struct srv *s, const struct req *r, struct obuf *b) {
    switch (r->route) {
    case R_HEALTH:
        if (db_health()) {
            ob_put(b, J_HEALTH, sizeof J_HEALTH);
            ob_int(b, s->uptime);
            ob_byte(b, '}');
            return 200;
        } else {
            const char *m = db_errmsg();
            ob_put(b, J_DEGRADED, sizeof J_DEGRADED);
            size_t ml = strlen(m);
            const char *__indexable mi = __null_terminated_to_indexable(m);
            uint8_t tmp[256];
            uint32_t l = ml < sizeof tmp ? (uint32_t)ml : (uint32_t)sizeof tmp;
            for (uint32_t i = 0; i < l; i++) tmp[i] = (uint8_t)mi[i];
            ob_jstr(b, tmp, l);
            ob_byte(b, '}');
            return 503;
        }
    case R_FEED:
        if (feed_body(s, b)) return 200;
        reset_body(b, OB_HEAD);
        put_err(b, E_INTERNAL);
        return 500;
    case R_POST: {
        int v = post_body(s, r->id, b);
        if (v == 1) return 200;
        reset_body(b, OB_HEAD);
        put_err(b, v == 0 ? E_NOPOST : E_INTERNAL);
        return v == 0 ? 404 : 500;
    }
    case R_CREATE: {
        /* a held post's strings are in the held queue's arena */
        uint8_t ts[24];
        os_timestamp(ts);
        int64_t id = -1;
        if (r->held) {
            if (s->warena && r->body_off <= s->warena_cap && r->body_len <= s->warena_cap - r->body_off)
                id = db_create(r->uid, s->warena + r->body_off, r->body_len, ts);
        } else if (s->arena && r->body_off <= s->arena_cap && r->body_len <= s->arena_cap - r->body_off)
            id = db_create(r->uid, s->arena + r->body_off, r->body_len, ts);
        if (id < 0) { put_err(b, E_INTERNAL); return 500; }
        ob_put(b, J_POST_OPEN, sizeof J_POST_OPEN);
        if (r->held) {
            if (s->warena && r->body_off <= s->warena_cap && r->body_len <= s->warena_cap - r->body_off &&
                r->name_off <= s->warena_cap && r->name_len <= s->warena_cap - r->name_off)
                ob_post(b, id, s->warena + r->body_off, r->body_len, ts, 24, s->warena + r->name_off, r->name_len, 0);
        } else if (s->arena && r->body_off <= s->arena_cap && r->body_len <= s->arena_cap - r->body_off &&
                   r->name_off <= s->arena_cap && r->name_len <= s->arena_cap - r->name_off)
            ob_post(b, id, s->arena + r->body_off, r->body_len, ts, 24, s->arena + r->name_off, r->name_len, 0);
        ob_byte(b, '}');
        return 201;
    }
    case R_LIKE: {
        uint8_t ts[24];
        os_timestamp(ts);
        int v = db_like(r->uid, r->id, ts);
        if (v == 1 || v == 0) {
            ob_put(b, J_LIKED, sizeof J_LIKED);
            if (v == 1) ob_put(b, J_FALSE, sizeof J_FALSE);
            else ob_put(b, J_TRUE, sizeof J_TRUE);
            ob_put(b, J_POST_ID, sizeof J_POST_ID);
            ob_int(b, r->id);
            ob_byte(b, '}');
            return v == 1 ? 201 : 200;
        }
        put_err(b, v == 2 ? E_NOPOST : E_INTERNAL);
        return v == 2 ? 404 : 500;
    }
    default:
        put_err(b, r->err);
        return err_status(r->err);
    }
}

static uint32_t put_head(uint8_t *__counted_by(cap) h, uint32_t cap, int st, uint32_t blen, int close) {
    uint32_t n = 0;
#define PUT(lit)                                   \
    do {                                           \
        if (sizeof(lit) > cap - n) return n;       \
        memcpy(h + n, lit, sizeof(lit));           \
        n += (uint32_t)sizeof(lit);                \
    } while (0)
    switch (st) {
    case 200: PUT(S200); break;
    case 201: PUT(S201); break;
    case 400: PUT(S400); break;
    case 401: PUT(S401); break;
    case 404: PUT(S404); break;
    case 503: PUT(S503); break;
    default: PUT(S500); break;
    }
    PUT(H_CTYPE);
    n = fmt_u64(h, cap, n, blen);
    if (close) PUT(H_END_CLOSE);
    else PUT(H_END);
#undef PUT
    return n;
}

/* The body goes into a pooled buffer after room for the head, and the head is written in front of it once the length
** is known: one contiguous send, no copy (unless an earlier answer on the connection waits to be sent). */
static void answer(struct srv *s, struct req r) {
    uint32_t cid = r.cid;
    if (cid >= s->nconn || !s->conns) return;
    if (r.held) s->conns[cid].held--;
    s->conns[cid].queued--;
    struct obuf *b = pool_take(s);
    int st = body(s, &r, b);
    uint8_t hdr[OB_HEAD];
    uint32_t hl = put_head(hdr, OB_HEAD, st, b->end - OB_HEAD, r.close);
    if (b->p && hl <= OB_HEAD && OB_HEAD <= b->cap) {
        memcpy(b->p + (OB_HEAD - hl), hdr, hl);
        b->start = OB_HEAD - hl;
    }
    if (!s->conns) { pool_give(s, b); return; }
    struct conn *c = &s->conns[cid];
    if (!c->out) c->out = b;
    else {
        struct obuf *_Owned _Nullable cur = _Take(c->out);
        if (cur && b->p && b->start <= b->end && b->end <= b->cap) ob_put(cur, b->p + b->start, b->end - b->start);
        if (s->conns) s->conns[cid].out = cur;
        else pool_give_opt(s, cur);
        pool_give(s, b);
    }
    if (!s->conns) return;
    c = &s->conns[cid];
    if (!(c->fl & F_DIRTY)) {
        c->fl |= F_DIRTY;
        if (s->ndirty >= s->dirty_cap || !s->dirty) {
            uint32_t cap = s->dirty_cap ? s->dirty_cap * 2 : 1024;
            uint32_t *d = realloc(_Take(s->dirty), (size_t)cap * sizeof(uint32_t));
            if (!d) abort();
            _Set(s->dirty, s->dirty_cap, d, cap);
        }
        if (s->dirty && s->ndirty < s->dirty_cap) s->dirty[s->ndirty++] = cid;
    }
}

/* Moves a request to the held queue: a write waiting out a hold, or a later request on a connection that has one there
** (a connection's requests keep their order). A new post's strings move to the queue's own arena, so the batch's arena
** can be reset while they wait. Each request is moved once; passes never walk the held queue. */
static void to_held(struct srv *s, struct req r) {
    uint32_t cid = r.cid;
    if (cid >= s->nconn || !s->conns) return;
    if (!r.held) {
        r.held = 1;
        s->conns[cid].held++;
        if (r.route == R_CREATE && s->arena &&
            (r.name_off > s->arena_cap || r.name_len > s->arena_cap - r.name_off || r.body_off > s->arena_cap ||
             r.body_len > s->arena_cap - r.body_off)) {
            r.route = R_ERR; /* (never: its strings are in the arena) answered with a 500, in its turn */
            r.err = E_INTERNAL;
        }
        if (r.route == R_CREATE) {
            uint32_t need = r.name_len + r.body_len;
            if (!s->warena || s->warena_cap - s->warena_len < need) {
                uint32_t cap = s->warena_cap * 2;
                if (cap < s->warena_len + need + 4096) cap = s->warena_len + need + 4096;
                uint8_t *a = realloc(_Take(s->warena), cap);
                if (!a) abort();
                _Set(s->warena, s->warena_cap, a, cap);
            }
            if (!s->warena || !s->arena) abort();
            memcpy(s->warena + s->warena_len, s->arena + r.name_off, r.name_len);
            r.name_off = s->warena_len;
            s->warena_len += r.name_len;
            memcpy(s->warena + s->warena_len, s->arena + r.body_off, r.body_len);
            r.body_off = s->warena_len;
            s->warena_len += r.body_len;
        }
    }
    if (s->wq_head + s->wq_len >= s->wq_cap || !s->wq) {
        if (s->wq && s->wq_head > 0) {
            memmove(s->wq, s->wq + s->wq_head, (size_t)s->wq_len * sizeof(struct req));
            s->wq_head = 0;
        }
        if (s->wq_len >= s->wq_cap || !s->wq) {
            uint32_t cap = s->wq_cap ? s->wq_cap * 2 : 1024;
            struct req *q = realloc(_Take(s->wq), (size_t)cap * sizeof(struct req));
            if (!q) abort();
            _Set(s->wq, s->wq_cap, q, cap);
        }
    }
    if (!s->wq) return;
    s->wq[s->wq_head + s->wq_len] = r;
    s->wq_len++;
}

static int is_write(uint8_t route) { return route == R_CREATE || route == R_LIKE; }

/* Answers or holds one request of the batch (or of the held queue when from_wq). Returns 1 if it was answered. */
static int serve(struct srv *s, struct req r, int hold, int *wrote, int *one_write, int *hold_now) {
    uint32_t cid = r.cid;
    if (cid >= s->nconn || !s->conns) return 0;
    struct conn *c = &s->conns[cid];
    int w = is_write(r.route);
    if (c->held > 0 || (hold && w)) {
        to_held(s, r);
        return 0;
    }
    answer(s, r);
    if (w) {
        *wrote = 1;
        s->ck_rewind = 0;
        /* the first commit after a rewind still overwrites old WAL pages, each read back from disk first when reclaim
        ** evicted it: it carries one write, not a batch */
        if (*one_write) {
            *one_write = 0;
            *hold_now = 1;
        }
    }
    return 1;
}

static uint64_t now_us(void) { return os_us(); }

/* Runs one pass in a transaction: a pass that writes commits it, one that only reads leaves it open, with its cursors
** where they are, for the next pass. While a WAL hold or the write window is on, writes wait in the held queue (with
** every later request on their connections) while reads are answered. When the hold ends, the held queue is answered
** first, oldest first, up to wq_max requests in the pass's one commit. */
static void flush(struct srv *s) {
    s->uptime = s->now - s->started;
    /* A write rewinds the WAL only in a transaction begun after the WAL was all copied: once it is, a transaction a
    ** read-only pass left open ends, so the next write can rewind. */
    if (db_carrying() && db_wal_frames() > 0 && s->ck_backfilled >= db_wal_frames() && !db_commit()) db_rollback();
    int is_win = s->c.wwin > 0 && s->pass_ms - s->last_write_ms < s->c.wwin;
    int hold = s->ck_hold || is_win;
    int one_write = s->ck_rewind && s->c.one_write && !hold;
    uint32_t first = s->req_head;
    int drain = !hold && s->wq_len > 0;
    if (!drain && s->nreq <= first) return;
    if (!s->reqs) return;
    uint32_t budget = s->c.answers > 0 ? s->c.answers : 0xFFFFFFFFu;
    uint32_t last = s->nreq - first > budget ? first + budget : s->nreq;
    /* A request answered more than 40 ms after it arrived costs the kernel a delayed-ACK timer and a bare ACK. In a
    ** backlog, oldest-first makes every newcomer wait that long too. So past one pass of backlog the newest go first;
    ** the old end gets a share of the pass from lifo_age on (all of it at twice that age), so waiting has a bound. A
    ** connection's own requests keep their order. */
    int lifo = s->c.lifo && s->nreq - first > budget;
    uint32_t old_share = budget;
    if (lifo && first < s->req_cap) {
        uint32_t age = s->pass_ms - s->reqs[first].ms;
        uint32_t part = age >= s->c.lifo_age * 2 ? 8 : age >= s->c.lifo_age ? s->c.lifo_cap : s->c.lifo_min;
        old_share = (uint32_t)((uint64_t)budget * part / 8);
    }
    int need_db = drain || lifo;
    for (uint32_t j = first; !need_db && j < last && j < s->req_cap; j++)
        if (s->reqs[j].route != R_ERR) need_db = 1;
    int wrote = 0;
    uint32_t answered = 0;
    int txn = need_db && db_begin();
    /* the held queue first */
    if (drain) {
        uint32_t n = 0;
        while (s->wq_len > 0 && n < s->c.wq_max && s->wq && s->wq_head < s->wq_cap) {
            struct req r = s->wq[s->wq_head];
            uint32_t cid = r.cid;
            int take = 1;
            if (cid < s->nconn && s->conns && s->conns[cid].gen == r.gen) {
                struct conn *c = &s->conns[cid];
                if (!(c->fl & (F_LIVE | F_CLOSEAFTER))) {
                    c->queued--;
                    c->held--;
                } else if (is_write(r.route) && hold) {
                    take = 0; /* the first commit after a rewind carried its one write: the rest wait */
                } else {
                    answer(s, r);
                    n++;
                    if (is_write(r.route)) {
                        wrote = 1;
                        s->ck_rewind = 0;
                        if (one_write) {
                            one_write = 0;
                            hold = 1;
                        }
                    }
                }
            }
            if (!take) break;
            s->wq_head++;
            s->wq_len--;
        }
        if (s->wq_len == 0) {
            s->wq_head = 0;
            s->warena_len = 0;
        }
    }
    uint32_t i = first;
    while (i < s->nreq && answered < budget && s->reqs && i < s->req_cap) {
        if (lifo && answered >= old_share) break;
        struct req r = s->reqs[i];
        uint32_t cid = r.cid;
        if (cid < s->nconn && s->conns && s->conns[cid].gen == r.gen) {
            if (!(s->conns[cid].fl & (F_LIVE | F_CLOSEAFTER))) s->conns[cid].queued--;
            else if (serve(s, r, hold, &wrote, &one_write, &hold)) answered++;
        }
        i++;
    }
    if (lifo) {
        uint32_t k = s->nreq;
        while (k > i && answered < budget && s->reqs && k - 1 < s->req_cap) {
            struct req r = s->reqs[k - 1];
            uint32_t cid = r.cid;
            if (cid < s->nconn && s->conns && s->conns[cid].gen == r.gen) {
                struct conn *c = &s->conns[cid];
                if (!(c->fl & (F_LIVE | F_CLOSEAFTER))) {
                    c->queued--;
                    k--;
                } else if (c->queued - c->held > 1) break; /* pipelined: its older request goes first */
                else {
                    if (serve(s, r, hold, &wrote, &one_write, &hold)) answered++;
                    k--;
                }
            } else k--;
        }
        s->nreq = k;
    }
    if (wrote) s->last_write_ms = s->pass_ms;
    s->n_held_now = s->wq_len;
    int ok = 1;
    int keep = txn && !wrote && s->c.carry;
    uint64_t c0 = s->c.stats ? now_us() : 0;
    if (keep) db_keep();
    else if (txn && !db_commit()) {
        ok = 0;
        db_rollback();
    } else if (!txn && !db_carrying()) db_rollback(); /* closes cursors (and an implicit read) when no BEGIN ran */
    if (s->c.stats && txn && !keep) {
        uint64_t us = now_us() - c0;
        s->commit_us += us;
        s->commits++;
        if (us > s->commit_max) s->commit_max = us;
    }
    if (!ok && wrote) {
        /* never acknowledge an uncommitted write: every connection of this pass closes without an answer */
        for (uint32_t d = 0; d < s->ndirty && s->dirty && d < s->dirty_cap; d++) {
            uint32_t cid = s->dirty[d];
            if (cid >= s->nconn || !s->conns) continue;
            struct obuf *_Owned _Nullable o = _Take(s->conns[cid].out);
            pool_give_opt(s, o);
            drop(s, cid);
        }
    }
    for (uint32_t d = 0; d < s->ndirty && s->dirty && d < s->dirty_cap; d++) {
        uint32_t cid = s->dirty[d];
        if (cid >= s->nconn || !s->conns) continue;
        struct conn *c = &s->conns[cid];
        uint8_t f = (uint8_t)(c->fl & ~F_DIRTY);
        c->fl = f;
        if (c->out && !(f & F_SENDING)) start_send(s, cid);
        else if (c->queued == 0 && !(f & (F_LIVE | F_SENDING)) && (f & F_CLOSEAFTER)) {
            c->fl = (uint8_t)(f & ~F_CLOSEAFTER);
            submit_close(s, cid);
        }
    }
    s->ndirty = 0;
    s->req_head = i;
    if (s->req_head >= s->nreq) {
        s->req_head = 0;
        s->nreq = 0;
        s->arena_len = 0;
    } else if (s->arena_len > (16u << 20) && s->arena && s->reqs) {
        /* a backlog that never empties: keep only the strings still waiting */
        if (!s->harena || s->harena_cap < s->arena_cap) {
            uint8_t *h = malloc(s->arena_cap);
            if (!h) abort();
            free(_Take(s->harena));
            _Set(s->harena, s->harena_cap, h, s->arena_cap);
        }
        uint32_t hl = 0;
        for (uint32_t k = s->req_head; k < s->nreq && k < s->req_cap && s->harena && s->arena && s->reqs; k++) {
            struct req *r = &s->reqs[k];
            if (r->route != R_CREATE) continue;
            if (r->name_off > s->arena_cap || r->name_len > s->arena_cap - r->name_off || r->body_off > s->arena_cap ||
                r->body_len > s->arena_cap - r->body_off || r->name_len + r->body_len > s->harena_cap - hl)
                continue;
            memcpy(s->harena + hl, s->arena + r->name_off, r->name_len);
            r->name_off = hl;
            hl += r->name_len;
            memcpy(s->harena + hl, s->arena + r->body_off, r->body_len);
            r->body_off = hl;
            hl += r->body_len;
        }
        /* swap the arenas */
        uint32_t ac = s->arena_cap;
        uint8_t *a = _Take(s->arena);
        uint32_t hc = s->harena_cap;
        uint8_t *h = _Take(s->harena);
        _Set(s->arena, s->arena_cap, h, hc);
        _Set(s->harena, s->harena_cap, a, ac);
        s->arena_len = hl;
    }
}

/* ------------------------------------------------------------------ completions */

static int rearm_later(struct srv *s, int k, uint32_t cid) {
    struct ringst *rs = &s->R[k];
    if (!s->rq || s->slots == 0 || rs->rq_len >= s->slots) return 0;
    uint32_t at = (uint32_t)k * s->slots + (rs->rq_head + rs->rq_len) % s->slots;
    if (at >= s->rq_cap) return 0;
    s->rq[at] = cid;
    rs->rq_len++;
    s->nrearm++;
    return 1;
}

static void on_cqe(struct srv *s, int k, struct cqe e) {
    uint64_t u = e.ud;
    int32_t res = e.res;
    uint32_t flags = e.flags;
    uint32_t cid = (uint32_t)k * s->slots + ud_slot(u);
    switch (ud_type(u)) {
    case UD_RECV: {
        int has_buf = (flags & CQE_F_BUFFER) != 0;
        uint32_t bid = flags >> 16;
        if (cid >= s->nconn || !s->conns || s->conns[cid].gen != ud_gen(u)) {
            if (has_buf) ur_recycle(k, bid);
            break;
        }
        struct conn *c = &s->conns[cid];
        if (!(flags & CQE_F_MORE)) c->fl = (uint8_t)(c->fl & ~F_RECV);
        if (res > 0) {
            if (c->fl & F_LIVE) on_data(s, cid, k, bid, (uint32_t)res);
            else ur_recycle(k, bid);
            if (s->conns && (s->conns[cid].fl & (F_RECV | F_LIVE)) == F_LIVE) arm_recv(s, cid);
        } else {
            if (has_buf) ur_recycle(k, bid);
            if (res == -ENOBUFS_) {
                s->nobufs++;
                if ((c->fl & (F_LIVE | F_REARM)) == F_LIVE) {
                    if (!rearm_later(s, k, cid)) arm_recv(s, cid); /* (the queue is full: armed now) */
                    else if (s->conns) s->conns[cid].fl |= F_REARM;
                }
            } else if (c->fl & F_LIVE) drop(s, cid);
        }
        break;
    }
    case UD_SEND: {
        struct obuf *_Owned _Nullable w = ur_sent(k, ud_slot(u));
        if (!w) break;
        if (cid >= s->nconn || !s->conns || s->conns[cid].gen != ud_gen(u)) { /* (never: no close while sending) */
            pool_give(s, w);
            break;
        }
        if (res > 0 && w->start + (uint32_t)res < w->end) {
            w->start += (uint32_t)res;
            ur_send(k, ud_slot(u), w, mkud(UD_SEND, ud_slot(u), s->conns[cid].gen));
            break;
        }
        pool_give(s, w);
        if (!s->conns) break;
        struct conn *c = &s->conns[cid];
        c->fl = (uint8_t)(c->fl & ~F_SENDING);
        if (res <= 0) c->fl = (uint8_t)((c->fl & ~F_LIVE) | F_CLOSEAFTER);
        if (c->fl & F_CLOSEAFTER) {
            if (c->queued == 0) { /* else the pass closes it after its last answer */
                c->fl = (uint8_t)(c->fl & ~(F_CLOSEAFTER | F_LIVE));
                submit_close(s, cid);
            }
        } else if (c->out) start_send(s, cid); /* what waits in out is committed */
        break;
    }
    case UD_ACCEPT: {
        struct ringst *rs = &s->R[k];
        if (!(flags & CQE_F_MORE)) {
            rs->accept_armed--;
            if (res == -23 || res == -24) { /* ENFILE / EMFILE: this ring's table is full */
                rs->full = 1;
                if (rs->accept_armed == 0) {
                    int q = accept_target(s);
                    if (q >= 0 && q < MAXRINGS && s->R[q].accept_armed == 0) arm_accept(s, q);
                }
            } else if (res != -ECANCELED_ && !rs->full && !rs->high) {
                /* one listener's multishot ended for another reason: armed again on this ring */
                uint32_t l = ud_gen(u);
                if (l < MAXLISTEN) {
                    ur_accept(k, s->lfd[l], u);
                    rs->accept_armed++;
                }
            }
        }
        if (res < 0) {
            s->acc_err++;
            s->last_acc_err = res;
            break;
        }
        uint32_t c = (uint32_t)k * s->slots + (uint32_t)res;
        if (c >= s->nconn || !s->conns) break;
        struct conn *cn = &s->conns[c];
        cn->gen = (cn->gen + 1) & 0xFFFFFFu;
        cn->fl = F_LIVE;
        cn->queued = 0;
        cn->held = 0;
        cn->in_len = 0;
        free(_Take(cn->in));
        s->R[k].live++;
        arm_recv(s, c);
        struct ringst *rk = &s->R[k];
        if (rk->live >= s->high_water && !rk->high) {
            rk->high = 1;
            int q = accept_target(s);
            if (q >= 0 && q < MAXRINGS && !s->R[q].high && s->R[k].accept_armed > 0) {
                cancel_accept(s, k);
                if (s->R[q].accept_armed == 0) arm_accept(s, q);
            }
        }
        break;
    }
    case UD_CLOSE:
        if (ud_gen(u) != NOGEN) {
            struct ringst *rs = &s->R[k];
            rs->live--;
            rs->full = 0;
            if (rs->high && rs->live + s->low_gap < s->high_water) rs->high = 0;
        }
        break;
    case UD_CKPT: ck_done(s, res); break;
    default: break;
    }
}

static void reap(struct srv *s, int k) {
    for (;;) {
        if (!s->cqes) return;
        uint32_t n = ur_reap(k, s->cqes, s->cqe_cap);
        for (uint32_t i = 0; i < n && s->cqes && i < s->cqe_cap; i++) {
            struct cqe e = s->cqes[i];
            on_cqe(s, k, e);
        }
        if (n < s->cqe_cap) break;
    }
    ur_publish(k);
}

static void stats(struct srv *s) {
    uint64_t live = 0, dropped = 0;
    for (int k = 0; k < s->nrings && k < MAXRINGS; k++) {
        live += s->R[k].live;
        dropped += ur_cq_dropped(k);
    }
    os_log_int("stats t", s->now - s->started);
    os_log_int("  live", (int64_t)live);
    os_log_int("  passes", (int64_t)s->passes);
    os_log_int("  answered", (int64_t)s->answered);
    os_log_int("  max_batch", s->max_batch);
    os_log_int("  held", s->wq_len);
    os_log_int("  wal", db_wal_frames());
    os_log_int("  nobufs", (int64_t)s->nobufs);
    os_log_int("  acc_err", (int64_t)s->acc_err);
    os_log_int("  cq_dropped", (int64_t)dropped);
    os_log_int("  commits", (int64_t)s->commits);
    os_log_int("  commit_max_us", (int64_t)s->commit_max);
    s->passes = s->answered = s->commits = s->commit_us = s->commit_max = 0;
    s->max_batch = 0;
}

/* ------------------------------------------------------------------ setup and the loop */

void srv_config(struct srv *s) {
    struct cfg *c = &s->c;
    c->bufs = (uint32_t)os_env_int("BUFS", 1024);
    c->bufsz = 1024;
    c->answers = (uint32_t)os_env_int("ANSWERS", 64);
    c->wwin = (uint32_t)os_env_int("WWIN", 20);
    c->lifo = os_env_int("LIFO", 1) == 1;
    c->lifo_cap = (uint32_t)os_env_int("LIFOCAP", 4);
    c->lifo_min = (uint32_t)os_env_int("LIFOMIN", 0);
    c->lifo_age = (uint32_t)os_env_int("LIFOAGE", 8000);
    c->one_write = os_env_int("ONEWRITE", 1) == 1;
    c->wq_max = (uint32_t)os_env_int("WQMAX", 4096);
    c->rearm_max = (uint32_t)os_env_int("REARM", 2048);
    c->ck_pass = (uint32_t)os_env_int("CKPASS", 16000);
    c->batch_n = (uint32_t)os_env_int("BATCH", 128);
    c->batch_wait_us = (uint32_t)os_env_int("BWAIT", 1000);
    c->batch_thresh = (uint32_t)os_env_int("BTHRESH", 8);
    c->pool_cap = (uint32_t)os_env_int("POOLCAP", 6144);
    c->pool_max = (uint32_t)os_env_int("POOLMAX", 4096);
    c->cq = (uint32_t)os_env_int("CQ", 65536);
    c->stats = os_env_int("STATS", 0) == 1;
    c->taskrun_flag = os_env_int("TASKRUN_FLAG", 1) == 1;
    c->carry = os_env_int("CARRY", 1) == 1;
    c->hold_rem = os_env_int("HOLDREM", 2000);
    c->hold_ms = os_env_int("HOLDMS", 250);
    c->hold_ride_ms = os_env_int("HOLDRIDE", 1500);
    c->hold_yield_us = os_env_int("HOLDYIELD", 200);
    c->hold_yield_after = os_env_int("HOLDYIELDAFTER", 20);
    if (c->pool_cap < 2 * OB_HEAD) c->pool_cap = 2 * OB_HEAD;
    if (c->bufs < 16 || (c->bufs & (c->bufs - 1))) c->bufs = 1024;
}

int srv_setup(struct srv *s, uint32_t slots, int nrings) {
    s->slots = slots;
    s->nrings_wanted = nrings;
    s->margin = slots / 4 < 4096 ? slots / 4 : 4096;
    s->high_water = slots - s->margin;
    s->low_gap = s->margin / 2;
    uint32_t total = slots * (uint32_t)nrings;
    struct conn *cs = calloc(total, sizeof(struct conn));
    uint32_t *rq = calloc(total, sizeof(uint32_t));
    struct cqe *cq = calloc(8192, sizeof(struct cqe));
    uint8_t *sb = malloc(65536);
    if (!cs || !rq || !cq || !sb) {
        free(cs);
        free(rq);
        free(cq);
        free(sb);
        return -1;
    }
    if (s->conns) { free(cs); free(rq); free(cq); free(sb); return -1; } /* set up once */
    _Set(s->conns, s->nconn, cs, total);
    if (s->rq) { free(rq); free(cq); free(sb); return -1; }
    _Set(s->rq, s->rq_cap, rq, total);
    if (s->cqes) { free(cq); free(sb); return -1; }
    _Set(s->cqes, s->cqe_cap, cq, 8192);
    if (s->sqlbuf) { free(sb); return -1; }
    _Set(s->sqlbuf, s->sql_cap, sb, 65536);
    for (int k = 0; k < nrings && k < MAXRINGS; k++) {
        int rc = ur_init(k, slots, s->c.bufs, s->c.bufsz, s->c.cq);
        if (rc < 0) {
            if (k == 0) {
                os_log_int("io_uring setup failed: errno", -rc);
                return -1;
            }
            os_log_int("serving on rings:", k);
            break;
        }
        if (k == 0) {
            int m = ur_buf_mode(0);
            os_log(m == 1   ? "receive buffers: buffer ring"
                   : m == 2 ? "receive buffers: buffer ring (registered on the retry with resv[0] = 1: Ubuntu 6.8 kernel)"
                            : "receive buffers: IORING_OP_PROVIDE_BUFFERS");
        }
        s->nrings = k + 1;
    }
    return 0;
}

_Noreturn void srv_run(struct srv *s) {
    arm_accept(s, 0);
    if (s->c.ck_on) ck_arm_read(s);
    uint32_t last_req = 0, idle = 0;
    for (;;) {
        int others = 0, ready = 0;
        for (int k = 1; k < s->nrings && k < MAXRINGS; k++) {
            if (!s->R[k].active) continue;
            others = 1;
            /* sends go out and this ring's completions run now; a ring with nothing queued and no completion work
            ** flagged by the kernel isn't entered at all */
            if (!s->c.taskrun_flag || ur_has_work(k)) ur_enter(k, 0, 0);
            if (ur_cq_ready(k) > 0) ready = 1;
        }
        int work = (s->nreq > s->req_head || (s->wq_len > 0 && (uint32_t)os_ms() - s->last_write_ms >= s->c.wwin)) &&
                   !s->ck_hold;
        /* under load, wait a little for more completions: bigger passes share one COMMIT and one enter */
        int ret;
        if (work || ready) ret = ur_enter(0, 0, 0);
        else if (s->c.batch_n > 1 && (last_req >= s->c.batch_thresh || s->nrearm > 0 || others || s->n_held_now > 0)) {
            uint32_t us = others && idle > 64 ? 5000 : s->c.batch_wait_us;
            ret = ur_enter(0, s->c.batch_n, (int64_t)us * 1000);
        } else ret = ur_enter(0, 1, 0);
        if (ret < 0) {
            int e = -ret;
            /* EINTR, ETIME, EBUSY, EAGAIN are expected; never exit (a dead process leaves no listener) */
            if (e != 4 && e != 62 && e != 16 && e != 11) {
                s->wait_errs++;
                if (s->wait_errs < 20 || (s->wait_errs & 1023) == 0) os_log_int("io_uring_enter: errno", e);
                if (e != 53) os_usleep(1000); /* EBADR: completions were dropped; go on */
            }
        }
        uint64_t t = os_ms();
        s->pass_ms = (uint32_t)t;
        if (t - s->last_utc >= 200) {
            s->last_utc = t;
            s->now = os_unix();
        }
        for (int k = 0; k < s->nrings && k < MAXRINGS; k++)
            if (k == 0 || s->R[k].active) reap(s, k);
        last_req = s->nreq - s->req_head;
        if (last_req > s->max_batch) s->max_batch = last_req;
        idle = last_req > 0 ? 0 : idle + 1;
        if (s->c.hold_yield_us > 0 && s->ck_hold && s->ck_busy && s->nreq > s->req_head &&
            (int64_t)(t - s->ck_clock) >= s->c.hold_yield_after)
            os_usleep((uint32_t)s->c.hold_yield_us);
        /* a hold at the WAL's bound is rare (once per wal_cap frames) and is for one short pass: it gets the long wait */
        if (s->ck_hold && (int64_t)(t - s->ck_clock) > (s->ck_ride || s->c.hold_rem > 0 ? s->c.hold_ride_ms : s->c.hold_ms)) {
            /* the checkpoint pass is slow: let writes in. The next hold starts at once on the same pass, so that one
            ** waits for the pass. */
            s->ck_hold = 0;
            s->ck_ride = s->ck_busy && s->c.hold_ride_ms > s->c.hold_ms;
        }
        if (s->nreq > s->req_head || s->wq_len > 0) {
            uint32_t before = s->nreq - s->req_head;
            flush(s);
            s->answered += before - (s->nreq - s->req_head);
            s->passes++;
            ck_after_flush(s);
        }
        if (s->nrearm > 0) {
            /* A burst empties the buffer ring and ends every other armed receive with ENOBUFS. Re-arming them all at
            ** once only ends them again, so a pass re-arms up to rearm_max per ring, oldest first. */
            for (int k = 0; k < s->nrings && k < MAXRINGS; k++) {
                struct ringst *rs = &s->R[k];
                uint32_t n = s->c.rearm_max > 0 && rs->rq_len > s->c.rearm_max ? s->c.rearm_max : rs->rq_len;
                for (uint32_t j = 0; j < n; j++) {
                    uint32_t at = (uint32_t)k * s->slots + s->R[k].rq_head;
                    if (!s->rq || at >= s->rq_cap) break;
                    uint32_t cid = s->rq[at];
                    s->R[k].rq_head = (s->R[k].rq_head + 1) % s->slots;
                    if (cid < s->nconn && s->conns) {
                        struct conn *c = &s->conns[cid];
                        c->fl = (uint8_t)(c->fl & ~F_REARM);
                        if ((c->fl & (F_LIVE | F_RECV)) == F_LIVE) arm_recv(s, cid);
                    }
                }
                s->R[k].rq_len -= n;
                s->nrearm -= n;
            }
        }
        if (!accept_armed_anywhere(s)) {
            int q = accept_target(s);
            if (q >= 0) arm_accept(s, q);
        }
        if (s->c.stats && s->now != s->last_stats) {
            s->last_stats = s->now;
            stats(s);
        }
    }
}

/* ------------------------------------------------------------------ the self-test */

static int same(const struct obuf *a, const struct obuf *b) {
    if (!a->p || !b->p || a->end > a->cap || b->end > b->cap || a->end - a->start != b->end - b->start) return 0;
    if (a->start > a->end || b->start > b->end) return 0;
    return memcmp(a->p + a->start, b->p + b->start, a->end - a->start) == 0;
}

int srv_selftest(struct srv *s) {
    if (!s->use_bt) return 0;
    struct obuf *a = pool_take(s);
    struct obuf *b = pool_take(s);
    int ok = db_begin();
    if (ok) ok = bt_feed(a) && sql_feed(s, b) && same(a, b);
    int64_t ids[28];
    int n = ok ? db_sql_newest(ids, 25) : 0;
    if (n >= 0 && n <= 25) {
        ids[n] = 1;
        ids[n + 1] = 0;
        ids[n + 2] = 4000000000000000000;
        n += 3;
    }
    for (int i = 0; ok && i < n && i < 28; i++) {
        a->start = a->end = OB_HEAD;
        b->start = b->end = OB_HEAD;
        int r1 = bt_post(ids[i], a);
        int r2 = sql_post(s, ids[i], b);
        ok = r1 == r2 && same(a, b);
    }
    db_rollback();
    pool_give(s, a);
    pool_give(s, b);
    return ok;
}
