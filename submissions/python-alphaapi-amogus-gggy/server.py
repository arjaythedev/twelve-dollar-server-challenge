import asyncio
import json
import os
import time
from pathlib import Path

from alphaapi import Application, JsonResponse, Response, jwt_required, path
import _btree


POST_ROWS = """
    SELECT p.id, p.body, p.created_at, u.username,
           (SELECT count(*) FROM likes WHERE post_id = p.id) AS like_count
    FROM posts AS p JOIN users AS u ON u.id = p.user_id
"""
POST_JSON = """
    json_object('id', id, 'body', body, 'created_at', created_at,
                'author', username, 'like_count', like_count)
"""
FEED_QUERY = f"""
    SELECT CAST(json_object('posts', json_group_array({POST_JSON})) AS BLOB)
    FROM ({POST_ROWS} ORDER BY p.created_at DESC, p.id DESC LIMIT 20)
"""
GET_POST = f"""
    SELECT CAST(json_object('post', {POST_JSON}) AS BLOB)
    FROM ({POST_ROWS} WHERE p.id = ?)
"""
CREATE_POST = """
    INSERT INTO posts (user_id, body) VALUES (?, ?)
    RETURNING CAST(json_object('post', json_object(
        'id', id, 'body', body, 'created_at', created_at,
        'author', ?, 'like_count', 0
    )) AS BLOB)
"""
LIKE_POST = """
    INSERT INTO likes (user_id, post_id) SELECT ?, id FROM posts WHERE id = ?
    ON CONFLICT (user_id, post_id) DO NOTHING
    RETURNING CAST(json_object(
        'liked', json('true'), 'already_liked', json('false'), 'post_id', post_id
    ) AS BLOB)
"""
POST_EXISTS = "SELECT 1 FROM posts WHERE id = ?"
LIKE_DUPLICATE = """
    SELECT CAST(json_object(
        'liked', json('true'), 'already_liked', json('true'), 'post_id', ?
    ) AS BLOB)
"""


class APIError(Exception):
    def __init__(self, status, message):
        self.status = status
        self.message = message


class ReadBatcher:
    __slots__ = ("connection", "loop", "pending", "timer")
    LIMIT = 256
    DELAY = 0.050

    def __init__(self, connection, loop):
        self.connection = connection
        self.loop = loop
        self.pending = {}
        self.timer = None

    def submit(self, key):
        existing = self.pending.get(key)
        if existing is not None:
            return existing
        future = self.loop.create_future()
        self.pending[key] = future
        count = len(self.pending)
        if count == 1:
            self.timer = self.loop.call_later(self.DELAY, self.flush)
        if count == self.LIMIT:
            timer, self.timer = self.timer, None
            if timer is not None:
                timer.cancel()
            self.flush()
        return future

    def flush(self):
        pending, self.pending = self.pending, {}
        self.timer = None
        if not pending:
            return
        keys = tuple(pending)
        try:
            values = _btree.read_many(self.connection, keys)
            if values is None:
                values = [None] * len(keys)
            for index, key in enumerate(keys):
                value = values[index]
                if value is None:
                    if key == 0:
                        [(value,)] = _btree.execute(self.connection, FEED_QUERY, ())[0]
                    else:
                        rows, _ = _btree.execute(self.connection, GET_POST, (key,))
                        value = rows[0][0] if rows else b""
                if key != 0 and not value:
                    response = Response(b'{"error":"post not found"}', 404, None, "application/json")
                else:
                    response = Response(value, 200, None, "application/json")
                future = pending[key]
                if not future.done():
                    future.set_result(response)
        except Exception as error:
            for future in pending.values():
                if not future.done():
                    future.set_exception(error)


class WriteBatcher:
    __slots__ = ("connection", "loop", "pending", "timer")
    LIMIT = 256
    DELAY = 0.050

    def __init__(self, connection, loop):
        self.connection = connection
        self.loop = loop
        self.pending = []
        self.timer = None

    def submit(self, sql, params):
        future = self.loop.create_future()
        if not self.pending:
            self.timer = self.loop.call_later(self.DELAY, self.flush)
        self.pending.append((sql, params, future))
        if len(self.pending) == self.LIMIT:
            timer, self.timer = self.timer, None
            if timer is not None:
                timer.cancel()
            self.flush()
        return future

    def flush(self):
        pending, self.pending = self.pending, []
        self.timer = None
        if not pending:
            return
        operations = [(sql, params) for sql, params, _ in pending]
        try:
            results = _btree.execute_many(self.connection, operations)
        except Exception as error:
            for _, _, future in pending:
                if not future.done():
                    future.set_exception(error)
            return
        for (_, _, future), result in zip(pending, results):
            if not future.done():
                future.set_result(result)


def positive_id(value):
    return _btree.parse_id(value) if isinstance(value, str) else None


def reject_constant(value):
    raise ValueError(f"Invalid JSON constant: {value}")


def authenticated_user(request):
    claims = request.jwt_claims
    if not isinstance(claims, dict):
        raise APIError(401, "invalid token payload")
    user_id = positive_id(claims.get("sub"))
    username = claims.get("username")
    if user_id is None or not isinstance(username, str):
        raise APIError(401, "invalid token payload")
    return user_id, username


def post_body(request):
    try:
        data = json.loads(request.body.decode("utf-8"), parse_constant=reject_constant)
        body = data.get("body") if isinstance(data, dict) else None
        if isinstance(body, str):
            body.encode("utf-8")
    except (ValueError, RecursionError):
        raise APIError(400, "malformed JSON body") from None

    body = body.strip() if isinstance(body, str) else ""
    if not body:
        raise APIError(400, "body is required")
    if len(body) > 500:
        raise APIError(400, "body must be at most 500 characters")
    return body


def make_app(sqlite_path, secret):
    database_path = str(Path(sqlite_path).resolve())
    connection = _btree.open(database_path)
    execute_sql = _btree.execute
    read_batcher = None
    write_batcher = None
    if execute_sql(connection, "PRAGMA journal_mode=WAL", ())[0] != [("wal",)]:
        raise RuntimeError("Could not enable WAL")
    execute_sql(connection, "PRAGMA synchronous=NORMAL", ())
    execute_sql(connection, "PRAGMA foreign_keys=ON", ())
    started = time.monotonic()

    async def health():
        try:
            execute_sql(connection, "SELECT 1", ())
        except RuntimeError as error:
            return JsonResponse({"status": "degraded", "db": "unreachable", "error": str(error)}, status=503)
        return JsonResponse({"status": "ok", "db": "ok", "uptime_s": int(time.monotonic() - started)})

    async def feed():
        nonlocal read_batcher
        if read_batcher is None:
            read_batcher = ReadBatcher(connection, asyncio.get_running_loop())
        return await read_batcher.submit(0)

    async def get_post(post_id: str):
        nonlocal read_batcher
        post_id = positive_id(post_id)
        if post_id is None:
            return JsonResponse({"error": "invalid post id"}, status=400)
        if read_batcher is None:
            read_batcher = ReadBatcher(connection, asyncio.get_running_loop())
        return await read_batcher.submit(post_id)

    @jwt_required(
        secret=secret,
        missing_error="missing bearer token",
        invalid_error="invalid or expired token",
    )
    async def create_post(request):
        nonlocal write_batcher
        if request.method != "POST":
            return not_found(request)
        try:
            user_id, username = authenticated_user(request)
            body = post_body(request)
            if write_batcher is None:
                write_batcher = WriteBatcher(connection, asyncio.get_running_loop())
            rows, _changes = await write_batcher.submit(CREATE_POST, (user_id, body, username))
            return Response(rows[0][0], 201, None, "application/json")
        except APIError as error:
            return JsonResponse({"error": error.message}, status=error.status)
        except Exception:
            return JsonResponse({"error": "internal server error"}, status=500)

    @jwt_required(
        secret=secret,
        missing_error="missing bearer token",
        invalid_error="invalid or expired token",
    )
    async def like_post(request, post_id):
        nonlocal write_batcher
        if request.method != "POST":
            return not_found(request)
        try:
            user_id, _ = authenticated_user(request)
            post_id = positive_id(post_id)
            if post_id is None:
                raise APIError(400, "invalid post id")
            if write_batcher is None:
                write_batcher = WriteBatcher(connection, asyncio.get_running_loop())
            rows, inserted = await write_batcher.submit(LIKE_POST, (user_id, post_id))
            if inserted:
                return Response(rows[0][0], 201, None, "application/json")
            if not execute_sql(connection, POST_EXISTS, (post_id,))[0]:
                raise APIError(404, "post not found")
            [(payload,)] = execute_sql(connection, LIKE_DUPLICATE, (post_id,))[0]
            return Response(payload, 200, None, "application/json")
        except APIError as error:
            return JsonResponse({"error": error.message}, status=error.status)
        except Exception:
            return JsonResponse({"error": "internal server error"}, status=500)

    def not_found(request, unmatched=None):
        return JsonResponse({"error": "not found"}, status=404)

    return Application(
        urlpatterns=[
            path("/health", health),
            path("/feed", feed),
            path("/posts", create_post),
            path("/posts/<str:post_id>", get_post),
            path("/posts/<str:post_id>/like", like_post),
            path("/", not_found),
            path("/<path:unmatched>", not_found),
        ],
        settings_config={"HTTP2_ENABLED": False},
    )


if __name__ == "__main__":
    make_app(os.environ["SQLITE_PATH"], os.environ["JWT_SECRET"].encode("utf-8")).run(
        host=os.environ.get("HOST", "0.0.0.0"),
        port=int(os.environ.get("PORT", "80")),
        workers=int(os.environ.get("ALPHAAPI_WORKERS", "1")),
        event_loop="rsloop",
        access_log=False,
        max_body_size=16 * 1024,
    )