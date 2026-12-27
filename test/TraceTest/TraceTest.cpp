// Deliberately built as WeaselServer.exe for observer sampling tests. This
// process owns no IPC endpoint, text service, keyboard hook or live profile.
#define WEASEL_TRACE_TEST
#include <WeaselTrace.h>
#include <WeaselPendingEdit.h>
#include <cstdio>
#include <cstdlib>

namespace t = weasel::trace;
static_assert(sizeof(t::Ring) == 32 + 88 * t::capacity, "cross-bitness ABI");

namespace {
void Check(bool ok, const char* what) {
  if (!ok) {
    std::fprintf(stderr, "FAILED: %s\n", what);
    std::exit(1);
  }
}

void SelfTest() {
  const auto handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr,
      PAGE_READWRITE, 0, sizeof(t::Ring), t::mapping);
  Check(handle && GetLastError() != ERROR_ALREADY_EXISTS,
        "requires exclusive test mapping; stop other test observers first");
  auto r = static_cast<t::Ring*>(MapViewOfFile(handle, FILE_MAP_WRITE, 0, 0,
                                              sizeof(t::Ring)));
  Check(r != nullptr, "map");
  InterlockedExchange64(&r->heartbeat, GetTickCount64());
  const DWORD marker = 0xa05;
  SetLastError(marker);
  {
    t::Span outer("tsf.key", 0);
    Check(GetLastError() == marker, "first open preserved LastError");
    auto id = t::CurrentId();
    auto slot = t::Top();
    Check(id && slot && !slot->event.end, "outer span not active");
    t::Session(7);
    {
      t::PeerScope peer(123);
      t::Span inner("rpc.echo", 0);
      auto child = t::Top();
      Check(t::CurrentId() != id && child && child->event.parent == slot->event.id &&
                child->event.depth == 2 && child->event.session == 7 &&
                child->event.peer == 123, "nested context");
      Check(t::FindRequest(GetCurrentProcessId(),7,"rpc.echo")==child->event.id &&
            !t::FindRequest(GetCurrentProcessId(),8,"rpc.echo") &&
            !t::FindRequest(GetCurrentProcessId(),7,"rpc.key"), "RPC association");
      t::Session(8);
      t::Mark("nested");
    }
    Check(t::CurrentId() == id && t::Top() == slot &&
              t::Current().session == 7 && !t::Current().peer,
          "outer context restored");
    t::Pending cancel;
    cancel.Start("tsf.edit_wait", id);
    const auto first = t::Read(&r->next);
    {
      t::Pending old;
      old.Start("tsf.refresh_wait", id);
      old = std::move(cancel);
      Check(r->slots[first + 1].event.end && !r->slots[first].event.end,
            "move assignment closed old wait");
    }
    Check(r->slots[first].event.end != 0, "destructor cancelled wait");
    SetLastError(marker);
  }
  Check(GetLastError() == marker && !t::Top() && !t::CurrentId(),
        "span close restored LastError and context");
  weasel::KeyEditQueue queue;
  {
    t::Span key("tsf.key", 0);
    const auto a = t::CurrentId();
    queue.Append(L"", 0);
    t::Span nested("tsf.key", 0);
    const auto b = t::CurrentId();
    const auto cancelled = queue.Append(L"", 0);
    const auto last = queue.Append(L"", 0);
    queue.Cancel(cancelled);
    queue.Grant(last);
    int applied = 0;
    queue.Drain([&](std::wstring&) {
      Check(t::CurrentId() == (applied++ ? b : a), "overtaking grant correlation");
    });
    Check(applied == 2 && t::CurrentId() == b && !queue.Pending(),
          "overlapping edit cancellation");
    queue.Append(L"", 0);
    queue.Clear();
  }
  for (const auto& s : r->slots)
    Check(!s.ticket || s.event.end >= s.event.start, "orphan after cancellation");

  InterlockedExchange64(&r->heartbeat, GetTickCount64());
  {
    t::Span active("api.hold", 0);
    auto slot = t::Top();
    Check(slot != nullptr, "active span");
    auto ticket = t::Read(&slot->ticket);
    for (LONG i = 0; i < t::capacity * 2; ++i)
      t::Mark("wrap");
    Check(t::Read(&slot->ticket) == ticket && !slot->event.end &&
              !std::strcmp(slot->event.stage, "api.hold") &&
              t::Read(&r->dropped) == 2, "wrap replaced an active span");
  }
  for (const auto& s : r->slots)
    Check(s.ticket > 0 && s.event.end >= s.event.start, "incomplete wrapped entry");
  InterlockedExchange64(&r->heartbeat, GetTickCount64() - 3000);
  const auto next = t::Read(&r->next);
  t::Mark("disabled");
  Check(t::Read(&r->next) == next, "expired observer still receiving events");
  InterlockedExchange64(&r->heartbeat, GetTickCount64());
  t::Mark("enabled");
  Check(t::Read(&r->next) == next + 1, "heartbeat recovery failed");
  UnmapViewOfFile(r);
  CloseHandle(handle);
  std::printf("PASS: Win%u isolated trace and queue\n", unsigned(sizeof(void*) * 8));
}

// Keep this frame visible to the external stack sampler.
__declspec(noinline) void Inject(const char* stage, DWORD duration) {
  const auto start = GetTickCount64();
  if (!std::strcmp(stage, "tsf.edit_wait")) {
    t::Pending wait;
    wait.Start(stage, 0);
    Sleep(duration);
    wait.End();
  } else {
    t::Span span(stage, 0);
    Check(t::Top() != nullptr, "observer offline or trace buffer full");
    t::Session(17);
    Sleep(duration);
  }
  std::printf("pid=%lu stage=%s expected_ms=%lu elapsed_ms=%llu\n",
              GetCurrentProcessId(), stage, duration, GetTickCount64() - start);
  std::fflush(stdout);
}

int Drive(const char* stage, const char* delay) {
  bool ran = false;
  for (const char* name : {"api.wait", "api.hold", "rime.process_key",
                           "tsf.edit_wait", "pipe.read"}) {
    if (std::strcmp(stage, "all") && std::strcmp(stage, name))
      continue;
    for (DWORD duration : {100u, 500u, 2000u, 8000u}) {
      if (std::strcmp(delay, "all") && std::to_string(duration) != delay)
        continue;
      Check(t::Active() != nullptr, "start the test observer before --drive");
      Inject(name, duration);
      ran = true;
      Sleep(200);  // Allow the observer to see the end between independent cases.
    }
  }
  Check(ran, "unknown stage or duration");
  return 0;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && !std::strcmp(argv[1], "--self-test")) {
    SelfTest();
    return 0;
  }
  if (argc >= 2 && argc <= 4 && !std::strcmp(argv[1], "--drive"))
    return Drive(argc > 2 ? argv[2] : "all", argc > 3 ? argv[3] : "all");
  std::fprintf(stderr, "use --self-test or --drive [stage|all] [100|500|2000|8000|all]\n");
  return 2;
}
