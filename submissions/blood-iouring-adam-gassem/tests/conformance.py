#!/usr/bin/env python3
"""Black-box tests of the server against SPEC.md, with SQLite itself as the oracle.

    python3 tests/conformance.py bin/server a-copy-of-any-challenge-database.db

Starts the server on copies of the database under several settings. Needs only Python 3."""
import base64, hashlib, hmac, json, os, random, re, shutil, signal, socket, sqlite3, subprocess, sys, tempfile, threading, time

BIN, SEED = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
SECRET = b"twelve-dollar-challenge"
PORT = int(os.environ.get("TEST_PORT", "3210"))
POST = """SELECT p.id, p.body, p.created_at, u.username, (SELECT count(*) FROM likes l WHERE l.post_id = p.id)
          FROM posts p JOIN users u ON u.id = p.user_id """
failures = checks = 0


def check(what, got, want):
    global failures, checks
    checks += 1
    if got != want:
        failures += 1
        print(f"  FAIL {what}\n    want {str(want)[:300]!r}\n    got  {str(got)[:300]!r}", flush=True)


def b64(b): return base64.urlsafe_b64encode(b).rstrip(b"=").decode()
def sign(payload, header={"alg": "HS256", "typ": "JWT"}):
    m = b64(json.dumps(header).encode()) + "." + b64(payload if isinstance(payload, bytes) else json.dumps(payload).encode())
    return m + "." + b64(hmac.new(SECRET, m.encode(), hashlib.sha256).digest())
def token(uid, name): return sign({"sub": str(uid), "username": name, "iat": int(time.time()), "exp": int(time.time()) + 3600})
def dumps(o): return json.dumps(o, ensure_ascii=False, separators=(",", ":"))
def post_obj(r): return dict(zip(("id", "body", "created_at", "author", "like_count"), r))


class Conn:
    def __init__(self):
        self.s = socket.create_connection(("127.0.0.1", PORT), timeout=10)
        self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.buf = b""
    def send(self, b): self.s.sendall(b)
    def response(self):
        while b"\r\n\r\n" not in self.buf:
            d = self.s.recv(65536)
            if not d: raise EOFError(self.buf)
            self.buf += d
        head, rest = self.buf.split(b"\r\n\r\n", 1)
        lines = head.decode().split("\r\n")
        h = {k.lower(): v.strip() for k, v in (l.split(":", 1) for l in lines[1:])}
        n = int(h["content-length"])
        while len(rest) < n:
            d = self.s.recv(65536)
            if not d: raise EOFError(rest)
            rest += d
        self.buf = rest[n:]
        assert h["content-type"] == "application/json", h
        return int(lines[0].split()[1]), rest[:n].decode()
    def req(self, method, path, auth=None, body=None):
        self.send(request(method, path, auth, body))
        return self.response()
    def closed(self):
        try: return self.buf == b"" and self.s.recv(100) == b""
        except ConnectionResetError: return True


def request(method, path, auth=None, body=None, extra=""):
    if isinstance(body, str): body = body.encode()
    h = f"{method} {path} HTTP/1.1\r\nHost: 127.0.0.1\r\n"
    if auth is not None: h += f"Authorization: {auth}\r\n"
    if body is not None: h += f"Content-Type: application/json\r\nContent-Length: {len(body)}\r\n"
    return (h + extra + "\r\n").encode() + (body or b"")


class Server:
    def __init__(self, dir, env={}, prepare=None):
        self.db = os.path.join(dir, "t.db")
        for x in ("", "-wal", "-shm"):
            if os.path.exists(self.db + x): os.remove(self.db + x)
        shutil.copy(SEED, self.db)
        if prepare:
            c = sqlite3.connect(self.db); prepare(c); c.commit(); c.execute("PRAGMA wal_checkpoint(TRUNCATE)"); c.close()
        self.oracle = sqlite3.connect(f"file:{SEED}?mode=ro", uri=True)
        if prepare:
            shutil.copy(self.db, self.db + ".oracle"); self.oracle = sqlite3.connect(self.db + ".oracle")
        self.env = env
        self.start()
    def start(self):
        e = {**os.environ, "SQLITE_PATH": self.db, "JWT_SECRET": SECRET.decode(), "HOST": "127.0.0.1", "PORT": str(PORT), **self.env}
        self.p = subprocess.Popen([BIN], env=e, stderr=subprocess.PIPE)
        for _ in range(200):
            try: Conn(); return
            except OSError: time.sleep(0.05)
        raise SystemExit("the server did not start: " + self.p.stderr.read().decode())
    def stop(self, sig=signal.SIGTERM):
        check("server is still running", self.p.poll(), None)
        self.p.send_signal(sig); self.p.wait()
        err = self.p.stderr.read().decode()
        check("no error output", [l for l in err.splitlines() if not l.startswith(("listening", "conns"))], [])
        c = sqlite3.connect(self.db)
        check("integrity", c.execute("PRAGMA integrity_check").fetchall(), [("ok",)])
        check("foreign keys", c.execute("PRAGMA foreign_key_check").fetchall(), [])
        return c


def reads(s, c):
    want = dumps({"posts": [post_obj(r) for r in s.oracle.execute(POST + "ORDER BY p.created_at DESC, p.id DESC LIMIT 20")]})
    check("feed", c.req("GET", "/feed"), (200, want))
    top = s.oracle.execute("SELECT max(id) FROM posts").fetchone()[0]
    ids = [1, 2, top, top - 1] + [random.randint(1, top) for _ in range(300)]
    for i in ids:
        r = s.oracle.execute(POST + "WHERE p.id = ?", (i,)).fetchone()
        check(f"post {i}", c.req("GET", f"/posts/{i}"), (200, dumps({"post": post_obj(r)})) if r else (404, '{"error":"post not found"}'))
    return top


def spec(s):
    c = Conn()
    top = reads(s, c)
    st, b = c.req("GET", "/health")
    check("health", (st, bool(re.fullmatch(r'\{"status":"ok","db":"ok","uptime_s":\d+\}', b))), (200, True))
    e = lambda st, m: (st, '{"error":"%s"}' % m)
    for p in ("/", "/nope", "/feed/", "/posts", "/posts/", "/posts/1/x", "/posts/1/like"): check(p, c.req("GET", p), e(404, "not found"))
    for i in ("0", "-1", "abc", "1.5", "1e3", "%31"): check(f"id {i}", c.req("GET", f"/posts/{i}"), e(400, "invalid post id"))
    for i in (999999999, 2**53, 10**30): check(f"id {i}", c.req("GET", f"/posts/{i}"), e(404, "post not found"))

    now = int(time.time())
    name = s.oracle.execute("SELECT username FROM users WHERE id = 1").fetchone()[0]
    ok = {"sub": "1", "username": name, "iat": now, "exp": now + 3600}
    good = sign(ok)
    A = "Bearer " + good
    missing, bad, payload = e(401, "missing bearer token"), e(401, "invalid or expired token"), e(401, "invalid token payload")
    without = lambda k: {a: b for a, b in ok.items() if a != k}
    for auth, want in [
        (None, missing), ("Basic abc", missing), ("Bearer", missing), (good, missing), ("Bearer abc", bad), (A + "x", bad), (A[:-1], bad), (A + "=", bad),
        ("Bearer " + good.rsplit(".", 1)[0] + ".c2lnbmF0dXJlLWlzLW5vdC12YWxpZC1hdC1hbGwtYXQtYWxsLTEyMzQ", bad),
        ("Bearer " + b64(b'{"alg":"none","typ":"JWT"}') + "." + good.split(".")[1] + ".", bad),
        ("Bearer " + sign(ok, {"alg": "HS512"}), bad), ("Bearer " + sign(ok, {"typ": "JWT"}), bad),
        ("Bearer " + sign({**ok, "exp": now - 3600}), bad), ("Bearer " + sign({**ok, "exp": "x"}), bad), ("Bearer " + sign(without("exp")), bad),
        ("Bearer " + sign(b"not json"), bad), ("Bearer " + sign(b"\xff"), bad),
        ("Bearer " + sign({**ok, "sub": "abc"}), payload), ("Bearer " + sign({**ok, "sub": "0"}), payload), ("Bearer " + sign({**ok, "sub": 1}), payload),
        ("Bearer " + sign(without("sub")), payload), ("Bearer " + sign(without("username")), payload), ("Bearer " + sign({**ok, "username": 5}), payload),
    ]:
        for m, p, b in (("POST", "/posts", '{"body":"x"}'), ("POST", "/posts/1/like", None), ("POST", "/posts/abc/like", None)):
            check(f"{p} with {str(auth)[:60]}", c.req(m, p, auth, b), want)
    for doc, m in [
        ('{"body":""}', "body is required"), ('{"body":"   "}', "body is required"), ('{"body":123}', "body is required"), ("{}", "body is required"), ("[]", "body is required"),
        ("{bad json", "malformed JSON body"), ("", "malformed JSON body"), (None, "malformed JSON body"), (b'{"body":"\xff"}', "malformed JSON body"), ('{"body":"a"}}', "malformed JSON body"),
        (dumps({"body": "a" * 501}), "body must be at most 500 characters"), (dumps({"body": "é" * 501}), "body must be at most 500 characters"),
    ]: check(f"create {str(doc)[:40]}", c.req("POST", "/posts", A, doc), e(400, m))

    n = top
    for text in ['  test: <b>&amp;</b> "quoted" / café ✓  ', "b" * 500, " " + "é✓😀" * 166 + " ", 'x\\"\n\t\x01\x1f\x7f', "😀" * 500]:
        st, b = c.req("POST", "/posts", A, json.dumps({"body": text}, ensure_ascii=random.random() < 0.5))
        o = json.loads(b)["post"]; n += 1
        check("create", (st, b), (201, dumps({"post": post_obj((n, text.strip(), o["created_at"], name, 0))})))
        check("created_at", bool(re.fullmatch(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3}Z", o["created_at"])), True)
        t = time.mktime(time.strptime(o["created_at"][:19], "%Y-%m-%dT%H:%M:%S")) - time.timezone
        check("created_at is now", abs(t - time.time()) < 5, True)
        for k, (st, seen) in enumerate([(201, "false"), (200, "true"), (200, "true")]):
            check("like", c.req("POST", f"/posts/{n}/like", A), (st, '{"liked":true,"already_liked":%s,"post_id":%d}' % (seen, n)))
        o["like_count"] = 1
        check("read back", c.req("GET", f"/posts/{n}"), (200, dumps({"post": o})))
        check("in the feed", json.loads(c.req("GET", "/feed")[1])["posts"][0], o)
    check("like a missing post", c.req("POST", "/posts/999999999/like", A), e(404, "post not found"))
    check("like a bad id", c.req("POST", "/posts/abc/like", A), e(400, "invalid post id"))
    ghost = "Bearer " + token(10**9, "ghost")
    check("like by a user that is not there", c.req("POST", "/posts/1/like", ghost)[0], 500)
    check("post by a user that is not there", c.req("POST", "/posts", ghost, '{"body":"boo"}')[0], 500)
    check("feed is intact", c.req("GET", "/feed")[0], 200)

    wire(A, n)


def wire(A, n):
    feed = Conn().req("GET", "/feed")
    # Every split of a request in two, and one byte at a time.
    r = request("POST", "/posts/1/like", A)
    for cut in random.sample(range(1, len(r)), 60):
        c = Conn(); c.send(r[:cut]); time.sleep(0.002); c.send(r[cut:])
        check(f"split at {cut}", c.response()[0] in (200, 201), True)
    c = Conn()
    for b in request("GET", "/feed"): c.send(bytes([b]))
    check("byte by byte", c.response(), feed)
    # A pipeline: answers come in order, and a read after a write sees it.
    c = Conn(); reqs, want = b"", []
    for i in range(400):
        k = random.choice(("feed", "post", "bad", "create", "auth"))
        if k == "feed": reqs += request("GET", "/feed"); want.append(k)
        if k == "post": reqs += request("GET", f"/posts/{i + 1}"); want.append(i + 1)
        if k == "bad": reqs += request("GET", "/x"); want.append(k)
        if k == "auth": reqs += request("POST", "/posts", "Bearer x", '{"body":"x"}'); want.append(k)
        if k == "create": reqs += request("POST", "/posts", A, dumps({"body": f"pipe {i}"})) + request("GET", "/feed"); want += [f"pipe {i}", f"top {i}"]
    threading.Thread(target=c.send, args=(reqs,), daemon=True).start()
    for w in want:
        st, b = c.response(); o = json.loads(b)
        if w == "feed": check("pipelined feed", len(o["posts"]), 20)
        elif w == "bad": check("pipelined 404", st, 404)
        elif w == "auth": check("pipelined 401", st, 401)
        elif isinstance(w, int): check("pipelined post", o["post"]["id"], w)
        elif w.startswith("pipe"): check("pipelined create", o["post"]["body"], w)
        else: check("pipelined read after write", o["posts"][0]["body"], "pipe" + w[3:])
    # The client stops sending first: everything it asked for is still answered.
    c = Conn(); c.send(request("GET", "/feed") + request("POST", "/posts/1/like", A) + request("GET", "/health")); c.s.shutdown(socket.SHUT_WR)
    check("half-closed", [c.response()[0] for _ in range(3)], [200, 200, 200]); check("then closed", c.closed(), True)
    c = Conn(); c.send(b"GET /fe"); c.s.shutdown(socket.SHUT_WR); check("closed after half a request", c.closed(), True)
    for raw in (request("GET", "/feed", extra="Connection: close\r\n"), b"GET /feed HTTP/1.0\r\n\r\n"):
        c = Conn(); c.send(raw + request("GET", "/health")); st, b = c.response()
        check("Connection: close", (st, c.closed()), (200, True))
    for raw, st in [(b"nonsense\r\n\r\n", 400), (b"GET / HTTP/1.1\nHost: a\n\n", 400), (b"POST /posts HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", 400),
                    (b"GET / HTTP/1.1\r\nA: " + b"a" * 9000, 413), (b"POST /posts HTTP/1.1\r\nContent-Length: 20000\r\n\r\n" + b"x" * 20000, 413)]:
        c = Conn(); c.send(raw); check(f"refused {raw[:30]}", (c.response()[0], c.closed()), (st, True))
    big = dumps({"body": "ok", "pad": "x" * 16000})
    check("a large body", Conn().req("POST", "/posts", A, big)[0], 201)
    # Clients that leave in the middle of everything.
    for i in range(300):
        c = Conn(); c.send(random.choice((request("GET", "/feed") * 5, request("POST", "/posts/2/like", A), b"GET /", b"")))
        if i % 3 == 0: c.s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, b"\x01\0\0\0\0\0\0\0")
        c.s.close()
    # One that sends and never reads must not hold up the others.
    c = Conn(); c.s.settimeout(1)
    try:
        for _ in range(300): c.send(request("GET", "/feed") * 20)
    except (TimeoutError, OSError): pass
    check("others are served", Conn().req("GET", "/feed")[0], 200)
    c.s.close()


def storm(s, seconds, kill):
    """Many clients at once. Every acknowledged write must be visible at once and on disk after."""
    users = dict(s.oracle.execute("SELECT id, username FROM users WHERE id <= 64"))
    start = s.oracle.execute("SELECT max(id) FROM posts").fetchone()[0]
    created, liked, errors, lock, stop = {}, set(), [], threading.Lock(), time.time() + seconds
    def client(uid):
        rnd, A = random.Random(uid), "Bearer " + token(uid, users[uid])
        try:
            c = Conn()
            while time.time() < stop:
                x = rnd.random()
                if x < 0.3:
                    text = f"u{uid} {rnd.random()}"
                    st, b = c.req("POST", "/posts", A, dumps({"body": text}))
                    if st != 201: errors.append((st, b)); continue
                    o = json.loads(b)["post"]
                    with lock: created[o["id"]] = (uid, text, o["created_at"])
                    st, b = c.req("GET", f"/posts/{o['id']}")
                    if json.loads(b)["post"]["body"] != text: errors.append(("not visible", b))
                elif x < 0.7:
                    i = rnd.randint(max(1, start - 50), start)
                    before = json.loads(c.req("GET", f"/posts/{i}")[1])["post"]["like_count"]
                    st, b = c.req("POST", f"/posts/{i}/like", A)
                    if st not in (200, 201): errors.append((st, b)); continue
                    new = st == 201
                    if new != ((uid, i) not in liked) and new: errors.append(("liked twice", uid, i))
                    with lock: liked.add((uid, i))
                    after = json.loads(c.req("GET", f"/posts/{i}")[1])["post"]["like_count"]
                    if after < before + new: errors.append(("lost like", before, after))
                else:
                    o = json.loads(c.req("GET", "/feed")[1])["posts"]
                    keys = [(p["created_at"], p["id"]) for p in o]
                    if len(o) != 20 or keys != sorted(keys, reverse=True): errors.append(("feed order", keys))
        except (OSError, EOFError) as e:
            if not kill: errors.append(repr(e))
    ts = [threading.Thread(target=client, args=(u,)) for u in users]
    [t.start() for t in ts]
    if kill: time.sleep(seconds * 0.7)
    else: [t.join() for t in ts]
    db = s.stop(signal.SIGKILL if kill else signal.SIGTERM)
    [t.join() for t in ts]
    check("storm errors", errors[:3], [])
    rows = {r[0]: r[1:] for r in db.execute("SELECT id, user_id, body, created_at FROM posts WHERE id > ?", (start,))}
    check("every acknowledged post is stored", [i for i, v in created.items() if rows.get(i) != v][:3], [])
    likes = set(db.execute("SELECT user_id, post_id FROM likes WHERE post_id > ?", (start - 60,)))
    check("every acknowledged like is stored", list(liked - likes)[:3], [])
    print(f"    {len(created)} posts and {len(liked)} likes acknowledged", flush=True)


def shuffled(c):  # ids no longer follow times, a gap, and a tie on created_at
    top = c.execute("SELECT max(id) FROM posts").fetchone()[0]
    c.execute("UPDATE posts SET created_at = '2027-01-01T00:00:00.000Z' WHERE id IN (3, 9, ?)", (top - 4,))
    c.execute("DELETE FROM likes WHERE post_id = ?", (top - 2,)); c.execute("DELETE FROM posts WHERE id = ?", (top - 2,))


def many(s):
    """More connections than one ring's table holds, all answered, twice."""
    for _ in range(2):
        cs = [Conn() for _ in range(900)]
        for c in cs: c.send(request("GET", "/feed"))
        check("900 connections", {c.response()[0] for c in cs}, {200})
        for c in cs: c.s.close()
        time.sleep(0.2)


def closing(s):
    """Bursts of requests that end their connection, some from clients that are already gone."""
    for _ in range(6):
        cs = [Conn() for _ in range(300)]
        for i, c in enumerate(cs): c.send(request("GET", "/feed", extra="Connection: close\r\n") if i % 2 else request("GET", "/feed") * 3)
        for i, c in enumerate(cs):
            if i % 4 == 0: c.s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, b"\x01\0\0\0\0\0\0\0"); c.s.close()
        got = [(c.response()[0], c.closed()) for i, c in enumerate(cs) if i % 2]
        check("closed after the answer", set(got), {(200, True)})
        for i, c in enumerate(cs):
            if i % 4 == 2: check("three answers", [c.response()[0] for _ in range(3)], [200] * 3)
            c.s.close()
    time.sleep(0.3)


def reuse(s):
    """A connection that takes the place of one that has just ended must not suffer from it."""
    stop, bad, served = time.time() + 4, [], [0]
    def ender():
        while time.time() < stop:
            try:
                c = Conn(); c.send(request("GET", "/health", extra="Connection: close\r\n")); c.response(); c.s.close()
            except (OSError, EOFError) as e: bad.append("ender " + repr(e))
    def stayer():
        while time.time() < stop:
            try:
                c = Conn()
                for _ in range(3):
                    if c.req("GET", "/health")[0] != 200: bad.append("status")
                    time.sleep(0.002)
                c.s.close(); served[0] += 1
            except (OSError, EOFError) as e: bad.append("stayer " + repr(e))
    ts = [threading.Thread(target=f) for f in [ender] * 24 + [stayer] * 24]
    [t.start() for t in ts]; [t.join() for t in ts]
    check("places used again", (len(bad), bad[:2]), (0, []))
    print(f"    {served[0]} connections next to ones that end", flush=True)


def few_posts(c):
    c.execute("DELETE FROM likes WHERE post_id > 3"); c.execute("DELETE FROM posts WHERE id > 3")


with tempfile.TemporaryDirectory() as d:
    def case(name, env, prepare, *tests):
        print(name, flush=True); s = Server(d, env, prepare)
        for t in tests: t(s)
        if s.p.poll() is None: s.stop()
    want = os.environ.get("CASE", "")
    for name, *rest in [
        ("defaults", {}, None, spec, lambda s: storm(s, 3, False)),
        ("no buffer rings", {"TDS_NO_PBUF_RING": "1"}, None, spec, lambda s: storm(s, 2, False)),
        ("small tables, small log", {"FEED_TABLE": "256", "FEED_RINGS": "1", "FEED_WAL_FRAMES": "50", "FEED_WINDOW_US": "0"}, None, many, spec, lambda s: storm(s, 4, False)),
        ("few buffers", {"FEED_BUFS": "8", "FEED_RINGS": "1"}, None, many, closing, spec, lambda s: storm(s, 2, False)),
        ("places used again", {"FEED_RINGS": "1"}, None, reuse),
        ("ids that do not follow times", {}, shuffled, lambda s: reads(s, Conn())),
        ("three posts", {}, few_posts, lambda s: reads(s, Conn())),
        ("killed while writing", {}, None, lambda s: storm(s, 3, True)),
        ("killed while writing, small log", {"FEED_WAL_FRAMES": "50", "FEED_WINDOW_US": "0"}, None, lambda s: storm(s, 3, True)),
    ]:
        if want in name: case(name, *rest)
print(f"{checks} checks, {failures} failed")
sys.exit(failures != 0)
