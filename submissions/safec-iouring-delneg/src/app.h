/* Declarations shared by the checked Safe C files (http/JSON/JWT/records/server). Everything declared here is defined
** in a file compiled with -fsafe-c, so the checker sees both sides of every call. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <td.h>

#define ERRV 0xFFFFFFFFu /* "no position": a parse error */

/* ------------------------------------------------------------------ response buffers (json.c) */
/* Room for the status line and headers in front of a body: written backwards once the body's length is known, so a
** response goes out as one contiguous send without a copy. */
#define OB_HEAD 128u

/* Makes room for `need` more bytes at b->end (grows the buffer). */
void ob_reserve(struct obuf *b, uint32_t need);
void ob_put(struct obuf *b, const uint8_t *__counted_by(n) s, uint32_t n);
void ob_byte(struct obuf *b, uint8_t c);
void ob_int(struct obuf *b, int64_t v);
/* a JSON string, quotes included: '"', '\\' and control characters escaped, the rest copied as is */
void ob_jstr(struct obuf *b, const uint8_t *__counted_by(n) s, uint32_t n);
/* decimal digits of v into out[at ..]; returns the position after them (out must hold 20 more bytes) */
uint32_t fmt_u64(uint8_t *__counted_by(cap) out, uint32_t cap, uint32_t at, uint64_t v);

/* ------------------------------------------------------------------ JSON input (json.c) */
/* Skips one JSON value at p[i ..] (after whitespace); returns the index after it, or ERRV. depth: nesting allowed. */
uint32_t json_skip_ws(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t i);
/* p[i] is '"': returns the index after the closing quote, or ERRV (bad escape, control byte, invalid UTF-8). *esc is
** set to 1 if the string has escapes. */
uint32_t json_string(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t i, int *esc);
uint32_t json_value(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t i, int depth);
/* Decodes the string whose content is p[from .. to) (no quotes, already validated) into out; returns its length, or
** -1 if out is too small. */
int32_t json_unescape(const uint8_t *__counted_by(n) p, uint32_t n, uint32_t from, uint32_t to,
                      uint8_t *__counted_by(cap) out, uint32_t cap);
/* The request body of POST /posts. Returns -1 if it is not valid JSON; otherwise 0, with *len the decoded length of the
** last top-level string member "body" in out, or -1 when the document is not an object or has no such string. */
int json_post_body(const uint8_t *__counted_by(n) p, uint32_t n, uint8_t *__counted_by(cap) out, uint32_t cap,
                   int32_t *len);

/* ------------------------------------------------------------------ JWT (jwt.c) */
enum { AUTH_OK = 0, AUTH_INVALID = 1, AUTH_PAYLOAD = 2 };
#define NAME_MAX_BYTES 256
struct hmac_key { uint32_t inner[8]; uint32_t outer[8]; };
void jwt_init(struct hmac_key *key, const uint8_t *__counted_by(n) secret, uint32_t n);
/* Verifies the token tok[0 .. n) (the part after "Bearer "): signature (HS256 only), exp (required, > now) and the
** payload's shape. On AUTH_OK: *uid, and the username decoded into name (*name_len bytes) when name_cap > 0. */
int jwt_verify(const struct hmac_key *key, const uint8_t *__counted_by(n) tok, uint32_t n, int64_t now, int64_t *uid,
               uint8_t *__counted_by(name_cap) name, uint32_t name_cap, uint32_t *name_len);
/* SHA-256 (exposed for the self-test) */
void sha256(const uint8_t *__counted_by(n) p, uint32_t n, uint8_t *__counted_by(32) out);

/* ------------------------------------------------------------------ records (record.c)
** Columns of a SQLite record (https://sqlite.org/fileformat2.html#record_format), as positions in it. */
struct col { uint32_t off; uint32_t len; uint32_t type; int64_t v; };
/* posts (id, user_id, body, created_at): user id, body and created_at. 1 ok, 0 not a record of that shape. */
int rec_post(const uint8_t *__counted_by(n) p, uint32_t n, int64_t *uid, struct col *body, struct col *ca);
/* users (id, username, ...): the username. */
int rec_user(const uint8_t *__counted_by(n) p, uint32_t n, struct col *name);
/* {"id":..,"body":..,"created_at":..,"author":..,"like_count":..} */
void ob_post(struct obuf *b, int64_t id, const uint8_t *__counted_by(body_n) body, uint32_t body_n,
             const uint8_t *__counted_by(ca_n) ca, uint32_t ca_n, const uint8_t *__counted_by(au_n) au, uint32_t au_n,
             int64_t likes);
