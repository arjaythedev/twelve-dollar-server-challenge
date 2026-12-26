// Tests of the modules that need no server: token verification, request parsing, JSON
// validation, the writer, the record decoder and the feed's digits. build.sh runs them
// before it builds the server.
#include "bytes.isph"
#include "test_text.h"
#include "http.isph"
#include "json.isph"
#include "jwt.isph"
#include "db.isph"
#include "feed.isph"

static uniform int64 checks, failures;
FN void check(flag ok, i32 line) {
  checks++;
  if (ok) return;
  failures++;
  sh_log(X_FAILED, line, failures, 0, 0);
}
#define CHECK(x) check(x, __LINE__)

static uniform Jwt jwt;
static uniform uint8 room[32768], dst[MAX_BODY + SLACK];
#define EXPIRES 2000000000

#define VERIFY(T, now) jwt_verify(jwt, T, T##_N, now)
FN void tokens() {
  uniform uint8 digest[32 + SLACK];
  uniform Sha s = SHA_START;
  sha_finish(s, 0, X_ABC, X_ABC_N, digest);
  CHECK(IS(digest, 32, X_ABC_HASH));
  s = SHA_START;
  sha_finish(s, 0, X_56, X_56_N, digest);
  CHECK(IS(digest, 32, X_56_HASH));

  jwt_init(jwt, DEF_SECRET, DEF_SECRET_N);
  CHECK(VERIFY(X_GOOD, EXPIRES - 1000) == TOKEN_OK);
  CHECK(jwt.user_id == 1);
  CHECK(IS(jwt.name, jwt.name_n, X_NAME));
  CHECK(VERIFY(X_GOOD, EXPIRES - 1) == TOKEN_OK);
  CHECK(VERIFY(X_GOOD, EXPIRES) == TOKEN_INVALID);
  CHECK(VERIFY(X_ESCAPED, EXPIRES - 1000) == TOKEN_OK);
  CHECK(jwt.user_id == 1);
  CHECK(VERIFY(X_ABC, EXPIRES - 1000) == TOKEN_INVALID);
  CHECK(VERIFY(X_LONGER, EXPIRES - 1000) == TOKEN_INVALID);
  CHECK(VERIFY(X_PADDED, EXPIRES - 1000) == TOKEN_INVALID);
  CHECK(VERIFY(X_STRAY, EXPIRES - 1000) == TOKEN_INVALID);
  CHECK(VERIFY(X_EXPONENT, EXPIRES - 1000) == TOKEN_INVALID);
  jwt_init(jwt, X_SECRET2, X_SECRET2_N);
  CHECK(VERIFY(X_GOOD, EXPIRES - 1000) == TOKEN_INVALID);
}

#define PARSE(T) parse_request(T, T##_N, r)
FN void requests() {
  uniform Req r;
  CHECK(PARSE(X_REQ_GET) == COMPLETE);
  CHECK(r.method == GET && r.close && r.consumed == X_REQ_GET_N);
  CHECK(IS(r.path, r.path_n, X_PATH_42));
  CHECK(IS(r.token, r.token_n, X_TOKEN));
  CHECK(PARSE(X_REQ_POST) == COMPLETE);
  CHECK(r.method == POST && !r.close && r.token == NULL && r.body_n == 12 && r.consumed == X_REQ_POST_N);
  CHECK(PARSE(X_REQ_10) == COMPLETE && r.close);
  CHECK(PARSE(X_REQ_HEAD) == INCOMPLETE);
  CHECK(PARSE(X_REQ_SHORT) == INCOMPLETE);
  CHECK(PARSE(X_REQ_MAX) == INCOMPLETE);
  CHECK(PARSE(X_REQ_OVER) == TOO_LARGE);
  CHECK(PARSE(X_REQ_CHUNKED) == BAD);
  CHECK(PARSE(X_REQ_TWO_LENGTHS) == BAD);
  for (i64 i = 0; i < 9000; i++) room[i] = CH_a;
  CHECK(parse_request(room, 9000, r) == TOO_LARGE);
  // Cut anywhere, a good request is only unfinished.
  for (i64 n = 0; n < X_REQ_POST_N; n++) CHECK(parse_request(X_REQ_POST, n, r) == INCOMPLETE);
}

#define BODY(T) validate_body(T, T##_N, dst)
// A document whose body is `n` times the letter a.
FN i64 letters(i64 n) {
  uniform Out o = { room, room + 32768, false };
  PUT(o, X_DOC_START);
  for (i64 i = 0; i < n; i++) put(o, CH_a);
  PUT(o, X_DOC_END);
  return validate_body(room, o.p - room, dst);
}
FN void bodies() {
  CHECK(IS(dst, BODY(X_DOC), X_DOC_TEXT));
  CHECK(BODY(X_DOC_KEY) == 2);
  CHECK(IS(dst, BODY(X_DOC_LAST), X_YES));
  CHECK(BODY(X_DOC_BLANK) == BODY_REQUIRED && BODY(X_DOC_BLANK) < 0);
  CHECK(BODY(X_DOC_NUMBER) == BODY_REQUIRED);
  CHECK(BODY(X_DOC_EMPTY) == BODY_REQUIRED);
  CHECK(letters(500) == 500);
  CHECK(letters(501) == BODY_TOO_LONG && letters(501) < 0);
  CHECK(BODY(X_DOC_BAD) == BODY_MALFORMED && BODY(X_DOC_BAD) < 0);
  CHECK(BODY(X_DOC_TRAILING) == BODY_MALFORMED);
  CHECK(BODY(X_DOC_ESCAPE) == BODY_MALFORMED);
  CHECK(BODY(X_DOC_HALF) == BODY_MALFORMED);
  CHECK(BODY(X_DOC_STRAY) == BODY_MALFORMED);
  CHECK(BODY(X_DOC_OVERLONG) == BODY_MALFORMED);
  CHECK(BODY(X_DOC_SURROGATE) == BODY_MALFORMED);
  CHECK(BODY(X_DOC_CUT) == BODY_MALFORMED);
  for (i64 i = 0; i < 100; i++) room[i] = CH_LBRACKET;
  CHECK(validate_body(room, 100, dst) == BODY_MALFORMED);
}

FN void ids() {
  CHECK(parse_pos_int(X_42, X_42_N) == 42);
  CHECK(parse_pos_int(X_042, X_042_N) == -1);
  CHECK(parse_pos_int(X_1_5, X_1_5_N) == -1);
  CHECK(parse_pos_int(X_42, 0) == -1);
}

FN void writer() {
  uniform Out o = { room, room + 256, false };
  put_int(o, 0);
  put(o, CH_SPACE);
  put_int(o, 1234567);
  put(o, CH_SPACE);
  put_int(o, -45);
  put(o, CH_SPACE);
  put_int(o, ((i64)1) << 63);
  CHECK(!o.full && IS(room, o.p - room, X_INTS));
  // Every length and position of the one byte to escape, so that each lane meets it.
  uniform uint8 plain[200 + SLACK];
  for (i64 n = 1; n <= 100; n++) {
    for (i64 bad = 0; bad <= n; bad++) {
      for (i64 i = 0; i < n; i++) plain[i] = i == bad ? CH_QUOTE : CH_a + (u8)(i % 26);
      plain[n] = CH_QUOTE;  // past the end, so it must not count
      uniform Out w = { room, room + 256, false };
      put_json(w, plain, n);
      flag ok = !w.full && w.p - room == (bad < n ? n + 1 : n);
      for (i64 i = 0; i < n; i++) ok = ok && room[i <= bad ? i : i + 1] == (i == bad ? CH_BACKSLASH : plain[i]);
      CHECK(ok);
    }
  }
  uniform Out e = { room, room + 256, false };
  put_json(e, X_RAW, X_RAW_N);
  CHECK(!e.full && IS(room, e.p - room, X_RAW_JSON));
  // Nothing is written past the end, and what does not fit is reported.
  for (i64 cap = 0; cap < X_RAW_JSON_N; cap++) {
    for (i64 i = 0; i < 64; i++) room[i] = 0;
    uniform Out w = { room, room + cap, false };
    put_json(w, X_RAW, X_RAW_N);
    CHECK(w.full && room[cap] == 0);
  }
}

FN void records() {
  uniform Columns c;
  // header of 5 bytes: NULL, 1-byte int, text of 2, text of 1; then -7, "hi", "x"
  uniform uint8 row[9] = { 5, 0, 1, 17, 15, 0xF9, 104, 105, 120 };
  CHECK(decode(row, 9, 4, c));
  CHECK(int_column(c, 1) == -7 && serial_len(c.type[2]) == 2 && c.at[2] == &row[6] && c.at[3] == &row[8]);
  for (i64 n = 0; n < 9; n++) CHECK(!decode(row, n, 4, c));
  CHECK(!decode(NULL, 0, 1, c));
  // a header that ends inside a varint, and a column of nearly 2^63 bytes
  uniform uint8 cut[2] = { 2, 0x81 };
  CHECK(!decode(cut, 2, 1, c));
  uniform uint8 huge[11] = { 10, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 1 };
  CHECK(!decode(huge, 11, 1, c));
  // an index entry: header of 3 bytes, 3-byte int, 1-byte int; then 500000 and 9
  uniform uint8 entry[7] = { 3, 3, 1, 0x07, 0xA1, 0x20, 9 };
  CHECK(decode(entry, 7, 1, c) && int_column(c, 0) == 500000);
  CHECK(!decode(entry, 5, 1, c));
}

FN void digits() {
  uniform int64 values[10] = { 0, 7, 42, 100, 9999, 10000, 12345678, 99999999, 100000000, -5 };
  uniform Digits d;
  for (uniform int k = 0; k < NUMBERS + SLACK; k++) d.value[k] = values[k % 10];
  to_digits(d);
  uniform Out o = { room, room + 1024, false };
  for (uniform int k = 0; k < NUMBERS; k++) {
    put_digits(o, d, k);
    put(o, CH_COMMA);
    if (k % 10 == 9) {
      CHECK(IS(room, o.p - room, X_DIGITS));
      o.p = room;
    }
  }
}

extern "C" uniform int main() {
  unmasked {
    tokens();
    requests();
    bodies();
    ids();
    writer();
    records();
    digits();
    if (failures == 0) sh_log(X_PASSED, checks, programCount, 0, 0);
  }
  return failures == 0 ? 0 : 1;
}
