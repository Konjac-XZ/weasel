#pragma once

#include <WeaselAsyncApi.h>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <utility>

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
    refreshes_.erase(session);
  }

  void Advance(RimeSessionId session) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = tickets_.find(session);
    if (it != tickets_.end())
      it->second = ++generation_;
    refreshes_.erase(session);
  }

  void Remove(RimeSessionId session) {
    std::lock_guard<std::mutex> lock(mutex_);
    tickets_.erase(session);
    refreshes_.erase(session);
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
    if (!wakeup_ || !Current(ticket) || !apply || !dispose ||
        completions_.size() >= 256)
      return false;
    completions_.push_back({ticket, apply, dispose, result});
    if (!wakeup_()) {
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
    if (refreshes_.emplace(session, it->second).second && !wakeup_())
      refreshes_.erase(session);
  }

  // Called without a notification/queue lock, under the server's API lock.
  // find_session must succeed before invoking any plugin callback.
  template <typename IsLive, typename RefreshUI>
  void Dispatch(IsLive is_live, RefreshUI refresh_ui) {
    RefreshSuppressionScope suppress_refresh;
    std::deque<Completion> completions;
    std::map<RimeSessionId, uint64_t> refreshes;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (dispatching_ || !wakeup_)
        return;
      dispatching_ = true;
      completions.swap(completions_);
      refreshes.swap(refreshes_);
    }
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
    std::lock_guard<std::mutex> lock(mutex_);
    dispatching_ = false;
  }

  void Stop() {
    std::deque<Completion> completions;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      wakeup_ = {};
      tickets_.clear();
      refreshes_.clear();
      completions.swap(completions_);
    }
    // Dispose before librime unloads plugin code. No user code under mutex_.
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
  std::deque<Completion> completions_;
  bool dispatching_ = false;
};

}  // namespace weasel
