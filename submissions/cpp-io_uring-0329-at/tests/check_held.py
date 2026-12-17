#!/usr/bin/env python3
"""Run production scheduling methods with real Scheduler/Connection/HTTP parsing.

Only the application handler and transport are doubles. No database or server is
started. check_ready_priority imports this harness so both scripts use the same
production methods and queue ownership model.
"""
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def extract(src, signature):
    start = src.index(signature)
    opening = src.index('{', start)
    depth, end = 1, opening + 1
    while depth:
        depth += (src[end] == '{') - (src[end] == '}')
        end += 1
    return src[start:end]


def harness(src_path):
    src_path = Path(src_path).resolve()
    src = src_path.read_text(encoding='utf-8')
    signatures = (
        'void retry_held()',
        'void queue_ready(',
        'void defer(',
        'void receive(',
        'void run_ready()',
        'void serve(',
        'static bool is_write(',
        'app::ByteBuf& out_of(',
    )
    methods = '\n'.join(extract(src, sig) for sig in signatures)
    # Keep the whole production block, including its loop condition. A conditional
    # drain or an extra budget guard must affect these regressions too.
    run = extract(src, '[[noreturn]] void run()')
    start = run.index('      last_cqes = 0;')
    end = run.index('      const uint64_t p2', start)
    transport = run[start:end]
    gate = next(line.strip() for line in run.splitlines()
                if line.strip() == 'if (writes_ok_) retry_held();')
    drain_budget = re.search(r'constexpr size_t kDrainBudget\s*=\s*\d+;', src).group()
    code = r'''
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "http.hpp"
#include "net/connection.hpp"
#include "runtime/scheduler.hpp"

DRAIN_BUDGET
namespace app {
void error(ByteBuf& out, int, const char*) { buf_append(out, "error"); }
}
struct FakeApp {
  std::vector<std::string> executed;
  void handle(const app::http::Request& req, app::ByteBuf& out, bool writes_ok) {
    if (req.method_len == 4 && std::memcmp(req.method, "POST", 4) == 0) assert(writes_ok);
    executed.emplace_back(reinterpret_cast<const char*>(req.path), req.path_len);
    app::buf_append(out, "ok");
  }
};
struct Worker {
  std::vector<net::Connection> slots = std::vector<net::Connection>(16);
  std::vector<std::pair<uint32_t, std::string>> arrivals;
  auto& table() { return slots; }
};
struct Server {
  runtime::Scheduler scheduler_;
  std::vector<std::unique_ptr<Worker>> workers_;
  FakeApp fake_app;
  FakeApp* app_ = &fake_app;
  app::Pool pool_;
  bool independent_held_ = false;
  bool writes_ok_ = true;
  mutable uint64_t clock = 100;
  uint64_t clock_step = 0;
  size_t last_cqes = 0;
  std::vector<uint32_t> drained;
  std::vector<uint32_t> drain_budget_left;
  std::vector<std::string> events;
  explicit Server(uint32_t count = 2) {
    for (uint32_t wi = 0; wi < count; ++wi) {
      workers_.push_back(std::make_unique<Worker>());
      for (auto& c : workers_.back()->slots) { c.gen = 1; c.open = true; }
    }
  }
  ~Server() {
    for (auto& w : workers_) for (auto& c : w->slots) {
      app::give_buf(pool_, c.staged); app::give_buf(pool_, c.out); app::give_buf(pool_, c.wire);
    }
    while (!pool_.empty()) { auto* b = app::take_buf(pool_); app::buf_release(*b); delete b; }
  }
  uint64_t now_ns() const { auto result = clock; clock += clock_step; return result; }
  void mark(Worker&, uint32_t) {
    events.emplace_back("execute");
  }
  METHODS
  void begin(uint32_t budget, bool writes = true) {
    scheduler_.begin(budget);
    writes_ok_ = writes;
    HELD_GATE
  }
  size_t drain(Worker& w, uint32_t wi, size_t budget) {
    assert(budget == kDrainBudget);
    events.emplace_back("drain");
    drained.push_back(wi);
    drain_budget_left.push_back(scheduler_.remaining());
    auto arrivals = std::move(w.arrivals);
    w.arrivals.clear();
    for (const auto& [idx, bytes] : arrivals)
      receive(w, wi, idx, reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
    return arrivals.size();
  }
  void transport_pass() { TRANSPORT }
  net::Connection& c(uint32_t wi, uint32_t idx) { return workers_.at(wi)->slots.at(idx); }
  void receive_bytes(uint32_t wi, uint32_t idx, const std::string& bytes) {
    receive(*workers_[wi], wi, idx, reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
  }
  void ready_bytes(uint32_t wi, uint32_t idx, const std::string& bytes) {
    defer(wi, idx, c(wi, idx), reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
  }
  void held_bytes(uint32_t wi, uint32_t idx, const std::string& bytes) {
    auto& slot = c(wi, idx);
    slot.part = std::make_unique<std::vector<uint8_t>>(bytes.begin(), bytes.end());
    slot.request = runtime::RequestState::Held;
    scheduler_.hold({wi, idx, slot.gen, clock});
  }
  const auto& executed() const { return fake_app.executed; }
};
std::string get(const std::string& path) { return "GET " + path + " HTTP/1.1\r\nHost: test\r\n\r\n"; }
std::string post(const std::string& path) {
  return "POST " + path + " HTTP/1.1\r\nHost: test\r\nContent-Length: 0\r\n\r\n";
}
std::string pending(const net::Connection& c) {
  return c.part ? std::string(c.part->begin(), c.part->end()) : std::string();
}
'''
    code = code.replace('DRAIN_BUDGET', drain_budget).replace('METHODS', methods)
    return code.replace('HELD_GATE', gate).replace('TRANSPORT', transport), src_path.parent


def run_cases(src_path, cases, prefix):
    code, base = harness(src_path)
    with tempfile.TemporaryDirectory(prefix=prefix) as tmp:
        p = Path(tmp)
        (p / 'test.cpp').write_text(code + '\n' + cases, encoding='utf-8')
        subprocess.run(['g++', '-std=c++23', '-Wall', '-Wextra', '-Werror',
                        '-I', str(base / 'src'), str(p / 'test.cpp'),
                        str(base / 'src/http.cpp'), '-o', str(p / 'test')], check=True)
        subprocess.run([str(p / 'test')], check=True, timeout=10)


HELD_CASES = r'''
int main() {
  { // Independent recovery preserves ordinary quota, and pipelines rejoin Ready.
    Server s; s.independent_held_ = true; s.scheduler_.fifo(true);
    s.held_bytes(0, 0, post("/h0") + get("/pipeline"));
    s.held_bytes(1, 0, post("/h1"));
    s.ready_bytes(0, 1, get("/ordinary"));
    s.begin(1);
    assert((s.executed() == std::vector<std::string>{"/h0", "/h1"}));
    assert(s.scheduler_.remaining() == 1 && s.scheduler_.held_size() == 0);
    s.run_ready();
    assert(s.executed().back() == "/ordinary" && s.scheduler_.ready_size() == 1);
    s.begin(1); s.run_ready(); assert(s.executed().back() == "/pipeline");
  }
  // FIFO spans workers; recovery leaves exactly floor(budget/2) for ready work.
  {
    Server s;
    s.held_bytes(0, 0, post("/h0")); s.held_bytes(1, 0, post("/h1"));
    s.held_bytes(0, 1, post("/h2")); s.held_bytes(1, 1, post("/h3"));
    s.ready_bytes(0, 2, get("/ready"));
    s.begin(4);
    assert((s.executed() == std::vector<std::string>{"/h0", "/h1"}));
    assert(s.scheduler_.remaining() == 2 && s.scheduler_.held_size() == 2);
    assert(s.scheduler_.ready_size() == 1 && s.c(0, 1).request == runtime::RequestState::Held);
    s.run_ready();
    assert(s.executed().back() == "/ready" && s.scheduler_.remaining() == 1);
    // No ordinary ready work: the remaining held FIFO may use the entire next pass.
    s.begin(2);
    assert((s.executed() == std::vector<std::string>{"/h0", "/h1", "/ready", "/h2", "/h3"}));
    assert(s.scheduler_.remaining() == 0 && s.scheduler_.held_size() == 0);
  }
  {
    Server s;
    for (uint32_t i = 0; i < 5; ++i) s.held_bytes(0, i, post("/odd" + std::to_string(i)));
    s.ready_bytes(1, 0, get("/ready")); s.begin(5);
    assert(s.executed().size() == 3 && s.scheduler_.remaining() == 2);
    assert(s.scheduler_.held_size() == 2 && s.scheduler_.ready_size() == 1);
  }
  // Invalid worker/slot, old generations, non-Held state and closed sockets do not execute.
  {
    Server s;
    s.scheduler_.hold({99, 0, 1, 0}); s.scheduler_.hold({0, 99, 1, 0});
    s.held_bytes(0, 0, post("/reused"));
    s.c(0, 0).gen = 2;
    s.scheduler_.hold({0, 0, 2, 0}); // only this generation may run
    s.held_bytes(0, 1, post("/idle")); s.c(0, 1).request = runtime::RequestState::Idle;
    s.held_bytes(0, 2, post("/closed")); s.c(0, 2).open = false;
    s.held_bytes(0, 3, post("/closing")); s.c(0, 3).closing = true;
    s.held_bytes(1, 0, post("/valid"));
    s.begin(3);
    assert((s.executed() == std::vector<std::string>{"/reused", "/valid"}));
    assert(s.scheduler_.remaining() == 1 && s.scheduler_.held_size() == 0);
    assert(s.c(0, 0).request == runtime::RequestState::Idle);
  }
  // Zero budget cannot pop a held entry or execute newly received bytes.
  {
    Server s; s.held_bytes(0, 0, post("/held")); s.begin(0);
    assert(s.executed().empty() && s.scheduler_.held_size() == 1);
    assert(!s.scheduler_.pop_held() && s.c(0, 0).request == runtime::RequestState::Held);
    s.receive_bytes(1, 0, post("/zero"));
    assert(s.c(1, 0).request == runtime::RequestState::Ready);
    assert(s.scheduler_.ready_size() == 1 && s.executed().empty());
    // Call actual serve directly to cover its own zero-budget branch as well.
    const auto bytes = post("/direct");
    s.serve(*s.workers_[1], 1, 1, reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
    assert(s.c(1, 1).request == runtime::RequestState::Ready && s.executed().empty());
  }
  // Actual serve must enforce the write gate; receive must retain Held ownership.
  {
    Server s; s.begin(3, false); s.receive_bytes(0, 0, post("/write"));
    assert(s.executed().empty() && s.c(0, 0).request == runtime::RequestState::Held);
    assert(s.scheduler_.held_size() == 1 && s.scheduler_.remaining() == 3);
    s.receive_bytes(0, 0, get("/after-write"));
    assert(pending(s.c(0, 0)) == post("/write") + get("/after-write"));
    s.receive_bytes(1, 0, get("/read"));
    assert((s.executed() == std::vector<std::string>{"/read"}));
    s.begin(3, false); s.run_ready();
    assert(s.scheduler_.held_size() == 1 && s.executed().size() == 1);
    s.begin(1, true);
    assert(s.executed().back() == "/write" && s.scheduler_.remaining() == 0);
    assert(s.scheduler_.held_size() == 0 && s.c(0, 0).request == runtime::RequestState::Ready);
    s.begin(1, false); s.run_ready();
    assert((s.executed() == std::vector<std::string>{"/read", "/write", "/after-write"}));
  }
}
'''

if __name__ == '__main__':
    source = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[1] / 'main.cpp'
    run_cases(source, HELD_CASES, 'held-scheduler-')
    print('PASS: production held FIFO/generation/state, half-quota, zero-budget and write-gate regressions')
