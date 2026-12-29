#!/usr/bin/env python3
import socket, json, time, sys, hmac, hashlib, base64, urllib.request, os, sqlite3, shutil, subprocess, tempfile, signal

HOST='127.0.0.1'; PORT=int(os.environ.get('PORT','3994'))
HERE=os.path.dirname(os.path.abspath(__file__))
SUB=os.path.dirname(HERE)
ROOT=os.path.abspath(os.path.join(SUB,'..','..'))
SERVER=os.path.join(SUB,'server')
BASE=f'http://{HOST}:{PORT}'
SECRET=b'twelve-dollar-challenge'
def b64(b): return base64.urlsafe_b64encode(b).rstrip(b'=').decode()
def jwt(payload):
    h=b64(json.dumps({"alg":"HS256","typ":"JWT"},separators=(',',':')).encode())
    p=b64(json.dumps(payload,separators=(',',':')).encode())
    s=b64(hmac.new(SECRET, (h+'.'+p).encode(), hashlib.sha256).digest())
    return h+'.'+p+'.'+s

def raw_http(method, path, headers=None, body=b'', timeout=5):
    s=socket.create_connection((HOST,PORT),timeout=timeout)
    h=f"{method} {path} HTTP/1.1\r\nHost: x\r\n"
    if headers:
        for k,v in headers.items(): h+=f"{k}: {v}\r\n"
    if body is not None and (body or method=='POST'):
        h+=f"Content-Length: {len(body)}\r\n"
    h+="\r\n"
    s.sendall(h.encode()+body)
    return s

_bufs={}
def read_resp(s):
    data=_bufs.get(s,b'')
    while b'\r\n\r\n' not in data:
        c=s.recv(65536)
        if not c: raise RuntimeError('eof before headers: '+repr(data[:100]))
        data+=c
    head,rest=data.split(b'\r\n\r\n',1)
    lines=head.split(b'\r\n')
    status=int(lines[0].split()[1])
    clen=0
    for l in lines[1:]:
        if l.lower().startswith(b'content-length:'): clen=int(l.split(b':')[1].strip())
    while len(rest)<clen:
        c=s.recv(65536)
        if not c: raise RuntimeError('eof before body')
        rest+=c
    _bufs[s]=rest[clen:]
    return status, rest[:clen], b''

def req(method, path, headers=None, body=b''):
    s=raw_http(method, path, headers, body)
    st,b,extra=read_resp(s)
    s.close()
    return st,b

def fresh_server(db=None):
    d=tempfile.mkdtemp(prefix='nt-')
    p=os.path.join(d,'feed.db')
    shutil.copy(db or os.path.join(ROOT,'seed','feed.db'), p)
    log=open(os.path.join(d,'log'),'wb')
    env=dict(os.environ, SQLITE_PATH=p, JWT_SECRET='twelve-dollar-challenge', HOST=HOST, PORT=str(PORT), STATS='1')
    srv=subprocess.Popen([SERVER], env=env, stdout=log, stderr=log)
    for _ in range(100):
        try:
            st,b=req('GET','/health')
            if st==200: return srv, d, p, log
        except Exception: pass
        time.sleep(0.05)
    raise RuntimeError('server did not start: '+open(os.path.join(d,'log')).read())

fails=[]
def check(name, cond, info=''):
    if cond: print(' ok  ', name)
    else:
        print(' FAIL', name, info); fails.append(name)

srv,d,dbp,log=fresh_server()
try:
    now=int(time.time())
    tok=jwt({"sub":"7","username":"tester_7","iat":now,"exp":now+3600})
    tok2=jwt({"sub":"8","username":"tester_8","iat":now,"exp":now+3600})
    auth={'Authorization':'Bearer '+tok}
    # 1. big body via chunked TCP writes spanning 512B buffers
    body_text='A'*500
    payload=json.dumps({'body':body_text}).encode()
    s=socket.create_connection((HOST,PORT))
    head=f"POST /posts HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer {tok}\r\nContent-Type: application/json\r\nContent-Length: {len(payload)}\r\n\r\n".encode()
    full=head+payload
    check('big request > 512 bytes', len(full)>512, str(len(full)))
    for i in range(0,len(full),97):
        s.sendall(full[i:i+97]); time.sleep(0.001)
    st,b,extra=read_resp(s)
    check('chunked POST 500 chars -> 201', st==201, f'{st} {b[:100]}')
    post=json.loads(b)['post']
    check('created body intact', post['body']==body_text and post['author']=='tester_7' and post['like_count']==0)
    pid=post['id']
    # GET back
    st,b=req('GET',f'/posts/{pid}')
    check('GET new post', st==200 and json.loads(b)['post']['body']==body_text)
    # feed top
    st,b=req('GET','/feed')
    feed=json.loads(b)['posts']
    check('feed top is new post', st==200 and feed[0]['id']==pid and feed[0]['body']==body_text)
    check('feed has 20', len(feed)==20)
    # 2. unicode 500 chars & 501 chars
    u='\u4f60'*500
    st,b=req('POST','/posts',auth,json.dumps({'body':u}).encode())
    check('unicode 500 chars ok', st==201 and json.loads(b)['post']['body']==u, f'{st} {b[:80]}')
    u501='a'*501
    st,b=req('POST','/posts',auth,json.dumps({'body':u501}).encode())
    check('501 chars -> 400', st==400 and json.loads(b)['error']=='body must be at most 500 characters', f'{st} {b}')
    # whitespace trim & escaped body
    st,b=req('POST','/posts',auth,json.dumps({'body':'  \t hi "quote" \\ back \n\n \u00e9  '}).encode())
    check('escaped/trim body 201', st==201, f'{st} {b[:120]}')
    if st==201:
        p2=json.loads(b)['post']
        check('escaped body json decoded', p2['body']=='hi "quote" \\ back \n\n \u00e9', repr(p2['body']))
        st,gb=req('GET',f"/posts/{p2['id']}")
        check('GET escaped body matches', st==200 and json.loads(gb)['post']['body']==p2['body'])
    st,b=req('POST','/posts',auth,b'{"body":"   "}')
    check('whitespace only -> 400 body required', st==400 and json.loads(b)['error']=='body is required')
    st,b=req('POST','/posts',auth,b'{"body":123}')
    check('non-string body -> 400 body required', st==400 and json.loads(b)['error']=='body is required')
    st,b=req('POST','/posts',auth,b'{bad')
    check('bad json -> 400 malformed', st==400 and json.loads(b)['error']=='malformed JSON body')
    # 3. pipelined requests on same connection
    s=socket.create_connection((HOST,PORT))
    p1=b"GET /health HTTP/1.1\r\nHost: x\r\n\r\n"
    p2=b"GET /feed HTTP/1.1\r\nHost: x\r\n\r\n"
    p3=f"POST /posts/{pid}/like HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer {tok2}\r\nContent-Length: 0\r\n\r\n".encode()
    p4=f"GET /posts/{pid} HTTP/1.1\r\nHost: x\r\n\r\n".encode()
    s.sendall(p1+p2+p3+p4)
    r1=read_resp(s); r2=read_resp(s); r3=read_resp(s); r4=read_resp(s)
    check('pipelined 1 health', r1[0]==200 and b'"status":"ok"' in r1[1])
    check('pipelined 2 feed', r2[0]==200 and b'"posts"' in r2[1])
    check('pipelined 3 like', r3[0]==201 and json.loads(r3[1])['liked']==True, f'{r3[0]} {r3[1][:80]}')
    j4=json.loads(r4[1])['post'] if r4[0]==200 else {}
    check('pipelined 4 sees own like count', r4[0]==200 and j4.get('like_count')==1, f'{r4[0]} {r4[1][:80]}')
    # duplicate like -> 200
    st,b=req('POST',f'/posts/{pid}/like',auth)
    check('like 201 first? (user7)', st==201, str(st))
    st,b=req('POST',f'/posts/{pid}/like',auth)
    check('like repeat 200', st==200 and json.loads(b)['already_liked']==True)
    # 4. auth precedence
    st,b=req('POST','/posts/abc/like')
    check('like no token bad id -> 401 missing', st==401 and json.loads(b)['error']=='missing bearer token', f'{st} {b}')
    st,b=req('POST','/posts/abc/like',auth)
    check('like bad id -> 400', st==400 and json.loads(b)['error']=='invalid post id', f'{st} {b}')
    st,b=req('POST','/posts/999999999/like',auth)
    check('like missing post -> 404', st==404 and json.loads(b)['error']=='post not found', f'{st} {b}')
    st,b=req('POST','/posts/0/like',auth)
    check('like id 0 -> 400', st==400 and json.loads(b)['error']=='invalid post id')
    st,b=req('POST','/posts',{'Authorization':'Basic x'},b'{"body":"x"}')
    check('basic auth -> 401 missing', st==401 and json.loads(b)['error']=='missing bearer token')
    st,b=req('POST','/posts',{'Authorization':'Bearer abc.def.ghi'},b'{"body":"x"}')
    check('garbage jwt -> 401 invalid', st==401 and json.loads(b)['error']=='invalid or expired token')
    # 5. routing/404
    st,b=req('GET','/posts/1/extra'); check('GET /posts/1/extra -> 404 not found', st==404 and json.loads(b)['error']=='not found')
    st,b=req('POST','/posts/1',auth); check('POST /posts/1 -> 404', st==404 and json.loads(b)['error']=='not found')
    st,b=req('POST','/posts/1/like/x',auth); check('POST /posts/1/like/x -> 404', st==404 and json.loads(b)['error']=='not found')
    st,b=req('GET','/nope'); check('GET /nope -> 404', st==404 and json.loads(b)['error']=='not found')
    # 6. HTTP/1.0 close & Connection: close
    s=socket.create_connection((HOST,PORT)); s.sendall(b"GET /health HTTP/1.0\r\n\r\n")
    st,b,extra=read_resp(s)
    s.settimeout(2)
    rest=b''
    try:
        while True:
            c=s.recv(100)
            if not c: break
            rest+=c
    except Exception as e: rest+=b'<timeout>'
    check('HTTP/1.0 response + close', st==200 and rest==b'', f'{st} extra={extra} rest={rest}')
    s.close()
    # 7. half-close: send request then shutdown write
    s=socket.create_connection((HOST,PORT))
    s.sendall(b"GET /health HTTP/1.1\r\nHost: x\r\n\r\n")
    s.shutdown(socket.SHUT_WR)
    st,b,extra=read_resp(s)
    s.settimeout(2); rest=b''
    try:
        while True:
            c=s.recv(100)
            if not c: break
            rest+=c
    except Exception: pass
    check('half-close answered then closed', st==200 and rest==b'')
    s.close()
    # 8. Bad request (chunked)
    s=socket.create_connection((HOST,PORT))
    s.sendall(b"POST /posts HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n")
    st,b,extra=read_resp(s)
    check('chunked -> 400 bad request', st==400 and json.loads(b)['error']=='bad request', f'{st} {b}')
    s.close()
    # 9. connection reuse many sequential requests
    s=socket.create_connection((HOST,PORT))
    ok=True
    for i in range(200):
        s.sendall(b"GET /health HTTP/1.1\r\nHost: x\r\n\r\n")
        st,b,extra=read_resp(s)
        if st!=200 or extra!=b'': ok=False; break
    check('keep-alive 200 sequential', ok)
    s.close()
finally:
    srv.send_signal(signal.SIGTERM)
    try: srv.wait(timeout=5)
    except Exception: srv.kill()
    # integrity check after stopping
    try:
        con=sqlite3.connect(dbp)
        r=con.execute('PRAGMA integrity_check').fetchone()[0]
        con.close()
        check('db integrity after load', r=='ok', str(r))
    except Exception as e:
        check('db integrity after load', False, str(e))

# 10. custom DB: delete newest post -> feed fallback SQL; non-monotonic timestamp
d2=tempfile.mkdtemp(prefix='nt2-')
p2=os.path.join(d2,'feed.db'); shutil.copy(os.path.join(ROOT,'seed','feed.db'), p2)
con=sqlite3.connect(p2)
con.execute('PRAGMA journal_mode=WAL')
con.execute('DELETE FROM posts WHERE id=500000')
con.commit(); con.close()
srv2=subprocess.Popen([SERVER], env=dict(os.environ, SQLITE_PATH=p2, JWT_SECRET='twelve-dollar-challenge', HOST=HOST, PORT=str(PORT+1)), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
try:
    for _ in range(100):
        try:
            r=urllib.request.urlopen(f'http://{HOST}:{PORT+1}/health',timeout=1)
            if r.status==200: break
        except Exception: time.sleep(0.05)
    r=json.loads(urllib.request.urlopen(f'http://{HOST}:{PORT+1}/feed').read())
    ids=[p['id'] for p in r['posts']]
    check('deleted newest -> fast fallback? feed ids', ids[0]==499999 and len(ids)==20, str(ids[:4]))
finally:
    srv2.send_signal(signal.SIGTERM); srv2.wait(timeout=5)
# non-monotonic timestamp
con=sqlite3.connect(p2)
con.execute("UPDATE posts SET created_at='2020-01-01T00:00:00.000Z' WHERE id=499999")
con.commit(); con.close()

srv3=subprocess.Popen([SERVER], env=dict(os.environ, SQLITE_PATH=p2, JWT_SECRET='twelve-dollar-challenge', HOST=HOST, PORT=str(PORT+2)), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
try:
    for _ in range(100):
        try:
            r=urllib.request.urlopen(f'http://{HOST}:{PORT+2}/health',timeout=1)
            if r.status==200: break
        except Exception: time.sleep(0.05)
    r=json.loads(urllib.request.urlopen(f'http://{HOST}:{PORT+2}/feed').read())
    ids=[p['id'] for p in r['posts']]
    check('non-monotonic created_at ordering', 499999 not in ids and ids[0]==499998 and len(ids)==20, str(ids[:5]))
    st,b=req('GET','/posts/499999') if False else (None,None)
finally:
    srv3.send_signal(signal.SIGTERM); srv3.wait(timeout=5)

print('FAILS:', fails)
sys.exit(1 if fails else 0)
