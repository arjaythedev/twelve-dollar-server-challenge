#!/usr/bin/env python3
"""Alternate prebuilt control/candidate servers; run official k6 from another host.

Run on the LOAD GENERATOR. Requires key-based SSH and Python 3 on the server.
No remote build or machine tuning is performed. Each run gets a fresh seed copy.
"""
import argparse
import json
import pathlib
import shlex
import subprocess
import time

REMOTE = r'''
import hashlib,json,os,pathlib,shutil,signal,subprocess,sys,tempfile,time,urllib.request
a=json.loads(sys.argv[1])
if a['action']=='start':
    folder=pathlib.Path(a['folder']).resolve()
    seed=pathlib.Path(a['seed']).resolve()
    binary=folder/'bin/server'
    if not binary.is_file() or not seed.is_file(): raise RuntimeError('prebuild both binaries and provide the seed')
    temp=pathlib.Path(tempfile.mkdtemp(prefix='challenge-ab-'))
    shutil.copyfile(seed,temp/'feed.db')
    env=os.environ.copy()
    env.update(a['env'])
    env.update(SQLITE_PATH=str(temp/'feed.db'),HOST='0.0.0.0',PORT=str(a['port']),JWT_SECRET=a['secret'])
    with (temp/'server.log').open('wb') as log:
        p=subprocess.Popen(['bash',str(folder/'start.sh')],cwd=folder,env=env,stdout=log,stderr=log,start_new_session=True)
    # Linux start time prevents teardown from signaling a reused PID.
    def starttime(pid): return pathlib.Path('/proc',str(pid),'stat').read_text().split(') ',1)[1].split()[19]
    try:
        stamp=starttime(p.pid)
        for i in range(60):
            if p.poll() is not None: raise RuntimeError('server exited: '+(temp/'server.log').read_text()[-4000:])
            try:
                with urllib.request.urlopen('http://127.0.0.1:'+str(a['port'])+'/health',timeout=1) as r:
                    if r.status==200: break
            except OSError: pass
            time.sleep(1)
        else: raise RuntimeError('health timeout')
        print(json.dumps(dict(pid=p.pid,stamp=stamp,temp=str(temp),binary_sha256=hashlib.sha256(binary.read_bytes()).hexdigest())))
    except BaseException:
        if p.poll() is None: os.killpg(p.pid,signal.SIGTERM)
        raise
else:
    temp=pathlib.Path(a['temp']).resolve()
    if temp.parent!=pathlib.Path(tempfile.gettempdir()).resolve() or not temp.name.startswith('challenge-ab-'):
        raise RuntimeError('unexpected run directory')
    stat=pathlib.Path('/proc',str(a['pid']),'stat')
    if stat.exists() and stat.read_text().split(') ',1)[1].split()[19]==a['stamp']:
        os.killpg(a['pid'],signal.SIGTERM)
        for i in range(100):
            if not stat.exists(): break
            time.sleep(.05)
    # Retain the remote directory for debugging; never remove caller-owned files.
    print(json.dumps(dict(log=(temp/'server.log').read_text(errors='replace'),temp=str(temp))))
'''

def assignments(values):
    result = {}
    for value in values:
        key, sep, val = value.partition('=')
        if not sep or not key or not key.replace('_', 'a').isalnum():
            raise ValueError('environment values must be NAME=value')
        if key in {'HOST','PORT','SQLITE_PATH','JWT_SECRET'}:
            raise ValueError('use dedicated arguments for '+key)
        result[key] = val
    return result

def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--server', required=True, help='SSH host; this script runs on a different load-generator host')
    p.add_argument('--control', required=True, help='absolute prebuilt submission folder on server')
    p.add_argument('--candidate', required=True, help='absolute prebuilt submission folder on server')
    p.add_argument('--seed', required=True, help='absolute pristine seed/feed.db on server')
    p.add_argument('--url', required=True, help='reachable http://server:port from this load generator')
    p.add_argument('--port', type=int, default=3000)
    p.add_argument('--secret', default='twelve-dollar-challenge')
    p.add_argument('--load-js', default='bench/load.js')
    p.add_argument('--tokens', default='seed/tokens.json')
    p.add_argument('--users', type=int, nargs='+', default=[300000,310000,320000])
    p.add_argument('--rounds', type=int, default=3)
    p.add_argument('--hold', default='5m')
    p.add_argument('--control-env', action='append', default=[])
    p.add_argument('--candidate-env', action='append', default=[])
    p.add_argument('--output', type=pathlib.Path, required=True)
    a = p.parse_args()
    if a.rounds < 1 or not a.users or min(a.users)<1: p.error('positive rounds and users required')
    if not 1 <= a.port <= 65535: p.error('invalid port')
    a.output.mkdir(parents=True, exist_ok=False)
    config=vars(a).copy(); config['output']=str(a.output); config.pop('secret')
    (a.output/'config.json').write_text(json.dumps(config,indent=2)+'\n')
    def remote(payload):
        command='python3 -c '+shlex.quote(REMOTE)+' '+shlex.quote(json.dumps(payload))
        r=subprocess.run(['ssh','-o','BatchMode=yes',a.server,command],check=True,capture_output=True,text=True)
        return json.loads(r.stdout)
    for users in a.users:
        for round_no in range(a.rounds):
            # AB, BA, AB: alternate the first variant too.
            order=['control','candidate'] if round_no%2==0 else ['candidate','control']
            for variant in order:
                stem=f'{users}-{round_no+1}-{variant}'
                env=assignments(getattr(a,variant+'_env'))
                run=remote(dict(action='start',folder=getattr(a,variant),seed=a.seed,port=a.port,secret=a.secret,env=env))
                try:
                    with (a.output/(stem+'.k6.log')).open('w') as log:
                        result=subprocess.run(['k6','run','--summary-export',str(a.output/(stem+'.summary.json')),
                            '-e','BASE_URL='+a.url,'-e','VUS='+str(users),'-e','RAMP_UP=60s','-e','DURATION='+a.hold,
                            '-e','TOKENS='+str(pathlib.Path(a.tokens).resolve()),a.load_js],stdout=log,stderr=subprocess.STDOUT)
                    run.update(exit_code=result.returncode,users=users,variant=variant,environment=env)
                finally:
                    stopped=remote(dict(action='stop',**{k:run[k] for k in ['pid','stamp','temp']}))
                    (a.output/(stem+'.server.log')).write_text(stopped['log'])
                    (a.output/(stem+'.run.json')).write_text(json.dumps(run,indent=2)+'\n')
                print(stem,'exit',result.returncode,flush=True)
                time.sleep(2)

if __name__ == '__main__':
    main()
