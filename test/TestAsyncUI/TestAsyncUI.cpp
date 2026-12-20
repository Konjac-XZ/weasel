#include <windows.h>
#include <atlbase.h>
#include <atlwin.h>
#include <wtl/atlapp.h>
#include <RimeWithWeasel.h>
#include <ResponseParser.h>
#include <PipeChannel.h>
#include <WeaselAsync.h>
#include <WeaselPendingEdit.h>
#include "WeaselServerImpl.h"
#include <rime/context.h>
#include <rime/engine.h>
#include <rime/menu.h>
#include <rime/service.h>
#include <rime/translation.h>
#include <rime/translator.h>
#include <atomic>
#include <array>
#include <boost/archive/text_woarchive.hpp>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>

CAppModule _Module;
namespace {
void Check(bool condition, const char* what) {
  if (!condition)
    throw std::runtime_error(what);
}

struct Job {
  RimeSessionId session = 0;
  uint64_t ticket = 0;
  std::string input;
};
Job latest;
std::vector<Job> queries;
WeaselAsyncApi* bridge;
std::map<RimeSessionId, std::string> results;
std::map<RimeSessionId, rime::Context*> contexts;  // Engine access domain only.
std::thread::id engine_thread;
int applied = 0, disposed = 0, notified = 0;
std::wstring response;
weasel::UIStyle style;
weasel::Context displayed;
weasel::Status displayed_status;
RimeWithWeaselHandler* handler;

class FixtureTranslator : public rime::Translator {
 public:
  explicit FixtureTranslator(const rime::Ticket& ticket) : Translator(ticket) {}
  ~FixtureTranslator() {
    if (session_)
      contexts.erase(session_);
  }
  rime::an<rime::Translation> Query(const std::string& input,
                                    const rime::Segment& segment) override {
    auto session = bridge->current_session();
    session_ = session;
    contexts[session] = engine_->context();
    latest = {session, bridge->capture(session), input};
    queries.push_back(latest);
    auto translation = rime::New<rime::FifoTranslation>();
    const bool ready = results[session] == input;
    for (int index = 0; index != 2; ++index) {
      const bool async = ready ? index == 0 : index == 1;
      translation->Append(rime::New<rime::SimpleCandidate>(
          "async_fixture", segment.start, segment.end,
          (async ? "async:" : "fallback:") + input));
    }
    return translation;
  }

 private:
  RimeSessionId session_ = 0;
};

Bool Apply(RimeSessionId session, void* payload) {
  Check(std::this_thread::get_id() == engine_thread, "callback on worker");
  auto& job = *static_cast<Job*>(payload);
  auto found = contexts.find(session);
  if (found == contexts.end() || found->second->input() != job.input)
    return False;
  ++applied;
  results[session] = job.input;
  // This is the core's retranslation operation, on serialized engine access.
  found->second->RefreshNonConfirmedComposition();
  found->second->set_property("_refresh_ui", "reason=fixture&value=1");
  return True;
}

void Dispose(void* payload) {
  ++disposed;
  delete static_cast<Job*>(payload);
}

bool Complete(Job job) {
  bool accepted = false;
  std::thread worker([&] {
    auto payload = new Job(job);
    accepted = !!bridge->post(job.session, job.ticket, Apply, Dispose, payload);
    if (!accepted)
      delete payload;
  });
  worker.join();
  return accepted;
}

void Pump() {
  MSG message;
  while (PeekMessage(&message, nullptr, 0, 0, PM_REMOVE)) {
    TranslateMessage(&message);
    DispatchMessage(&message);
  }
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wp, LPARAM lp) {
  if (message == WM_WEASEL_ASYNC_UI) {
    handler->ProcessAsyncNotifications();
    return 0;
  }
  if (message == WM_WEASEL_ASYNC_CLIENT) {
    ++notified;
    response.clear();
    if (handler->RefreshContext(static_cast<DWORD>(wp), [](std::wstring& line) {
          response += line;
          return true;
        })) {
      weasel::Config config;
      weasel::ResponseParser parser(nullptr, &displayed, &displayed_status,
                                    &config, &style);
      parser(response.data(), static_cast<DWORD>(response.size()));
    }
    return 0;
  }
  return DefWindowProc(window, message, wp, lp);
}

void Write(const std::filesystem::path& path, const std::string& value) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream(path) << value;
}

void TestQueue() {
  weasel::AsyncUI queue;
  int wakes = 0, paints = 0;
  queue.Start([&] {
    ++wakes;
    return true;
  });
  queue.Track(1);
  const auto first = queue.Capture(1);
  queue.Refresh(1);
  queue.Refresh(1);
  Check(wakes == 1, "refreshes not coalesced");
  queue.Dispatch(
      [](auto) { return true; },
      [&](auto) {
        ++paints;
        queue.Refresh(1);  // A get_context/paint notification must not loop.
      });
  Check(paints == 1 && wakes == 1, "refresh notification loop");
  queue.Dispatch([](auto) { return true; }, [&](auto) { ++paints; });
  Check(paints == 1, "refresh loop left pending work");
  queue.Refresh(1);
  queue.Dispatch([](auto) { return true; },
                 [&](auto) {
                   ++paints;
                   std::thread worker([&] { queue.Refresh(1); });
                   worker.join();
                 });
  queue.Dispatch([](auto) { return true; }, [&](auto) { ++paints; });
  Check(paints == 3, "independent worker notification lost during dispatch");
  queue.Refresh(1);
  queue.Advance(1);
  queue.Dispatch([](auto) { return true; }, [&](auto) { ++paints; });
  Check(paints == 3, "old refresh crossed an input change");
  queue.Remove(1);
  queue.Track(1);  // A librime SessionId is a recyclable address.
  Check(queue.Capture(1) != first, "recycled session accepted old ticket");
  Check(!queue.Post({1, first}, Apply, Dispose, nullptr),
        "old ticket posted to recycled session");
  queue.Stop();
  Check(!queue.Capture(1), "capture after stop");
  queue.Start([] { return false; });
  queue.Track(1);
  auto payload = new Job;
  Check(!queue.Post({1, queue.Capture(1)}, Apply, Dispose, payload),
        "post accepted failed wakeup");
  delete payload;
  queue.Stop();
  queue.Start([] { return true; });
  queue.Track(1);
  int releases = 0;
  auto ignore = [](RimeSessionId, void*) -> Bool { return False; };
  auto release = [](void* value) { ++*static_cast<int*>(value); };
  for (int index = 0; index != 256; ++index)
    Check(queue.Post({1, queue.Capture(1)}, ignore, release, &releases),
          "bounded queue rejected below capacity");
  Check(!queue.Post({1, queue.Capture(1)}, ignore, release, &releases),
        "bounded queue exceeded capacity");
  queue.Stop();
  Check(releases == 256, "accepted cancellation did not dispose exactly once");
}

void TestQueueBursts() {
  weasel::AsyncUI queue;
  int wakes = 0, paints = 0;
  queue.Start([&] {
    ++wakes;
    return true;
  });
  struct Stats {
    int applied = 0, disposed = 0;
    std::thread::id engine = std::this_thread::get_id();
  } old, current_batch, other;
  auto apply = [](RimeSessionId, void* data) -> Bool {
    auto& stats = *static_cast<Stats*>(data);
    Check(stats.engine == std::this_thread::get_id(), "worker applied result");
    ++stats.applied;
    return True;
  };
  auto dispose = [](void* data) {
    auto& stats = *static_cast<Stats*>(data);
    Check(stats.engine == std::this_thread::get_id(), "worker freed result");
    ++stats.disposed;
  };
  auto post = [&](RimeSessionId session, Stats& stats) {
    return queue.Post({session, queue.Capture(session)}, apply, dispose,
                      &stats);
  };
  auto live = [](auto) { return true; };
  auto paint = [&](auto) { ++paints; };
  queue.Track(1);
  queue.Track(2);
  for (int i = 0; i != 128; ++i)
    Check(post(1, old) && post(2, other), "mixed burst rejected early");
  queue.Refresh(1);
  queue.Refresh(2);
  queue.Advance(1);
  bool accepted = true;
  std::thread worker([&] {
    for (int i = 0; i != 128; ++i)
      accepted &= post(1, current_batch);
  });
  worker.join();
  Check(accepted && !post(1, current_batch) && wakes == 1 && !old.disposed,
        "stale results blocked current input or duplicate wakeup");
  queue.Dispatch(live, paint);
  Check(!old.applied && old.disposed == 128 && current_batch.applied == 128 &&
            current_batch.disposed == 128 && other.applied == 128 &&
            other.disposed == 128 && paints == 2,
        "stale retirement lost, applied or double-freed a result");

  Check(post(1, current_batch), "new burst rejected");
  queue.Dispatch(live, [&](auto session) {
    if (session != 1)
      return;
    Check(post(2, other), "post during dispatch rejected");
    // Simulate a nested pump consuming the newly posted wakeup.
    queue.Dispatch(live, paint);
  });
  Check(wakes == 3 && current_batch.applied == 129 && other.applied == 129,
        "reentrant dispatch lost a wakeup");
  queue.Dispatch(live, paint);
  Check(other.applied == 129, "nested result applied twice");

  for (int i = 0; i != 256; ++i)
    Check(post(1, old), "full old batch rejected");
  queue.Remove(1);
  queue.Track(1);
  for (int i = 0; i != 256; ++i)
    Check(post(1, current_batch), "old session filled capacity");
  queue.Advance(1);
  Check(!post(1, current_batch) && wakes == 4, "retired queue not bounded");
  queue.Stop();
  Check(old.disposed == 384 && current_batch.disposed == 385 &&
            current_batch.applied == 129 && !old.applied,
        "shutdown did not release both queues exactly once");

  queue.Start([&] { return ++wakes != 5; });
  queue.Track(1);
  Check(!post(1, current_batch) && post(1, current_batch) && wakes == 6,
        "failed wakeup suppressed a subsequent wakeup");
  queue.Dispatch(live, paint);
  Check(current_batch.disposed == 386,
        "ownership transferred on failed wakeup");
  queue.Stop();

  wakes = 0;
  queue.Start([&] { return ++wakes != 3 && wakes != 6; });
  queue.Track(1);
  queue.Refresh(1);
  Check(queue.RetryWakeup() && wakes == 2, "missing timer fallback signal");
  Check(!queue.RetryWakeup(), "timer fallback failure not reported");
  queue.Refresh(1);
  Check(wakes == 4, "repeated refresh could not recover lost signal");
  queue.Dispatch(live, paint);
  for (int i = 0; i != 256; ++i)
    Check(post(1, current_batch), "full queue after timer failure");
  Check(!queue.RetryWakeup() && !post(1, current_batch) && wakes == 7,
        "saturated queue could not recover lost signal");
  queue.Dispatch(live, paint);
  Check(current_batch.disposed == 642, "timer fallback lost accepted work");
  queue.Stop();
}

void TestConcurrentPosts() {
  // As in the server, Dispatch/Stop run serially while worker posts overlap.
  constexpr int kWorkers = 4, kJobs = 2048;
  struct Payload {
    bool accepted = false;
    unsigned applied = 0, disposed = 0;
  };
  auto apply = [](RimeSessionId, void* data) -> Bool {
    ++static_cast<Payload*>(data)->applied;
    return False;
  };
  auto dispose = [](void* data) { ++static_cast<Payload*>(data)->disposed; };
  for (bool stop_early : {false, true}) {
    weasel::AsyncUI queue;
    std::vector<Payload> jobs(kWorkers * kJobs);
    std::atomic<bool> wake = false, start = false;
    std::atomic<int> finished = 0, attempted = 0;
    queue.Start([&] {
      wake = true;
      return true;
    });
    queue.Track(1);
    auto ticket = queue.Capture(1);
    std::array<std::thread, kWorkers> workers;
    for (int i = 0; i != kWorkers; ++i) {
      workers[i] = std::thread([&, i] {
        while (!start)
          std::this_thread::yield();
        for (int j = 0; j != kJobs; ++j) {
          auto& job = jobs[i * kJobs + j];
          job.accepted = queue.Post({1, ticket}, apply, dispose, &job);
          ++attempted;
        }
        ++finished;
      });
    }
    start = true;
    auto drain = [&] {
      queue.Dispatch([](auto) { return true; }, [](auto) {});
    };
    while (finished != kWorkers) {
      if (stop_early && attempted >= 32)
        break;
      if (wake.exchange(false))
        drain();
      else
        std::this_thread::yield();
    }
    if (!stop_early && wake.exchange(false))
      drain();
    queue.Stop();
    for (auto& worker : workers)
      worker.join();
    for (const auto& job : jobs)
      Check(job.disposed == unsigned(job.accepted) &&
                job.applied <= job.disposed &&
                (stop_early || job.applied == job.disposed),
            "worker post lost, duplicated or incorrectly owned");
  }
}

void TestWireCompatibility() {
  std::ifstream file(
      std::filesystem::path(WEASEL_TEST_FIXTURES) / "style-0.17.4.archive",
      std::ios::binary);
  Check(file.good(), "legacy style fixture missing");
  std::string bytes((std::istreambuf_iterator<char>(file)), {});
  const std::wstring legacy(bytes.begin(), bytes.end());
  weasel::UIStyle wire_style;
  wire_style.font_face = L"Legacy Test Font";
  wire_style.min_width = 311;
  wire_style.max_width = 777;
  wire_style.border = 3;
  wire_style.baseline = 4;
  wire_style.linespacing = 5;
  wire_style.vertical_right_to_left = true;
  std::wstringstream encoded;
  {
    boost::archive::text_woarchive archive(encoded);
    archive << wire_style;
  }
  auto encoded_text = encoded.str();
  while (!encoded_text.empty() &&
         (encoded_text.back() == L'\n' || encoded_text.back() == L'\r'))
    encoded_text.pop_back();
  Check(encoded_text == legacy,
        "new server broke the frozen 0.17.4 wire format");

  weasel::UIStyle parsed;
  std::wstring commit = L"retained";
  weasel::Context context;
  context.preedit.str = L"retained preedit";
  weasel::Status status;
  weasel::Config config;
  weasel::ResponseParser parser(&commit, &context, &status, &config, &parsed);
  auto parse = [&](std::wstring value) {
    return parser(value.data(), static_cast<UINT>(value.size()));
  };
  Check(parse(L"action=style\nstyle=" + legacy + L"\n.\n") &&
            parsed.font_face == wire_style.font_face &&
            parsed.min_width == 311 && parsed.max_width == 777 &&
            parsed.baseline == 4 && !parsed.vertical_right_to_left,
        "new client cannot read legacy server style");
  Check(parse(L"action=style,style_ext\nstyle=" + legacy +
              L"\nstyle_ext.vertical_right_to_left=1\n.\n") &&
            parsed.vertical_right_to_left,
        "new style extension lost its field");
  std::ifstream vertical_file(std::filesystem::path(WEASEL_TEST_FIXTURES) /
                                  "style-0.17.4-vertical.archive",
                              std::ios::binary);
  Check(vertical_file.good(), "legacy vertical style fixture missing");
  std::string vertical_bytes((std::istreambuf_iterator<char>(vertical_file)),
                             {});
  const std::wstring legacy_vertical(vertical_bytes.begin(),
                                     vertical_bytes.end());
  wire_style.layout_type = weasel::UIStyle::LAYOUT_VERTICAL_TEXT_FULLSCREEN;
  std::wstringstream fullscreen;
  {
    boost::archive::text_woarchive archive(fullscreen);
    archive << wire_style;
  }
  Check(fullscreen.str() == legacy_vertical + L"\n",
        "legacy client received an unsupported new layout enum");
  Check(parse(L"action=style,style_ext\nstyle=" + legacy_vertical +
              L"\nstyle_ext.layout_type=5\n.\n") &&
            parsed.layout_type ==
                weasel::UIStyle::LAYOUT_VERTICAL_TEXT_FULLSCREEN,
        "new client did not restore fullscreen vertical-text layout");
  Check(parse(L"action=style_ext\nstyle_ext.layout_type=999\n.\n") &&
            parsed.layout_type ==
                weasel::UIStyle::LAYOUT_VERTICAL_TEXT_FULLSCREEN,
        "unknown extension introduced an invalid layout enum");
  const auto saved_style = parsed;
  for (const auto& malformed :
       {std::wstring(L"invalid-header"), legacy.substr(0, legacy.size() - 2),
        legacy + L" 999"}) {
    Check(!parse(L"action=commit,ctx,status,style\ncommit=changed\n"
                 L"ctx.preedit=changed\nstatus.composing=1\nstyle=" +
                 malformed + L"\n.\n") &&
              commit == L"retained" &&
              context.preedit.str == L"retained preedit" && !status.composing &&
              !(parsed != saved_style),
          "malformed style changed live state or was accepted");
  }
  Check(!parse(L"action=ctx\nctx.cand=invalid-header\n.\n"),
        "malformed candidate archive accepted");
  Check(!parse(L"action=commit\ncommit=changed\n") && commit == L"retained",
        "unterminated response changed live commit");
  weasel::ResponseParser config_only(nullptr, nullptr, nullptr, &config);
  std::wstring config_response = L"action=config\nconfig.inline_preedit=1\n.\n";
  Check(config_only(config_response.data(),
                    static_cast<UINT>(config_response.size())) &&
            config.inline_preedit,
        "config-only response ignored or dereferenced a missing target");
}

void TestPendingEdits() {
  using weasel::AsyncRefreshAction;
  // A first-key reply has not established composing state yet. Its wakeup
  // must survive until the ordinary edit consumes that reply.
  Check(
      weasel::PlanAsyncRefresh(true, true, false) == AsyncRefreshAction::Defer,
      "first-key wakeup discarded before its normal edit");
  Check(weasel::PlanAsyncRefresh(true, false, true) ==
            AsyncRefreshAction::Request,
        "non-inline composing session cannot refresh candidates");
  Check(weasel::PlanAsyncRefresh(false, true, true) ==
                AsyncRefreshAction::Ignore &&
            weasel::PlanAsyncRefresh(true, false, false) ==
                AsyncRefreshAction::Ignore,
        "inactive or ended composition requested an async edit");
  auto current = std::make_shared<weasel::PendingEditState>();
  {
    weasel::PendingEditGuard cancelled(current);
    Check(current->count == 1, "normal edit was not tracked");
  }
  Check(!current->count, "cancelled edit blocks future async updates");
  {
    weasel::PendingEditGuard completed(current);
    completed.Complete();
    completed.Complete();
    Check(!current->count, "completed edit counted more than once");
  }
  auto previous = current;
  auto old_edit = std::make_unique<weasel::PendingEditGuard>(previous);
  current = std::make_shared<weasel::PendingEditState>();
  weasel::PendingEditGuard new_edit(current);
  old_edit.reset();
  Check(!previous->count && current->count == 1,
        "old context cancellation changed a new context's pending count");

  weasel::PendingEditState state;
  state.deferred = 7;
  Check(!state.ShouldResume(true) && state.ShouldResume(false),
        "deferred refresh did not wait for last normal edit");
  state.resume_posted = true;
  Check(!state.ShouldResume(false), "posted duplicate refresh");
  state.resume_posted = false;
  for (unsigned delay : {10u, 20u, 40u, 0u})
    Check(state.RetryDelay(7) == delay, "incorrect retry cap or backoff");
  state.NewNotification();
  Check(!state.retry && !state.deferred && state.RetryDelay(8) == 10,
        "new notification did not renew retry budget");
}

void TestDelayedKeyReplies() {
  // A local, message-mode pipe exercises the production receive buffer. Use
  // small messages so no server thread or installed service is required.
  const auto name = L"\\\\.\\pipe\\WeaselKeyReplyTest." +
                    std::to_wstring(GetCurrentProcessId());
  auto sender =
      CreateNamedPipe(name.c_str(), PIPE_ACCESS_OUTBOUND,
                      PIPE_TYPE_MESSAGE | PIPE_WAIT, 1, 4096, 4096, 0, nullptr);
  Check(sender != INVALID_HANDLE_VALUE, "create key reply test pipe");
  auto receiver = CreateFile(name.c_str(), GENERIC_READ | FILE_WRITE_ATTRIBUTES,
                             0, nullptr, OPEN_EXISTING, 0, nullptr);
  DWORD mode = PIPE_READMODE_MESSAGE;
  Check(receiver != INVALID_HANDLE_VALUE &&
            SetNamedPipeHandleState(receiver, &mode, nullptr, nullptr),
        "open key reply test pipe");
  struct TestReceiver : weasel::PipeChannel<weasel::PipeMessage> {
    TestReceiver() : PipeChannel(L"") {}
    void Read(HANDLE pipe) {
      DWORD result;
      _Receive(pipe, &result, sizeof(result));
    }
  } channel;
  weasel::KeyEditQueue queue;
  auto receive = [&](const std::wstring& body, bool truncate = false) {
    std::wstring packet(sizeof(DWORD) / sizeof(wchar_t), L'\0');
    packet += body;
    DWORD written;
    const DWORD size = static_cast<DWORD>(packet.size() * sizeof(wchar_t)) -
                       static_cast<DWORD>(truncate);
    Check(WriteFile(sender, packet.data(), size, &written, nullptr) &&
              written == size,
          "write key reply");
    channel.Read(receiver);
    weasel::KeyEditQueue::Id id = 0;
    weasel::ResponseHandler capture = [&](LPWSTR data, DWORD length) {
      Check(length >= WEASEL_IPC_BUFFER_LENGTH, "legacy buffer length changed");
      id = queue.Append(data, wcsnlen_s(data, length));
      return true;
    };
    channel.HandleResponseData(capture);
    return id;
  };
  for (bool reverse : {false, true}) {
    const auto first =
        receive(L"action=commit,status\ncommit=甲\nstatus.composing=0\n.\n");
    const auto next =
        receive(L"action=ctx,status\nctx.preedit=yi\nstatus.composing=1\n.\n");
    Check(first && next && !receive(L"") && !receive(L"bad", true),
          "missing response or stale response after bodyless/truncated IPC");
    std::wstring committed;
    weasel::Context context;
    weasel::Status status;
    int reply_count = 0;
    auto consume = [&](std::wstring& data) {
      Check(queue.Pending(), "async refresh interrupted normal edit");
      std::wstring commit;
      weasel::ResponseParser parser(&commit, &context, &status);
      Check(parser(data.data(), static_cast<UINT>(data.size())),
            "parse delayed key reply");
      committed += commit;
      ++reply_count;
    };
    queue.Grant(reverse ? next : first);
    queue.Drain(consume);
    Check(committed == L"甲" && reply_count == (reverse ? 2 : 1),
          "a later response overwrote the first commit");
    queue.Grant(reverse ? first : next);
    queue.Drain(consume);
    Check(reply_count == 2 && committed == L"甲" &&
              context.preedit.str == L"yi" && status.composing &&
              !queue.Pending(),
          "delayed key replies out of order or replayed");
  }
  CloseHandle(receiver);
  CloseHandle(sender);

  auto first = queue.Append(L"A", 1);
  auto cancelled = queue.Append(L"B", 1);
  auto last = queue.Append(L"C", 1);
  queue.Cancel(cancelled);
  queue.Grant(first);
  std::wstring text;
  queue.Drain([&](std::wstring& reply) {
    text += reply;
    if (reply == L"A") {
      queue.Grant(last);
      queue.Drain([](auto&) { Check(false, "reentrant edit ran early"); });
    }
  });
  Check(text == L"AC" && !queue.Pending(), "nested key grant lost or replayed");
  const auto stale = queue.Append(L"old", 3);
  queue.Clear();
  queue.Grant(stale);
  queue.Drain([](auto&) { Check(false, "stale grant applied after reset"); });
}

void TestStalledClientQuit() {
  const auto requested = CreateEvent(nullptr, TRUE, FALSE, nullptr);
  const auto release_client = CreateEvent(nullptr, TRUE, FALSE, nullptr);
  const auto finished = CreateEvent(nullptr, TRUE, FALSE, nullptr);
  struct EchoHandler : weasel::RequestHandler {
    HANDLE requested;
    bool finalized = false;
    DWORD FindSession(DWORD) override {
      SetEvent(requested);
      return 42;
    }
    void Finalize() override { finalized = true; }
  } echo;
  echo.requested = requested;
  const auto name = L"\\\\.\\pipe\\WeaselAsyncQuitTest." +
                    std::to_wstring(GetCurrentProcessId());
  weasel::ServerImpl server(name);
  server.SetRequestHandler(&echo);
  // Create directly to avoid the installed service's singleton mutex/endpoint.
  auto window = server.Create(nullptr);
  Check(window != nullptr, "create isolated pipe server window");
  std::atomic<bool> client_ok = false;
  std::atomic<bool> quit_timed_out = false;
  std::thread client([&] {
    HANDLE pipe = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt != 200 && pipe == INVALID_HANDLE_VALUE;
         ++attempt) {
      pipe = CreateFile(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                        OPEN_EXISTING, 0, nullptr);
      if (pipe == INVALID_HANDLE_VALUE)
        Sleep(10);
    }
    if (pipe != INVALID_HANDLE_VALUE) {
      weasel::PipeMessage request{WEASEL_IPC_ECHO, 0, 1};
      DWORD written;
      client_ok =
          !!WriteFile(pipe, &request, sizeof(request), &written, nullptr);
      // Deliberately never read the server response.
      WaitForSingleObject(release_client, 5000);
      CloseHandle(pipe);
    }
  });
  std::thread stopper([&] {
    WaitForSingleObject(requested, 2500);
    Sleep(30);  // Allow response FlushFileBuffers to block on the client.
    PostMessage(window, WM_CLOSE, 0, 0);
    if (WaitForSingleObject(finished, 2000) != WAIT_OBJECT_0) {
      quit_timed_out = true;
      SetEvent(release_client);  // Unblock a regression so the test can fail.
    }
  });
  server.Run();
  SetEvent(finished);
  SetEvent(release_client);
  stopper.join();
  client.join();
  CloseHandle(requested);
  CloseHandle(release_client);
  CloseHandle(finished);
  Check(client_ok && echo.finalized && !quit_timed_out,
        "unread pipe response prevented bounded server shutdown");
}
}  // namespace

int main(int argc, char** argv) {
  try {
    Check(argc == 2, "fixture directory required");
    TestQueue();
    TestQueueBursts();
    TestConcurrentPosts();
    TestWireCompatibility();
    TestPendingEdits();
    TestDelayedKeyReplies();
    _Module.Init(nullptr, GetModuleHandle(nullptr));
    TestStalledClientQuit();
    _Module.Term();
    engine_thread = std::this_thread::get_id();
    const auto root = std::filesystem::absolute(argv[1]);
    const auto shared = (root / "shared").u8string();
    const auto user = (root / "user").u8string();
    const auto logs = (root / "logs").u8string();
    std::filesystem::create_directories(user);
    std::filesystem::create_directories(logs);
    Write(root / "shared/default.yaml",
          "config_version: '1'\nschema_list:\n  - schema: async_fixture\n"
          "switcher:\n  hotkeys: [F4]\n");
    const std::string weasel_config =
        "config_version: '1'\nshow_notifications: false\nglobal_ascii: true\n"
        "style:\n  inline_preedit: true\n  font_point: 12\n"
        "  vertical_right_to_left: true\n"
        "app_options:\n  soft-cursor-test.exe:\n    inline_preedit: false\n";
    Write(root / "shared/weasel.yaml", weasel_config);
    Write(root / "user/build/weasel.yaml", weasel_config);
    Write(root / "shared/async_fixture.schema.yaml",
          "schema:\n  schema_id: async_fixture\n  name: Async fixture\n"
          "  version: '1'\nengine:\n  processors: [chord_composer, speller, "
          "selector, "
          "express_editor]\n"
          "  segmentors: [abc_segmentor]\n  translators: [async_fixture]\n"
          "chord_composer:\n  alphabet: h\n"
          "speller:\n  alphabet: abcdefghijklmnopqrstuvwxyz\nmenu:\n  "
          "page_size: 5\n");
    RIME_STRUCT(RimeTraits, traits);
    traits.shared_data_dir = shared.c_str();
    traits.user_data_dir = user.c_str();
    traits.log_dir = logs.c_str();
    traits.app_name = "rime.weasel.async-test";
    weasel::UI ui;
    RimeWithWeaselHandler instance(&ui, &traits);
    handler = &instance;
    WNDCLASS wc = {};
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = GetModuleHandle(nullptr);
    wc.lpszClassName = L"WeaselAsyncTest";
    RegisterClass(&wc);
    auto window = CreateWindowEx(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0,
                                 HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    Check(window != nullptr, "test notification window");
    instance.SetAsyncWakeup(
        [window] { return !!PostMessage(window, WM_WEASEL_ASYNC_UI, 0, 0); });
    instance.Initialize();
    auto api = rime_get_api();
    Check(std::string(api->get_version()) == "1.17.0",
          "unexpected librime version");
    auto module = api->find_module("weasel_async");
    Check(module && module->get_api, "async module not discoverable");
    bridge = reinterpret_cast<WeaselAsyncApi*>(module->get_api());
    Check(RIME_PROVIDED(bridge, post), "async module ABI");
    rime::Registry::instance().Register("async_fixture",
                                        new rime::Component<FixtureTranslator>);
    std::wstring info =
        L"session.client_app=async-test.exe\n"
        L"session.notification_window=" +
        std::to_wstring(
            static_cast<UINT32>(reinterpret_cast<UINT_PTR>(window))) +
        L"\n.\n";
    // The parser reads the existing fixed IPC buffer size.
    std::vector<wchar_t> buffer(WEASEL_IPC_BUFFER_LENGTH);
    std::copy(info.begin(), info.end(), buffer.begin());
    // Exercise the production response against real librime in an isolated
    // session; changing the displayed cursor must not alter engine text.
    std::vector<wchar_t> cursor_buffer(WEASEL_IPC_BUFFER_LENGTH);
    const std::wstring cursor_info =
        L"session.client_app=soft-cursor-test.exe\n.\n";
    std::copy(cursor_info.begin(), cursor_info.end(), cursor_buffer.begin());
    const auto cursor_ipc = instance.AddSession(cursor_buffer.data());
    Check(cursor_ipc != 0, "create soft cursor session");
    const auto collect = [](std::wstring& line) {
      response += line;
      return true;
    };
    instance.ProcessKeyEvent(weasel::KeyEvent('a', 0), cursor_ipc, collect);
    instance.ProcessKeyEvent(weasel::KeyEvent('b', 0), cursor_ipc, collect);
    const auto cursor_session = latest.session;
    const auto check_cursor = [&](const std::wstring& expected,
                                  const std::string& engine_expected) {
      response.clear();
      Check(instance.RefreshContext(cursor_ipc, collect), "cursor refresh");
      weasel::Context panel;
      weasel::ResponseParser parser(nullptr, &panel, nullptr, nullptr, nullptr);
      Check(parser(response.data(), static_cast<DWORD>(response.size())),
            "parse cursor response");
      Check(panel.preedit.str == expected, "unexpected panel soft cursor");
      RIME_STRUCT(RimeContext, raw);
      Check(api->get_context(cursor_session, &raw), "read raw cursor context");
      const bool intact = raw.composition.preedit == engine_expected;
      const auto offset = [&](int bytes) {
        return bytes == 0 ? 0
                          : MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                                raw.composition.preedit, bytes,
                                                nullptr, 0);
      };
      Check(panel.preedit.attributes.size() == 1 &&
                panel.preedit.attributes[0].range ==
                    weasel::TextRange(offset(raw.composition.sel_start),
                                      offset(raw.composition.sel_end),
                                      offset(raw.composition.cursor_pos)),
            "preedit response changed selection/caret offsets");
      api->free_context(&raw);
      Check(intact, "preedit response changed engine composition");
    };
    check_cursor(L"ab\u2038", "ab\xe2\x80\xb8");
    api->set_caret_pos(cursor_session, 1);
    check_cursor(L"a\u2038b",
                 "a\xe2\x80\xb8"
                 "b");
    api->set_option(cursor_session, "soft_cursor", false);
    check_cursor(L"ab", "ab");
    instance.ClearComposition(cursor_ipc);
    instance.RemoveSession(cursor_ipc);
    auto ipc = instance.AddSession(buffer.data());
    Check(ipc != 0, "create fixture session");
    auto key = [&](char value) {
      response.clear();
      Check(instance.ProcessKeyEvent(weasel::KeyEvent(value, 0), ipc,
                                     [](std::wstring& line) {
                                       response += line;
                                       return true;
                                     }),
            "normal key");
      Check(latest.session && latest.ticket,
            "translator cannot capture session");
    };
    key('a');
    Check(response.find(L"|") == std::wstring::npos &&
              response.find(L"\u2038") == std::wstring::npos,
          "soft cursor leaked into inline preedit");
    Check(response.find(L"style_ext.vertical_right_to_left=1") !=
              std::wstring::npos,
          "production response omitted negotiated style extension");
    Check(response.find(L"fallback:a") != std::wstring::npos,
          "fallback missing");
    const auto normal = latest;
    std::vector<std::string> boundaries;
    auto boundary_observer =
        contexts.at(normal.session)
            ->property_update_notifier()
            .connect([&](rime::Context* ctx, const std::string& name) {
              if (name == "_weasel_input_boundary")
                boundaries.push_back(ctx->get_property(name));
            });
    auto press = [&](UINT code, UINT mask = 0) {
      return instance.ProcessKeyEvent(weasel::KeyEvent(code, mask), ipc,
                                      [](std::wstring&) { return true; });
    };
    // Neither an ordinary release nor a modifier with no translation should
    // discard in-flight work. Exercise the already queued result as well.
    press('a', ibus::RELEASE_MASK);
    press(ibus::Shift_L);
    press(ibus::Shift_L, ibus::RELEASE_MASK);
    press(ibus::F15);
    Check(Complete(normal), "worker result not accepted");
    auto ignore = [](std::wstring&) { return true; };
    Check(!instance.HighlightCandidateOnCurrentPage(0, ipc, ignore) &&
              !instance.ChangePage(true, ipc, ignore),
          "no-op mouse action changed the menu");
    instance.SelectCandidateOnCurrentPage(1000, ipc);
    press(ibus::Control_L);
    press('c', ibus::CONTROL_MASK);
    press(ibus::Control_L, ibus::RELEASE_MASK);
    Check(boundaries.empty(), "modifier or copy crossed the editing boundary");
    Check(applied == 0, "worker applied result synchronously");
    Pump();
    Check(applied == 1 && notified == 1 && !displayed.cinfo.candies.empty() &&
              displayed.cinfo.candies[0].str == L"async:a",
          "no-key candidate refresh");
    Check(response.find(L"commit=") == std::wstring::npos,
          "refresh consumed commit");
    instance.EndMaintenance();
    Check(instance.FindSession(ipc) == ipc,
          "redundant maintenance-end discarded a live session");
    instance.CommitComposition(ipc);
    response.clear();
    Check(instance.RefreshContext(ipc,
                                  [](std::wstring& line) {
                                    response += line;
                                    return true;
                                  }),
          "read committed session state");
    RIME_STRUCT(RimeCommit, pending);
    Check(response.find(L"commit=") == std::wstring::npos &&
              api->get_commit(normal.session, &pending),
          "async refresh consumed pending committed text");
    api->free_commit(&pending);

    instance.ClearComposition(ipc);
    Check(!press(ibus::Left) && !press(ibus::Delete) &&
              boundaries == std::vector<std::string>{"edit", "edit"},
          "document navigation and deletion failed to reset context");
    boundaries.clear();
    Check(!press(ibus::KP_9) && !press(ibus::KP_Add) &&
              !press('Q', ibus::SHIFT_MASK) &&
              boundaries == std::vector<std::string>{"edit", "edit", "edit"},
          "literal and numpad passthrough left stale context");
    boundaries.clear();
    Check(press(ibus::F4), "failed to open scheme menu");
    instance.FocusOut(0, ipc);
    instance.UpdateInputPosition(RECT{}, ipc);
    Check(boundaries.empty() &&
              !instance.RefreshContext(ipc, [](std::wstring&) { return true; }),
          "late position acquired focus while the scheme menu was open");
    instance.FocusIn(0, ipc);
    Check(
        press(ibus::Escape) && boundaries == std::vector<std::string>{"focus"},
        "missing deferred boundary when exiting the scheme menu");
    boundaries.clear();
    key('u');
    auto other_document = latest;
    instance.FocusOut(weasel::kDocumentChanged, ipc);
    Check(boundaries == std::vector<std::string>{"focus"} &&
              !Complete(other_document) &&
              instance.RefreshContext(ipc, [](std::wstring&) { return true; }),
          "document switch lost focus or retained the old document ticket");
    instance.ClearComposition(ipc);
    boundaries.clear();
    key('t');
    auto old = latest;
    Check(press(ibus::BackSpace) && !Complete(old) && boundaries.empty(),
          "internal deletion kept old work or cleared committed context");
    key('b');
    old = latest;
    Check(Complete(old), "queue old result");
    key('c');
    Pump();
    Check(applied == 1, "rapid input applied an old result");
    Check(!Complete(old), "late result accepted after input changed");
    Check(Complete(latest), "newest result rejected");
    Pump();
    Check(applied == 2 && displayed.cinfo.candies[0].str == L"async:bc",
          "latest candidates not displayed");

    // ReservedProperty alone follows the same notification/response path.
    int before = notified;
    std::thread notification([&] {
      rime::Service::instance().Notify(latest.session, "property",
                                       "_refresh_ui=1");
      rime::Service::instance().Notify(latest.session, "property",
                                       "_refresh_ui=");
      rime::Service::instance().Notify(latest.session, "property", "other=1");
    });
    notification.join();
    Pump();
    Check(notified == before + 1, "reserved property dispatch");

    // The highlighted item changes even though the input and caret do not.
    old = latest;
    Check(Complete(old), "queue before in-menu navigation");
    Check(press(ibus::Down), "in-menu navigation was not handled");
    Pump();
    Check(applied == 2 && !Complete(old),
          "highlight change kept the old ticket");
    Check(boundaries.empty(), "menu navigation discarded committed context");

    key('g');
    old = latest;
    Check(Complete(old), "queue before document edit");
    Check(!press('v', ibus::CONTROL_MASK), "fixture swallowed paste");
    press('v', ibus::CONTROL_MASK | ibus::RELEASE_MASK);
    Pump();
    Check(applied == 2 && !Complete(old) &&
              boundaries == std::vector<std::string>{"edit"},
          "external edit failed to fence old work or notified twice");
    Check(!press('v', ibus::CONTROL_MASK) && boundaries.size() == 2,
          "repeated document edits must each notify the plugin");
    key('i');
    old = latest;
    Check(Complete(old), "queue before focus out");
    instance.FocusOut(0, ipc);
    Check(boundaries.size() == 3 && boundaries.back() == "focus",
          "filter not notified synchronously on focus loss");
    boundary_observer.disconnect();
    Pump();
    Check(applied == 2 && !Complete(old), "result survived focus loss");
    instance.FocusIn(0, ipc);
    key('d');
    old = latest;
    Check(Complete(old), "queue before session destruction");
    const auto closed_ipc = ipc;
    instance.RemoveSession(ipc);
    Pump();
    Check(applied == 2 && !Complete(old),
          "result survived session destruction");
    Check(!instance.RefreshContext(ipc, [](std::wstring&) { return true; }),
          "refresh revived destroyed session");

    ipc = instance.AddSession(buffer.data());
    instance.ClearComposition(ipc);
    key('e');
    old = latest;
    Check(ipc != closed_ipc, "new session reused a closed client ID");
    instance.FocusOut(0, closed_ipc);
    instance.FocusIn(0, closed_ipc);
    instance.UpdateInputPosition(RECT{}, closed_ipc);
    instance.ClearComposition(closed_ipc);
    instance.CommitComposition(closed_ipc);
    Check(instance.RefreshContext(ipc, [](std::wstring&) { return true; }) &&
              contexts.at(old.session)->input() == "e" && Complete(old),
          "late messages from a closed client disturbed the active session");
    instance.SetOption(ipc, "fixture_option", true);
    const auto option_job = latest;
    Check(option_job.session == old.session && option_job.ticket &&
              option_job.ticket != old.ticket && !Complete(old),
          "option change did not replace the old input generation");
    Check(Complete(option_job),
          "option notification invalidated its own query");
    Pump();

    const auto first_ipc = ipc;
    const auto first_session = option_job.session;
    ipc = instance.AddSession(buffer.data());
    Check(contexts.at(first_session)->get_property("_weasel_input_boundary") ==
              "focus",
          "opening a second session left the old work running");
    const auto second_ipc = ipc;
    key('f');
    const auto second_session = latest.session;
    instance.FocusIn(0, first_ipc);
    Check(contexts.at(second_session)->get_property("_weasel_input_boundary") ==
              "focus",
          "implicit session switch did not fence the previous context");
    instance.SetOption(first_ipc, "ascii_mode", true);
    const auto first_option_job = latest;
    queries.clear();
    Check(
        instance.RefreshContext(first_ipc, [](std::wstring&) { return true; }),
        "read first session to synchronize global ascii mode");
    Job second_option_job;
    for (const auto& query : queries) {
      if (query.input == "f") {
        Check(query.session == second_session && query.ticket,
              "cross-session option query captured the caller's identity");
        second_option_job = query;
      }
    }
    Check(second_option_job.ticket && first_option_job.session == first_session,
          "global option synchronization did not retranslate both sessions");
    instance.UpdateInputPosition(RECT{35, 80, 37, 92}, second_ipc);
    Check(
        instance.RefreshContext(first_ipc, [](std::wstring&) { return true; }),
        "a live background session took focus with its late layout");
    Check(Complete(first_option_job) && Complete(second_option_job),
          "global option refresh invalidated newly translated jobs");
    Pump();
    Check(displayed.cinfo.candies[0].str == L"async:e",
          "inactive session result replaced the active session candidates");
    instance.CommitComposition(second_ipc);
    instance.ClearComposition(second_ipc);
    Check(
        instance.RefreshContext(first_ipc, [](std::wstring&) { return true; }),
        "late background commit or clear took focus from the active session");
    instance.RemoveSession(second_ipc);
    ipc = first_ipc;
    instance.SetOption(ipc, "ascii_mode", false);
    instance.ClearComposition(ipc);
    key('h');
    Check(instance.ProcessKeyEvent(
              weasel::KeyEvent('h', ibus::Modifier::RELEASE_MASK), ipc,
              [](std::wstring&) { return true; }),
          "chord release was not handled");
    old = latest;
    Check(old.session == first_session && old.input == "h" && Complete(old),
          "key-up retranslation cancelled its newly captured ticket");
    Pump();
    Check(displayed.cinfo.candies[0].str == L"async:h",
          "chord-release candidates did not refresh without another key");
    old = latest;
    Check(Complete(old), "queue before maintenance");
    const int dispose_before = disposed;
    instance.StartMaintenance();
    Check(disposed == dispose_before + 1 && !Complete(old),
          "maintenance did not cancel accepted completion");
    instance.EndMaintenance();
    Check(!Complete(old), "old generation survived reinitialize");
    instance.Finalize();
    DestroyWindow(window);
    std::cout
        << "PASS: real librime 1.17.0, fallback, no-key reranking, key-up, "
           "rapid input, property refresh, focus, close, late results, "
           "maintenance, disposal, coalescing and loop suppression\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
  }
}
