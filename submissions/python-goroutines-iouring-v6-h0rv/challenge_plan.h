/*
 * Everything this module knows about the $12 server challenge lives in this file:
 * the schema it pins, the two read queries, the JSON shape and which columns feed it.
 * btreedb.c is generic and only interprets the ReadPlan below. It is included after the
 * plan types are defined.
 *
 * The SQL text must stay identical to the scored server (python-goroutines-h0rv), because
 * it is the reference the B-tree path is tested against and the fallback when it cannot answer.
 */

#define POST_OBJECT \
    "json_object('id',p.id,'body',p.body,'created_at',p.created_at,\n" \
    "                      'author',u.username,'like_count',\n" \
    "                      (SELECT count(*) FROM likes WHERE post_id=p.id))"
#define POST_SOURCE "FROM posts p JOIN users u ON u.id=p.user_id"

/* Exact text of each object in sqlite_schema (the CREATE statements of schema.sql). */
static const Pinned CHALLENGE_PINS[] = {
    {"users",
     "CREATE TABLE users (\n"
     "  id          INTEGER PRIMARY KEY,\n"
     "  username    TEXT NOT NULL UNIQUE,\n"
     "  created_at  TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now'))\n"
     ")"},
    {"posts",
     "CREATE TABLE posts (\n"
     "  id          INTEGER PRIMARY KEY,\n"
     "  user_id     INTEGER NOT NULL REFERENCES users(id),\n"
     "  body        TEXT NOT NULL CHECK (length(body) BETWEEN 1 AND 500),\n"
     "  created_at  TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now'))\n"
     ")"},
    {"likes",
     "CREATE TABLE likes (\n"
     "  user_id     INTEGER NOT NULL REFERENCES users(id),\n"
     "  post_id     INTEGER NOT NULL REFERENCES posts(id),\n"
     "  created_at  TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now')),\n"
     "  PRIMARY KEY (user_id, post_id)\n"
     ")"},
    {"posts_created_at_id_idx",
     "CREATE INDEX posts_created_at_id_idx ON posts (created_at DESC, id DESC)"},
    {"likes_post_id_idx",
     "CREATE INDEX likes_post_id_idx       ON likes (post_id)"},
};

/* One post object: the key text, where the value comes from and which column holds it. */
static const JsonField CHALLENGE_POST[] = {
    {LIT("{\"id\":"), FROM_ROWID, 0},
    {LIT(",\"body\":"), FROM_ROW_TEXT, 2},
    {LIT(",\"created_at\":"), FROM_ROW_TEXT, 3},
    {LIT(",\"author\":"), FROM_JOINED_TEXT, 1},
    {LIT(",\"like_count\":"), FROM_LIKE_COUNT, 0},
};

static const ReadPlan CHALLENGE = {
    .feed_sql =
        "SELECT '{\"posts\":[' || coalesce(group_concat(item), '') || ']}' FROM (\n"
        "    SELECT " POST_OBJECT " AS item " POST_SOURCE
        " ORDER BY p.created_at DESC,p.id DESC LIMIT 20)",
    .one_sql = "SELECT json_object('post'," POST_OBJECT ") " POST_SOURCE " WHERE p.id=?",
    .pins = CHALLENGE_PINS,
    .npins = sizeof CHALLENGE_PINS / sizeof CHALLENGE_PINS[0],
    .row_table = "posts",
    .join_table = "users",
    .newest_index = "posts_created_at_id_idx",
    .likes_index = "likes_post_id_idx",
    /* newest index record: created_at, id, rowid. Both key columns are DESC. */
    .newest_index_id_column = 1,
    .join_column = 1,
    /* created_at, the first key of the newest index */
    .order_column = 3,
    .feed_rows = 20,
    /* One range walk of the likes index when the feed's ids lie this close together. */
    .narrow_span = 512,
    .fields = CHALLENGE_POST,
    .nfields = sizeof CHALLENGE_POST / sizeof CHALLENGE_POST[0],
    .object_end = LIT("}"),
    .feed_open = LIT("{\"posts\":["),
    .feed_close = LIT("]}"),
    .one_open = LIT("{\"post\":"),
    .one_close = LIT("}"),
};
