import asyncio
import json
import os
import time
from concurrent.futures import ThreadPoolExecutor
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
    if execute_sql(connection, "PRAGMA journal_mode=WAL", ())[0] != [("wal",)]:
        raise RuntimeError("Could not enable WAL")
    writer = None
    write_connection = None
    started = time.monotonic()

    def execute_write(sql, params):
        nonlocal write_connection
        if write_connection is None:
            opened = _btree.open(database_path)
            execute_sql(opened, "PRAGMA synchronous=NORMAL", ())
            execute_sql(opened, "PRAGMA wal_autocheckpoint=4096", ())
            execute_sql(opened, "PRAGMA foreign_keys=ON", ())
            write_connection = opened
        return execute_sql(write_connection, sql, params)

    async def write(sql, params):
        nonlocal writer
        if writer is None:
            writer = ThreadPoolExecutor(max_workers=1, thread_name_prefix="alphaapi-sqlite")
        return await asyncio.wrap_future(writer.submit(execute_write, sql, params))

    def read(post_id):
        payload = _btree.read(connection, post_id)
        if payload is None:
            if post_id == 0:
                [(payload,)] = execute_sql(connection, FEED_QUERY, ())[0]
            else:
                rows, _ = execute_sql(connection, GET_POST, (post_id,))
                payload = rows[0][0] if rows else b""
        if post_id != 0 and not payload:
            return Response(b'{"error":"post not found"}', 404, None, "application/json")
        return Response(payload, 200, None, "application/json")

    async def health():
        try:
            execute_sql(connection, "SELECT 1", ())
        except RuntimeError as error:
            return JsonResponse({"status": "degraded", "db": "unreachable", "error": str(error)}, status=503)
        return JsonResponse({"status": "ok", "db": "ok", "uptime_s": int(time.monotonic() - started)})

    async def feed():
        return read(0)

    async def get_post(post_id: str):
        post_id = positive_id(post_id)
        if post_id is None:
            return JsonResponse({"error": "invalid post id"}, status=400)
        return read(post_id)

    @jwt_required(
        secret=secret,
        missing_error="missing bearer token",
        invalid_error="invalid or expired token",
    )
    async def create_post(request):
        if request.method != "POST":
            return not_found(request)
        try:
            user_id, username = authenticated_user(request)
            body = post_body(request)
            rows, _changes = await write(CREATE_POST, (user_id, body, username))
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
        if request.method != "POST":
            return not_found(request)
        try:
            user_id, _ = authenticated_user(request)
            post_id = positive_id(post_id)
            if post_id is None:
                raise APIError(400, "invalid post id")
            rows, inserted = await write(LIKE_POST, (user_id, post_id))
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
        settings_config={"HTTP2_ENABLED": False, "SECURITY_HEADERS": False},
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
