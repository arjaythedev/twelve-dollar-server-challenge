#!/usr/bin/env python3
"""Run isolated data-path and checkpoint-dispatch regressions; never modify seed."""
import os, re, subprocess, tempfile
from pathlib import Path
S=Path(__file__).resolve().parents[1]; R=S.parents[1]
def run(args, **kw): subprocess.run(list(map(str,args)),check=True,**kw)
def function(src, signature):
 start=src.index(signature); a=src.index('{',start); depth=1; i=a+1
 while depth:
  depth+=(src[i]=='{')-(src[i]=='}'); i+=1
 return src[start:i]
with tempfile.TemporaryDirectory(prefix='cpp-data-test-') as tmp:
 B=Path(tmp); lua=(S/'xmake.lua').read_text(); defs=re.findall(r'"([A-Z_][A-Z_0-9]*(?:=[0-9]+)?)"',lua.split('add_defines(',1)[1].split(')',1)[0])
 run(['gcc','-std=c11','-O2','-march=native','-I'+str(S/'vendor')]+['-D'+x for x in defs]+['-c',S/'src/shim.c','-o',B/'shim.o'])
 common=['g++','-std=c++23','-O3','-march=native','-I'+str(S/'src')]
 run(common+[S/'tests/data_path.cpp',S/'src/db.cpp',S/'src/json.cpp',B/'shim.o','-lpthread','-lm','-o',B/'full'])
 run(['python3',S/'tests/check_data.py',B,R])
 src=(S/'src/db.cpp').read_text(); h=(S/'src/db.hpp').read_text(); test=(S/'tests/checkpoint_dispatch.cpp').read_text()
 a=test.index('struct CkState'); z=test.index('struct dbx',a); state=function(h,'struct CkState')
 test=test[:a]+state+';'+chr(10)+test[z:]
 a=test.index('enum { kCkBulk'); z=test.index('int main()',a)
 loop=function(src,'void checkpoint_loop('); kick=function(src,'void Db::ck_kick()').replace('void Db::ck_kick()','void kick()')
 constants=chr(10).join(['enum { kCkBulk = 0, kCkUrgent = 1, kCkTail = 2 };','constexpr long long kCkBehindFrames = 32768;',''])
 test=test[:a]+constants+loop+chr(10)+kick+chr(10)+test[z:]
 (B/'dispatch.cpp').write_text(test); run(common+[B/'dispatch.cpp','-lpthread','-o',B/'dispatch']); env=os.environ.copy();env.pop('NO_CKPT',None);run([B/'dispatch'],env=env)
 run(['python3', S/'tests/check_checkpoint_force.py'])
 run(['python3', S/'tests/checkpoint_state_test.py'])
 run(['python3', S/'tests/check_capacity.py'])
 for name in ['scheduler_test','transaction_epoch']:
  run(common+['-I'+str(S),S/('tests/'+name+'.cpp'),'-o',B/name])
  run([B/name])
 run(common+[S/'tests/json_size.cpp',S/'src/json.cpp','-o',B/'json_size'])
 run([B/'json_size'])
 run(common+[S/'tests/buffer_pool.cpp','-fno-builtin-free','-Wl,--wrap=free','-o',B/'buffer_pool'])
 run([B/'buffer_pool'])
 run(['python3', S/'tests/check_held.py'])
 run(['python3', S/'tests/check_ready_priority.py'])
 run(['python3', S/'tests/check_fifo.py'])
 run(['python3', S/'tests/check_commit_visibility.py'])
 run(['python3', S/'tests/check_feed_utf8.py', B, R])
 run(common+[S/'tests/likes_paths.cpp',B/'shim.o','-lpthread','-lm','-o',B/'likes_paths'])
 import shutil
 shutil.copyfile(R/'seed/feed.db', B/'likes.db')
 run([B/'likes_paths',B/'likes.db'])
 run(['python3', S/'tests/check_network.py'])
 print('ALL_DATA_AND_DISPATCH_TESTS_PASS',flush=True)
