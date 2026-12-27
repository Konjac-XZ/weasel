// Only synthetic DWORD payloads on a one-instance, process-private pipe.
// Run this executable in a separate process with a timeout (see Run.ps1).
#include <PipeChannel.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
struct Client : weasel::PipeChannel<DWORD> {
  using PipeChannel::PipeChannel;
  using PipeChannel::_ReceiveResponse;
};
double elapsed(Clock::time_point t) {
  return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}
void check(bool condition, const char* message) {
  if (!condition) {
    fprintf(stderr, "FAIL %s (last error %lu)\n", message, GetLastError());
    ExitProcess(1);
  }
}
struct Fixture {
  std::wstring name = LR"(\\.\pipe\WeaselIsolatedStallTest-)" +
                      std::to_wstring(GetCurrentProcessId()) + L"-" +
                      std::to_wstring(GetCurrentThreadId());
  HANDLE instance() {
    return CreateNamedPipeW(
        name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT |
            PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 65536, 0, nullptr);
  }
  HANDLE server = instance();
  void replace() {
    check(DisconnectNamedPipe(server), "disconnect");
    CloseHandle(server);
    server = instance();
    check(server != INVALID_HANDLE_VALUE, "replace");
  }
  Client client{std::wstring(name)};
  Fixture() {
    check(server != INVALID_HANDLE_VALUE, "create");
    check(client.Connect(), "connect");
    check(ConnectNamedPipe(server, nullptr) ||
              GetLastError() == ERROR_PIPE_CONNECTED, "accept");
  }
  ~Fixture() {
    client.Disconnect();
    CloseHandle(server);
  }
};
struct Responder : Client {
  Responder() : Client(L"") {}
  using Client::_Receive;
  using Client::_Send;
};

// Keep an existing instance busy longer than the 500 ms WaitNamedPipe slice.
double busy(bool baseline) {
  Fixture f;
  Client second{std::wstring(f.name)};
  std::thread release([&] {
    Sleep(800);
    check(DisconnectNamedPipe(f.server), "release");
    if (baseline)
      check(ConnectNamedPipe(f.server, nullptr) ||
                GetLastError() == ERROR_PIPE_CONNECTED, "re-listen");
  });
  auto t = Clock::now();
  bool connected = second.Connect();
  double ms = elapsed(t);
  release.join();
  check(baseline ? (connected && ms > 600) : (!connected && ms < 500),
        "busy pipe connection deadline");
  second.Disconnect();
  return ms;
}

// _Send is also used by the response writer. A non-reading client must not
// delay a small write, and removing Flush must preserve the actual message.
double slowReader(bool baseline) {
  Fixture f;
  double ms = 0;
  std::atomic<bool> ready{false};
  std::thread writer([&] {
    Responder channel;
    DWORD response = 42;
    auto t = Clock::now();
    ready.store(true);
    channel._Send(f.server, response);
    ms = elapsed(t);
  });
  while (!ready.load()) std::this_thread::yield();
  Sleep(800);
  check(f.client._ReceiveResponse() == 42, "delayed message value");
  writer.join();
  check(baseline ? ms > 600 : ms < 500, "response write latency");
  return ms;
}

void brokenConnection(bool baseline) {
  Fixture f;
  f.replace();
  f.client.Write(L"synthetic");
  DWORD value = 42;
  bool failed = false;
  try {
    f.client.Transact(value);
  } catch (DWORD) {
    failed = true;
  }
  bool connected = f.client.Connected();
  printf("write_failed=%d connected_after_error=%d\n", failed, connected);
  check(failed && connected == baseline, "broken write must not reconnect");
  if (baseline) return;
  check(f.client.Connect(), "explicit reconnect");
  std::thread reply([&] {
    Responder channel;
    DWORD request;
    channel._Receive(f.server, &request, sizeof(request));
    check(request == 43, "no automatic replay");
    check(!channel.HandleResponseData(
              std::function<bool(LPWSTR, UINT)>([](LPWSTR, UINT) { return true; })),
          "no stale payload");
    channel._Send(f.server, request);
  });
  value = 43;
  check(f.client.Transact(value) == value, "reconnected transaction");
  reply.join();
}

// A short response is a protocol error, never a valid partially initialized
// DWORD. A disconnected peer must also invalidate the client connection.
void badReply(bool shortMessage) {
  Fixture f;
  std::thread reply([&] {
    Responder channel;
    DWORD request;
    channel._Receive(f.server, &request, sizeof(request));
    if (shortMessage) {
      DWORD written;
      check(WriteFile(f.server, &request, 1, &written, nullptr) && written == 1,
            "partial reply");
    } else {
      check(DisconnectNamedPipe(f.server), "disconnect before reply");
    }
  });
  DWORD msg = 45;
  DWORD cause = ERROR_SUCCESS;
#if defined(WEASEL_TRACE_TEST) && !defined(STALL_DIAGNOSTIC_ONLY)
  Client::Delivery state;
  try {
    f.client.Transact(msg, &state);
#else
  try {
    f.client.Transact(msg);
#endif
  } catch (DWORD error) {
    cause = error;
  }
  reply.join();
#if defined(WEASEL_TRACE_TEST) && !defined(STALL_DIAGNOSTIC_ONLY)
  check(state == Client::Delivery::AwaitingReply, "unknown reply was not unsent");
#endif
  check(!f.client.Connected() && cause != ERROR_SUCCESS &&
            (!shortMessage || cause == ERROR_INVALID_DATA), "bad reply");
}

void measure() {
  constexpr int samples = 10000;
  Fixture f;
  std::thread echo([&] {
    Responder channel;
    for (int i = 0; i < 5 * samples + 250; ++i) {
      DWORD message;
      channel._Receive(f.server, &message, sizeof(message));
      channel._Send(f.server, message);
    }
  });
  for (DWORD i = 0; i < 250; ++i)
    check(f.client.Transact(i) == i, "warmup");
  for (int run = 1; run <= 5; ++run) {
    std::vector<double> values(samples);
    for (DWORD i = 0; i < samples; ++i) {
      auto t = Clock::now();
      check(f.client.Transact(i) == i, "echo mismatch");
      values[i] = elapsed(t);
    }
    std::sort(values.begin(), values.end());
    printf("run=%d n=%d ms p50=%.6f p95=%.6f p99=%.6f p999=%.6f max=%.6f",
           run, samples, values[4999], values[9499], values[9899], values[9989],
           values.back());
    for (int ms : {50, 100, 200, 500, 1000})
      printf(" ge%d=%td", ms, values.end() -
                 std::lower_bound(values.begin(), values.end(), ms));
    puts("");
  }
  echo.join();
}
}  // namespace

// Separate binaries compiled from different revisions exercise the unchanged
// message layout in both directions. Never connect to the desktop endpoint.
int mixed(bool listen, const char* token) {
  std::string suffix(token);
  check(suffix.size()==32 && suffix.find_first_not_of("0123456789abcdef")==std::string::npos,
        "private pipe suffix");
  auto name=LR"(\\.\pipe\WeaselMixed-)" + std::wstring(suffix.begin(),suffix.end());
  constexpr DWORD total=1000;
  if (listen) {
    HANDLE h=CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX|FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_MESSAGE|PIPE_READMODE_MESSAGE|PIPE_WAIT|PIPE_REJECT_REMOTE_CLIENTS,
        1,65536,65536,0,nullptr);
    check(h!=INVALID_HANDLE_VALUE,"create mixed");
    check(ConnectNamedPipe(h,nullptr)||GetLastError()==ERROR_PIPE_CONNECTED,"accept mixed");
    Responder server;
    for (DWORD i=0;i<total;++i) {
      DWORD request=0;
      server._Receive(h,&request,sizeof(request));
      check(request==i,"request order");
      if (i%2) server.Write(L"body");
      server._Send(h,request);
    }
    FlushFileBuffers(h); // drain before the test endpoint exits
    CloseHandle(h);
  } else {
    Client client(std::move(name));
    for (int attempt=0;attempt<100 && !client.Connect();++attempt) Sleep(20);
    check(client.Connected(),"connect mixed");
    for (DWORD i=0;i<total;++i) {
      check(client.Transact(i)==i,"reply order");
      bool body=client.HandleResponseData(std::function<bool(LPWSTR,UINT)>(
          [](LPWSTR data,UINT n){return n>=5 && std::wstring(data)==L"body";}));
      check(body==bool(i%2),"reply payload");
    }
    client.Disconnect();
  }
  return 0;
}

int main(int argc, char** argv) {
  if (argc==3) return mixed(std::string(argv[1])=="--listen",argv[2]);
  setbuf(stdout, nullptr);
  bool baseline = argc == 2 && std::string(argv[1]) == "--baseline";
#ifdef STALL_DIAGNOSTIC_ONLY
  baseline = true;
#endif
  printf("baseline=%d\n", baseline);
  printf("busy_ms=%.3f\n", busy(baseline));
  printf("slow_reader_ms=%.3f\n", slowReader(baseline));
  brokenConnection(baseline);
#ifdef WEASEL_TRACE_TEST
  if (argc == 2 && std::string(argv[1]) == "--traced") {
    // Exercise only the cost of publishing events. The observer has its own
    // test suite. The harness links a private copy of the mapping name.
    using namespace weasel::trace;
    HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                  0, sizeof(Ring), mapping);
    check(h && GetLastError() != ERROR_ALREADY_EXISTS, "private test mapping");
    auto* ring = static_cast<Ring*>(
        MapViewOfFile(h, FILE_MAP_WRITE, 0, 0, sizeof(Ring)));
    check(ring != nullptr, "map trace events");
    InterlockedExchange64(&ring->heartbeat, GetTickCount64());
    Sleep(1050);  // let the cached failed lookup expire
    InterlockedExchange64(&ring->heartbeat, GetTickCount64());
    check(Active() != nullptr, "enable tracing");
    std::atomic<bool> done{false};
    std::thread heartbeat([&] {
      while (!done.load()) {
        InterlockedExchange64(&ring->heartbeat, GetTickCount64());
        Sleep(100);
      }
    });
    measure();
    done.store(true);
    heartbeat.join();
    printf("events=%lld dropped=%lld\n", Read(&ring->next), Read(&ring->dropped));
    check(Read(&ring->next) >= 3 * 50000 && !Read(&ring->dropped),
          "tracing coverage");
    UnmapViewOfFile(ring);
    CloseHandle(h);
    return 0;
  }
#endif
  measure();
  if (!baseline) {
    badReply(true);
    badReply(false);
    std::vector<std::thread> runs;
    for (int i = 0; i < 10; ++i)
      runs.emplace_back([] {
        for (int j = 0; j < 10; ++j) {
          busy(false);
          slowReader(false);
        }
      });
    for (auto& r : runs) r.join();
    puts("100 busy and slow-reader repetitions passed");
  }
  return 0;
}
