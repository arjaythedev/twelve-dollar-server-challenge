"""Drives bin/server over a socket: multi-buffer posts, repeat likes, mixed pipelines, input
after a terminal request, rows on overflow pages, more waiting requests than receive buffers,
and the committed feed after a hard stop.

Run after build.sh with the challenge seed. Only a temporary copy of the database is written."""
import contextlib
import json
import os
from pathlib import Path
import resource
import shutil
import signal
import socket
import sqlite3
import subprocess
import tempfile
import time
import unittest

HERE = Path(__file__).resolve().parent
SEED = HERE.parents[1] / "seed"


def request(path, token=None, body=b"", close=False):
    method = "POST" if token else "GET"
    headers = f"{method} {path} HTTP/1.1\r\nHost: localhost\r\n"
    if token:
        headers += f"Authorization: Bearer {token}\r\nContent-Type: application/json\r\n"
    if close:
        headers += "Connection: close\r\n"
    return (headers + f"Content-Length: {len(body)}\r\n\r\n").encode() + body


class BatchTest(unittest.TestCase):
    env = {}

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.db = Path(temp.name) / "feed.db"
        shutil.copyfile(SEED / "feed.db", self.db)
        # A post too long for one database page, so that reading it follows overflow pages. The
        # schema refuses one that long; the server must still not trip over it.
        self.long = "long " * 4000
        with contextlib.closing(sqlite3.connect(self.db)) as db, db:
            db.execute("PRAGMA ignore_check_constraints=ON")
            self.long_id = db.execute("INSERT INTO posts (user_id, body) VALUES (1, ?)", (self.long,)).lastrowid
        self.tokens = json.loads((SEED / "tokens.json").read_text())
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            self.addr = probe.getsockname()
        self.server = subprocess.Popen([HERE / "bin/server"], env=dict(
            os.environ, HOST=self.addr[0], PORT=str(self.addr[1]), SQLITE_PATH=str(self.db),
            JWT_SECRET="twelve-dollar-challenge", **self.env))
        self.addCleanup(self.stop)
        for _ in range(200):
            try:
                self.sock = socket.create_connection(self.addr, timeout=3)
                break
            except ConnectionRefusedError:
                if self.server.poll() is not None:
                    self.fail("server exited during startup")
                time.sleep(0.05)
        else:
            self.fail("server did not start")
        self.addCleanup(self.sock.close)
        self.reader = self.sock.makefile("rb")
        self.addCleanup(self.reader.close)

    def stop(self):
        if self.server.poll() is None:
            self.server.kill()
            self.server.wait(timeout=5)

    def reply(self, status, reader=None):
        reader = reader or self.reader
        self.assertEqual(reader.readline().split()[1], str(status).encode())
        length = None
        while (line := reader.readline()) != b"\r\n":
            self.assertTrue(line)
            if line.lower().startswith(b"content-length:"):
                length = int(line.split(b":")[1])
        self.assertIsNotNone(length)
        return json.loads(reader.read(length))

    def test_backlog(self):
        # 3,000 connections send while the server is stopped, so it finds more requests than it
        # has receive buffers or handles in one pass. Some requests end in a later receive, and
        # some connections are closed for writing right behind theirs.
        count = 3000
        soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
        resource.setrlimit(resource.RLIMIT_NOFILE, (hard, hard))
        self.addCleanup(resource.setrlimit, resource.RLIMIT_NOFILE, (soft, hard))
        socks = []
        for _ in range(count):
            socks.append(socket.create_connection(self.addr, timeout=10))
            self.addCleanup(socks[-1].close)
        socks[-1].sendall(request("/health"))
        with socks[-1].makefile("rb") as last:
            self.reply(200, last)  # accepted in order, so all of them are
        self.server.send_signal(signal.SIGSTOP)
        second = [request(f"/posts/{i + 2}") for i in range(count)]
        for i, sock in enumerate(socks):
            sock.sendall(request(f"/posts/{i + 1}") + (second[i][:20] if i % 3 == 0 else b""))
            if i % 3 == 1:
                sock.shutdown(socket.SHUT_WR)
        self.server.send_signal(signal.SIGCONT)
        for i in range(0, count, 3):
            socks[i].sendall(second[i][20:])
        for i, sock in enumerate(socks):
            with sock.makefile("rb") as reader:
                self.assertEqual(self.reply(200, reader)["post"]["id"], i + 1)
                if i % 3 == 0:
                    self.assertEqual(self.reply(200, reader)["post"]["id"], i + 2)
                elif i % 3 == 1:
                    self.assertEqual(reader.read(1), b"")

    def test_long_row(self):
        # One request at a time, so that each read is in a new transaction.
        for _ in range(20):
            self.sock.sendall(request(f"/posts/{self.long_id}"))
            self.assertEqual(self.reply(200)["post"]["body"], self.long)
            self.sock.sendall(request("/feed"))
            self.assertEqual(self.reply(200)["posts"][0]["body"], self.long)

    def test_batch(self):
        # Fill more than one feed with distinct authors and multi-buffer requests.
        for i in range(24):
            body = json.dumps({"body": str(i) + "x" * 490}).encode()
            self.sock.sendall(request("/posts", self.tokens[i]["token"], body))
            post = self.reply(201)["post"]
            self.assertEqual(post["author"], self.tokens[i]["username"])
        path = f"/posts/{post['id']}"
        like = request(path + "/like", self.tokens[0]["token"])
        self.sock.sendall(like + like)
        self.assertFalse(self.reply(201)["already_liked"])
        self.assertTrue(self.reply(200)["already_liked"])
        self.sock.sendall((request("/feed") + request(path)) * 4)
        for _ in range(4):
            feed = self.reply(200)["posts"]
            self.assertEqual(feed[0], self.reply(200)["post"])
            self.assertEqual([p["author"] for p in feed],
                             [u["username"] for u in self.tokens[4:24][::-1]])
            self.assertEqual(feed[0]["like_count"], 1)

        # Trailing input in a later receive cannot execute after a terminal request.
        terminal = request("/posts", self.tokens[0]["token"], b'{"body":"last"}', True)
        extra = request("/posts", self.tokens[1]["token"], b'{"body":"ignored"}')
        self.sock.sendall(terminal + extra)
        last = self.reply(201)["post"]
        self.assertEqual(self.reader.read(1), b"")
        self.stop()
        # Reopen after a hard stop. The newest 21 posts must be the acknowledged ones.
        db = sqlite3.connect(self.db.as_uri() + "?mode=ro", uri=True)
        self.addCleanup(db.close)
        db.row_factory = sqlite3.Row
        rows = db.execute("""SELECT p.id, p.body, p.created_at, u.username author,
            (SELECT count(*) FROM likes l WHERE l.post_id=p.id) like_count
            FROM posts p JOIN users u ON p.user_id=u.id
            ORDER BY p.created_at DESC, p.id DESC LIMIT 21""")
        self.assertEqual([dict(row) for row in rows], [last] + feed)


class FewBuffersTest(BatchTest):
    """The same with 16 receive buffers (96 with the spare ones), so that in test_backlog more
    receives wait to be armed again than one pass may arm."""
    env = {"FEED_NBUFS_OVERRIDE": "16"}


if __name__ == "__main__":
    unittest.main()
