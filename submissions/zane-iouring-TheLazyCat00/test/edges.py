#!/usr/bin/env python3
"""Checks what the challenge's own test suite leaves out: how requests may be
cut and joined, tokens, text, and that every acknowledged write survives a
kill. Usage: edges.py SERVER_BINARY SEED_DATABASE"""
import base64, hashlib, hmac, json, os, shutil, signal, socket, sqlite3, struct, subprocess, sys, tempfile, threading, time, urllib.request

BINARY, SEED = sys.argv[1:3]
PORT, SECRET = 3917, b"twelve-dollar-challenge"
folder = tempfile.mkdtemp(prefix="edges")
path = folder + "/feed.db"
shutil.copy(SEED, path)
environment = dict(os.environ, SQLITE_PATH=path, JWT_SECRET=SECRET.decode(), HOST="127.0.0.1", PORT=str(PORT))
failed = 0


def check(name, good, seen=""):
    global failed
    if not good:
        failed += 1
        print("FAIL", name, repr(seen)[:400])


def start():
    server = subprocess.Popen([BINARY], env=environment, stdout=subprocess.DEVNULL)
    for _ in range(100):
        try:
            socket.create_connection(("127.0.0.1", PORT)).close()
            return server
        except OSError:
            time.sleep(0.05)
    raise SystemExit("the server does not start")


def b64(data):
    return base64.urlsafe_b64encode(data).rstrip(b"=").decode()


def token(claims=None, header=b'{"alg":"HS256","typ":"JWT"}', secret=SECRET, raw=None):
    if claims is None:
        claims = {"sub": "7", "username": "someone", "iat": 1, "exp": 4102444800}
    body = raw if raw is not None else json.dumps(claims, separators=(",", ":")).encode()
    text = b64(header) + "." + b64(body)
    return text + "." + b64(hmac.new(secret, text.encode(), hashlib.sha256).digest())


class Client:
    def __init__(self):
        self.socket = socket.create_connection(("127.0.0.1", PORT))
        self.socket.settimeout(5)
        self.rest = b""

    def send(self, data):
        self.socket.sendall(data)

    def read(self):
        while b"\r\n\r\n" not in self.rest:
            more = self.socket.recv(65536)
            if not more:
                return None
            self.rest += more
        head, self.rest = self.rest.split(b"\r\n\r\n", 1)
        length = [int(line.split(b":")[1]) for line in head.split(b"\r\n") if line.lower().startswith(b"content-length:")][0]
        while len(self.rest) < length:
            more = self.socket.recv(65536)
            if not more:
                return None
            self.rest += more
        body, self.rest = self.rest[:length], self.rest[length:]
        return int(head.split(b" ")[1]), body, head

    def ended(self):
        try:
            return self.rest == b"" and self.socket.recv(1) == b""
        except ConnectionResetError:
            return True


def request(method, target, body=None, auth=None, more="", client=None):
    data = f"{method} {target} HTTP/1.1\r\nHost: x\r\n{more}"
    if auth is not None:
        data += f"Authorization: {auth}\r\n"
    if body is not None:
        data += f"Content-Length: {len(body)}\r\n"
    data = data.encode() + b"\r\n" + (body or b"")
    client = client or Client()
    client.send(data)
    return client.read()


def post(text, auth=None, raw=None):
    body = raw if raw is not None else json.dumps({"body": text}).encode()
    return request("POST", "/posts", body, "Bearer " + (auth or token()))


server = start()

# Requests cut and joined
whole = b"GET /posts/1 HTTP/1.1\r\nHost: x\r\n\r\n"
expected = request("GET", "/posts/1")
client = Client()
for cut in range(1, len(whole)):
    client.send(whole[:cut])
    time.sleep(0.002)
    client.send(whole[cut:])
    check(f"cut at {cut}", client.read() == expected)
client.send(whole * 50)
check("50 pipelined", all(client.read() == expected for _ in range(50)))
body = json.dumps({"body": "pipelined"}).encode()
write = f"POST /posts HTTP/1.1\r\nHost: x\r\nauthorization: Bearer {token()}\r\ncontent-length: {len(body)}\r\n\r\n".encode() + body
client.send(write + whole + write + b"GET /feed?x=1 HTTP/1.1\r\n\r\n")
statuses = [client.read() for _ in range(4)]
check("reads after writes stay in order", [s[0] for s in statuses] == [201, 200, 201, 200], statuses)
check("a feed sees the write before it", json.loads(statuses[3][1])["posts"][0]["id"] == json.loads(statuses[2][1])["post"]["id"])
long = json.dumps({"body": "\U0001f600" * 500}).encode()  # 6,000 bytes of escapes
check("long body in pieces", post(None, raw=long)[0] == 201)
check("a post of 500 emoji reads back", json.loads(request("GET", "/feed")[1])["posts"][0]["body"] == "\U0001f600" * 500)
check("501 emoji", post("\U0001f600" * 501)[0] == 400)
controls = "a\"\\/\b\f\n\r\t\x01\x1f\x7f\u2028é z"
made = post(controls)
check("escapes", made[0] == 201 and json.loads(made[1])["post"]["body"] == controls, made)
identity = json.loads(made[1])["post"]["id"]
again = request("GET", f"/posts/{identity}")
check("escapes read back", json.loads(again[1])["post"]["body"] == controls, again)
for i in range(1, 32):
    c = "x" + chr(i) + "y"
    check(f"control {i}", json.loads(post(c)[1])["post"]["body"] == c)
check("unicode space is trimmed", json.loads(post("\u00a0\u3000 hi \ufeff\n")[1])["post"]["body"] == "hi")
check("only unicode space", post("\u2003\u00a0")[0] == 400)
check("500 after trimming", post("  " + "x" * 500 + "  ")[0] == 201)
check("invalid UTF-8 is no crash", post(None, raw=b'{"body":"\xff\xfeabc"}')[0] in (201, 400))
check("lone surrogate is no crash", post(None, raw=b'{"body":"a\\ud800b"}')[0] in (201, 400))
check("zero is no crash", post(None, raw=b'{"body":"a\\u0000b"}')[0] in (201, 400))
check("only a zero", post(None, raw=b'{"body":"\\u0000"}')[0] == 400)
for raw in (b"", b"[]", b"3", b"null", b'{"body":null}', b'{"body":{}}', b'{"Body":"x"}'):
    check(f"body {raw}", post(None, raw=raw)[0] == 400)
check("deep nesting", post(None, raw=b"[" * 60000)[0] == 400)

# HTTP
check("HTTP/1.0 ends", (lambda c: (c.send(b"GET /health HTTP/1.0\r\n\r\n"), c.read()[0] == 200 and c.ended())[1])(Client()))
closing = Client()
check("Connection: close", request("GET", "/feed", more="Connection: Close\r\n", client=closing)[0] == 200 and closing.ended())
half = Client()
half.send(write)
half.socket.shutdown(socket.SHUT_WR)
check("half-closed client gets its answer", (half.read() or [0])[0] == 201 and half.ended())
for data, status in ((b"\r\n\r\n", 400), (b"GET\r\n\r\n", 400), (b"GET / HTTP/2.0\r\n\r\n", 400), (b"\x16\x03\x01\x02\x00\x01\n", 400),
                     (b"POST /posts HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n", 411), (b"POST /posts HTTP/1.1\r\nContent-Length: 70000\r\n\r\n", 413),
                     (b"POST /posts HTTP/1.1\r\nContent-Length: -1\r\n\r\n", 400), (b"POST /posts HTTP/1.1\r\nContent-Length: 99999999999999999999999\r\n\r\n", 413),
                     (b"GET /" + b"a" * 9000, 431), (b"GET / HTTP/1.1\r\nX: " + b"a" * 9000 + b"\r\n\r\n", 431)):
    c = Client()
    c.send(data)
    check(f"{data[:30]}", (c.read() or [0])[0] == status and c.ended())
for target in ("/", "/posts/", "/posts//", "/posts/1/", "/posts/1/like", "/feedx", "/Feed", "*", "/posts"):
    seen = request("GET", target)
    check(f"GET {target}", seen[0] == 404 and seen[1] == b'{"error":"not found"}', seen)
for target in ("/posts/99999999999999999999999999", "/posts/9223372036854775807", "/posts/500000000"):
    check(f"GET {target}", request("GET", target)[0] == 404)
for target in ("/posts/01", "/posts/+1", "/posts/%31", "/posts/1e3", "/posts/0x1", "/posts/ "):
    seen = request("GET", target)
    check(f"GET {target}", seen is None or seen[0] == 400, seen)
check("PUT", request("PUT", "/feed")[0] == 404)

# Tokens
def like(auth):
    return request("POST", "/posts/1/like", b"", auth)

base = {"sub": "7", "username": "someone", "iat": 1, "exp": 4102444800}
check("a like", like("Bearer " + token())[0] == 201)
check("once", like("Bearer " + token())[:2] == (200, b'{"liked":true,"already_liked":true,"post_id":1}'))
for name, auth, status in (
    ("spaces in the claims", token(raw=b'{ "sub" : "7", "username": "a", "exp": 4102444800 }'), 200),
    ("an escaped name", token(raw=b'{"sub":"7","username":"\\u0061\\"","exp":4102444800}'), 200),
    ("a fractional expiry", token(dict(base, exp=4102444800.5)), 200),
    ("nested claims", token(dict(base, more={"exp": 1, "list": [1, "}"]})), 200),
    ("a doubled claim", token(raw=b'{"sub":"9","sub":"7","username":"a","exp":4102444800}'), 200),
    ("another order of the header", token(header=b'{"typ":"JWT","alg":"HS256"}'), 200),
    ("HS512", token(header=b'{"alg":"HS512","typ":"JWT"}'), 401), ("none", token(header=b'{"alg":"none"}'), 401),
    ("no expiry", token({"sub": "7", "username": "a"}), 401), ("a text expiry", token(dict(base, exp="4102444800")), 401),
    ("expired", token(dict(base, exp=1000)), 401), ("expired now", token(dict(base, exp=int(time.time()))), 401),
    ("a number as subject", token(dict(base, sub=7)), 401), ("subject 0", token(dict(base, sub="0")), 401), ("subject 07", token(dict(base, sub="07")), 401),
    ("subject -7", token(dict(base, sub="-7")), 401), ("no subject", token({"username": "a", "exp": 4102444800}), 401),
    ("a number as name", token(dict(base, username=5)), 401), ("claims that are a list", token(raw=b"[]"), 401), ("no JSON", token(raw=b"{"), 401),
    ("another secret", token(secret=b"x"), 401), ("a cut signature", token()[:-1], 401), ("a longer one", token() + "A", 401), ("four parts", token() + ".x", 401),
    ("two parts", token().rsplit(".", 1)[0], 401), ("empty", "", 401), ("dots", "..", 401)):
    seen = like("Bearer " + auth)
    check(name, seen[0] == status, seen)
good = token()
for i in range(0, len(good), 7):
    bad = good[:i] + ("A" if good[i] != "A" else "B") + good[i + 1:]
    check(f"changed at {i}", like("Bearer " + bad)[0] == 401)
check("lower-case scheme", like("bearer " + good)[0] == 401)
long_name = token(dict(base, username="n" * 3000))
check("a long name", like("Bearer " + long_name)[0] == 200)
check("an unknown author's post is no row of the feed", (post("ghost", token(dict(base, sub="7777777")))[0], len(json.loads(request("GET", "/feed")[1])["posts"]))[1] == 20)

# A client that never reads, one that resets, and thousands that come and go
slow = Client()
slow.send(b"GET /feed HTTP/1.1\r\n\r\n" * 2000)
for _ in range(300):
    c = Client()
    c.send(whole[: len(whole) // 2] if _ % 2 else b"GET /feed HTTP/1.1\r\n\r\n")
    c.socket.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    c.socket.close()
check("still serving", request("GET", "/posts/1")[0] == 200)
check("the slow client's 2,000 feeds", all((slow.read() or [0])[0] == 200 for _ in range(2000)))

# Feeds in one read transaction share cursors, so each feed of a burst, with
# reads of other posts between them, must match posts read on their own
import random

random.seed(1)
clients = [Client() for _ in range(40)]
bearers = ["Bearer " + token(dict(base, sub=str(user))) for user in range(100, 700)]


def get(target):
    return f"GET {target} HTTP/1.1\r\n\r\n".encode()


for turn in range(60):
    newest = json.loads(request("GET", "/feed")[1])["posts"]
    for client in clients:
        others = [random.choice([random.randint(1, 500000), newest[random.randrange(20)]["id"], 499990 + random.randrange(20)]) for _ in range(3)]
        client.send(get("/feed") + get(f"/posts/{others[0]}") + get("/feed") + get(f"/posts/{others[1]}") + get(f"/posts/{others[2]}") + get("/feed"))
    answers = [[client.read() for _ in range(6)] for client in clients]
    feeds = {answer[i][1] for answer in answers for i in (0, 2, 5)}
    check("the feeds of a burst are alike", len(feeds) == 1, len(feeds))
    alone = [json.loads(request("GET", f"/posts/{post['id']}", client=clients[0])[1])["post"] for post in newest]
    check("a feed matches its posts", json.loads(feeds.pop())["posts"] == alone == newest, turn)
    # Likes on the feed's posts and some new posts, all in flight at once
    for client in clients:
        for _ in range(4):
            auth = random.choice(bearers)
            if random.random() < 0.9:
                client.send(f"POST /posts/{random.choice(newest)['id']}/like HTTP/1.1\r\nAuthorization: {auth}\r\nContent-Length: 0\r\n\r\n".encode())
            else:
                client.send(f'POST /posts HTTP/1.1\r\nAuthorization: {auth}\r\nContent-Length: 12\r\n\r\n{{"body":"x"}}'.encode())
        client.send(get("/feed"))
    check("writes among feeds", all(client.read()[0] in (200, 201) for client in clients for _ in range(5)))

# Every acknowledged write survives a kill
kept, stop = [], False


def writer(user):
    c, n = Client(), 0
    auth = "Bearer " + token(dict(base, sub=str(user)))
    try:
        while not stop:
            n += 1
            made = request("POST", "/posts", json.dumps({"body": f"durable {user} {n}"}).encode(), auth, client=c)
            if made and made[0] == 201:
                kept.append((json.loads(made[1])["post"]["id"], user, f"durable {user} {n}"))
    except OSError:
        pass


threads = [threading.Thread(target=writer, args=(u,)) for u in range(1, 41)]
[t.start() for t in threads]
time.sleep(4)
server.send_signal(signal.SIGKILL)
server.wait()
stop = True
[t.join() for t in threads]
server = start()
database = {}
for identity, user, text in kept[-200:]:
    seen = request("GET", f"/posts/{identity}")
    check(f"post {identity} after the kill", seen[0] == 200 and json.loads(seen[1])["post"]["body"] == text, seen)
last_feed = json.loads(request("GET", "/feed")[1])["posts"]
server.terminate()
server.wait()
database = sqlite3.connect(path)
QUERY = """SELECT p.id, p.body, p.created_at, u.username, (SELECT count(*) FROM likes l WHERE l.post_id = p.id)
FROM posts p JOIN users u ON u.id = p.user_id ORDER BY p.created_at DESC, p.id DESC LIMIT 20"""
check("the feed is the query's", [tuple(p[k] for k in ("id", "body", "created_at", "author", "like_count")) for p in last_feed] == database.execute(QUERY).fetchall())
rows = dict(((r[0]), (r[1], r[2])) for r in database.execute("SELECT id, user_id, body FROM posts WHERE id > 500000"))
check("every acknowledged post is stored", all(rows.get(i) == (u, t) for i, u, t in kept), len(kept))
check("the database is whole", database.execute("PRAGMA integrity_check").fetchall() == [("ok",)])
shutil.rmtree(folder)
print(f"{len(kept)} posts acknowledged before the kill; {failed} checks failed")
sys.exit(failed > 0)
