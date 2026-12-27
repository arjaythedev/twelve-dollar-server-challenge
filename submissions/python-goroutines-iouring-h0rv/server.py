"""Single worker HTTP/1.1 feed server for the SQLite challenge."""

import binascii
import hmac
import json
import math
import os
import resource
import time
from dataclasses import dataclass, field
from typing import NamedTuple

import btreedb
import goroutines as go
import tonio.colored as t
from tonio.http import HeadError, HeadParser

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
HEADER = b"\r\nContent-Type: application/json\r\nContent-Length: "
OK = b"HTTP/1.1 200 OK" + HEADER
CREATED = b"HTTP/1.1 201 Created" + HEADER
NOT_FOUND = b"HTTP/1.1 404 Not Found" + HEADER
BAD = b"HTTP/1.1 400 Bad Request" + HEADER
UNAUTHORIZED = b"HTTP/1.1 401 Unauthorized" + HEADER
INTERNAL = b"HTTP/1.1 500 Internal Server Error" + HEADER
UNAVAILABLE = b"HTTP/1.1 503 Service Unavailable" + HEADER
END = b"\r\n\r\n"
# Direct descriptors live in the rings' tables, not in the process table, so the 65,535 descriptor limit does not apply.
# Memory is the cap: at most 4.2 KB per open connection, so 150,000 connections take about 0.63 GB, plus the 64 MB page cache
# and the interpreter. That fits a 2 GB box with room left. Each ring holds 65,535 slots, so this uses three rings.
#: the kernel sizes each ring's table by the soft descriptor limit, and the transport allows 16 rings.
#  A small soft limit is raised to the hard limit, and the connection limit shrinks to what the rings hold.
_soft, _hard = resource.getrlimit(resource.RLIMIT_NOFILE)
if _soft < 65535 and _soft != _hard:
    _soft = 65535 if _hard == resource.RLIM_INFINITY else min(_hard, 65535)
    resource.setrlimit(resource.RLIMIT_NOFILE, (_soft, _hard))
OPEN_LIMIT = min(int(os.environ.get("OPEN_LIMIT", "200000")), 14 * _soft)
KEEP_ALIVE_LIMIT = OPEN_LIMIT
MAX_HEAD = 16384
MAX_BODY = 16384
HEAD_PARSER = HeadParser(
    ["authorization", "transfer-encoding"],
    max_head=MAX_HEAD + len(END),
    max_content_length=MAX_BODY,
)
MAX_WRITES = 512


type Reply = tuple[bytes, bytes]


def frame(reply: Reply, *, close: bool) -> bytes:
    status, body = reply
    end = b"\r\nConnection: close\r\n\r\n" if close else END
    return b"%b%d%b%b" % (status, len(body), end, body)


def error(status: bytes, message: str) -> Reply:
    return status, json.dumps({"error": message}, separators=(",", ":")).encode()


class User(NamedTuple):
    uid: int
    name: str


def reject_constant(value: str) -> None:
    raise ValueError(value)


parse_json = json.JSONDecoder(parse_constant=reject_constant).decode


def decode(segment: bytes) -> bytes:
    return binascii.a2b_base64(
        segment,
        alphabet=binascii.URLSAFE_BASE64_ALPHABET,
        strict_mode=True,
        padded=False,
        canonical=True,
    )


STANDARD_HEADER = b"eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9"  # {"alg":"HS256","typ":"JWT"}


def authenticate(auth: bytes | None) -> User | Reply:
    if auth is None or not auth.startswith(b"Bearer "):
        return error(UNAUTHORIZED, "missing bearer token")
    try:
        header, claims, signature = auth[7:].split(b".")
        digest = hmac.digest(SECRET, header + b"." + claims, "sha256")
        if not hmac.compare_digest(digest, decode(signature)):
            raise ValueError("signature")
        if header != STANDARD_HEADER:
            meta: object = parse_json(decode(header).decode())
            if not isinstance(meta, dict) or meta.get("alg") != "HS256":
                raise ValueError("token")
        payload: object = parse_json(decode(claims).decode())
        if not isinstance(payload, dict):
            raise ValueError("token")
        exp: object = payload.get("exp")
        if (
            not isinstance(exp, (int, float))
            or not math.isfinite(exp)
            or exp <= time.time()
        ):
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


def dispatch(
    db: btreedb.Connection, method: bytes, path: bytes, auth: bytes | None, body: bytes
) -> Reply | NewPost | Like:
    if method == b"GET":
        if path == b"/feed":
            return OK, db.feed()
        if path == b"/health":
            try:
                db.execute("SELECT 1")
            except btreedb.Error as exc:
                return (
                    UNAVAILABLE,
                    json.dumps(
                        {"status": "degraded", "db": "unreachable", "error": str(exc)},
                        separators=(",", ":"),
                    ).encode(),
                )
            return (
                OK,
                b'{"status":"ok","db":"ok","uptime_s":%d}'
                % int(time.monotonic() - START),
            )
        if path.startswith(b"/posts/"):
            key = path[7:]
            if (post := post_id(key)) is not None:
                row = db.post(post)
                return (OK, row) if row else error(NOT_FOUND, "post not found")
            if key.find(b"/") < 0:
                return error(BAD, "invalid post id")
    elif method == b"POST" and (
        path == b"/posts"
        or (
            path.startswith(b"/posts/")
            and path.endswith(b"/like")
            and path.find(b"/", 7, -5) < 0
        )
    ):
        user = authenticate(auth)
        if not isinstance(user, User):
            return user
        if path == b"/posts":
            return parse_post(user, body)
        if (post := post_id(path[7:-5])) is None:
            return error(BAD, "invalid post id")
        return Like(user.uid, post)
    return error(NOT_FOUND, "not found")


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


def database() -> btreedb.Connection:
    # A batch starts its transaction on the first insert and commits on context exit.
    db = btreedb.connect(os.environ["SQLITE_PATH"])
    db.executescript("""PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;
        PRAGMA foreign_keys=ON; PRAGMA locking_mode=EXCLUSIVE;
        PRAGMA mmap_size=0; PRAGMA cache_size=-65536;""")
    return db


@dataclass(slots=True)
class Batch:
    done: t.Event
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
    pending: Batch | None = None
    connections: int = 0
    queued_writes: int = 0

    async def submit(self, command: NewPost | Like) -> Reply:
        # One worker owns the queue. Never acknowledge a write we could not admit.
        if self.queued_writes >= MAX_WRITES:
            return error(UNAVAILABLE, "write queue full")
        batch = self.pending
        if batch is None or len(batch.commands) >= 64:
            self.pending = batch = Batch(t.Event())
        slot = len(batch.commands)
        batch.commands.append(command)
        self.queued_writes += 1
        if slot == 0:
            try:
                await t.sleep(0.001)
                batch.commit(self.db)
            finally:
                self.queued_writes -= len(batch.commands)
                if self.pending is batch:
                    self.pending = None
                batch.done.set()
        else:
            await batch.done.wait()
        if not batch.replies:
            return error(INTERNAL, "internal server error")
        return batch.replies[slot]

    async def handle(self, conn: go.Connection) -> None:
        self.connections += 1
        keep_alive = self.connections <= KEEP_ALIVE_LIMIT
        try:
            buf = b""
            head = None
            requests = 0
            while True:
                while head is None:
                    if not (chunk := await conn.recv(8192)):
                        return
                    buf += chunk
                    del chunk
                    head = HEAD_PARSER.parse(buf)
                auth, coding = head.headers
                if coding is not None:
                    return await refuse(conn)
                start = head.size
                stop = start + (head.content_length or 0)
                while len(buf) < stop:
                    if not (chunk := await conn.recv(8192)):
                        return
                    buf += chunk
                    del chunk
                body, buf = buf[start:stop], buf[stop:]
                try:
                    result = dispatch(self.db, head.method, head.path, auth, body)
                    if isinstance(result, WRITES):
                        result = await self.submit(result)
                except btreedb.Error, UnicodeError:
                    result = error(INTERNAL, "internal server error")
                close = not (head.keep_alive and keep_alive and head.minor_version)
                await conn.send_all(frame(result, close=close))
                del auth, result, body
                if close:
                    if buf:
                        await drain(conn)
                    return
                head = HEAD_PARSER.parse(buf) if buf else None
                requests += 1
                if requests == 16:
                    requests = 0
                    await t.sleep(0)
        except HeadError:
            try:
                await refuse(conn)
            except OSError:
                return
        except OSError, ValueError:
            return
        finally:
            self.connections -= 1


async def drain(conn: go.Connection) -> None:
    #: closing a socket with unread input makes the kernel reset it, and the client can lose the end of the reply.
    for _ in range(8):
        if not await conn.recv(8192):
            return


async def refuse(conn: go.Connection) -> None:
    await conn.send_all(frame(error(BAD, "bad request"), close=True))
    await drain(conn)


async def main() -> None:
    server = Server(database())
    try:
        await go.serve(
            os.environ["HOST"],
            int(os.environ["PORT"]),
            server.handle,
            limit=OPEN_LIMIT,
            backend="uring",
            direct=True,
            listeners=8,
        )
    finally:
        server.db.close()


if __name__ == "__main__":
    go.run(main, threads=0, blocking_threads=1)
