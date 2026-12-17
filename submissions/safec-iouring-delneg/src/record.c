/* SQLite records (https://sqlite.org/fileformat2.html#record_format), checked Safe C. The trusted layer copies a row's
** record out of SQLite's page into our buffer; this decodes it. Every read is bounds-checked against the copy, so a
** malformed record is refused (the caller then answers with SQL), never read past. */
#include <string.h>

#include "app.h"

/* a varint at p[*h] (at most 9 bytes), clamped to 32 bits; ERRV at the end of the buffer */
static uint32_t varint(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t *h) {
    uint64_t x = 0;
    for (uint32_t k = 0; k < 9; k++) {
        if (*h >= n) return ERRV;
        uint8_t b = p[*h];
        *h += 1;
        if (k == 8) { x = (x << 8) | b; break; }
        x = (x << 7) | (b & 0x7f);
        if (b < 0x80) break;
    }
    return x > 0xFFFFFFF0u ? 0xFFFFFFF0u : (uint32_t)x;
}

static uint32_t width(uint32_t t) {
    if (t >= 12) return (t - 12) / 2;
    switch (t) {
    case 1: return 1;
    case 2: return 2;
    case 3: return 3;
    case 4: return 4;
    case 5: return 6;
    case 6: case 7: return 8;
    default: return 0;
    }
}

static int is_int(uint32_t t) { return (t >= 1 && t <= 6) || t == 8 || t == 9; }
static int is_text(uint32_t t) { return t >= 13 && (t & 1); }

/* Decodes the first k columns of the record p[0 .. n) into c[0 .. k). 1 ok, 0 malformed. */
static int columns(const uint8_t *__counted_by(n) p, uint32_t n, struct col *__counted_by(k) c, uint32_t k) {
    uint32_t h = 0;
    uint32_t hdr = varint(p, n, &h);
    if (hdr == ERRV || hdr > n || hdr < h) return 0;
    uint32_t d = hdr;
    for (uint32_t i = 0; i < k; i++) {
        if (h >= hdr) return 0;
        uint32_t t = varint(p, hdr, &h);
        if (t == ERRV || t == 10 || t == 11) return 0;
        uint32_t len = width(t);
        if (len > n - d) return 0;
        int64_t v = 0;
        if (t == 9) v = 1;
        else if (t >= 1 && t <= 6) {
            v = (int8_t)p[d];
            for (uint32_t j = 1; j < len; j++) v = (int64_t)((uint64_t)v << 8) | p[d + j];
        }
        c[i].off = d;
        c[i].len = len;
        c[i].type = t;
        c[i].v = v;
        d += len;
    }
    return 1;
}

int rec_post(const uint8_t *__counted_by(n) p, uint32_t n, int64_t *uid, struct col *body, struct col *ca) {
    struct col c[4];
    if (!columns(p, n, c, 4)) return 0;
    /* id is the rowid: stored as NULL (type 0) in a rowid table's record */
    if (!(c[0].type == 0 || is_int(c[0].type)) || !is_int(c[1].type) || !is_text(c[2].type) || !is_text(c[3].type)) return 0;
    *uid = c[1].v;
    *body = c[2];
    *ca = c[3];
    return 1;
}

int rec_user(const uint8_t *__counted_by(n) p, uint32_t n, struct col *name) {
    struct col c[2];
    if (!columns(p, n, c, 2)) return 0;
    if (!(c[0].type == 0 || is_int(c[0].type)) || !is_text(c[1].type)) return 0;
    *name = c[1];
    return 1;
}

static const uint8_t K_ID[6] = "{\"id\":", K_BODY[8] = ",\"body\":", K_CA[14] = ",\"created_at\":",
                     K_AU[10] = ",\"author\":", K_LIKES[14] = ",\"like_count\":";

void ob_post(struct obuf *b, int64_t id, const uint8_t *__counted_by(body_n) body, uint32_t body_n,
             const uint8_t *__counted_by(ca_n) ca, uint32_t ca_n, const uint8_t *__counted_by(au_n) au, uint32_t au_n,
             int64_t likes) {
    ob_put(b, K_ID, sizeof K_ID);
    ob_int(b, id);
    ob_put(b, K_BODY, sizeof K_BODY);
    ob_jstr(b, body, body_n);
    /* created_at is sent as stored (SPEC.md: it is stored in exactly the response format), escaped like any string */
    ob_put(b, K_CA, sizeof K_CA);
    ob_jstr(b, ca, ca_n);
    ob_put(b, K_AU, sizeof K_AU);
    ob_jstr(b, au, au_n);
    ob_put(b, K_LIKES, sizeof K_LIKES);
    ob_int(b, likes);
    ob_byte(b, '}');
}
