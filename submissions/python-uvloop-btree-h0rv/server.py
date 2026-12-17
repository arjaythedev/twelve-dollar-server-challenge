"""Single thread asyncio.Protocol HTTP/1.1 feed server for the SQLite challenge, on uvloop."""

import asyncio
import binascii
import hmac
import json
import math
import os
import time
from typing import NamedTuple

import btreedb
import uvloop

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
# Leave room for new arrivals under the challenge's 65,535 descriptor limit.
KEEP_ALIVE_LIMIT = 50_000
MAX_WRITES = 512
ADMISSION_LIMIT = 60_000


type Reply = tuple[bytes, bytes]


def frame(reply: Reply, *, close: bool) -> bytes:
    status, body = reply
    end = b"\r\nConnection: close\r\n\r\n" if close else END
    return b"".join((status, str(len(body)).encode(), end, body))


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


def authenticate(auth: bytes) -> User | Reply:
    if not auth.startswith(b"Bearer "):
        return error(UNAUTHORIZED, "missing bearer token")
    try:
        header, claims, signature = auth[7:].split(b".")
        digest = hmac.digest(SECRET, header + b"." + claims, "sha256")
        if not hmac.compare_digest(digest, decode(signature)):
            raise ValueError("signature")
        meta: object = parse_json(decode(header).decode())
        payload: object = parse_json(decode(claims).decode())
        if (
            not isinstance(meta, dict)
            or meta.get("alg") != "HS256"
            or not isinstance(payload, dict)
        ):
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
    db: btreedb.Connection, method: bytes, path: bytes, auth: bytes, body: bytes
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
        if path.startswith(b"/posts/") and (key := path[7:]).find(b"/") < 0:
            if (post := post_id(key)) is None:
                return error(BAD, "invalid post id")
            row = db.post(post)
            return (OK, row) if row else error(NOT_FOUND, "post not found")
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


def parse(head: bytes) -> tuple[bytes, bytes, int, bytes, bool]:
    first, _, headers = head.partition(b"\r\n")
    method, url, version = first.split(b" ")
    if version != b"HTTP/1.1":
        raise ValueError("expected HTTP/1.1")
    lower = headers.lower()
    if (
        method == b"GET"
        and lower.find(b"transfer-encoding") < 0
        and lower.find(b"content-length") < 0
        and lower.find(b"connection:") < 0
    ):
        return method, url, 0, b"", False
    length = 0
    has_length = close = False
    auth = b""
    for line in headers.split(b"\r\n"):
        key, value = line.split(b":", 1)
        if key.strip() != key:
            raise ValueError("invalid header")
        key = key.lower()
        if key == b"transfer-encoding":
            raise ValueError("transfer coding not supported")
        if key == b"content-length":
            if has_length or not value.strip().isdigit():
                raise ValueError("invalid length")
            length = int(value)
            has_length = True
            if length > 16384:
                raise ValueError("body too large")
        elif key == b"authorization":
            auth = value.strip()
        elif key == b"connection":
            close = close or any(
                v.strip() == b"close" for v in value.lower().split(b",")
            )
    return method, url, length, auth, close


def database() -> btreedb.Connection:
    # A batch begins on entering the block and commits on leaving it.
    db = btreedb.connect(os.environ["SQLITE_PATH"])
    db.executescript("""PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;
        PRAGMA foreign_keys=ON; PRAGMA locking_mode=EXCLUSIVE;
        PRAGMA mmap_size=0; PRAGMA cache_size=-65536;""")
    return db


class Batch:
    __slots__ = ("waiters", "commands", "replies")

    def __init__(self) -> None:
        self.waiters: list[tuple[Conn, bool]] = []
        self.commands: list[NewPost | Like] = []
        self.replies: list[Reply] = []

    def commit(self, db: btreedb.Connection) -> None:
        staged: list[Reply] = []
        # Nothing yields inside the transaction. A read can never see a partial batch.
        with db:
            for command in self.commands:
                try:
                    staged.append(write(db, command))
                except btreedb.IntegrityError, UnicodeError:
                    # A constraint failure aborts just this statement.
                    staged.append(error(INTERNAL, "internal server error"))
        self.replies = staged


class Server:
    __slots__ = ("db", "loop", "pending", "connections", "queued_writes")

    def __init__(self, db: btreedb.Connection, loop: asyncio.AbstractEventLoop) -> None:
        self.db = db
        self.loop = loop
        self.pending: Batch | None = None
        self.connections = 0
        self.queued_writes = 0

    def submit(
        self, conn: "Conn", command: NewPost | Like, close: bool
    ) -> Reply | None:
        """Queue a write. Returns a reply only when the write is refused."""
        if self.queued_writes >= MAX_WRITES:
            return error(UNAVAILABLE, "write queue full")
        batch = self.pending
        if batch is None or len(batch.commands) >= 64:
            self.pending = batch = Batch()
        batch.commands.append(command)
        batch.waiters.append((conn, close))
        self.queued_writes += 1
        if len(batch.commands) == 1:
            self.loop.call_later(0.001, self.flush, batch)
        return None

    def flush(self, batch: Batch) -> None:
        try:
            batch.commit(self.db)
        except btreedb.Error:
            batch.replies = []
        finally:
            self.queued_writes -= len(batch.commands)
            if self.pending is batch:
                self.pending = None
        failed = error(INTERNAL, "internal server error")
        replies = batch.replies
        for slot, (conn, close) in enumerate(batch.waiters):
            conn.reply(replies[slot] if replies else failed, close)


class Conn(asyncio.Protocol):
    __slots__ = ("server", "transport", "buf", "busy", "keep_alive", "paused")

    def __init__(self, server: Server) -> None:
        self.server = server
        self.transport: asyncio.Transport | None = None
        self.buf = b""
        self.busy = False
        self.paused = False
        self.keep_alive = True

    def connection_made(self, transport: asyncio.Transport) -> None:  # type: ignore[override]
        server = self.server
        server.connections += 1
        if server.connections > ADMISSION_LIMIT:
            # The goroutines server leaves the extra client queued in the accept backlog.
            # Here the extra client is refused.
            transport.abort()
            return
        self.keep_alive = server.connections <= KEEP_ALIVE_LIMIT
        self.transport = transport

    def connection_lost(self, exc: Exception | None) -> None:
        self.server.connections -= 1
        self.transport = None
        self.buf = b""

    def data_received(self, data: bytes) -> None:
        self.buf = self.buf + data if self.buf else data
        if not self.busy:
            self.process()
        elif len(self.buf) > 32768 and not self.paused and self.transport:
            # A client that pipelines behind a pending write gets TCP backpressure.
            self.paused = True
            self.transport.pause_reading()

    def process(self) -> None:
        transport = self.transport
        server = self.server
        while transport is not None and self.buf:
            buf = self.buf
            end = buf.find(END)
            if end < 0:
                if len(buf) > 16384:
                    transport.close()
                return
            if end > 16384:
                transport.close()
                return
            try:
                method, url, length, auth, close = parse(buf[:end])
            except ValueError:
                transport.close()
                return
            start = end + 4
            if len(buf) < start + length:
                return
            body = buf[start : start + length]
            self.buf = buf[start + length :]
            try:
                result = dispatch(server.db, method, url.partition(b"?")[0], auth, body)
                if isinstance(result, (NewPost, Like)):
                    result = server.submit(self, result, close or not self.keep_alive)
                    if result is None:
                        self.busy = True
                        return
            except btreedb.Error, UnicodeError:
                result = error(INTERNAL, "internal server error")
            close = close or not self.keep_alive
            transport.write(frame(result, close=close))
            if close:
                transport.close()
                return

    def reply(self, result: Reply, close: bool) -> None:
        transport = self.transport
        if transport is None:
            return
        transport.write(frame(result, close=close))
        if close:
            transport.close()
            return
        self.busy = False
        if self.paused:
            self.paused = False
            transport.resume_reading()
        if self.buf:
            self.process()


async def main() -> None:
    loop = asyncio.get_running_loop()
    server = Server(database(), loop)
    listener = await loop.create_server(
        lambda: Conn(server), os.environ["HOST"], int(os.environ["PORT"]), backlog=4096
    )
    try:
        await asyncio.Event().wait()
    finally:
        listener.close()
        server.db.close()


if __name__ == "__main__":
    asyncio.run(main(), loop_factory=uvloop.new_event_loop)
