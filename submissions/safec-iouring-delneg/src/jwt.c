/* HS256 JWTs (SPEC.md, Auth), checked Safe C: SHA-256 and HMAC of our own, base64url, and the claims. Every token's
** signature (compared in constant time), `alg` and `exp` are checked on every request; nothing is remembered between
** requests. Only the key's inner and outer padded blocks are hashed once, at startup. */
#include <string.h>

#include "app.h"

/* ------------------------------------------------------------------ SHA-256 (FIPS 180-4) */
static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
    0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
    0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
static const uint32_t H0[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

static inline uint32_t ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

/* every index here is a constant or a loop counter below a constant bound: proven at compile time, no run-time checks */
__bounds_proven static void compress(uint32_t *__counted_by(8) h, const uint8_t *__counted_by(64) blk) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)blk[4 * i] << 24 | (uint32_t)blk[4 * i + 1] << 16 | (uint32_t)blk[4 * i + 2] << 8 | blk[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = hh + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        uint32_t t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

/* Hashes p[0 .. n) continuing from state h, `before` bytes having been hashed already (a multiple of 64); writes the
** digest. */
static void sha256_from(const uint32_t *__counted_by(8) h0, uint64_t before, const uint8_t *__counted_by(n) p,
                        uint32_t n, uint8_t *__counted_by(32) out) {
    uint32_t h[8];
    memcpy(h, h0, sizeof h);
    uint32_t i = 0;
    while (n - i >= 64) {
        compress(h, p + i);
        i += 64;
    }
    uint8_t blk[128];
    memset(blk, 0, sizeof blk);
    uint32_t rest = n - i;
    memcpy(blk, p + i, rest);
    blk[rest] = 0x80;
    uint32_t total = rest + 9 <= 64 ? 64 : 128;
    uint64_t bits = (before + n) * 8;
    for (int k = 0; k < 8; k++) blk[total - 1 - (uint32_t)k] = (uint8_t)(bits >> (8 * k));
    compress(h, blk);
    if (total == 128) compress(h, blk + 64);
    for (int k = 0; k < 8; k++) {
        out[4 * k] = (uint8_t)(h[k] >> 24);
        out[4 * k + 1] = (uint8_t)(h[k] >> 16);
        out[4 * k + 2] = (uint8_t)(h[k] >> 8);
        out[4 * k + 3] = (uint8_t)h[k];
    }
}

void sha256(const uint8_t *__counted_by(n) p, uint32_t n, uint8_t *__counted_by(32) out) { sha256_from(H0, 0, p, n, out); }

void jwt_init(struct hmac_key *key, const uint8_t *__counted_by(n) secret, uint32_t n) {
    uint8_t k[64];
    memset(k, 0, sizeof k);
    if (n > 64) sha256(secret, n, k);
    else memcpy(k, secret, n);
    uint8_t pad[64];
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x36;
    memcpy(key->inner, H0, sizeof key->inner);
    compress(key->inner, pad);
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x5c;
    memcpy(key->outer, H0, sizeof key->outer);
    compress(key->outer, pad);
}

static void hmac(const struct hmac_key *key, const uint8_t *__counted_by(n) p, uint32_t n, uint8_t *__counted_by(32) out) {
    uint8_t inner[32];
    sha256_from(key->inner, 64, p, n, inner);
    sha256_from(key->outer, 64, inner, 32, out);
}

/* ------------------------------------------------------------------ base64url (no padding) */
static int b64v(uint8_t c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '-') return 62;
    if (c == '_') return 63;
    return -1;
}

/* Decodes p[from .. to) into out; returns the length, or -1 (bad character, a length of 4k+1, non-zero spare bits:
** only the canonical spelling is accepted, or out too small). */
static int32_t b64url(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t from, uint32_t to,
                      uint8_t *__counted_by(cap) out, uint32_t cap) {
    if (to > n || from > to || (to - from) % 4 == 1) return -1;
    uint32_t w = 0, acc = 0, bits = 0;
    for (uint32_t i = from; i < to; i++) {
        int v = b64v(p[i]);
        if (v < 0) return -1;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (w >= cap) return -1;
            out[w++] = (uint8_t)(acc >> bits);
            acc &= (1u << bits) - 1;
        }
    }
    if (acc != 0) return -1;
    return (int32_t)w;
}

/* ------------------------------------------------------------------ claims */
static const uint8_t K_ALG[3] = "alg", K_SUB[3] = "sub", K_EXP[3] = "exp", K_USERNAME[8] = "username";
static const uint8_t V_HS256[5] = "HS256";
static const uint8_t STD_HEADER[27] = "{\"alg\":\"HS256\",\"typ\":\"JWT\"}";

/* the member name at p[i] (a string) equal to w? (decoded first if it has escapes) */
static int key_is(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t i, uint32_t end, int esc,
                  const uint8_t *__counted_by(m) w, uint32_t m) {
    if (!esc) return end - i - 2 == m && memcmp(p + i + 1, w, m) == 0;
    uint8_t k[16];
    int32_t kl = json_unescape(p, n, i + 1, end - 1, k, 16);
    return kl >= 0 && (uint32_t)kl == m && memcmp(k, w, m) == 0;
}

/* the header: an object whose "alg" is the string "HS256" */
static int header_ok(const uint8_t *__counted_by(n) p, uint32_t n) {
    if (n == 27 && memcmp(p, STD_HEADER, 27) == 0) return 1;
    uint32_t i = json_skip_ws(p, n, 0);
    if (i >= n || p[i] != '{') return 0;
    i = json_skip_ws(p, n, i + 1);
    int alg = 0;
    if (i < n && p[i] == '}') return 0;
    for (;;) {
        if (i >= n || p[i] != '"') return 0;
        int esc = 0;
        uint32_t ke = json_string(p, n, i, &esc);
        if (ke == ERRV) return 0;
        int isAlg = key_is(p, n, i, ke, esc, K_ALG, 3);
        i = json_skip_ws(p, n, ke);
        if (i >= n || p[i] != ':') return 0;
        i = json_skip_ws(p, n, i + 1);
        uint32_t ve = json_value(p, n, i, 32);
        if (ve == ERRV) return 0;
        if (isAlg) {
            alg = 0;
            if (p[i] == '"') {
                int vesc = 0;
                (void)json_string(p, n, i, &vesc);
                alg = key_is(p, n, i, ve, vesc, V_HS256, 5);
            }
        }
        i = json_skip_ws(p, n, ve);
        if (i >= n) return 0;
        if (p[i] == '}') return alg && json_skip_ws(p, n, i + 1) == n;
        if (p[i] != ',') return 0;
        i = json_skip_ws(p, n, i + 1);
    }
}

/* exp at p[i .. e) (a valid JSON number) greater than now? An integer (what every library writes) is compared
** exactly; a fraction or exponent goes through a double, exact for any value near the current time. */
static int exp_after(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t i, uint32_t e, int64_t now) {
    if (e > n || i >= e) return 0;
    if (p[i] == '-') return 0; /* negative (or -0): never after now >= 0 */
    int64_t ip = 0;
    int big = 0;
    while (i < e && p[i] >= '0' && p[i] <= '9') {
        if (ip < 100000000000000000) ip = ip * 10 + (p[i] - '0');
        else big = 1;
        i++;
    }
    if (i == e) return big || ip > now;
    double v = (double)ip;
    if (big) return 1;
    double scale = 0.1;
    if (p[i] == '.') {
        i++;
        while (i < e && p[i] >= '0' && p[i] <= '9') {
            v += (p[i] - '0') * scale;
            scale /= 10;
            i++;
        }
    }
    if (i < e && (p[i] == 'e' || p[i] == 'E')) {
        i++;
        int neg = 0;
        if (i < e && (p[i] == '+' || p[i] == '-')) { neg = p[i] == '-'; i++; }
        int ex = 0;
        while (i < e && p[i] >= '0' && p[i] <= '9') { if (ex < 400) ex = ex * 10 + (p[i] - '0'); i++; }
        for (int k = 0; k < ex && v != 0 && v < 1e300; k++) v = neg ? v / 10 : v * 10;
    }
    return v > (double)now;
}

/* a positive integer in decimal digits only (at most 18): the value, or 0 */
static int64_t decimal_id(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t from, uint32_t to) {
    if (to > n || from >= to || to - from > 18) return 0;
    int64_t v = 0;
    for (uint32_t i = from; i < to; i++) {
        if (p[i] < '0' || p[i] > '9') return 0;
        v = v * 10 + (p[i] - '0');
    }
    return v;
}

#define JWT_MAX 4096

int jwt_verify(const struct hmac_key *key, const uint8_t *__counted_by(n) tok, uint32_t n, int64_t now, int64_t *uid,
               uint8_t *__counted_by(name_cap) name, uint32_t name_cap, uint32_t *name_len) {
    *uid = 0;
    *name_len = 0;
    if (n < 5 || n > JWT_MAX) return AUTH_INVALID;
    uint32_t d1 = ERRV, d2 = ERRV, dots = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t c = tok[i];
        if (c < '!' || c > '~') return AUTH_INVALID;
        if (c == '.') {
            dots++;
            if (d1 == ERRV) d1 = i;
            else d2 = i;
        }
    }
    if (dots != 2 || d1 < 1 || d2 <= d1 + 1) return AUTH_INVALID;
    /* nothing in the token is looked at before its signature checks out */
    uint8_t sig[48];
    if (b64url(tok, n, d2 + 1, n, sig, sizeof sig) != 32) return AUTH_INVALID;
    uint8_t ours[32];
    hmac(key, tok, d2, ours);
    uint8_t diff = 0;
    for (int i = 0; i < 32; i++) diff |= (uint8_t)(ours[i] ^ sig[i]);
    if (diff) return AUTH_INVALID;

    uint8_t buf[JWT_MAX];
    int32_t hl = b64url(tok, n, 0, d1, buf, sizeof buf);
    if (hl < 0 || !header_ok(buf, (uint32_t)hl)) return AUTH_INVALID;
    int32_t pl = b64url(tok, n, d1 + 1, d2, buf, sizeof buf);
    if (pl < 0) return AUTH_INVALID;
    uint32_t m = (uint32_t)pl;
    const uint8_t *__counted_by(m) p = buf;

    /* the payload: an object; sub, exp and username as SPEC.md asks (the last duplicate wins) */
    uint32_t i = json_skip_ws(p, m, 0);
    if (i >= m || p[i] != '{') return AUTH_INVALID;
    i = json_skip_ws(p, m, i + 1);
    int hasExp = 0, expOk = 0, nameOk = 0;
    int64_t id = 0;
    uint32_t nl = 0;
    if (i < m && p[i] == '}') i = ERRV; /* empty: no exp */
    while (i != ERRV) {
        if (i >= m || p[i] != '"') return AUTH_INVALID;
        int esc = 0;
        uint32_t ke = json_string(p, m, i, &esc);
        if (ke == ERRV) return AUTH_INVALID;
        int which = key_is(p, m, i, ke, esc, K_SUB, 3) ? 1 : key_is(p, m, i, ke, esc, K_EXP, 3) ? 2
                  : key_is(p, m, i, ke, esc, K_USERNAME, 8) ? 3 : 0;
        i = json_skip_ws(p, m, ke);
        if (i >= m || p[i] != ':') return AUTH_INVALID;
        i = json_skip_ws(p, m, i + 1);
        uint32_t ve = json_value(p, m, i, 32);
        if (ve == ERRV) return AUTH_INVALID;
        int isStr = p[i] == '"';
        int vesc = 0;
        if (isStr) (void)json_string(p, m, i, &vesc);
        if (which == 1) id = isStr && !vesc ? decimal_id(p, m, i + 1, ve - 1) : 0;
        else if (which == 2) {
            hasExp = p[i] == '-' || (p[i] >= '0' && p[i] <= '9');
            expOk = hasExp && exp_after(p, m, i, ve, now);
        } else if (which == 3) {
            nameOk = isStr;
            if (isStr && name_cap > 0) {
                int32_t l = json_unescape(p, m, i + 1, ve - 1, name, name_cap);
                if (l < 0) return AUTH_PAYLOAD;
                nl = (uint32_t)l;
            }
        }
        i = json_skip_ws(p, m, ve);
        if (i >= m) return AUTH_INVALID;
        if (p[i] == '}') {
            if (json_skip_ws(p, m, i + 1) != m) return AUTH_INVALID;
            break;
        }
        if (p[i] != ',') return AUTH_INVALID;
        i = json_skip_ws(p, m, i + 1);
    }
    if (!hasExp || !expOk) return AUTH_INVALID;
    if (id <= 0 || !nameOk) return AUTH_PAYLOAD;
    *uid = id;
    *name_len = nl;
    return AUTH_OK;
}
