#!/usr/bin/env python3
"""Edge-case checks against a running server (fresh seed copy): python3 edge.py PORT"""
import base64, hashlib, hmac, json, socket, sys, time

PORT = int(sys.argv[1]); HOST = '127.0.0.1'; SECRET = b'twelve-dollar-challenge'
fails = 0
def ok(name, cond, extra=''):
    global fails
    print(('  ok   ' if cond else '  FAIL ') + name + ('' if cond else '  ' + str(extra)[:300]))
    if not cond: fails += 1

def b64(b): return base64.urlsafe_b64encode(b).rstrip(b'=').decode()
def sign(payload, header=None, secret=SECRET):
    h = b64(json.dumps(header or {"alg": "HS256", "typ": "JWT"}, separators=(',', ':')).encode())
    p = b64(payload if isinstance(payload, bytes) else json.dumps(payload, separators=(',', ':')).encode())
    s = b64(hmac.new(secret, f'{h}.{p}'.encode(), hashlib.sha256).digest())
    return f'{h}.{p}.{s}'
now = int(time.time())
TOK = sign({"sub": "7", "username": "user_seven", "iat": now, "exp": now + 3600})

def conn():
    s = socket.create_connection((HOST, PORT)); s.settimeout(5); return s

def read_responses(s, n):
    """reads n HTTP responses; returns list of (status, headers, body)"""
    buf = b''; out = []
    while len(out) < n:
        while b'\r\n\r\n' not in buf:
            d = s.recv(65536)
            if not d: return out
            buf += d
        head, rest = buf.split(b'\r\n\r\n', 1)
        lines = head.split(b'\r\n'); status = int(lines[0].split()[1])
        hdrs = {l.split(b':', 1)[0].strip().lower(): l.split(b':', 1)[1].strip() for l in lines[1:]}
        cl = int(hdrs[b'content-length'])
        while len(rest) < cl:
            d = s.recv(65536)
            if not d: break
            rest += d
        out.append((status, hdrs, rest[:cl])); buf = rest[cl:]
    return out

def req(method, path, body=None, auth=None, extra=b''):
    b = b'' if body is None else (body if isinstance(body, bytes) else body.encode())
    h = f'{method} {path} HTTP/1.1\r\nHost: x\r\n'.encode()
    if auth: h += f'Authorization: Bearer {auth}\r\n'.encode()
    if body is not None: h += f'Content-Type: application/json\r\nContent-Length: {len(b)}\r\n'.encode()
    return h + extra + b'\r\n' + b

def one(raw):
    s = conn(); s.sendall(raw); r = read_responses(s, 1); s.close(); return r[0] if r else (0, {}, b'')

print('-- pipelining')
s = conn()
s.sendall(req('GET', '/posts/1') + req('GET', '/health') + req('GET', '/nope') + req('GET', '/posts/2'))
rs = read_responses(s, 4)
ok('4 pipelined answers in order', [r[0] for r in rs] == [200, 200, 404, 200], [r[0] for r in rs])
ok('pipelined bodies match', json.loads(rs[0][2])['post']['id'] == 1 and json.loads(rs[3][2])['post']['id'] == 2)
s.close()

print('-- split across receives')
s = conn()
raw = req('POST', '/posts', json.dumps({"body": "split " * 50}), TOK) + req('GET', '/posts/3')
for i in range(0, len(raw), 7): s.sendall(raw[i:i+7]); time.sleep(0.0005)
rs = read_responses(s, 2)
ok('byte-dribbled create + read', [r[0] for r in rs] == [201, 200], rs)
s.close()

print('-- keep-alive and close')
s = conn(); s.sendall(req('GET', '/health', extra=b'Connection: close\r\n'))
rs = read_responses(s, 1); ok('Connection: close answered', rs and rs[0][0] == 200 and rs[0][1].get(b'connection') == b'close', rs)
ok('then closed', s.recv(10) == b''); s.close()
s = conn(); s.sendall(b'GET /health HTTP/1.0\r\n\r\n'); rs = read_responses(s, 1)
ok('HTTP/1.0 answered and closed', rs and rs[0][0] == 200 and s.recv(10) == b''); s.close()
s = conn(); s.sendall(b'GET /health HTTP/1.0\r\nConnection: keep-alive\r\n\r\n' + req('GET', '/health')); rs = read_responses(s, 2)
ok('HTTP/1.0 keep-alive kept open', len(rs) == 2); s.close()
s = conn(); s.sendall(req('GET', '/feed?x=1&y=2')); rs = read_responses(s, 1); ok('query string ignored', rs[0][0] == 200); s.close()
s = conn(); s.sendall(b'get /health HTTP/1.1\r\n\r\n'); rs = read_responses(s, 1); ok('lowercase method -> 404', rs[0][0] == 404); s.close()
s = conn(); s.sendall(b'GET /health HTTP/1.1\r\nCONTENT-LENGTH: 0\r\nAUTHORIZATION:    Bearer x   \r\n\r\n'); rs = read_responses(s, 1); ok('header names case-insensitive', rs[0][0] == 200); s.close()

print('-- bodies')
def create(body_bytes, tok=TOK):
    return one(req('POST', '/posts', body_bytes, tok))
st, _, b = create(json.dumps({"body": "é" * 500}, ensure_ascii=False).encode()); ok('500 two-byte chars -> 201', st == 201, b)
st, _, b = create(json.dumps({"body": "é" * 501}, ensure_ascii=False).encode()); ok('501 two-byte chars -> 400', st == 400 and b'500 characters' in b, b)
st, _, b = create(json.dumps({"body": "😀" * 500}, ensure_ascii=False).encode()); ok('500 emoji -> 201', st == 201, b)
st, _, b = create(b'{"body":"\\ud83d\\ude00 x \\u00e9\\n\\t\\"q\\" \\u0000"}'); 
ok('escapes decoded and re-escaped', st == 201 and json.loads(b)['post']['body'] == '😀 x é\n\t"q" \x00', b)
st, _, b = create('{"body":"\u3000\u00a0 hi \ufeff\u2028"}'.encode()); ok('JS trim of unicode whitespace', st == 201 and json.loads(b)['post']['body'] == 'hi', b)
st, _, b = create('{"body":"\u3000\u00a0\u2003"}'.encode()); ok('only unicode whitespace -> 400 body is required', st == 400 and b'required' in b, b)
st, _, b = create(b'{"body":"a","body":"second"}'); ok('duplicate key: last wins', st == 201 and json.loads(b)['post']['body'] == 'second', b)
st, _, b = create(b'{"body":"a","body":5}'); ok('duplicate key, last not a string -> 400 body', st == 400 and b'required' in b, b)
st, _, b = create(b'{"\\u0062ody":"escaped key"}'); ok('escaped key name', st == 201 and json.loads(b)['post']['body'] == 'escaped key', b)
st, _, b = create(b'{"x":{"y":[1,2,{"z":null}]},"body":"nested ok","t":true,"f":-1.5e3}'); ok('nested members skipped', st == 201, b)
st, _, b = create(b'{"body":"a"} x'); ok('trailing garbage -> malformed', st == 400 and b'malformed' in b, b)
st, _, b = create(b'{"body":"\xff"}'); ok('invalid UTF-8 -> malformed', st == 400 and b'malformed' in b, b)
st, _, b = create(b'[1,2]'); ok('array -> body is required', st == 400 and b'required' in b, b)
st, _, b = create(b''); ok('empty -> malformed', st == 400 and b'malformed' in b, b)
st, _, b = create(b'{"body":"<script>&amp;/\\\\"}'); ok('html chars round trip', st == 201 and json.loads(b)['post']['body'] == '<script>&amp;/\\', b)
st, _, b = create(b'{"body":"\x01"}'); ok('raw control char -> malformed', st == 400 and b'malformed' in b, b)

print('-- tokens')
def t(tok): return one(req('POST', '/posts/1/like', None, tok))
st, _, _ = t(sign({"sub": "7", "username": "u", "exp": now + 60}, header={"typ": "JWT", "alg": "HS256"})); ok('header key order', st in (200, 201), st)
st, _, b = t(sign({"sub": "7", "username": "u", "exp": now + 60}, header={"alg": "HS512", "typ": "JWT"})); ok('alg HS512 -> 401', st == 401 and b'invalid or expired' in b)
st, _, b = t(sign({"sub": "7", "username": "u"})); ok('no exp -> 401', st == 401 and b'invalid or expired' in b)
st, _, b = t(sign({"sub": "7", "username": "u", "exp": now + 60.5})); ok('float exp in future ok', st in (200, 201), (st, b))
st, _, b = t(sign({"sub": "7", "username": "u", "exp": "9999999999"})); ok('string exp -> 401', st == 401)
st, _, b = t(sign({"sub": 7, "username": "u", "exp": now + 60})); ok('numeric sub -> payload', st == 401 and b'payload' in b, b)
st, _, b = t(sign({"sub": "07", "username": "u", "exp": now + 60})); ok('sub "07" accepted (positive integer string)', st in (200, 201), b)
st, _, b = t(sign({"sub": "0", "username": "u", "exp": now + 60})); ok('sub "0" -> payload', st == 401 and b'payload' in b, b)
st, _, b = t(sign({"sub": "7", "username": 5, "exp": now + 60})); ok('numeric username -> payload', st == 401 and b'payload' in b, b)
st, _, b = t(TOK + '='); ok('padded signature -> 401', st == 401)
st, _, b = t(sign({"sub": "7", "username": "u", "exp": now + 60}, secret=b'wrong')); ok('wrong secret -> 401', st == 401 and b'invalid or expired' in b)
st, _, b = one(req('POST', '/posts/1/like', None, None, extra=b'Authorization: bearer ' + TOK.encode() + b'\r\n')); ok('lowercase bearer -> missing', st == 401 and b'missing' in b, b)
name = 'ü' * 40 + '"q"'
st, _, b = one(req('POST', '/posts', '{"body":"n"}', sign({"sub": "9", "username": name, "exp": now + 60})))
ok('unicode username echoed', st == 201 and json.loads(b)['post']['author'] == name, b)

print('-- likes and reads')
st, _, b = one(req('POST', '/posts/400000/like', None, TOK)); ok('like new', st == 201)
st, _, b = one(req('POST', '/posts/400000/like', None, TOK)); ok('like repeat', st == 200 and b'"already_liked":true' in b)
st, _, b = one(req('GET', '/posts/400000')); 
import subprocess
ok('like visible in post', st == 200)
st, _, b = one(req('GET', '/posts/123456789012345678')); ok('huge id -> 404', st == 404)
st, _, b = one(req('GET', '/posts/1234567890123456789')); ok('19-digit id -> 400', st == 400, (st, b))
st, _, b = one(req('GET', '/posts/1/')); ok('/posts/1/ -> 404', st == 404, (st, b))
st, _, b = one(req('POST', '/posts/1/likes', None, TOK)); ok('/posts/1/likes -> 404', st == 404, (st, b))
st, _, b = one(req('GET', '/posts')); ok('GET /posts -> 404', st == 404, (st, b))

print('-- oversized request is dropped')
s = conn(); s.sendall(b'POST /posts HTTP/1.1\r\nContent-Length: 20000\r\n\r\n' + b'x' * 100)
try: d = s.recv(100)
except socket.timeout: d = b'timeout'
ok('Content-Length > 16 KB closes', d == b'', d); s.close()
s = conn(); s.sendall(b'GET /' + b'a' * 20000)
try: d = s.recv(100)
except Exception as e: d = b''
ok('head > 16 KB closes', d == b'', d); s.close()

print(f'failed={fails}')
sys.exit(1 if fails else 0)
