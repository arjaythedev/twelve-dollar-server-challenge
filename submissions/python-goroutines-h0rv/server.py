"""Single worker HTTP/1.1 feed server for the SQLite challenge."""

import binascii
import errno
import hmac
import json
import math
import os
import sqlite3
import time
from collections.abc import Awaitable, Callable
from dataclasses import dataclass, field
from typing import NamedTuple, Protocol

from streams import park
from tonio.colored.net.native import NativeIdlePool as IdlePool
from tonio.colored.net.native import TcpLease as Connection
from tonio.colored.net.native import recv, send_all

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
RETRY_ACCEPT = (errno.EMFILE, errno.ENFILE, errno.ENOBUFS, errno.ENOMEM)


type Reply = tuple[bytes, bytes]


def frame(reply: Reply, *, close: bool) -> bytes:
    status, body = reply
    end = b"\r\nConnection: close\r\n\r\n" if close else END
    return b"".join((status, str(len(body)).encode(), end, body))


def write_reply(fd: Connection, reply: Reply, *, close: bool) -> bytes:
    status, body = reply
    end = b"\r\nConnection: close\r\n\r\n" if close else END
    head = b"".join((status, str(len(body)).encode(), end))
    try:
        sent = fd.send_nowait(head, body)
    except BlockingIOError:
        sent = 0
    if sent < len(head):
        return head[sent:] + body
    return body[sent - len(head) :]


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
    db: sqlite3.Cursor, method: bytes, path: bytes, auth: bytes, body: bytes
) -> Reply | NewPost | Like:
    if method == b"GET":
        if path == b"/feed":
            return OK, db.execute(FEED).fetchone()[0]
        if path == b"/health":
            try:
                db.execute("SELECT 1").fetchone()
            except sqlite3.Error as exc:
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
        if path.startswith(b"/posts/") and b"/" not in (key := path[7:]):
            if (post := post_id(key)) is None:
                return error(BAD, "invalid post id")
            row = db.execute(ONE, (post,)).fetchone()
            return (OK, row[0]) if row else error(NOT_FOUND, "post not found")
    elif method == b"POST" and (
        path == b"/posts"
        or (
            path.startswith(b"/posts/")
            and path.endswith(b"/like")
            and b"/" not in path[7:-5]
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


def write(db: sqlite3.Cursor, command: NewPost | Like) -> Reply:
    if isinstance(command, NewPost):
        user, body = command
        (row,) = db.execute(CREATE, (user.uid, body, user.name)).fetchall()
        return CREATED, row[0]
    inserted = db.execute(LIKE, command).rowcount
    if (
        not inserted
        and not db.execute("SELECT 1 FROM posts WHERE id=?", (command.post,)).fetchone()
    ):
        return error(NOT_FOUND, "post not found")
    return (
        CREATED if inserted else OK,
        b'{"liked":true,"already_liked":%s,"post_id":%d}'
        % (b"false" if inserted else b"true", command.post),
    )


class Signal(Protocol):
    def wait(self) -> Awaitable[object]: ...
    def set(self) -> bool | None: ...


@dataclass(slots=True)
class Batch:
    done: Signal
    commands: list[NewPost | Like] = field(default_factory=list)
    replies: list[Reply] = field(default_factory=list)

    def commit(self, db: sqlite3.Cursor) -> None:
        staged: list[Reply] = []
        # No await inside the transaction. A read can never see a partial batch.
        with db.connection:
            for command in self.commands:
                try:
                    staged.append(write(db, command))
                except sqlite3.IntegrityError, UnicodeError:
                    # A constraint failure aborts just this statement.
                    staged.append(error(INTERNAL, "internal server error"))
        self.replies = staged


@dataclass(slots=True)
class Server:
    db: sqlite3.Cursor
    event: Callable[[], Signal]
    sleep: Callable[[float], Awaitable[None]]
    pending: Batch | None = None
    connections: int = 0
    keep_alive_limit: int = KEEP_ALIVE_LIMIT
    queued_writes: int = 0

    async def submit(self, command: NewPost | Like) -> Reply:
        # One worker owns the queue. Never acknowledge a write we could not admit.
        if self.queued_writes >= MAX_WRITES:
            return error(UNAVAILABLE, "write queue full")
        batch = self.pending
        if batch is None or len(batch.commands) >= 64:
            self.pending = batch = Batch(self.event())
        slot = len(batch.commands)
        batch.commands.append(command)
        self.queued_writes += 1
        if slot == 0:
            try:
                await self.sleep(0.001)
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


async def handle(
    conn: Connection,
    server: Server,
    buf: bytes = b"",
    pending_close: bytes = b"",
    *,
    read_or_park: Callable[[], bytes | None] | None = None,
    pending_keep: bytes = b"",
    counted: bool = False,
) -> None:
    if not counted:
        server.connections += 1
    try:
        if pending_close:
            await send_all(conn, pending_close)
            return
        if pending_keep:
            await send_all(conn, pending_keep)
        requests = 0
        while True:
            if not buf:
                chunk = (
                    await recv(conn, 8192) if read_or_park is None else read_or_park()
                )
                if not chunk:
                    return
                buf = chunk
                del chunk
            while (end := buf.find(END)) < 0:
                if len(buf) > 16384 or not (chunk := await recv(conn, 8192)):
                    return
                buf += chunk
                del chunk
            if end > 16384:
                return
            method, url, length, auth, close = parse(buf[:end])
            start = end + 4
            while len(buf) < start + length:
                if not (chunk := await recv(conn, 8192)):
                    return
                buf += chunk
                del chunk
            body, buf = buf[start : start + length], buf[start + length :]
            try:
                result = dispatch(server.db, method, url.partition(b"?")[0], auth, body)
                if isinstance(result, (NewPost, Like)):
                    result = await server.submit(result)
            except sqlite3.Error, UnicodeError:
                result = error(INTERNAL, "internal server error")
            # Apply keep-alive admission to new connections, not admitted ones.
            close = close or (
                not counted and server.connections > server.keep_alive_limit
            )
            data = frame(result, close=close)
            del result, body, auth
            await send_all(conn, data)
            del data
            if close:
                return
            requests += 1
            if requests == 16:
                requests = 0
                await server.sleep(0)
    except OSError, ValueError:
        return
    finally:
        server.connections -= 1
        conn.close()


def parse(head: bytes) -> tuple[bytes, bytes, int, bytes, bool]:
    first, _, headers = head.partition(b"\r\n")
    method, url, version = first.split(b" ")
    if version != b"HTTP/1.1":
        raise ValueError("expected HTTP/1.1")
    lower = headers.lower()
    if (
        method == b"GET"
        and b"transfer-encoding" not in lower
        and b"content-length" not in lower
        and b"connection:" not in lower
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


def database() -> sqlite3.Cursor:
    # A batch starts its transaction on the first insert and commits on context exit.
    db = sqlite3.connect(os.environ["SQLITE_PATH"], isolation_level="DEFERRED")
    db.text_factory = bytes
    db.executescript("""PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;
        PRAGMA foreign_keys=ON; PRAGMA locking_mode=EXCLUSIVE;
        PRAGMA mmap_size=536870912; PRAGMA cache_size=-32768;""")
    return db.cursor()


class Admission:
    """One worker shares a connection budget across all listening sockets."""

    retry_errors = RETRY_ACCEPT

    def __init__(self, server: Server, *, batch: int, limit: int) -> None:
        import goroutines as go
        import tonio.colored as t

        if batch < 1 or limit <= server.keep_alive_limit:
            raise ValueError("leave room above the keep-alive limit")
        self.server = server
        self.batch = batch
        self.limit = limit
        self.active = 0
        self.burst = 0
        self.ready = t.Event()
        self.launch = go.detach
        self.idle: IdlePool | None = None

    async def room(self) -> None:
        if self.burst >= self.batch:
            self.burst = 0
            await self.server.sleep(0)
        while self.active >= self.limit:
            await self.ready.wait()

    def try_inline_close(self, fd: Connection) -> tuple[bytes, bytes] | None:
        try:
            buf = fd.recv_nowait(8192)
        except BlockingIOError:
            return b"", b""
        except OSError:
            return None
        if not buf:
            return None
        end = buf.find(END)
        if end < 0 or not buf.startswith(b"GET "):
            return buf, b""
        try:
            method, url, length, auth, close = parse(buf[:end])
            if length or not (
                close or self.server.connections >= self.server.keep_alive_limit
            ):
                return buf, b""
            try:
                result = dispatch(
                    self.server.db, method, url.partition(b"?")[0], auth, b""
                )
            except sqlite3.Error, UnicodeError:
                result = error(INTERNAL, "internal server error")
            assert not isinstance(result, (NewPost, Like))
            if rest := write_reply(fd, result, close=True):
                return b"", rest
        except OSError, ValueError:
            pass
        return None

    def submit(
        self,
        conn: Connection,
        buf: bytes = b"",
        pending_close: bytes = b"",
        *,
        resumed: bool = False,
        pending_keep: bytes = b"",
    ) -> None:
        if not resumed:
            self.active += 1
            self.burst += 1
        task = self.serve(conn, buf, pending_close, pending_keep, resumed)
        try:
            self.launch(task)
        except BaseException:
            task.close()
            self.release()
            if resumed:
                self.server.connections -= 1
            conn.close()
            raise

    def release(self) -> None:
        self.active -= 1
        if self.active == self.limit - 1:
            ready, self.ready = self.ready, self.server.event()
            ready.set()

    async def serve(
        self,
        conn: Connection,
        buf: bytes,
        pending_close: bytes,
        pending_keep: bytes,
        resumed: bool,
    ) -> None:
        parked = False

        def read_or_park() -> bytes | None:
            nonlocal parked
            assert self.idle is not None
            try:
                return conn.recv_nowait(8192)
            except BlockingIOError:
                pass
            park(conn, self.idle)
            parked = True
            self.server.connections += 1
            return None

        try:
            await handle(
                conn,
                self.server,
                buf,
                pending_close,
                read_or_park=read_or_park if self.idle is not None else None,
                pending_keep=pending_keep,
                counted=resumed,
            )
        finally:
            if not parked:
                self.release()

    def resume_idle(self, fd: Connection) -> None:
        idle = self.idle
        assert idle is not None
        handed_off = False
        try:
            try:
                buf = fd.recv_nowait(8192)
            except BlockingIOError:
                park(fd, idle)
                handed_off = True
                return
            if not buf:
                return
            end = buf.find(END)
            if end >= 0 and end + 4 == len(buf) and buf.startswith(b"GET "):
                method, url, length, auth, close = parse(buf[:end])
                if not length:
                    try:
                        result = dispatch(
                            self.server.db, method, url.partition(b"?")[0], auth, b""
                        )
                    except sqlite3.Error, UnicodeError:
                        result = error(INTERNAL, "internal server error")
                    assert not isinstance(result, (NewPost, Like))
                    if rest := write_reply(fd, result, close=close):
                        handed_off = True
                        self.submit(
                            fd,
                            pending_close=rest if close else b"",
                            pending_keep=b"" if close else rest,
                            resumed=True,
                        )
                    elif not close:
                        park(fd, idle)
                        handed_off = True
                    return
            handed_off = True
            self.submit(fd, buf, resumed=True)
        except OSError, ValueError:
            pass
        finally:
            if not handed_off:
                self.server.connections -= 1
                self.release()
                fd.close()


async def serve(*, accept_batch: int = 64, listeners: int = 8) -> None:
    import tonio.colored as t
    from streams import listen

    server = Server(database(), t.Event, t.sleep, keep_alive_limit=KEEP_ALIVE_LIMIT)
    await listen(
        Admission(server, batch=accept_batch, limit=60_000),
        listeners=listeners,
    )


if __name__ == "__main__":
    import goroutines as go

    go.run(serve, threads=1, blocking_threads=1)
