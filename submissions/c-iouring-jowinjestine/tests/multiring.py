import asyncio,subprocess,os,resource,time,json,signal,tempfile,shutil
from pathlib import Path
import argparse
parser=argparse.ArgumentParser(description='4,600-connection multi-ring burst recovery test; no capacity claim')
parser.add_argument('--seed',type=Path,required=True)
parser.add_argument('--binary',type=Path,default=Path(__file__).resolve().parents[1]/'bin/server')
parser.add_argument('--output',type=Path,required=True)
args=parser.parse_args()
ROOT=args.output.resolve();ROOT.mkdir(parents=True,exist_ok=False)
BIN=args.binary.resolve();SEED=args.seed.resolve()
COUNT=4600
def limits():resource.setrlimit(resource.RLIMIT_NOFILE,(1024,1024))
async def response(reader):
    head=await reader.readuntil(b'\r\n\r\n')
    assert head.startswith(b'HTTP/1.1 200 '),head
    length=next(int(line.split(b':',1)[1]) for line in head.split(b'\r\n') if line.lower().startswith(b'content-length:'))
    return json.loads(await reader.readexactly(length))
async def run(mode):
    with tempfile.TemporaryDirectory(prefix='multi-ring-',dir=ROOT) as temp:
        database=Path(temp)/'feed.db';shutil.copyfile(SEED,database)
        env=os.environ.copy();env.update(HOST='127.0.0.1',PORT='3399',SQLITE_PATH=str(database),JWT_SECRET='twelve-dollar-challenge',
            TASKRUN_HARVEST=str(mode),MAX_CONNS='6000',PRE_CONNS='6000',RECV_BUFS='32')
        log=(ROOT/('multiring-'+str(mode)+'.log')).open('w')
        server=subprocess.Popen([str(BIN)],env=env,stdout=log,stderr=log,preexec_fn=limits)
        connections=[]
        try:
            for _ in range(200):
                if server.poll() is not None:raise RuntimeError('server startup failed')
                try:
                    r,w=await asyncio.open_connection('127.0.0.1',3399);w.close();await w.wait_closed();break
                except OSError:await asyncio.sleep(.05)
            else:raise RuntimeError('startup timeout')
            sem=asyncio.Semaphore(128)
            async def connect(i):
                async with sem:
                    r,w=await asyncio.open_connection('127.0.0.1',3399)
                    w.write(b'GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n');await w.drain()
                    assert (await response(r))['status']=='ok'
                    connections.append((r,w))
            await asyncio.wait_for(asyncio.gather(*(connect(i) for i in range(COUNT))),120)
            os.kill(server.pid,signal.SIGSTOP)
            async def burst(pair):
                r,w=pair;w.write(b'GET /feed HTTP/1.1\r\nHost: localhost\r\n\r\n');await w.drain()
                assert len((await response(r))['posts'])==20
            tasks=[asyncio.create_task(burst(c)) for c in connections]
            await asyncio.sleep(.1);os.kill(server.pid,signal.SIGCONT)
            await asyncio.wait_for(asyncio.gather(*tasks),120)
            return dict(mode=mode,connections=COUNT,successful_requests=COUNT*2,result='pass')
        finally:
            if server.poll() is None:
                os.kill(server.pid,signal.SIGCONT);server.terminate()
            for r,w in connections:w.close()
            try:server.wait(timeout=30)
            except subprocess.TimeoutExpired:server.kill();server.wait()
            log.close()
async def main():
    results=[]
    for mode in [1,0]:
        r=await run(mode);print(json.dumps(r),flush=True);results.append(r)
    (ROOT/'multiring-results.json').write_text(json.dumps(results,indent=2))
asyncio.run(main())
