#pragma once
#include <windows.h>
#include <stdint.h>
#include <atomic>
#include <cstring>
#include <utility>

// Single fixed layout for Win32 and x64. Only the observer creates the
// mapping. Writers neither take a lock nor wait for the consumer.
namespace weasel { namespace trace {
#ifdef WEASEL_TRACE_TEST
constexpr wchar_t mapping[] = L"Local\\WeaselTiming.Test.v1";
#else
constexpr wchar_t mapping[] = L"Local\\WeaselTiming.v1";
#endif
constexpr LONG capacity = 16384;
struct alignas(8) Event {
  LONG64 id, parent, start, end;
  DWORD pid, tid, session, peer;
  char stage[28];
  DWORD depth;
};
struct alignas(8) Slot {
  // Negative = being published, positive = stable. Active slots with
  // end == 0 must not be reused even if the ring has wrapped.
  volatile LONG64 ticket;
  Event event;
};
struct alignas(8) Ring {
  volatile LONG64 next, ids, dropped, heartbeat;
  Slot slots[capacity];
};
static_assert(sizeof(Event)==80 && sizeof(Slot)==88, "trace ABI");
struct PreserveError {
  DWORD saved = GetLastError();
  ~PreserveError() noexcept { SetLastError(saved); }
};
inline LONG64 Now() noexcept {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return t.QuadPart;
}
inline LONG64 Read(volatile LONG64* p) noexcept {
  return InterlockedCompareExchange64(p,0,0);
}
struct View {
  Ring* ring = nullptr;
  ULONGLONG retry = 0;
  ~View() { if (ring) UnmapViewOfFile(ring); }
  Ring* get() noexcept {
    const auto ms = GetTickCount64();
    if (!ring && ms >= retry) {
      retry = ms+1000;
      HANDLE h = OpenFileMappingW(FILE_MAP_WRITE,FALSE,mapping);
      if (h) {
        ring = static_cast<Ring*>(MapViewOfFile(h,FILE_MAP_WRITE,0,0,sizeof(Ring)));
        CloseHandle(h);
      }
    }
    if (!ring) return nullptr;
    auto stamp = Read(&ring->heartbeat);
    return stamp && GetTickCount64()-stamp < 2000 ? ring : nullptr;
  }
};
// Process-wide mapping lifetime. Pending edits may outlive a thread.
inline Ring* Active() noexcept {
  static View view;
  static volatile LONG busy = 0;
  static std::atomic<Ring*> published{nullptr};
  if (auto* p = published.load(std::memory_order_acquire)) {
    auto stamp = Read(&p->heartbeat);
    return stamp && GetTickCount64()-stamp < 2000 ? p : nullptr;
  }
  if (InterlockedCompareExchange(&busy,1,0)) return nullptr;
  auto* p = view.get();
  if (p) published.store(p,std::memory_order_release);
  InterlockedExchange(&busy,0);
  return p;
}
struct Context { LONG64 id; DWORD session, peer, depth; };
inline Context& Current() noexcept { static thread_local Context ctx{}; return ctx; }
inline uint64_t CurrentId() noexcept { return Current().id; }
class PeerScope {
  DWORD prev;
 public:
  explicit PeerScope(DWORD pid) : prev(Current().peer) { Current().peer = pid; }
  ~PeerScope() { Current().peer = prev; }
};
inline Slot* Begin(Ring* r,const char* name,LONG64 id,LONG64 parent) noexcept {
  auto n = InterlockedIncrement64(&r->next);
  auto& s = r->slots[n % capacity];
  auto old = Read(&s.ticket);
  if (old<0 || InterlockedCompareExchange64(&s.ticket,-n,old)!=old) {
    InterlockedIncrement64(&r->dropped);
    return nullptr;
  }
  if (old && !Read(&s.event.end)) {
    InterlockedExchange64(&s.ticket,old);
    InterlockedIncrement64(&r->dropped);
    return nullptr;
  }
  auto& c = Current();
  Event e{id,parent,Now(),0,GetCurrentProcessId(),GetCurrentThreadId(),
          c.session,c.peer,{},c.depth};
  for (size_t i=0;i+1<sizeof(e.stage) && name[i];++i) e.stage[i]=name[i];
  s.event=e;
  InterlockedExchange64(&s.ticket,n);
  return &s;
}
class Pending {
  Slot* slot = nullptr;
 public:
  Pending() = default;
  Pending(Pending&& other) noexcept : slot(std::exchange(other.slot,nullptr)) {}
  Pending& operator=(Pending&& other) noexcept {
    if (&other!=this) { End(); slot=std::exchange(other.slot,nullptr); }
    return *this;
  }
  ~Pending() { End(); }
  void Start(const char* name,uint64_t id) noexcept {
    PreserveError err;
    End();
    if (auto* r=Active()) slot=Begin(r,name,id?id:InterlockedIncrement64(&r->ids),CurrentId());
  }
  void End() noexcept {
    if (slot) {
      PreserveError err;
      InterlockedExchange64(&slot->event.end,Now());
      slot=nullptr;
    }
  }
};
inline Slot*& Top() { static thread_local Slot* top=nullptr; return top; }
inline void Session(uint32_t id) noexcept {
  Current().session=id;
  if (auto p=Top()) InterlockedExchange(reinterpret_cast<volatile LONG*>(&p->event.session),id);
}
// Match a worker to an in-flight, synchronous client request. No data is
// added to the wire. Ambiguity, old clients and ring churn fail open.
inline LONG64 FindRequest(DWORD pid, DWORD session, const char* stage) noexcept {
  PreserveError err;
  if (!pid || !session || !stage) return 0;
  auto* r = Active();
  if (!r) return 0;
  LONG64 found = 0;
  const LONG64 newest = Read(&r->next);
  for (auto n = newest; n > 0 && newest-n < 128; --n) {
    auto& s = r->slots[n % capacity];
    if (Read(&s.ticket)!=n || s.event.pid!=pid || s.event.session!=session ||
        Read(&s.event.end) || std::strncmp(s.event.stage,stage,sizeof(s.event.stage)))
      continue;
    auto id = s.event.id;
    if (Read(&s.ticket)!=n || Read(&s.event.end)) continue;
    if (found && found!=id) return 0;
    found=id;
  }
  return found;
}
class Span {
  Context prev;
  Slot* outer;
 public:
  explicit Span(const char* name) noexcept : Span(name,CurrentId()) {}
  Span(const char* name,uint64_t id) noexcept : prev(Current()),outer(Top()) {
    PreserveError err;
    Top()=nullptr;
    if (auto* r=Active()) {
      Current().id=id?id:InterlockedIncrement64(&r->ids);
      ++Current().depth;
      Top()=Begin(r,name,Current().id,prev.id);
    }
  }
  Span(const Span&)=delete;
  Span& operator=(const Span&)=delete;
  ~Span() noexcept {
    PreserveError err;
    if (Top()) InterlockedExchange64(&Top()->event.end,Now());
    Top()=outer;
    Current()=prev;
  }
};
inline void Mark(const char* name) noexcept { Span mark(name); }
}} // namespace weasel::trace
