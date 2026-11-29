from pathlib import Path
import subprocess,tempfile
S=Path(__file__).resolve().parents[1]
s=(S/'main.cpp').read_text();a=s.index('        const uint32_t usable = slots > kAcceptDepth');b=s.index('\n        break;',a);code=s[a:b]
t='''#include <algorithm>
#include <cstdint>
#include <cassert>
constexpr uint32_t kTargetConns=400000,kAcceptDepth=512,kMaxRingsLimit=16;
uint32_t cap(uint32_t slots,uint32_t max_rings_){CODE;return max_rings_;}
int main(){assert(cap(131072,2)==4);assert(cap(65535,7)==7);assert(cap(8192,2)==16);assert(cap(262144,2)==2);}
'''.replace('CODE',code)
with tempfile.TemporaryDirectory() as d:
 p=Path(d);(p/'t.cpp').write_text(t);subprocess.run(['g++','-std=c++23',str(p/'t.cpp'),'-o',str(p/'t')],check=True);subprocess.run([str(p/'t')],check=True)
print('PASS: actual fallback table capacity preserves target or reports ring cap')
