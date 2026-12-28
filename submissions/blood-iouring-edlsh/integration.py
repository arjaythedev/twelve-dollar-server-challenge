#!/usr/bin/env python3
"""Black-box checks missing from test/test.sh. Run after build.sh on Linux."""
import asyncio
import base64
import hashlib
import hmac
import json
import os
from pathlib import Path
import resource
import secrets
import shutil
import socket
import sqlite3
import subprocess
import tempfile
import time

HERE = Path(__file__).resolve().parent
KEY = secrets.token_bytes(32).hex()
HOST = '127.0.0.1'


def jwt(uid, name=None, *, algorithm='HS256', **extra):
    def part(data):
        return base64.urlsafe_b64encode(data).rstrip(b'=')

    header = json.dumps(dict(alg=algorithm)).encode()
    claims = dict(sub=str(uid), username=name or f'user{uid}', exp=time.time() + 900)
    claims.update(extra)
    signed = part(header) + b'.' + part(json.dumps(claims).encode())
    return signed + b'.' + part(hmac.new(KEY.encode(), signed, hashlib.sha256).digest())


def request(path, token=None, data=None, close=False):
    method = 'POST' if token is not None else 'GET'
    msg = f'{method} {path} HTTP/1.1\r\nHost: test\r\n'.encode()
    if close:
        msg += b'Connection: close\r\n'
    if token is not None:
        msg += b'authorization: Bearer ' + token + b'\r\n'
    raw = b'' if data is None else json.dumps(dict(body=data)).encode()
    return msg + f'Content-Length: {len(raw)}\r\n\r\n'.encode() + raw


async def read(reader, status):
    head = await reader.readuntil(b'\r\n\r\n')
    lines = head.split(b'\r\n')
    headers = dict(x.lower().split(b': ', 1) for x in lines[1:] if x)
    body = json.loads(await reader.readexactly(int(headers[b'content-length'])))
    code = int(lines[0].split()[1])
    assert code in status, (code, status, str(body)[:180])
    return code, body


def low_limit():
    # Force ring rollover using hundreds of real sockets instead of hundreds of thousands.
    resource.setrlimit(resource.RLIMIT_NOFILE, (128, 128))


async def exercise(port, db, proc):
    async def connect():
        return await asyncio.open_connection(HOST, port)

    for _ in range(100):
        assert proc.poll() is None, 'early server exit'
        try:
            r, w = await connect()
            break
        except ConnectionRefusedError:
            await asyncio.sleep(.025)
    else:
        raise AssertionError('startup timed out')

    special = ('☃"𝄞\\\n' * 100).strip()
    author = 'Dr "Quién"\n'
    wire = request('/posts', jwt(1, author), '  ' + special + '\t')
    for i in range(0, len(wire), 83):
        w.write(wire[i:i+83])
        await w.drain()
        await asyncio.sleep(.0001)
    _, result = await read(r, {201})
    new = result['post']
    assert new['author'] == author and new['body'] == special
    pid = new['id']
    path = f'/posts/{pid}'
    # A new SQLite connection must see a successful write immediately.
    with sqlite3.connect(db, timeout=1) as conn:
        assert conn.execute('SELECT body FROM posts WHERE id=?', (pid,)).fetchone() == (special,)

    w.write(request('/posts', jwt(1), '𝄞' * 501) +
            request('/posts', jwt(2, algorithm='HS512'), 'wrong algorithm') +
            request(path + '/like', jwt(2, nbf=time.time() + 3600)) +
            request('/posts', jwt(3), '𝄞' * 500))
    assert (await read(r, {400}))[1]['error'] == 'body must be at most 500 characters'
    for _ in range(2):
        await read(r, {401})
    assert (await read(r, {201}))[1]['post']['body'] == '𝄞' * 500

    # Include conflicting Content-Length, transfer encoding and duplicate credentials.
    for invalid in (b'Content-Length: 2\r\nContent-Length: 3', b'Transfer-Encoding: chunked',
                    b'Authorization: x\r\nAuthorization: y', b'Content-Length : 2'):
        bad, out = await connect()
        out.write(b'POST /posts HTTP/1.1\r\nHost: test\r\n' + invalid + b'\r\n\r\n{}' + request('/feed'))
        await read(bad, {400})
        assert await bad.read() == b''
        out.close()

    async def like(uid):
        reader, writer = await connect()
        action = request(path + '/like', jwt(uid))
        writer.write(action + request(path) + action)
        code, item = await read(reader, {200, 201})
        assert item == dict(liked=True, already_liked=code == 200, post_id=pid)
        _, value = await read(reader, {200})
        assert value['post']['id'] == pid and value['post']['like_count'] >= 1
        assert (await read(reader, {200}))[1]['already_liked'] is True
        return reader, writer, code

    clients = await asyncio.gather(*(like(1 + i % 120) for i in range(360)))
    assert sum(code == 201 for _, _, code in clients) == 120
    for _, writer, _ in clients:
        writer.write(request(path, close=True) + request('/feed'))
    for reader, writer, _ in clients:
        _, value = await read(reader, {200})
        assert value['post']['like_count'] == 120
        assert await reader.read() == b''
        writer.close()

    # Feed order is by timestamp then id, including ties, gaps, rollback of the
    # clock and older high rowids. Compare every field with an independent join.
    with sqlite3.connect(db) as conn:
        conn.row_factory = sqlite3.Row
        conn.execute("INSERT INTO posts (id,user_id,body,created_at) VALUES (?,?,?,?)",
                     (pid + 100, 123, 'out of order', '2000-01-01T00:00:00.000Z'))
        for delta in (101, 107):
            conn.execute("INSERT INTO posts (id,user_id,body,created_at) VALUES (?,?,?,?)",
                         (pid + delta, 3, 'same instant', '2099-01-01T00:00:00.000Z'))
        conn.commit()
        expected = [dict(row) for row in conn.execute(
            'SELECT p.id,p.body,p.created_at,u.username AS author,'
            '(SELECT count(*) FROM likes WHERE post_id=p.id) AS like_count '
            'FROM posts p JOIN users u ON u.id=p.user_id ORDER BY p.created_at DESC,p.id DESC LIMIT 20')]
    w.write(request('/feed'))
    assert (await read(r, {200}))[1]['posts'] == expected

    # Kill the server immediately after the response, before a normal shutdown
    # can commit work or run a final checkpoint.
    w.write(request('/posts', jwt(42), 'must survive'))
    _, item = await read(r, {201})
    proc.kill()
    proc.wait(timeout=5)
    w.close()
    with sqlite3.connect(db) as conn:
        assert conn.execute('SELECT body FROM posts WHERE id=?', (item['post']['id'],)).fetchone() == ('must survive',)
        assert conn.execute('SELECT count(*) FROM likes WHERE post_id=?', (pid,)).fetchone() == (120,)
        assert conn.execute('PRAGMA quick_check').fetchall() == [('ok',)]
    print('OK: fragmented UTF-8, signed claims, framing, 360 pipelined connections, '
          '120 unique likes, SQL feed parity, crash recovery and quick_check')


def main():
    with tempfile.TemporaryDirectory() as tmp:
        db = Path(tmp) / 'feed.db'
        shutil.copyfile(HERE.parents[1] / 'seed' / 'feed.db', db)
        with socket.socket() as s:
            s.bind((HOST, 0))
            port = s.getsockname()[1]
        env = dict(os.environ, HOST=HOST, PORT=str(port), JWT_SECRET=KEY, SQLITE_PATH=str(db))
        proc = subprocess.Popen(['bash', HERE / 'start.sh'], env=env, preexec_fn=low_limit)
        try:
            asyncio.run(asyncio.wait_for(exercise(port, db, proc), 25))
        finally:
            if proc.poll() is None:
                proc.kill()
            proc.wait(timeout=5)


if __name__ == '__main__':
    main()
