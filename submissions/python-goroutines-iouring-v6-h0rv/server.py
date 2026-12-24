"""Single worker HTTP/1.1 feed server for the SQLite challenge."""

import binascii
import gc
import hashlib
import hmac
import json
import os
import resource
import sys
import threading
import time
from collections.abc import Awaitable
from dataclasses import dataclass, field
from typing import NamedTuple

import btreedb
import goroutines as go
import tonio.colored as t
from tonio.http import Head

START = time.monotonic()
SECRET = os.environ["JWT_SECRET"].encode()
POST = """json_object('id',p.id,'body',p.body,'created_at',p.created_at,
                      'author',u.username,'like_count',
                      (SELECT count(*) FROM likes WHERE post_id=p.id))"""
SOURCE = "FROM posts p JOIN users u ON u.id=p.user_id"
# Each item is already valid JSON. Do not parse it a second time just to join it.
FEED = f"""SELECT '{{"posts":[' || coalesce(group_concat(item), '') || ']}}' FROM (
    SELECT {POST} AS item {SOURCE} ORDER BY p.created_at DESC,p.id DESC LIMIT 20)"""
ONE = f"SELECT json_object('post',{POST}) {SOURCE} WHERE p.id=?"
CREATE = """INSERT INTO posts(user_id,body) VALUES(?,?) RETURNING
    json_object('post',json_object('id',id,'body',body,'created_at',created_at,
                'author',?,'like_count',0))"""
LIKE = """INSERT INTO likes(user_id,post_id) SELECT ?,id FROM posts WHERE id=?
          ON CONFLICT(user_id,post_id) DO NOTHING"""
HEADER = b"\r\nContent-Type: application/json"
OK = b"HTTP/1.1 200 OK" + HEADER
CREATED = b"HTTP/1.1 201 Created" + HEADER
NOT_FOUND = b"HTTP/1.1 404 Not Found" + HEADER
BAD = b"HTTP/1.1 400 Bad Request" + HEADER
UNAUTHORIZED = b"HTTP/1.1 401 Unauthorized" + HEADER
INTERNAL = b"HTTP/1.1 500 Internal Server Error" + HEADER
UNAVAILABLE = b"HTTP/1.1 503 Service Unavailable" + HEADER
END = b"\r\n\r\n"
# Direct descriptors live in the rings' tables, not in the process table, so the 65,535 descriptor limit does not apply.
# Memory is the cap. A connection that needs no Python object takes about 2 KB, nearly all of it in the kernel, and the
# server held about 610 MB with 290,000 open connections in tests, plus file cache that the kernel can take back.
#: the kernel sizes each ring's table by the soft descriptor limit, and the transport allows 16 rings.
#  A small soft limit is raised to the hard limit, and the connection limit shrinks to what the rings hold.
_soft, _hard = resource.getrlimit(resource.RLIMIT_NOFILE)
if _soft < 65535 and _soft != _hard:
    _soft = 65535 if _hard == resource.RLIM_INFINITY else min(_hard, 65535)
    resource.setrlimit(resource.RLIMIT_NOFILE, (_soft, _hard))
OPEN_LIMIT = min(int(os.environ.get("OPEN_LIMIT", "340000")), 16 * _soft - 2048)
#: The checkpoint thread copies the WAL into the database after this many writes. Commits go on meanwhile.
CHECKPOINT_WRITES = 8192
#: SQLite reuses the WAL from its start only when all of it is copied, and that needs commits to pause for
#  three disk flushes. So commits pause only once the WAL holds this many frames, about 256 MB.
RESTART_FRAMES = 65536
#: Rounds of copying before commits pause. Each is shorter than the last.
TAIL_ROUNDS = 4
#: The long copies run at the lowest priority, so requests go first. No commit waits for them.
CHECKPOINT_NICE = 19
MAX_HEAD = 16384
MAX_BODY = 16384
#: Writes wait this long and then share one transaction. A longer wait means fewer commits per second.
WRITE_WINDOW = 0.020
BATCH_WRITES = 256
#: A pass of the loop waits for this many completions or this long, so one kernel entry serves many requests.
WAIT_COMPLETIONS = 256
WAIT_TIME = 0.004
#: When more requests wait than this, the newest are answered first. In a short overload most clients then still get a
#  quick reply. A request that has waited 8 seconds gets every fourth answer, so none waits for ever.
NEWEST_FIRST = 128
#: A write that cannot be queued gets a 503. The queue holds about two seconds of writes at 240,000 users.
MAX_WRITES = 4096


type Reply = tuple[bytes, bytes]


def error(status: bytes, message: str) -> Reply:
    return status, json.dumps({"error": message}, separators=(",", ":")).encode()


KEY = (hashlib.sha256(SECRET).digest() if len(SECRET) > 64 else SECRET).ljust(64, b"\0")
INNER = hashlib.sha256(bytes(byte ^ 0x36 for byte in KEY))
OUTER = hashlib.sha256(bytes(byte ^ 0x5C for byte in KEY))


def sign(text: bytes) -> bytes:
    """HMAC-SHA256 of the text. hmac.digest looks up the algorithm and hashes the key again on every call."""
    inner, outer = INNER.copy(), OUTER.copy()
    inner.update(text)
    outer.update(inner.digest())
    return outer.digest()


class User(NamedTuple):
    uid: int
    name: str


def reject_constant(value: str) -> None:
    raise ValueError(value)


DECODER = json.JSONDecoder(parse_constant=reject_constant)


def parse_json(text: str) -> object:
    # decode also runs two regular expressions for the space around the document, which clients rarely send.
    try:
        value, end = DECODER.scan_once(text, 0)
    except StopIteration:
        return DECODER.decode(text)
    return value if end == len(text) else DECODER.decode(text)


def decode(segment: bytes) -> bytes:
    return binascii.a2b_base64(
        segment,
        alphabet=binascii.URLSAFE_BASE64_ALPHABET,
        strict_mode=True,
        padded=False,
        canonical=True,
    )


STANDARD_HEADER = b"eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9."  # {"alg":"HS256","typ":"JWT"}


def authenticate(auth: bytes | None) -> User | Reply:
    if auth is None or not auth.startswith(b"Bearer "):
        return error(UNAUTHORIZED, "missing bearer token")
    try:
        signed, _, signature = auth[7:].rpartition(b".")
        digest = sign(signed)
        if not hmac.compare_digest(digest, decode(signature)):
            raise ValueError("signature")
        if signed.startswith(STANDARD_HEADER):
            claims = signed[len(STANDARD_HEADER) :]
        else:
            header, claims = signed.split(b".")
            meta: object = parse_json(decode(header).decode())
            if not isinstance(meta, dict) or meta.get("alg") != "HS256":
                raise ValueError("token")
        payload: object = parse_json(decode(claims).decode())
        if not isinstance(payload, dict):
            raise ValueError("token")
        exp: object = payload.get("exp")
        # NaN, infinity and integers above every float fail this comparison too.
        if not isinstance(exp, (int, float)) or not time.time() < exp <= sys.float_info.max:
            raise ValueError("expired")
    except ValueError, OverflowError, RecursionError:
        return error(UNAUTHORIZED, "invalid or expired token")
    sub: object = payload.get("sub")
    name: object = payload.get("username")
    if (
        not isinstance(sub, str)
        or not sub.isascii()
        or not sub.isdecimal()
        or not (digits := sub.lstrip("0"))
        or len(digits) > 18
        or not isinstance(name, str)
    ):
        return error(UNAUTHORIZED, "invalid token payload")
    return User(int(digits), name)


class NewPost(NamedTuple):
    user: User
    body: str


class Like(NamedTuple):
    uid: int
    post: int


WRITES = (NewPost, Like)


def parse_post(user: User, data: bytes) -> NewPost | Reply:
    try:
        doc: object = parse_json(data.decode())
    except ValueError, RecursionError:
        return error(BAD, "malformed JSON body")
    text: object = doc.get("body") if isinstance(doc, dict) else None
    if not isinstance(text, str) or not (body := text.strip()):
        return error(BAD, "body is required")
    if len(body) > 500:
        return error(BAD, "body must be at most 500 characters")
    return NewPost(user, body)


def post_id(raw: bytes) -> int | None:
    digits = raw.lstrip(b"0")
    return int(digits) if len(digits) <= 16 and digits.isdigit() else None


def health(db: btreedb.Connection) -> Reply:
    try:
        db.execute("SELECT 1")
    except btreedb.Error as exc:
        report = {"status": "degraded", "db": "unreachable", "error": str(exc)}
        return UNAVAILABLE, json.dumps(report, separators=(",", ":")).encode()
    return OK, b'{"status":"ok","db":"ok","uptime_s":%d}' % int(time.monotonic() - START)


def parse_write(path: bytes, auth: bytes | None, body: bytes) -> NewPost | Like | Reply:
    creates = path == b"/posts"
    if not creates and not (
        path.startswith(b"/posts/") and path.endswith(b"/like") and path.find(b"/", 7, -5) < 0
    ):
        return error(NOT_FOUND, "not found")
    user = authenticate(auth)
    if not isinstance(user, User):
        return user
    if creates:
        return parse_post(user, body)
    if (post := post_id(path[7:-5])) is None:
        return error(BAD, "invalid post id")
    return Like(user.uid, post)


def write(db: btreedb.Connection, command: NewPost | Like) -> Reply:
    if isinstance(command, NewPost):
        user, body = command
        (row,) = db.execute(CREATE, (user.uid, body, user.name))
        return CREATED, row[0]
    db.execute(LIKE, command)
    inserted = db.changes()
    if not inserted and not db.execute(
        "SELECT 1 FROM posts WHERE id=?", (command.post,)
    ):
        return error(NOT_FOUND, "post not found")
    return (
        CREATED if inserted else OK,
        b'{"liked":true,"already_liked":%s,"post_id":%d}'
        % (b"false" if inserted else b"true", command.post),
    )


def database(cache: int = -65536) -> btreedb.Connection:
    #: unix-excl keeps the WAL index in this process's memory, so the connections share it without a lock file.
    db = btreedb.connect(os.environ["SQLITE_PATH"], "unix-excl")
    db.executescript(f"""PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;
        PRAGMA foreign_keys=ON; PRAGMA wal_autocheckpoint=0;
        PRAGMA mmap_size=0; PRAGMA cache_size={cache};""")
    return db


def copy_wal(db: btreedb.Connection) -> int:
    """Copy what readers allow without waiting for them. Returns the WAL's length in frames, or -1 when it is busy."""
    ((_, frames, _),) = db.execute("PRAGMA wal_checkpoint(PASSIVE)")
    return frames


def restarts(ready: threading.Event, writing: threading.Lock) -> None:
    """Copy the last few frames while commits wait, so that SQLite can reuse the WAL from its start."""
    db = database(cache=16)
    while True:
        ready.wait()
        ready.clear()
        with writing:
            copy_wal(db)


def checkpoints(wake: threading.Event, writing: threading.Lock) -> None:
    """Copy the WAL into the database on a second thread, so the serving thread never waits for the disk."""
    db = database(cache=16)
    #: never closed, because closing any descriptor of this file drops SQLite's lock on it
    file = os.open(os.environ["SQLITE_PATH"], os.O_RDONLY)
    wal = os.open(os.environ["SQLITE_PATH"] + "-wal", os.O_RDONLY)
    ready = threading.Event()
    #: started before this thread lowers its priority, because a new thread inherits it and cannot raise it
    threading.Thread(target=restarts, args=(ready, writing), daemon=True).start()
    os.setpriority(os.PRIO_PROCESS, threading.get_native_id(), CHECKPOINT_NICE)
    while True:
        wake.wait()
        wake.clear()
        if copy_wal(db) < RESTART_FRAMES:
            continue
        # SQLite flushes the database only when a copy reaches the end of the WAL, and commits outrun most copies.
        # Each round flushes and copies what arrived during the one before, so little is left for when commits wait.
        os.fdatasync(file)
        for _ in range(TAIL_ROUNDS):
            os.fdatasync(wal)
            copy_wal(db)
            os.fdatasync(file)
        ready.set()


@dataclass(slots=True)
class Batch:
    waiting: list[go.Later] = field(default_factory=list)
    commands: list[NewPost | Like] = field(default_factory=list)
    replies: list[Reply] = field(default_factory=list)

    def commit(self, db: btreedb.Connection) -> None:
        staged: list[Reply] = []
        # No await inside the transaction. A read can never see a partial batch.
        with db:
            for command in self.commands:
                try:
                    staged.append(write(db, command))
                except btreedb.IntegrityError, UnicodeError:
                    # A constraint failure aborts just this statement.
                    staged.append(error(INTERNAL, "internal server error"))
        self.replies = staged


@dataclass(slots=True)
class Server:
    db: btreedb.Connection
    wake: threading.Event
    writing: threading.Lock
    pending: Batch | None = None
    queued_writes: int = 0
    unsaved: int = 0

    def submit(self, command: NewPost | Like) -> Reply | go.Later:
        # One worker owns the queue. Never acknowledge a write we could not admit.
        if self.queued_writes >= MAX_WRITES:
            return error(UNAVAILABLE, "write queue full")
        batch = self.pending
        if batch is None or len(batch.commands) >= BATCH_WRITES:
            self.pending = batch = Batch()
            t.spawn.without_tracking(self.flush(batch))
        reply = go.Later()
        batch.commands.append(command)
        batch.waiting.append(reply)
        self.queued_writes += 1
        return reply

    async def flush(self, batch: Batch) -> None:
        try:
            await t.sleep(WRITE_WINDOW)
            while not self.writing.acquire(blocking=False):
                await t.sleep(0.001)
            try:
                batch.commit(self.db)
            finally:
                self.writing.release()
            self.unsaved += len(batch.commands)
            if self.unsaved >= CHECKPOINT_WRITES:
                self.unsaved = 0
                self.wake.set()
        except btreedb.Error, UnicodeError:
            pass  # the batch has no replies, so each request in it gets an error
        finally:
            self.queued_writes -= len(batch.commands)
            if self.pending is batch:
                self.pending = None
            replies = batch.replies or [error(INTERNAL, "internal server error")] * len(batch.waiting)
            for waiting, reply in zip(batch.waiting, replies, strict=True):
                waiting.set(reply)

    def handle(self, head: Head, body: bytes) -> Reply | Awaitable[Reply]:
        # A read replies at once, with no coroutine. A write parks on its batch.
        path = head.path
        try:
            if head.method == b"GET":
                if path == b"/feed":
                    return OK, self.db.feed()
                if path.startswith(b"/posts/"):
                    key = path[7:]
                    post = int(key) or None if key.isdigit() and len(key) <= 16 else post_id(key)
                    if post is not None:
                        row = self.db.post(post)
                        return (OK, row) if row else error(NOT_FOUND, "post not found")
                    if key.find(b"/") < 0:
                        return error(BAD, "invalid post id")
                elif path == b"/health":
                    return health(self.db)
            elif head.method == b"POST":
                result = parse_write(path, head.headers[0], body)
                return self.submit(result) if isinstance(result, WRITES) else result
            return error(NOT_FOUND, "not found")
        except btreedb.Error, UnicodeError:
            return error(INTERNAL, "internal server error")


async def main() -> None:
    wake, writing = threading.Event(), threading.Lock()
    threading.Thread(target=checkpoints, args=(wake, writing), daemon=True).start()
    server = Server(database(), wake, writing)
    status, body = error(BAD, "bad request")
    try:
        # Requests make no reference cycles, and a collection would stop the loop to look at every object.
        gc.freeze()
        gc.disable()
        await go.serve_http(
            os.environ["HOST"],
            int(os.environ["PORT"]),
            server.handle,
            limit=OPEN_LIMIT,
            backend="uring",
            direct=True,
            resume_gap=1,
            listeners=2,
            multishot=True,
            wait_min=WAIT_COMPLETIONS,
            wait_max=WAIT_TIME,
            open_rings=True,
            newest_first=NEWEST_FIRST,
            headers=("authorization",),
            max_head=MAX_HEAD + len(END),
            max_body=MAX_BODY,
            refusal=b"%b\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%b" % (status, len(body), body),
            drop=(OSError, ValueError),
        )
    finally:
        server.db.close()


if __name__ == "__main__":
    go.run(main, threads=0, blocking_threads=1)
