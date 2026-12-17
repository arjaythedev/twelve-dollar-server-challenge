import os,socket,subprocess,tempfile,time,json,shutil,urllib.request
from pathlib import Path
S=Path(__file__).resolve().parents[1];R=S.parents[1]
with tempfile.TemporaryDirectory() as d:
 db=Path(d)/'feed.db';shutil.copyfile(R/'seed/feed.db',db)
 env={**os.environ,'SQLITE_PATH':str(db),'HOST':'127.0.0.1','PORT':'3996','JWT_SECRET':'twelve-dollar-challenge','ANSWERS':'1'}
 with open(Path(d)/'log','w') as log:
  p=subprocess.Popen([str(S/'server')],env=env,stdout=log,stderr=log)
  try:
   for _ in range(100):
    try:urllib.request.urlopen('http://127.0.0.1:3996/health',timeout=.1);break
    except Exception:time.sleep(.05)
   def parse(f):
    status=f.readline().decode();headers={}
    assert status.startswith('HTTP/1.1 '),status
    while True:
     line=f.readline()
     if line==b'\r\n':break
     assert line,line
     k,v=line.decode().split(':',1);headers[k.lower()]=v.strip()
    body=f.read(int(headers['content-length']));return int(status.split()[1]),json.loads(body)
   # One scheduler quantum per request must preserve all pipelined responses.
   with socket.create_connection(('127.0.0.1',3996),timeout=5) as c:
    c.sendall(b'GET /posts/1 HTTP/1.1\r\nHost: x\r\n\r\n'*80)
    f=c.makefile('rb')
    for _ in range(80):
     code,body=parse(f);assert code==200 and body['post']['id']==1
   # Existing queued bytes followed by a later receive cannot overtake.
   with socket.create_connection(('127.0.0.1',3996),timeout=5) as c:
    c.sendall(b'GET /posts/1 HTTP/1.1\r\nHost: x\r\n\r\n'*20)
    time.sleep(.001)
    c.sendall(b'GET /posts/2 HTTP/1.1\r\nHost: x\r\n\r\n'*20)
    f=c.makefile('rb')
    for expected in [1]*20+[2]*20:
     code,body=parse(f);assert code==200 and body['post']['id']==expected,(code,body,expected)
   # A partial request must remain dormant until its tail arrives.
   with socket.create_connection(('127.0.0.1',3996),timeout=5) as c:
    c.sendall(b'GET /posts/3 HTTP/1.1\r\nHost:');time.sleep(.01);c.sendall(b' x\r\n\r\n')
    code,body=parse(c.makefile('rb'));assert code==200 and body['post']['id']==3
    # Half-close drains complete queued input before closing the send side.
    with socket.create_connection(('127.0.0.1',3996),timeout=5) as c:
     c.sendall(b'GET /posts/4 HTTP/1.1\r\nHost: x\r\n\r\n'*40);c.shutdown(socket.SHUT_WR)
     f=c.makefile('rb')
     for _ in range(40):
      code,body=parse(f);assert code==200 and body['post']['id']==4
     assert f.read(1)==b''
    import base64,hmac,hashlib
    def enc(v):return base64.urlsafe_b64encode(json.dumps(v,separators=(',',':')).encode()).rstrip(b'=')
    head=enc({'alg':'HS256','typ':'JWT'});payload=enc({'sub':'1','username':'user1','exp':int(time.time())+3600})
    msg=head+b'.'+payload;token=msg+b'.'+base64.urlsafe_b64encode(hmac.new(b'twelve-dollar-challenge',msg,hashlib.sha256).digest()).rstrip(b'=')
    requests=[]
    for i in range(12):
     data=json.dumps({'body':'ordered-'+str(i)}).encode()
     requests.append(b'POST /posts HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer '+token+b'\r\nContent-Type: application/json\r\nContent-Length: '+str(len(data)).encode()+b'\r\n\r\n'+data)
    with socket.create_connection(('127.0.0.1',3996),timeout=5) as c:
     c.sendall(b''.join(requests));c.shutdown(socket.SHUT_WR);f=c.makefile('rb')
     for i in range(12):
      code,body=parse(f);assert code==201 and body['post']['body']=='ordered-'+str(i),(code,body)
     assert f.read(1)==b''
    print('PASS: real socket pipeline, queued receive, partial input, half-close and held write ordering')

  finally:
   p.terminate();p.wait(timeout=5)
