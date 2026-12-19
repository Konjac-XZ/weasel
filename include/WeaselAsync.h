#pragma once

#include <WeaselAsyncApi.h>
#include <algorithm>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <utility>
#include <vector>

namespace weasel {

inline thread_local RimeSessionId async_engine_session = 0;
inline thread_local bool async_refresh_in_progress = false;

struct RefreshSuppressionScope {
  RefreshSuppressionScope() : previous(async_refresh_in_progress) {
    async_refresh_in_progress = true;
  }
  ~RefreshSuppressionScope() { async_refresh_in_progress = previous; }
  bool previous;
};

struct EngineSessionScope {
  explicit EngineSessionScope(RimeSessionId session)
      : previous(async_engine_session) {
    async_engine_session = session;
  }
  ~EngineSessionScope() { async_engine_session = previous; }
  RimeSessionId previous;
};

// Completion handoff only: plugins own their workers and immutable results.
// Session mutation and Dispatch/Stop require serialized engine access. The
// notification path, Capture and Post never access librime or UI objects.
class AsyncUI {
 public:
  using Wakeup = std::function<bool()>;
  using Ticket = std::pair<RimeSessionId, uint64_t>;

  static AsyncUI& instance() {
    static AsyncUI queue;
    return queue;
  }

  void Start(Wakeup wakeup) {
    std::lock_guard<std::mutex> lock(mutex_);
    wakeup_ = std::move(wakeup);
  }

  void Track(RimeSessionId session) {
    std::lock_guard<std::mutex> lock(mutex_);
    tickets_[session] = ++generation_;
    Invalidate(session);
  }

  void Advance(RimeSessionId session) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = tickets_.find(session);
    if (it != tickets_.end())
      it->second = ++generation_;
    Invalidate(session);
  }

  void Remove(RimeSessionId session) {
    std::lock_guard<std::mutex> lock(mutex_);
    tickets_.erase(session);
    Invalidate(session);
  }

  uint64_t Capture(RimeSessionId session) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = tickets_.find(session);
    return wakeup_ && it != tickets_.end() ? it->second : 0;
  }

  bool Post(Ticket ticket,
            WeaselAsyncApply apply,
            WeaselAsyncDispose dispose,
            void* result) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!wakeup_ || !Current(ticket) || !apply || !dispose)
      return false;
    if (completions_.size() == kCapacity && !ReclaimStale()) {
      Wake();  // A previous timer and its fallback signal may both have failed.
      return false;
    }
    completions_.push_back({ticket, apply, dispose, result});
    if (!Wake()) {
      completions_.pop_back();
      return false;
    }
    return true;
  }

  void Refresh(RimeSessionId session) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = tickets_.find(session);
    if (!wakeup_ || async_refresh_in_progress || it == tickets_.end())
      return;
    // Coalesce notifications; payloads are intentionally opaque, as in
    // Squirrel.
    const bool inserted = refreshes_.emplace(session, it->second).second;
    if (!Wake() && inserted)
      refreshes_.erase(session);
  }

  // The window consumed the signal while the API lock was busy and could not
  // arm its retry timer. A failed repost must leave the next producer free to
  // signal the still-owned batch, even if it just repeats a refresh.
  bool RetryWakeup() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!wake_pending_ || !wakeup_)
      return true;
    wake_pending_ = false;
    return Wake();
  }

  // Called without a notification/queue lock, under the server's API lock.
  // find_session must succeed before invoking any plugin callback.
  template <typename IsLive, typename RefreshUI>
  void Dispatch(IsLive is_live, RefreshUI refresh_ui) {
    RefreshSuppressionScope suppress_refresh;
    std::unique_lock<std::mutex> lock(mutex_);
    if (!wakeup_)
      return;
    if (dispatching_) {
      // A nested message loop already consumed the next wakeup.
      redispatch_ = true;
      return;
    }
    dispatching_ = true;
    do {
      std::vector<Completion> completions, retired;
      std::map<RimeSessionId, uint64_t> refreshes;
      redispatch_ = wake_pending_ = may_have_stale_ = false;
      completions.swap(completions_);
      retired.swap(retired_);
      refreshes.swap(refreshes_);
      lock.unlock();
      for (auto& completion : retired)
        completion.dispose(completion.result);
      std::set<RimeSessionId> updated;
      for (auto& completion : completions) {
        EngineSessionScope scope(completion.ticket.first);
        if (IsCurrent(completion.ticket) && is_live(completion.ticket.first) &&
            completion.apply(completion.ticket.first, completion.result))
          updated.insert(completion.ticket.first);
        completion.dispose(completion.result);
      }
      for (auto& ticket : refreshes) {
        if (IsCurrent(ticket) && is_live(ticket.first))
          updated.insert(ticket.first);
      }
      for (auto session : updated)
        refresh_ui(session);
      lock.lock();
    } while (redispatch_ && wakeup_);
    dispatching_ = false;
  }

  void Stop() {
    std::vector<Completion> completions, retired;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      wakeup_ = {};
      redispatch_ = wake_pending_ = may_have_stale_ = false;
      tickets_.clear();
      refreshes_.clear();
      completions.swap(completions_);
      retired.swap(retired_);
    }
    // Dispose before librime unloads plugin code. No user code under mutex_.
    for (auto& completion : retired)
      completion.dispose(completion.result);
    for (auto& completion : completions)
      completion.dispose(completion.result);
  }

 private:
  struct Completion {
    Ticket ticket;
    WeaselAsyncApply apply;
    WeaselAsyncDispose dispose;
    void* result;
  };
  static constexpr size_t kCapacity = 256;
  // The queue lock covers both publication and the transition to "signalled".
  // Dispatch clears the flag with the swap, before running any callbacks.
  bool Wake() {
    if (!wake_pending_)
      wake_pending_ = wakeup_();
    return wake_pending_;
  }
  void Invalidate(RimeSessionId session) {
    refreshes_.erase(session);
    may_have_stale_ = !completions_.empty();
  }
  // Workers and librime notification callbacks may hold unrelated locks.
  // Keep disposal in Dispatch/Stop, even when a stale batch fills the queue.
  bool ReclaimStale() {
    if (!may_have_stale_ || retired_.size() == kCapacity)
      return false;
    may_have_stale_ = false;
    auto end = std::remove_if(
        completions_.begin(), completions_.end(), [this](const Completion& c) {
          if (retired_.size() == kCapacity || Current(c.ticket))
            return false;
          retired_.push_back(c);
          return true;
        });
    completions_.erase(end, completions_.end());
    return completions_.size() < kCapacity;
  }
  bool Current(Ticket ticket) const {
    auto it = tickets_.find(ticket.first);
    return ticket.second && it != tickets_.end() && it->second == ticket.second;
  }
  bool IsCurrent(Ticket ticket) {
    std::lock_guard<std::mutex> lock(mutex_);
    return Current(ticket);
  }
  std::mutex mutex_;
  Wakeup wakeup_;
  uint64_t generation_ =
      0;  // Never reset: librime session addresses are reused.
  std::map<RimeSessionId, uint64_t> tickets_;
  std::map<RimeSessionId, uint64_t> refreshes_;
  std::vector<Completion> completions_, retired_;
  bool wake_pending_ = false;
  bool may_have_stale_ = false;
  bool dispatching_ = false;
  bool redispatch_ = false;
};

}  // namespace weasel
