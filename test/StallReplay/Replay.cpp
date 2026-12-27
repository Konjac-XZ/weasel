// Synthetic real-engine replay. No TSF, window or live profile is opened.
#include <windows.h>
#include <WeaselAsyncApi.h>
#ifdef WEASEL_TRACE_TEST
#include <WeaselTrace.h>
#endif
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
RimeSessionId sid;
std::atomic<uint64_t> epoch{1};
struct Event {
  uint64_t id;
  WeaselAsyncApply apply;
  WeaselAsyncDispose dispose;
  void* data;
};
std::mutex lock;
std::vector<Event> pending;

Bool Post(RimeSessionId session, uint64_t id, WeaselAsyncApply apply,
          WeaselAsyncDispose dispose, void* data) {
  std::lock_guard<std::mutex> guard(lock);
  if (id != epoch || session != sid)
    return False;
  pending.push_back({id, apply, dispose, data});
  return True;
}

void Drain() {
  std::vector<Event> ready;
  {
    std::lock_guard<std::mutex> guard(lock);
    pending.swap(ready);
  }
  for (const auto& e : ready) {
    if (e.id == epoch)
      e.apply(sid, e.data);
    e.dispose(e.data);
  }
}

void Stats(std::vector<double> ms) {
  std::sort(ms.begin(), ms.end());
  std::cout << " n=" << ms.size() << " ms percentiles(50,95,99,99.9,max)=";
  for (int n : {500, 950, 990, 999, 1000})
    std::cout << " " << ms[(n * ms.size() + 999) / 1000 - 1];
  std::cout << " counts_ge(50,100,200,500,1000)=";
  for (int n : {50, 100, 200, 500, 1000})
    std::cout << " " << (ms.end() - std::lower_bound(ms.begin(), ms.end(), n));
  std::cout << std::endl;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc != 6 || !std::filesystem::exists("u/build/moran.schema.yaml"))
    return 1;
  int rounds = std::stoi(argv[1]), keys = std::stoi(argv[2]), length = std::stoi(argv[3]);
  int prefix = std::stoi(argv[4]);
  bool disable = std::stoi(argv[5]) != 0;
  if (rounds <= 0 || keys <= 0 || length < 0 || prefix < 0 ||
      (prefix >= length && prefix != 0))
    return 1;
  auto library = LoadLibraryW(L".\\rime.dll");
  auto entry = reinterpret_cast<decltype(&rime_get_api)>(
      GetProcAddress(library, "rime_get_api"));
  if (!entry)
    return 2;
  auto api = entry();
#ifdef WEASEL_TRACE_TEST
  using namespace weasel::trace;
  HANDLE mapping_handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                            0, sizeof(Ring), mapping);
  if (!mapping_handle || GetLastError() == ERROR_ALREADY_EXISTS)
    return 7;
  auto ring = static_cast<Ring*>(MapViewOfFile(mapping_handle, FILE_MAP_WRITE, 0, 0, sizeof(Ring)));
  if (!ring)
    return 8;
  InterlockedExchange64(&ring->heartbeat, GetTickCount64());
#endif
  auto root = std::filesystem::current_path();
  auto user = (root / "u").u8string(), shared = (root / "s").u8string();
  auto logs = (root / "logs").u8string();
  RIME_STRUCT(RimeTraits, traits);
  traits.user_data_dir = user.c_str();
  traits.shared_data_dir = shared.c_str();
  traits.app_name = "rime.stall";
  traits.log_dir = logs.c_str();
  api->setup(&traits);
  static WeaselAsyncApi bridge = {
      sizeof(WeaselAsyncApi) - sizeof(int), [] { return sid; },
      [](RimeSessionId id) -> uint64_t { return sid == id ? epoch.load() : 0; },
      Post};
  RIME_STRUCT(RimeModule, mod);
  mod.module_name = "weasel_async";
  mod.initialize = mod.finalize = [] {};
  mod.get_api = [] { return reinterpret_cast<RimeCustomApi*>(&bridge); };
  if (!api->register_module(&mod))
    return 3;
  api->initialize(&traits);
  sid = api->create_session();
  if (!sid || !api->select_schema(sid, "moran"))
    return 4;
  std::string pattern = "mytmtmqizfmeyh wosizr 1234_abc\b\b_niha wosm xiangmu\b\b\b\bmu "
                        "jxtmwomfyyqivjgs hhzivuij wmyu bxms zlhv ";
  if (length) {
    pattern.clear();
    while (pattern.size() < length) pattern += "mytmtmqizfmeyh";
    pattern.resize(length);
    pattern += std::string(length, '\b');
  }
  api->set_option(sid, "msime_disabled", disable);
  api->set_option(sid, "msime_personal_disabled", disable);
  std::vector<double> all;
  for (int r = 0; r < rounds; ++r) {
    api->clear_composition(sid);
    api->set_option(sid, "ascii_mode", False);
    if (prefix && !api->set_input(sid, pattern.substr(0, prefix).c_str()))
      return 5;
    std::vector<double> ms;
    size_t commits = 0;
    for (int i = 0; i < keys; ++i) {
      char x = pattern[(prefix + i) % pattern.size()];
      int code = x == '_' ? 0xffe1 : x == '\b' ? 0xff08 : x;
#ifdef WEASEL_TRACE_TEST
      InterlockedExchange64(&ring->heartbeat, GetTickCount64());
#endif
      auto start = Clock::now();
      Drain();
      auto drained = Clock::now();
      ++epoch;
      if (!api->process_key(sid, code, 0) && code < 128)
        api->set_property(sid, "_weasel_input_boundary", "edit");
      auto processed = Clock::now();
      RIME_STRUCT(RimeCommit, commit);
      if (api->get_commit(sid, &commit)) {
        ++commits;
        api->free_commit(&commit);
      }
      RIME_STRUCT(RimeContext, context);
      if (api->get_context(sid, &context))
        api->free_context(&context);
      api->process_key(sid, code, 1 << 30);
      double elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
      ms.push_back(elapsed);
      if (elapsed >= 200)
        std::cout << "slow index=" << i << " total_ms=" << elapsed
                  << " drain_ms=" << std::chrono::duration<double,std::milli>(drained - start).count()
                  << " process_ms=" << std::chrono::duration<double,std::milli>(processed - drained).count() << std::endl;
    }
    std::cout << "round=" << r + 1 << " commits=" << commits;
    Stats(ms);
    all.insert(all.end(), ms.begin(), ms.end());
  }
  std::cout << "overall";
  Stats(all);
  const bool loaded = GetModuleHandleW(L"msime_native_v3.dll") != nullptr;
  ++epoch;
  Drain();
  api->destroy_session(sid);
  api->finalize();
#ifdef WEASEL_TRACE_TEST
  bool traced = ring->next > 0 && !ring->dropped;
  std::cout << "trace events=" << ring->next << " dropped=" << ring->dropped << std::endl;
  UnmapViewOfFile(ring);
  CloseHandle(mapping_handle);
  if (!traced) return 9;
#endif
  return loaded || disable ? 0 : 6;
}
