#!/usr/bin/env python3
from pathlib import Path
from check_held import run_cases
cases=r'''
int main() {
 { Server s; s.independent_held_=true;
   s.held_bytes(0,0,post("/first")); s.held_bytes(0,1,post("/second"));
   s.clock_step=600000; s.begin(7,true);
   assert((s.executed()==std::vector<std::string>{"/first"}));
   assert(s.scheduler_.held_size()==1 && s.scheduler_.remaining()==7);
   s.clock_step=0; s.begin(7,true); assert(s.executed().back()=="/second"); }
 { Server s; s.independent_held_=true;
   for(unsigned i=0;i<4096;++i) s.scheduler_.hold({99,99,0,0});
   s.held_bytes(0,0,post("/after-stale")); s.begin(3,true);
   assert(s.executed().empty() && s.scheduler_.held_size()==1 && s.scheduler_.remaining()==3);
   s.begin(3,true); assert(s.executed().back()=="/after-stale"); }
 { Server s; s.independent_held_=true;
   s.held_bytes(0,0,post("/stale")); s.c(0,0).gen=2;
   s.held_bytes(0,1,post("/closed")); s.c(0,1).open=false;
   s.held_bytes(0,2,post("/valid")); s.begin(2,true);
   assert((s.executed()==std::vector<std::string>{"/valid"}));
   assert(s.scheduler_.remaining()==2 && s.scheduler_.recovery_remaining()==4095); }

 { Server s; s.scheduler_.fifo(true); s.begin(1, false);
   s.ready_bytes(0,0,get("/old")); s.receive_bytes(1,0,get("/fresh"));
   assert(s.executed().empty()); s.run_ready();
   assert((s.executed()==std::vector<std::string>{"/old"}));
   s.begin(1,false); s.run_ready(); assert(s.executed().back()=="/fresh"); }
 { Server s; s.scheduler_.fifo(true); s.begin(4,false);
   s.ready_bytes(0,0,get("/a")+get("/a2")); s.ready_bytes(1,0,get("/b"));
   s.run_ready(); assert((s.executed()==std::vector<std::string>{"/a","/b","/a2"})); }
 { Server s; s.independent_held_=true; s.scheduler_.fifo(true);
   s.held_bytes(0,0,post("/a")); s.held_bytes(1,0,post("/b"));
   s.begin(0,false); assert(s.executed().empty());
   s.begin(0,true); assert(s.executed().size()==2 && s.scheduler_.remaining()==0); }
}
'''
run_cases(Path(__file__).resolve().parents[1]/'main.cpp',cases,'fifo-')
print('PASS: FIFO fresh-arrival ownership, pipeline round-robin and independent zero-normal-budget recovery')
