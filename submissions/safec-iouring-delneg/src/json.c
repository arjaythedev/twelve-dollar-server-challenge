/* JSON in and out (checked Safe C).
** Out: response bodies written by hand as compact JSON, SPEC.md's key order; strings escaped ('"', '\\' and control
** characters, the scan 8 bytes at a time), non-ASCII copied as is.
** In: a strict RFC 8259 validator over the whole document (strings must be valid UTF-8), and the one member the API
** reads, "body" (the last duplicate wins, as in JSON.parse). */
#include <stdlib.h>
#include <string.h>

#include "app.h"

/* ------------------------------------------------------------------ out */

void ob_reserve(struct obuf *b, uint32_t need) {
    if (b->p && b->cap - b->end >= need) return;
    uint32_t want = b->cap * 2;
    if (want < b->end + need + 1024) want = b->end + need + 1024;
    uint8_t *np = realloc(_Take(b->p), want);
    if (!np) abort(); /* out of memory: nothing sensible to answer with */
    _Set(b->p, b->cap, np, want);
}

void ob_put(struct obuf *b, const uint8_t *__counted_by(n) s, uint32_t n) {
    ob_reserve(b, n);
    if (!b->p) return;
    memcpy(b->p + b->end, s, n);
    b->end += n;
}

void ob_byte(struct obuf *b, uint8_t c) {
    ob_reserve(b, 1);
    if (!b->p) return;
    b->p[b->end] = c;
    b->end += 1;
}

uint32_t fmt_u64(uint8_t *__counted_by(cap) out, uint32_t cap, uint32_t at, uint64_t v) {
    uint8_t tmp[20];
    uint32_t i = 20;
    do {
        i--;
        tmp[i] = (uint8_t)('0' + v % 10);
        v /= 10;
    } while (v && i > 0);
    uint32_t len = 20 - i;
    if (at > cap || len > cap - at) return at;
    memcpy(out + at, tmp + i, len);
    return at + len;
}

void ob_int(struct obuf *b, int64_t v) {
    ob_reserve(b, 21);
    if (!b->p) return;
    uint64_t u = (uint64_t)v;
    if (v < 0) {
        b->p[b->end] = '-';
        b->end += 1;
        u = 0 - u;
    }
    b->end = fmt_u64(b->p, b->cap, b->end, u);
}

static const uint8_t HEX[16] = "0123456789abcdef";

/* SWAR: a byte of x below 0x20, or equal to '"' or '\\' */
static uint64_t needs_escape(uint64_t x) {
    const uint64_t ones = 0x0101010101010101ull, high = 0x8080808080808080ull;
    uint64_t lt = (x - ones * 0x20) & ~x;
    uint64_t q = x ^ (ones * '"');
    uint64_t bs = x ^ (ones * '\\');
    return (lt | ((q - ones) & ~q) | ((bs - ones) & ~bs)) & high;
}

static int esc_byte(uint8_t c) { return c < 0x20 || c == '"' || c == '\\'; }

/* the length of the run at s[i ..] that needs no escaping */
/* the length of the run at s[i ..] that needs no escaping; every access proven in bounds at compile time */
__bounds_proven static uint32_t clean_run(const uint8_t *__counted_by(n) s, uint32_t n, uint32_t i) {
    uint32_t j = i;
    while (j < n && n - j >= 8) {
        uint64_t x;
        if (j + 8 > n) break;
        memcpy(&x, s + j, 8);
        if (needs_escape(x)) break;
        j += 8;
    }
    while (j < n && !esc_byte(s[j])) j++;
    return j - i;
}

void ob_jstr(struct obuf *b, const uint8_t *__counted_by(n) s, uint32_t n) {
    ob_reserve(b, n * 6 + 2);
    if (!b->p) return;
    uint32_t cap = b->cap;
    uint8_t *__counted_by(cap) o = b->p;
    uint32_t w = b->end;
    o[w++] = '"';
    uint32_t i = 0;
    while (i < n) {
        /* a clean run goes out with one copy (one bounds check), escapes one by one */
        uint32_t run = clean_run(s, n, i);
        if (run) {
            memcpy(o + w, s + i, run);
            w += run;
            i += run;
            if (i >= n) break;
        }
        uint8_t c = s[i++];
        o[w++] = '\\';
        switch (c) {
        case '"': o[w++] = '"'; break;
        case '\\': o[w++] = '\\'; break;
        case '\n': o[w++] = 'n'; break;
        case '\r': o[w++] = 'r'; break;
        case '\t': o[w++] = 't'; break;
        case '\b': o[w++] = 'b'; break;
        case '\f': o[w++] = 'f'; break;
        default:
            o[w++] = 'u';
            o[w++] = '0';
            o[w++] = '0';
            o[w++] = HEX[(c >> 4) & 15];
            o[w++] = HEX[c & 15];
        }
    }
    o[w++] = '"';
    b->end = w;
}

/* ------------------------------------------------------------------ in */

uint32_t json_skip_ws(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t i) {
    while (i < n && (p[i] == ' ' || p[i] == '\t' || p[i] == '\n' || p[i] == '\r')) i++;
    return i;
}

static int hexval(uint8_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* one UTF-8 sequence starting at p[i] (a byte >= 0x80): its length, or 0 if invalid (RFC 3629: no overlongs, no
** surrogates, nothing above U+10FFFF) */
static uint32_t utf8_len(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t i) {
    uint8_t c = p[i];
    uint32_t len;
    uint8_t lo = 0x80, hi = 0xBF;
    if (c >= 0xC2 && c <= 0xDF) len = 2;
    else if (c == 0xE0) { len = 3; lo = 0xA0; }
    else if (c >= 0xE1 && c <= 0xEC) len = 3;
    else if (c == 0xED) { len = 3; hi = 0x9F; }
    else if (c >= 0xEE && c <= 0xEF) len = 3;
    else if (c == 0xF0) { len = 4; lo = 0x90; }
    else if (c >= 0xF1 && c <= 0xF3) len = 4;
    else if (c == 0xF4) { len = 4; hi = 0x8F; }
    else return 0;
    if (n - i < len) return 0;
    uint8_t c1 = p[i + 1];
    if (c1 < lo || c1 > hi) return 0;
    for (uint32_t k = 2; k < len; k++)
        if ((p[i + k] & 0xC0) != 0x80) return 0;
    return len;
}

uint32_t json_string(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t i, int *esc) {
    i++; /* the opening quote */
    while (i < n) {
        uint8_t c = p[i];
        if (c == '"') return i + 1;
        if (c < 0x20) return ERRV;
        if (c == '\\') {
            *esc = 1;
            if (i + 1 >= n) return ERRV;
            uint8_t e = p[i + 1];
            if (e == 'u') {
                if (n - i < 6) return ERRV;
                for (uint32_t k = 2; k < 6; k++)
                    if (hexval(p[i + k]) < 0) return ERRV;
                i += 6;
            } else if (e == '"' || e == '\\' || e == '/' || e == 'b' || e == 'f' || e == 'n' || e == 'r' || e == 't') {
                i += 2;
            } else return ERRV;
        } else if (c >= 0x80) {
            uint32_t l = utf8_len(p, n, i);
            if (!l) return ERRV;
            i += l;
        } else i++;
    }
    return ERRV;
}

static uint32_t json_number(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t i) {
    if (i < n && p[i] == '-') i++;
    if (i >= n) return ERRV;
    if (p[i] == '0') i++;
    else if (p[i] >= '1' && p[i] <= '9') {
        while (i < n && p[i] >= '0' && p[i] <= '9') i++;
    } else return ERRV;
    if (i < n && p[i] == '.') {
        i++;
        if (i >= n || p[i] < '0' || p[i] > '9') return ERRV;
        while (i < n && p[i] >= '0' && p[i] <= '9') i++;
    }
    if (i < n && (p[i] == 'e' || p[i] == 'E')) {
        i++;
        if (i < n && (p[i] == '+' || p[i] == '-')) i++;
        if (i >= n || p[i] < '0' || p[i] > '9') return ERRV;
        while (i < n && p[i] >= '0' && p[i] <= '9') i++;
    }
    return i;
}

static uint32_t json_lit(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t i, const uint8_t *__counted_by(m) w,
                         uint32_t m) {
    if (n - i < m) return ERRV;
    for (uint32_t k = 0; k < m; k++)
        if (p[i + k] != w[k]) return ERRV;
    return i + m;
}

static const uint8_t L_TRUE[4] = "true", L_FALSE[5] = "false", L_NULL[4] = "null";

uint32_t json_value(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t i, int depth) {
    i = json_skip_ws(p, n, i);
    if (i >= n || depth <= 0) return ERRV;
    uint8_t c = p[i];
    if (c == '"') {
        int esc = 0;
        return json_string(p, n, i, &esc);
    }
    if (c == '{' || c == '[') {
        uint8_t close = c == '{' ? '}' : ']';
        i = json_skip_ws(p, n, i + 1);
        if (i < n && p[i] == close) return i + 1;
        for (;;) {
            if (c == '{') {
                if (i >= n || p[i] != '"') return ERRV;
                int esc = 0;
                i = json_string(p, n, i, &esc);
                if (i == ERRV) return ERRV;
                i = json_skip_ws(p, n, i);
                if (i >= n || p[i] != ':') return ERRV;
                i++;
            }
            i = json_value(p, n, i, depth - 1);
            if (i == ERRV) return ERRV;
            i = json_skip_ws(p, n, i);
            if (i >= n) return ERRV;
            if (p[i] == close) return i + 1;
            if (p[i] != ',') return ERRV;
            i = json_skip_ws(p, n, i + 1);
        }
    }
    if (c == 't') return json_lit(p, n, i, L_TRUE, 4);
    if (c == 'f') return json_lit(p, n, i, L_FALSE, 5);
    if (c == 'n') return json_lit(p, n, i, L_NULL, 4);
    return json_number(p, n, i);
}

static uint32_t put_utf8(uint8_t *__counted_by(cap) out, uint32_t cap, uint32_t w, uint32_t cp) {
    if (cp < 0x80) {
        if (cap - w < 1) return ERRV;
        out[w] = (uint8_t)cp;
        return w + 1;
    }
    if (cp < 0x800) {
        if (cap - w < 2) return ERRV;
        out[w] = (uint8_t)(0xC0 | (cp >> 6));
        out[w + 1] = (uint8_t)(0x80 | (cp & 0x3F));
        return w + 2;
    }
    if (cp < 0x10000) {
        if (cap - w < 3) return ERRV;
        out[w] = (uint8_t)(0xE0 | (cp >> 12));
        out[w + 1] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
        out[w + 2] = (uint8_t)(0x80 | (cp & 0x3F));
        return w + 3;
    }
    if (cap - w < 4) return ERRV;
    out[w] = (uint8_t)(0xF0 | (cp >> 18));
    out[w + 1] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
    out[w + 2] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
    out[w + 3] = (uint8_t)(0x80 | (cp & 0x3F));
    return w + 4;
}

static uint32_t hex4(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t i) {
    if (n - i < 4) return ERRV;
    uint32_t v = 0;
    for (uint32_t k = 0; k < 4; k++) {
        int h = hexval(p[i + k]);
        if (h < 0) return ERRV;
        v = (v << 4) | (uint32_t)h;
    }
    return v;
}

int32_t json_unescape(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t from, uint32_t to,
                      uint8_t *__counted_by(cap) out, uint32_t cap) {
    if (to > n || from > to) return -1;
    uint32_t w = 0, i = from;
    while (i < to) {
        uint8_t c = p[i];
        if (c != '\\') {
            if (w >= cap) return -1;
            out[w++] = c;
            i++;
            continue;
        }
        if (i + 1 >= to) return -1;
        uint8_t e = p[i + 1];
        i += 2;
        uint8_t v = 0;
        switch (e) {
        case '"': v = '"'; break;
        case '\\': v = '\\'; break;
        case '/': v = '/'; break;
        case 'b': v = '\b'; break;
        case 'f': v = '\f'; break;
        case 'n': v = '\n'; break;
        case 'r': v = '\r'; break;
        case 't': v = '\t'; break;
        case 'u': {
            uint32_t cp = hex4(p, to, i);
            if (cp == ERRV) return -1;
            i += 4;
            if (cp >= 0xD800 && cp <= 0xDBFF && to - i >= 6 && p[i] == '\\' && p[i + 1] == 'u') {
                uint32_t lo = hex4(p, to, i + 2);
                if (lo != ERRV && lo >= 0xDC00 && lo <= 0xDFFF) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    i += 6;
                }
            }
            if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0xFFFD; /* a lone surrogate: what a JS string gives UTF-8 */
            w = put_utf8(out, cap, w, cp);
            if (w == ERRV) return -1;
            continue;
        }
        default: return -1;
        }
        if (w >= cap) return -1;
        out[w++] = v;
    }
    return (int32_t)w;
}

static const uint8_t K_BODY[4] = "body";

int json_post_body(const uint8_t *__counted_by(n) p, uint32_t n, uint8_t *__counted_by(cap) out, uint32_t cap,
                   int32_t *len) {
    *len = -1;
    uint32_t i = json_skip_ws(p, n, 0);
    if (i >= n) return -1;
    if (p[i] != '{') {
        uint32_t e = json_value(p, n, i, 64);
        if (e == ERRV || json_skip_ws(p, n, e) != n) return -1;
        return 0; /* valid, not an object */
    }
    i = json_skip_ws(p, n, i + 1);
    if (i < n && p[i] == '}') return json_skip_ws(p, n, i + 1) == n ? 0 : -1;
    for (;;) {
        if (i >= n || p[i] != '"') return -1;
        int esc = 0;
        uint32_t ke = json_string(p, n, i, &esc);
        if (ke == ERRV) return -1;
        int isBody = 0;
        if (!esc) isBody = ke - i - 2 == 4 && memcmp(p + i + 1, K_BODY, 4) == 0;
        else {
            uint8_t k[8];
            int32_t kl = json_unescape(p, n, i + 1, ke - 1, k, 8);
            isBody = kl == 4 && memcmp(k, K_BODY, 4) == 0;
        }
        i = json_skip_ws(p, n, ke);
        if (i >= n || p[i] != ':') return -1;
        i = json_skip_ws(p, n, i + 1);
        if (i >= n) return -1;
        uint32_t ve;
        if (p[i] == '"') {
            int vesc = 0;
            ve = json_string(p, n, i, &vesc);
            if (ve == ERRV) return -1;
            if (isBody) {
                int32_t l = json_unescape(p, n, i + 1, ve - 1, out, cap);
                if (l < 0) return -1;
                *len = l;
            }
        } else {
            ve = json_value(p, n, i, 63);
            if (ve == ERRV) return -1;
            if (isBody) *len = -1; /* the last "body" is not a string */
        }
        i = json_skip_ws(p, n, ve);
        if (i >= n) return -1;
        if (p[i] == '}') return json_skip_ws(p, n, i + 1) == n ? 0 : -1;
        if (p[i] != ',') return -1;
        i = json_skip_ws(p, n, i + 1);
    }
}
