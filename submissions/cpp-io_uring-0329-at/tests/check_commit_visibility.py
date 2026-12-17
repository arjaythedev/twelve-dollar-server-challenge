#!/usr/bin/env python3
"""Exercise production publication methods with controlled commits and transport."""
from pathlib import Path
import subprocess,tempfile
ROOT=Path(__file__).resolve().parents[1]
def extract(s,sig):
 a=s.index(sig);p=s.index('{',a);d=1;q=p+1
 while d:d+=(s[q]=='{')-(s[q]=='}');q+=1
 return s[a:q]
s=(ROOT/'main.cpp').read_text()
methods='\n'.join(extract(s,x) for x in ('  void flush_response(', '  void commit_and_flush('))
h=r'''
#include "src/runtime/transaction.hpp"
#include "src/runtime/scheduler.hpp"
#include <cassert>
#include <string>
#include <vector>
#include <memory>
namespace app {
struct ByteBuf { std::string storage; const uint8_t* p=nullptr; unsigned len=0; void set(std::string s){storage=std::move(s);len=storage.size();p=(const uint8_t*)storage.data();} };
void buf_append(ByteBuf& b,const uint8_t* p,unsigned n){auto s=b.storage;s.append((const char*)p,n);b.set(s);}
void give_buf(int&,ByteBuf*& b){delete b;b=nullptr;}
void error(ByteBuf& b,int,const char*){b.set("500");}
}
namespace net {
enum class WriteState {Idle,Sending,Flushed};
struct Connection {unsigned gen=1;uint64_t response_epoch=0;bool open=true,closing=false,close_after=false;WriteState write=WriteState::Idle;app::ByteBuf* staged=nullptr,*out=nullptr,*wire=nullptr;unsigned sent=0;};
}
struct Worker {std::vector<net::Connection> conns=std::vector<net::Connection>(8);auto& table(){return conns;}unsigned index(){return 0;}};
struct Db {bool boundary=false,ok=true;unsigned commits=0;bool checkpoint_needs_boundary(){return boundary;}bool commit(){++commits;return ok;}};
struct App {bool wrote=false;Db db;};
struct Server {
App app;App*app_=&app;int pool_=0;unsigned responded_=0,sends=0,closes=0;uint64_t now=100;
std::vector<std::unique_ptr<Worker>> workers_;runtime::ResponseBatch<runtime::RequestRef> batch_{20};
Server(){workers_.push_back(std::make_unique<Worker>());}
~Server(){for(auto&c:workers_[0]->table()){delete c.staged;delete c.out;delete c.wire;}}
uint64_t now_ns(){return now;}
auto& c(unsigned i){return workers_[0]->table()[i];}
app::ByteBuf& out_of(net::Connection& c){if(!c.staged)c.staged=new app::ByteBuf;return *c.staged;}
void arm_send(Worker&,unsigned,unsigned,net::Connection& c){assert(c.wire);c.write=net::WriteState::Sending;++sends;}
void arm_close(Worker&,unsigned,unsigned,net::Connection&){++closes;}
void add(unsigned i,const char* s){auto&v=c(i);out_of(v).set(s);batch_.include(v.response_epoch,{0,i,(uint16_t)v.gen,0});}
METHODS
};
int main(){
{Server s;s.app.wrote=true;s.add(0,"writer");s.add(1,"reader");assert(!s.c(0).wire&&!s.c(1).wire);s.commit_and_flush();assert(s.app.db.commits==1&&s.sends==2&&!s.app.wrote);assert(s.c(0).wire->storage=="writer"&&s.c(1).wire->storage=="reader");}
{Server s;s.add(0,"pure read");s.commit_and_flush();assert(s.app.db.commits==0&&s.sends==1&&s.batch_.due(100,true,false));s.app.db.boundary=true;s.commit_and_flush();assert(s.app.db.commits==1);}
{Server s;s.add(0,"first");s.commit_and_flush();s.add(0,"committed pending");s.commit_and_flush();assert(s.c(0).out->storage=="committed pending");s.add(0,"uncommitted");s.app.wrote=true;s.app.db.ok=false;s.commit_and_flush();assert(s.c(0).wire->storage=="first");assert(s.c(0).out->storage=="committed pending500"&&s.c(0).close_after);assert(s.sends==1);}
{Server s;s.app.wrote=true;s.app.db.ok=false;s.add(0,"writer");s.add(1,"dependent read");s.commit_and_flush();assert(s.c(0).wire->storage=="500"&&s.c(1).wire->storage=="500");assert(s.c(0).close_after&&s.c(1).close_after);}
{Server s;s.add(0,"stale");++s.c(0).gen;s.commit_and_flush();assert(s.sends==0);s.add(1,"new");s.batch_.include(s.c(1).response_epoch,{0,1,1,0});s.commit_and_flush();assert(s.sends==1&&s.responded_==1);}
}
'''.replace('METHODS',methods)
with tempfile.TemporaryDirectory() as d:
 p=Path(d);(p/'test.cpp').write_text(h)
 subprocess.run(['g++','-std=c++20','-O0','-I',str(ROOT),str(p/'test.cpp'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
print('PASS: production commit/flush, cross-connection visibility, rollback isolation, stale generation, epoch dedup')
