#!/usr/bin/env python3
"""Exercise production ready/receive/serve and the actual pass's drain order."""
from pathlib import Path
import sys

from check_held import run_cases


READY_CASES = r'''
int main() {
  // New bytes append to the existing queue owner, including a blocked write.
  {
    Server s;
    s.ready_bytes(0, 0, get("/r0")); s.held_bytes(1, 0, post("/h0"));
    s.begin(3, false);
    s.receive_bytes(0, 0, get("/r1")); s.receive_bytes(1, 0, get("/h1"));
    assert(s.executed().empty() && s.scheduler_.remaining() == 3);
    assert(s.scheduler_.ready_size() == 1 && s.scheduler_.held_size() == 1);
    assert(s.c(0, 0).request == runtime::RequestState::Ready);
    assert(s.c(1, 0).request == runtime::RequestState::Held);
    assert(pending(s.c(0, 0)) == get("/r0") + get("/r1"));
    assert(pending(s.c(1, 0)) == post("/h0") + get("/h1"));
    s.run_ready();
    assert((s.executed() == std::vector<std::string>{"/r0", "/r1"}));
    assert(s.scheduler_.remaining() == 1 && s.scheduler_.ready_size() == 0);
    assert(s.scheduler_.held_size() == 1 && s.c(1, 0).request == runtime::RequestState::Held);
  }
  // Zero quota keeps all bytes and one queue entry; each later quota executes one request.
  {
    Server s(1); s.begin(0, false);
    s.receive_bytes(0, 0, get("/first")); s.receive_bytes(0, 0, get("/second"));
    s.run_ready();
    assert(s.executed().empty() && s.scheduler_.ready_size() == 1);
    assert(pending(s.c(0, 0)) == get("/first") + get("/second"));
    s.begin(1, false); s.run_ready();
    assert((s.executed() == std::vector<std::string>{"/first"}));
    assert(s.scheduler_.remaining() == 0 && s.scheduler_.ready_size() == 1);
    assert(s.c(0, 0).request == runtime::RequestState::Ready);
    assert(pending(s.c(0, 0)) == get("/second"));
    s.begin(1, false); s.run_ready();
    assert((s.executed() == std::vector<std::string>{"/first", "/second"}));
    assert(!s.c(0, 0).part && s.c(0, 0).request == runtime::RequestState::Idle);
    assert(s.scheduler_.ready_size() == 0 && s.scheduler_.remaining() == 0);
  }
  // The actual Scheduler alternates aged/fresh requests, then fully prioritizes very old work.
  {
    Server s(1); s.clock = 0;
    s.ready_bytes(0, 0, get("/old0")); s.ready_bytes(0, 1, get("/old1"));
    s.clock = 9000000000ULL;
    s.ready_bytes(0, 2, get("/new0")); s.ready_bytes(0, 3, get("/new1"));
    s.ready_bytes(0, 4, get("/new2"));
    s.begin(4, false); s.run_ready();
    assert((s.executed() == std::vector<std::string>{"/old0", "/new2", "/old1", "/new1"}));
    assert(s.scheduler_.ready_size() == 1 && s.scheduler_.remaining() == 0);
  }
  {
    Server s(1); s.clock = 0;
    s.ready_bytes(0, 0, get("/old0")); s.ready_bytes(0, 1, get("/old1"));
    s.clock = 17000000000ULL; s.ready_bytes(0, 2, get("/new"));
    s.begin(3, false); s.run_ready();
    assert((s.executed() == std::vector<std::string>{"/old0", "/old1", "/new"}));
  }
  // Invalid/stale refs never execute or reset the state of a reused/current slot.
  {
    Server s(1); s.clock = 0;
    s.ready_bytes(0, 0, get("/current")); s.c(0, 0).gen = 2;
    s.scheduler_.ready({0, 0, 2, 0});
    s.ready_bytes(0, 1, get("/idle")); s.c(0, 1).request = runtime::RequestState::Idle;
    s.ready_bytes(0, 2, get("/closed")); s.c(0, 2).open = false;
    s.ready_bytes(0, 3, get("/closing")); s.c(0, 3).closing = true;
    s.ready_bytes(0, 4, post("/held")); s.c(0, 4).request = runtime::RequestState::Held;
    s.scheduler_.hold({0, 4, 1, 0});
    s.scheduler_.ready({99, 0, 1, 0}); s.scheduler_.ready({0, 99, 1, 0});
    s.clock = 17000000000ULL; s.begin(2, false); s.run_ready();
    assert((s.executed() == std::vector<std::string>{"/current"}));
    assert(s.scheduler_.remaining() == 1 && s.scheduler_.ready_size() == 0);
    assert(s.scheduler_.held_size() == 1 && s.c(0, 4).request == runtime::RequestState::Held);
  }
  // Execute the unmodified ready/drain/ready pass block with fresh completions on
  // every ring. Old work receives quota before harvesting; both rings still drain
  // after execution quota reaches zero. The drain endpoint supplies bytes only.
  {
    Server s; s.clock = 0;
    for (uint32_t i = 0; i < 5; ++i) s.ready_bytes(0, i, get("/old" + std::to_string(i)));
    s.clock = 17000000000ULL;
    for (uint32_t pass = 0; pass < 3; ++pass) {
      s.workers_[0]->arrivals.emplace_back(8, get("/fresh0"));
      s.workers_[1]->arrivals.emplace_back(8, get("/fresh1"));
      s.begin(2, false);
      const size_t before_events = s.events.size();
      s.transport_pass();
      assert(s.events.at(before_events) == "execute");
      assert(s.last_cqes == 2 && s.scheduler_.remaining() == 0);
      assert(s.drained.size() == (pass + 1) * 2);
      assert(s.drained[pass * 2] == 0 && s.drained[pass * 2 + 1] == 1);
      assert(s.drain_budget_left[pass * 2] == 0 && s.drain_budget_left[pass * 2 + 1] == 0);
      assert(s.c(0, 8).request == runtime::RequestState::Ready);
      assert(s.c(1, 8).request == runtime::RequestState::Ready);
    }
    assert(s.executed().size() == 6);
    for (uint32_t i = 0; i < 5; ++i) assert(s.executed()[i] == "/old" + std::to_string(i));
    // A completely empty execution budget still runs both transport harvests.
    s.begin(0, false); s.transport_pass();
    assert(s.drained.size() == 8 && s.executed().size() == 6);
  }
}
'''

if __name__ == '__main__':
    source = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[1] / 'main.cpp'
    run_cases(source, READY_CASES, 'ready-priority-')
    print('PASS: production ready/receive/serve ownership, aging, generation, pipeline quota and all-ring drain order')
