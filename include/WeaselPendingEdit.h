#pragma once

#include <memory>
#include <utility>

namespace weasel {

enum class AsyncRefreshAction { Ignore, Defer, Request };

// A pending key may not have established Rime/TSF composing state yet. Keep
// that wakeup until the key response is consumed. Local TSF composition is
// deliberately not an input: non-inline hosts may terminate an empty one.
inline AsyncRefreshAction PlanAsyncRefresh(bool current_target,
                                           bool edit_in_progress,
                                           bool rime_composing) {
  if (!current_target)
    return AsyncRefreshAction::Ignore;
  if (edit_in_progress)
    return AsyncRefreshAction::Defer;
  return rime_composing ? AsyncRefreshAction::Request
                        : AsyncRefreshAction::Ignore;
}

// Used only on a TSF apartment thread. Each focused context gets its own state.
struct PendingEditState {
  unsigned int count = 0;
};

class PendingEditGuard {
 public:
  explicit PendingEditGuard(std::shared_ptr<PendingEditState> state)
      : state_(std::move(state)) {
    ++state_->count;
  }
  PendingEditGuard(const PendingEditGuard&) = delete;
  PendingEditGuard& operator=(const PendingEditGuard&) = delete;
  ~PendingEditGuard() { Complete(); }

  void Complete() {
    if (pending_) {
      --state_->count;
      pending_ = false;
    }
  }
  const std::shared_ptr<PendingEditState>& state() const { return state_; }

 private:
  std::shared_ptr<PendingEditState> state_;
  bool pending_ = true;
};

}  // namespace weasel
