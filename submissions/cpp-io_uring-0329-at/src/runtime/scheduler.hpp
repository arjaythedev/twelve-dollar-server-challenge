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

// Normal-budget execution is shared by socket arrivals, deferred requests and
// held writes; transport processing never replenishes it. Recovered held writes
// draw on a separate recovery budget and leave the normal pass untouched.
class Scheduler {
 public:
  void begin_recovery(uint32_t limit) { recovery_left_ = limit; }
  uint32_t recovery_remaining() const { return recovery_left_; }
  bool consume_recovery() { if (!recovery_left_) return false; --recovery_left_; return true; }
  void begin(uint32_t limit) { left_ = limit; }
  uint32_t remaining() const { return left_; }
  bool consume() { if (!left_) return false; --left_; return true; }
  bool ready_empty() const { return ready_.empty(); }
  size_t ready_size() const { return ready_.size(); }
  size_t held_size() const { return held_.size(); }
  uint64_t oldest(uint64_t now) const { return ready_.empty() ? 0 : now - ready_.back().ts; }
  void ready(RequestRef ref) { ready_.push_front(ref); }
  void hold(RequestRef ref) { held_.push_back(ref); }
  std::optional<RequestRef> pop_ready(uint64_t /*now*/) {
    if (!left_ || ready_.empty()) return {};
    RequestRef ref = ready_.back();
    ready_.pop_back();
    return ref;
  }
  std::optional<RequestRef> pop_held(bool recovery = false) {
    if (!(recovery ? recovery_left_ : left_) || held_.empty()) return {};
    RequestRef ref = held_.front(); held_.pop_front(); return ref;
  }
 private:
  uint32_t left_ = 0, recovery_left_ = 0;
  std::deque<RequestRef> ready_, held_;
};

}  // namespace runtime
