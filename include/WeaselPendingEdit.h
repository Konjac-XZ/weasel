#pragma once

#include <WeaselTrace.h>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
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

// Each focused TSF context has its own apartment-local queue. A second pipe
// transaction (including a caret update) overwrites the first reply. Keep
// the exact wire data until TSF grants a write cookie for that context.
class KeyEditQueue {
 public:
  using Id = uint64_t;
  Id revision() const { return serial_; }

  Id Append(const wchar_t* data, size_t length) {
    entries_.push_back({++serial_, std::wstring(data, length),
                        trace::CurrentId(), {}});
    auto& entry = entries_.back();
    entry.wait.Start("tsf.edit_wait", entry.correlation);
    return serial_;
  }
  void Cancel(Id id) {
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
      if (it->id == id) {
        trace::Span cancelled("tsf.edit_cancel", it->correlation);
        entries_.erase(it);
        return;
      }
    }
  }
  void Clear() {
    for (auto& entry : entries_) {
      trace::Span cancelled("tsf.edit_cancel", entry.correlation);
      entry.wait.End();
    }
    entries_.clear();
  }
  bool Pending() const { return applying_ || !entries_.empty(); }

  // A synchronous B grant can overtake an asynchronous A grant. Apply A
  // before B using B's same-context write cookie. A's late grant is a no-op.
  void Grant(Id id) {
    if (id <= granted_)
      return;
    // The *first usable* cookie ends the wait, even if it is a later
    // edit's cookie. The original callback can arrive much later.
    for (auto& entry : entries_) {
      if (entry.id > id)
        break;
      if (entry.id > granted_)
        entry.wait.End();
    }
    granted_ = id;
  }
  template <typename Apply>
  void Drain(Apply apply) {
    if (applying_)
      return;  // A nested grant extended the current drain.
    applying_ = true;
    while (!entries_.empty() && entries_.front().id <= granted_) {
      trace::Span applying("tsf.apply", entries_.front().correlation);
      auto reply = std::move(entries_.front().response);
      entries_.pop_front();
      apply(reply);
    }
    applying_ = false;
  }

 private:
  struct Entry {
    Id id;
    std::wstring response;
    uint64_t correlation;
    trace::Pending wait;
  };
  std::deque<Entry> entries_;
  Id serial_ = 0, granted_ = 0;
  bool applying_ = false;
};

// The timer is for failed/cancelled async lock requests only. Normal edits
// resume a deferred pull on completion, including cancellation by the host.
struct PendingEditState {
  // At most one refresh request is outstanding per context generation.
  trace::Pending refresh_wait;
  unsigned int count = 0;
  bool refreshing = false;
  bool resume_posted = false;
  uint32_t deferred = 0;
  uint32_t retry = 0;
  unsigned int failures = 0;

  void NewNotification() { deferred = retry = failures = 0; }
  bool ShouldResume(bool keys_pending) const {
    return deferred && !keys_pending && !count && !refreshing && !resume_posted;
  }
  unsigned int RetryDelay(uint32_t session) {
    if (failures >= 3)
      return 0;
    retry = session;
    return 10u << failures++;
  }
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

  bool Complete() {
    if (!pending_)
      return false;
    --state_->count;
    pending_ = false;
    return true;
  }
  const std::shared_ptr<PendingEditState>& state() const { return state_; }

 private:
  std::shared_ptr<PendingEditState> state_;
  bool pending_ = true;
};

}  // namespace weasel
