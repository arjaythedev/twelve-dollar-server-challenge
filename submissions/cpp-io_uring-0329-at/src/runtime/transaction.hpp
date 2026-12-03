#pragma once

#include <cstdint>
#include <vector>

namespace runtime {

// Generic response ownership and write-admission epoch. Ref is opaque to this type.
template <class Ref>
class ResponseBatch {
 public:
  explicit ResponseBatch(uint64_t window_ns = 20'000'000) : window_ns_(window_ns) {}

  void window(uint64_t ns) noexcept { window_ns_ = ns; }
  [[nodiscard]] uint64_t epoch() const noexcept { return epoch_; }
  [[nodiscard]] uint64_t last_commit_ns() const noexcept { return last_commit_ns_; }
  [[nodiscard]] std::size_t size() const noexcept { return refs_.size(); }
  [[nodiscard]] bool empty() const noexcept { return refs_.empty(); }

  // Register at most once in the current epoch. The caller stores token per Ref;
  // release() advances epoch, making all prior tokens stale.
  bool include(uint64_t& token, const Ref& ref) {
    if (token == epoch_) return false;
    token = epoch_;
    refs_.push_back(ref);
    return true;
  }

  // Write admission: a dirty pass opens immediately on first use, then at most
  // once per window. Pure reads and checkpoint boundaries are always actionable.
  [[nodiscard]] bool due(uint64_t now_ns, bool dirty, bool boundary) const noexcept {
    if (boundary || !dirty) return true;
    return last_commit_ns_ == 0 || now_ns - last_commit_ns_ >= window_ns_;
  }

  // Record a successful/attempted commit only when the pass changed the DB.
  void committed(uint64_t now_ns) noexcept {
    last_commit_ns_ = now_ns;
  }

  template <class Fn>
  void release(Fn&& fn) {
    for (const Ref& ref : refs_) fn(ref);
    refs_.clear();
    ++epoch_;
  }

 private:
  std::vector<Ref> refs_;
  uint64_t epoch_ = 1;
  uint64_t last_commit_ns_ = 0;
  uint64_t window_ns_;
};

}  // namespace runtime
