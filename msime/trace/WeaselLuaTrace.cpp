// Optional x64 Lua 5.4 module. Use the running core's Lua ABI and the same
// diagnostic mapping as the host, without rebuilding the Rust plugin.
#include <WeaselTrace.h>
#include <new>

namespace {
using State = void;
using Callback = int (*)(State*);
using weasel::trace::Pending;
constexpr char kGuard[] = "msime.trace.v1.guard";

struct Lua {
  double (*version)(State*);
  void (*pushcclosure)(State*, Callback, int);
  void (*createtable)(State*, int, int);
  void (*setfield)(State*, int, const char*);
  void* (*newuserdatauv)(State*, size_t, int);
  int (*setmetatable)(State*, int);
  int (*newmetatable)(State*, const char*);
  void* (*testudata)(State*, int, const char*);

  bool Load() {
    HMODULE h = GetModuleHandleW(L"rime.dll");
    if (!h) return false;
#define REQUIRED(field, symbol) \
    field = reinterpret_cast<decltype(field)>(GetProcAddress(h, symbol)); \
    if (!field) return false
    REQUIRED(version, "lua_version");
    REQUIRED(pushcclosure, "lua_pushcclosure");
    REQUIRED(createtable, "lua_createtable");
    REQUIRED(setfield, "lua_setfield");
    REQUIRED(newuserdatauv, "lua_newuserdatauv");
    REQUIRED(setmetatable, "lua_setmetatable");
    REQUIRED(newmetatable, "luaL_newmetatable");
    REQUIRED(testudata, "luaL_testudata");
#undef REQUIRED
    return true;
  }
};

const Lua& Api() {
  static const Lua a = [] { Lua api{}; return api.Load() ? api : Lua{}; }();
  return a;
}

void Set(State* L, const char* name, Callback fn) {
  Api().pushcclosure(L, fn, 0);
  Api().setfield(L, -2, name);
}

// A Lua coroutine can be suspended, abandoned or resumed on a different
// thread. No thread-local Span survives a Lua return, yield or error.
struct Guard {
  alignas(Pending) unsigned char storage[sizeof(Pending)];
  bool open;
};
int Finish(State* L) {
  auto* g = static_cast<Guard*>(Api().testudata(L, 1, kGuard));
  if (g && g->open) {
    g->open = false;
    std::launder(reinterpret_cast<Pending*>(g->storage))->~Pending();
  }
  return 0;
}

int Start(State* L, const char* stage) {
  if (!weasel::trace::Active()) return 0;
  auto* g = new (Api().newuserdatauv(L, sizeof(Guard), 0)) Guard{};
  if (Api().newmetatable(L, kGuard)) {
    Set(L, "__call", Finish);  // end the scan before yielding to Rime
    Set(L, "__close", Finish);
    Set(L, "__gc", Finish);
  }
  Api().setmetatable(L, -2);
  auto* timer = new (g->storage) Pending;
  g->open = true;
  timer->Start(stage, 0);
  return 1;
}
}  // namespace

extern "C" __declspec(dllexport) int luaopen_msime_trace_v1(State* L) {
  if (!Api().version || Api().version(L) != 504.0) return 0;
  Api().createtable(L, 0, 9);
  // No Lua argument is read. Only fixed stage names enter the trace.
#define STAGE(name) Set(L, #name, [](State* s) { return Start(s, "msime." #name); })
  STAGE(scan);
  STAGE(history_score);
  STAGE(history_record);
  STAGE(dual);
  STAGE(async);
  STAGE(fast);
  STAGE(prefill);
  STAGE(cancel);
  STAGE(review);
#undef STAGE
  return 1;
}
