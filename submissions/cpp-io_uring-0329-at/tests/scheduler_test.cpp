#include "src/runtime/scheduler.hpp"
#include <cassert>
#include <iostream>

using runtime::Scheduler;
using runtime::RequestRef;
static RequestRef ref(unsigned id, uint64_t ts = 0, unsigned wi = 0) {
  return {wi, id, 7, ts};
}
static unsigned ready(Scheduler& s, uint64_t now) {
  auto r = s.pop_ready(now); assert(r); return r->idx;
}
int main() {
  { // Zero budget cannot dequeue either queue, nor underflow.
    Scheduler s; s.ready(ref(1)); s.hold(ref(2)); s.begin(0);
    assert(!s.consume()); assert(!s.pop_ready(0)); assert(!s.pop_held());
    assert(s.ready_size() == 1 && s.held_size() == 1);
  }
  { // Queue pops do not themselves charge requests: stale refs/partial frames need no charge.
    Scheduler s; s.ready(ref(1)); s.hold(ref(2)); s.begin(2);
    assert(ready(s, 0) == 1 && s.remaining() == 2);
    assert(s.consume() && s.remaining() == 1);
    auto r = s.pop_held(); assert(r && r->idx == 2 && s.remaining() == 1);
    assert(s.consume() && !s.consume() && s.remaining() == 0);
    s.begin(3); assert(s.remaining() == 3 && s.ready_empty());
  }
  { // Ready requests are strict FIFO; newly queued work cannot jump ahead.
    Scheduler s; s.begin(9); s.ready(ref(1, 10)); s.ready(ref(2, 20));
    s.ready(ref(3, 30));
    assert(s.oldest(40) == 30);
    assert(ready(s, 40) == 1); assert(ready(s, 40) == 2); assert(ready(s, 40) == 3);
    assert(!s.pop_ready(40) && s.oldest(40) == 0);
  }
  { // Held writes are globally FIFO across rings and carry generation for caller validation.
    Scheduler s; s.begin(2); s.hold(ref(11, 0, 1)); s.hold(ref(22, 0, 0));
    auto a = s.pop_held(); assert(a && a->idx == 11 && a->wi == 1 && a->gen == 7);
    assert(s.consume()); auto b = s.pop_held(); assert(b && b->idx == 22 && b->wi == 0);
    assert(s.consume()); assert(!s.pop_held());
  }
  { // Budget exhaustion leaves queued work intact for the next pass.
    Scheduler s; s.begin(1); s.ready(ref(1)); s.ready(ref(2));
    assert(ready(s, 1) == 1); assert(s.consume()); assert(!s.pop_ready(1));
    assert(s.ready_size() == 1); s.begin(1); assert(ready(s, 1) == 2);
  }
  std::cout << "scheduler_test: 7 scenarios passed\n";
}
