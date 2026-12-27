"""Training run for the profile guided build of btreedb. It makes a small database with the challenge schema
and runs the server's own read and write paths on it. Nothing from this run is kept except compiler profile data."""

import os
import sys

os.environ.setdefault("JWT_SECRET", "training")
os.environ["SQLITE_PATH"] = path = sys.argv[1]
import server  # noqa: E402

SCHEMA = """
CREATE TABLE users (
  id          INTEGER PRIMARY KEY,
  username    TEXT NOT NULL UNIQUE,
  created_at  TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now'))
);
CREATE TABLE posts (
  id          INTEGER PRIMARY KEY,
  user_id     INTEGER NOT NULL REFERENCES users(id),
  body        TEXT NOT NULL CHECK (length(body) BETWEEN 1 AND 500),
  created_at  TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now'))
);
CREATE TABLE likes (
  user_id     INTEGER NOT NULL REFERENCES users(id),
  post_id     INTEGER NOT NULL REFERENCES posts(id),
  created_at  TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now')),
  PRIMARY KEY (user_id, post_id)
);
CREATE INDEX posts_created_at_id_idx ON posts (created_at DESC, id DESC);
CREATE INDEX likes_post_id_idx       ON likes (post_id);
"""
USERS, POSTS = 20_000, 100_000

for suffix in ("", "-wal", "-shm"):
    if os.path.exists(path + suffix):
        os.unlink(path + suffix)
db = server.database()
db.executescript(SCHEMA)
with db:
    for uid in range(1, USERS + 1):
        db.execute("INSERT INTO users(id,username) VALUES(?,?)", (uid, f"user_{uid}"))
    for pid in range(1, POSTS + 1):
        db.execute("INSERT INTO posts(user_id,body) VALUES(?,?)", (pid * 7919 % USERS + 1, f"post number {pid} " * (pid % 9 + 1)))
    for pid in range(1, POSTS + 1, 3):
        for k in range(pid % 5):
            db.execute(server.LIKE, ((pid + k * 131) % USERS + 1, pid))
db.execute("PRAGMA wal_checkpoint(TRUNCATE)")

for step in range(400):
    for _ in range(75):
        server.dispatch(db, b"GET", b"/feed", None, b"")
    for k in range(8):
        server.dispatch(db, b"GET", b"/posts/%d" % (POSTS - (step * 37 + k * 101) % 5000), None, b"")
    batch = server.Batch(None)
    for k in range(4):
        user = server.User((step * 13 + k) % USERS + 1, "user")
        batch.commands.append(server.NewPost(user, f"training post {step} {k}"))
        batch.commands.append(server.Like(user.uid, POSTS - (step + k * 17) % 300))
    batch.commit(db)
    if step % 100 == 99:
        db.execute("PRAGMA wal_checkpoint(PASSIVE)")
assert b'"posts":[' in db.feed()
db.close()
