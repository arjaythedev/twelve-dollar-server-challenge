#pragma once

#include <cstdint>
#include <deque>
#include <optional>

namespace runtime {

struct RequestRef {
  uint32_t wi;
  uint32_t idx;
  uint16_t gen;
  uint64_t ts = 0;
};

enum class RequestState : uint8_t { Idle, Ready, Held };

// One execution budget for socket arrivals, deferred requests and held writes.
// Transport completion processing never replenishes this budget.
class Scheduler {
 public:
  void begin(uint32_t limit) { left_ = limit; old_turn_ = 0; }
  uint32_t remaining() const { return left_; }
  bool consume() { if (!left_) return false; --left_; return true; }
  bool ready_empty() const { return ready_.empty(); }
  size_t ready_size() const { return ready_.size(); }
  size_t held_size() const { return held_.size(); }
  uint64_t oldest(uint64_t now) const { return ready_.empty() ? 0 : now - ready_.back().ts; }
  void ready(RequestRef ref) { ready_.push_front(ref); }
  void hold(RequestRef ref) { held_.push_back(ref); }
  std::optional<RequestRef> pop_ready(uint64_t now) {
    if (!left_ || ready_.empty()) return {};
    const uint64_t age = now - ready_.back().ts;
    const bool old = age >= 2 * kAge || (age >= kAge && ((old_turn_++ & 1u) == 0));
    RequestRef ref = old ? ready_.back() : ready_.front();
    if (old) ready_.pop_back(); else ready_.pop_front();
    return ref;
  }
  std::optional<RequestRef> pop_held() {
    if (!left_ || held_.empty()) return {};
    RequestRef ref = held_.front(); held_.pop_front(); return ref;
  }
 private:
  static constexpr uint64_t kAge = 8000000000ULL;
  uint32_t left_ = 0, old_turn_ = 0;
  std::deque<RequestRef> ready_, held_;
};

}  // namespace runtime
