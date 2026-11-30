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
  { // FIFO is round-robin by request: requeued pipelines go behind older work.
    Scheduler s; s.fifo(true); s.begin(3);
    s.ready(ref(1, 0)); s.ready(ref(2, 1));
    assert(ready(s, 2) == 1); s.ready(ref(1, 2));
    assert(ready(s, 2) == 2); assert(ready(s, 2) == 1);
    s.begin_recovery(4096);
    assert(s.consume_recovery()); assert(s.remaining() == 3);
    assert(s.recovery_remaining() == 4095);
  }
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
  { // Before ageing, newest ready connection runs first; identity is preserved.
    Scheduler s; s.begin(9); s.ready(ref(1, 10)); s.ready(ref(2, 20));
    assert(s.oldest(30) == 20); assert(ready(s, 30) == 2); assert(ready(s, 30) == 1);
    assert(!s.pop_ready(30) && s.oldest(30) == 0);
  }
  { // Old/new alternation survives separate draining calls during the SAME pass.
    Scheduler s; s.begin(8);
    s.ready(ref(1, 0)); s.ready(ref(2, 1)); s.ready(ref(3, 2)); s.ready(ref(4, 3));
    const uint64_t now = 8000000010ULL;
    assert(ready(s, now) == 1); assert(ready(s, now) == 4);
    assert(ready(s, now) == 2); assert(ready(s, now) == 3);
  }
  { // At twice the age threshold, oldest requests take all service opportunities.
    Scheduler s; s.begin(8);
    s.ready(ref(1, 0)); s.ready(ref(2, 1)); s.ready(ref(3, 2));
    assert(ready(s, 16000000002ULL) == 1);
    assert(ready(s, 16000000002ULL) == 2);
    assert(ready(s, 16000000002ULL) == 3);
  }
  { // Held writes are globally FIFO across rings and carry generation for caller validation.
    Scheduler s; s.begin(2); s.hold(ref(11, 0, 1)); s.hold(ref(22, 0, 0));
    auto a = s.pop_held(); assert(a && a->idx == 11 && a->wi == 1 && a->gen == 7);
    assert(s.consume()); auto b = s.pop_held(); assert(b && b->idx == 22 && b->wi == 0);
    assert(s.consume()); assert(!s.pop_held());
  }
  { // Budget exhaustion leaves queued work intact for the next pass.
    Scheduler s; s.begin(1); s.ready(ref(1)); s.ready(ref(2));
    assert(ready(s, 1) == 2); assert(s.consume()); assert(!s.pop_ready(1));
    assert(s.ready_size() == 1); s.begin(1); assert(ready(s, 1) == 1);
  }
  std::cout << "scheduler_test: 7 scenarios passed\n";
}
