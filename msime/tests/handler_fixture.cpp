// End-to-end, in-process test of the production Weasel async bridge.
// No named-pipe client, desktop input, visible window or real user profile.
#include <windows.h>
#include <atlbase.h>
#include <atlwin.h>
#include <wtl/atlapp.h>
#include <RimeWithWeasel.h>
#include <ResponseParser.h>
#include <WeaselAsync.h>
#include <rime/processor.h>
#include <rime/registry.h>
#include <algorithm>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <vector>

CAppModule _Module;
namespace {
namespace fs = std::filesystem;
RimeWithWeaselHandler* host;
WeaselAsyncApi* bridge;
RimeSessionId observed = 0;
DWORD ipc = 0;
int pushes = 0, wakes = 0;
bool wire_ok = true;
std::wstring first;
std::wstring commit;

void Check(bool ok, const char* message) {
  if (!ok)
    throw std::runtime_error(message);
}

// Read only the session selected by the production host. This processor
// never handles input, captures tickets, mutates candidates or posts work.
class Observer : public rime::Processor {
 public:
  explicit Observer(const rime::Ticket& ticket) : Processor(ticket) {}
  rime::ProcessResult ProcessKeyEvent(const rime::KeyEvent&) override {
    observed = bridge->current_session();
    return rime::kNoop;
  }
};

std::string Property(const char* key) {
  char value[512] = {};
  rime_get_api()->get_property(observed, key, value, sizeof(value));
  return value;
}

void Sample() {
  rime_get_api()->set_property(observed, "test_sample", "1");
}

void Decode(std::wstring& data, bool push) {
  weasel::Context panel;
  weasel::Status status;
  weasel::Config config;
  weasel::UIStyle style;
  std::wstring text;
  weasel::ResponseParser parser(&text, &panel, &status, &config, &style);
  wire_ok &= parser(data.data(), static_cast<UINT>(data.size()));
  if (push)
    wire_ok &= text.empty();
  else
    commit = text;
  first = panel.cinfo.candies.empty() ? L"" : panel.cinfo.candies[0].str;
}

LRESULT CALLBACK OnMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_WEASEL_ASYNC_UI) {
    ++wakes;
    host->ProcessAsyncNotifications();
    return 0;
  }
  if (msg == WM_WEASEL_ASYNC_CLIENT) {
    ++pushes;
    std::wstring data;
    wire_ok &= static_cast<DWORD>(wp) == ipc;
    if (host->RefreshContext(static_cast<DWORD>(wp), [&](std::wstring& line) {
          data += line;
          return true;
        })) {
      Decode(data, true);
    } else {
      wire_ok = false;
    }
    return 0;
  }
  return DefWindowProc(hwnd, msg, wp, lp);
}

void Pump() {
  MSG msg;
  while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
    TranslateMessage(&msg);
    DispatchMessage(&msg);
  }
  Check(wire_ok, "bad session, commit or wire response");
}

template <class F>
void Wait(F ready, const char* message) {
  auto deadline = GetTickCount64() + 5000;
  do {
    Pump();
    if (ready())
      return;
    Sleep(1);
  } while (GetTickCount64() < deadline);
  throw std::runtime_error(message);
}

bool Key(UINT code, UINT mask = 0) {
  std::wstring data;
  const bool handled = !!host->ProcessKeyEvent(weasel::KeyEvent(code, mask),
                                               ipc, [&](std::wstring& line) {
                                                 data += line;
                                                 return true;
                                               });
  Decode(data, false);
  Check(wire_ok && observed, "invalid key response or missing host session");
  return handled;
}

void Type(const std::string& code) {
  host->ClearComposition(ipc);
  Pump();
  for (auto ch : code)
    Check(Key(ch), "key unexpectedly passed through");
  const char* input = rime_get_api()->get_input(observed);
  Check(input && code == input, "host input changed");
}

void WaitPosted() {
  // Keep the posted worker result queued while changing a dependency.
  Check(Property("msime_status") == "async-pending", "expected pending answer");
  MSG message;
  const auto deadline = GetTickCount64() + 5000;
  do {
    if (PeekMessage(&message, nullptr, WM_WEASEL_ASYNC_UI, WM_WEASEL_ASYNC_UI,
                    PM_NOREMOVE))
      return;
    Sleep(1);
  } while (GetTickCount64() < deadline);
  throw std::runtime_error("worker did not post");
}

template <class F>
void DiscardPosted(F change, const char* message) {
  WaitPosted();
  Sample();
  const int before = pushes;
  const auto completed = Property("test_completed");
  const int cancelled = std::stoi(Property("test_cancelled"));
  change();
  Pump();
  Sample();
  Check(pushes == before && Property("test_limit") == "0" &&
            Property("test_completed") == completed &&
            std::stoi(Property("test_cancelled")) == cancelled + 1,
        message);
}

void Settled() {
  Wait(
      [] {
        auto status = Property("msime_status");
        return status == "async-cached" || status == "async-unchanged";
      },
      "review did not settle");
}

void WaitPrefill(int expected) {
  Wait(
      [=] {
        Sample();
        return std::stoi(Property("test_small_prefill")) >= expected &&
               std::stoi(Property("test_large_prefill")) >= expected;
      },
      "both workers did not prefill");
}

void Exercise() {
  host->SetOption(ipc, "ascii_mode", false);
  host->SetOption(ipc, "inflexible", false);
  host->SetOption(ipc, "msime_disabled", false);
  host->SetOption(ipc, "msime_personal_disabled", true);
  host->SetOption(ipc, "msime_contextual_disabled", false);
  host->FocusIn(0, ipc);
  // Wait for the large worker's first real answer during cold loading.
  Type("nidek");
  Settled();
  Type("mytmt");
  char schema[64] = {};
  Check(rime_get_api()->get_current_schema(observed, schema, sizeof(schema)) &&
            std::string(schema) == "moran",
        "Moran schema not selected");
  Check(Property("msime_status") == "async-pending" &&
            Property("msime_fast_status") == "scored",
        "both models required");
  Check(first == L"明填", "unexpected real 8M decision");
  const int count = pushes;
  WaitPosted();
  // No-op menu movement, an out-of-range selection and an unhandled
  // modifier must not invalidate this already-posted answer.
  const auto ignore = [](std::wstring&) { return true; };
  Check(!host->HighlightCandidateOnCurrentPage(0, ipc, ignore),
        "repeated highlight changed selection");
  Check(!host->ChangePage(true, ipc, ignore), "went before the first page");
  host->SelectCandidateOnCurrentPage(1000, ipc);
  Check(!Key(ibus::Control_L), "unexpected consumed modifier");
  Wait([&] { return pushes > count; }, "25M result did not reach client");
  Check(pushes == count + 1 && first == L"名填" &&
            Property("msime_status") == "async-cached",
        "25M did not replace provisional answer");
  std::cout
      << "PASS 8M -> 25M across no-op highlighting, paging and modifier\n";
  Key(ibus::Control_L, ibus::RELEASE_MASK);
  const auto before = pushes;
  Type("mytmtmqizfmeyh");
  Settled();
  Check(first == L"明天天气怎么样", "unexpected sentence result");
  Check(pushes == before && Property("msime_status") == "async-unchanged",
        "identical decision did not avoid recomposition");
  Check(Key('1') && commit == L"明天天气怎么样", "digit selection commit");
  Key('1', ibus::RELEASE_MASK);
  WaitPrefill(1);
  Check(Key(',') && commit == L"，", "punctuation commit");
  Key(',', ibus::RELEASE_MASK);
  WaitPrefill(2);
  Type("tlwj");
  Sample();
  Check(Property("test_context") == "明天天气怎么样，",
        "commit/release/punctuation context mismatch");
  Settled();
  std::cout
      << "PASS unchanged review, digit release, punctuation, dual prefill\n";
  Type("mytmtmq");
  DiscardPosted([] { host->FocusOut(0, ipc); }, "stale work after focus loss");
  Check(Property("_weasel_input_boundary") == "focus",
        "missing focus boundary");
  host->FocusIn(0, ipc);
  // Avoid the learned first sentence, now protected by the user dictionary.
  Type("mytmtmqizf");
  Sample();
  Check(Property("test_context").empty(), "old context survived focus loss");
  Settled();
  Check(Key('1') && !commit.empty(), "second commit");
  Check(!Key(ibus::Left), "idle left arrow must pass through");
  Sample();
  Check(Property("_weasel_input_boundary") == "edit" &&
            Property("test_limit") == "0",
        "unhandled edit boundary");
  Type("jntmw");
  Sample();
  Check(Property("test_context").empty(), "old context survived edit");
  DiscardPosted([] { host->FocusOut(weasel::kDocumentChanged, ipc); },
                "stale work after document change");
  Check(Property("_weasel_input_boundary") == "focus",
        "missing document boundary");
  Type("mytmt");
  Settled();
  Check(first == L"名填", "review lost after changing document");
  Check(Key('1') && commit == L"名填", "reviewed selection did not commit");
  Type("jntmwjuhii");
  DiscardPosted([] { host->SetOption(ipc, "sensitive", true); },
                "stale work after sensitive mode");
  std::cout << "PASS focus, external edit, document, reviewed commit, "
               "sensitive mode\n"
            << "observed wakes=" << wakes << " refreshes=" << pushes
            << " completed=" << Property("test_completed")
            << " cancelled=" << Property("test_cancelled")
            << " prefill_8m=" << Property("test_small_prefill")
            << " prefill_25m=" << Property("test_large_prefill") << '\n';
}

bool LoadedFrom(const fs::path& path) {
  const auto module = GetModuleHandleW(path.filename().c_str());
  wchar_t file[MAX_PATH] = {};
  return module && GetModuleFileNameW(module, file, MAX_PATH) &&
         fs::equivalent(file, path);
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc != 2)
    return 2;
  const auto root = fs::absolute(argv[1]);
  if (!fs::is_regular_file(root / "isolated-msime-fixture") ||
      !fs::equivalent(fs::temp_directory_path(), root / "temp") ||
      !LoadedFrom(root / "cmake" / "Release" / "rime.dll"))
    return 3;
  const auto shared = (root / "shared").u8string();
  const auto user = (root / "user").u8string();
  const auto logs = (root / "logs").u8string();
  RIME_STRUCT(RimeTraits, traits);
  traits.shared_data_dir = shared.c_str();
  traits.user_data_dir = user.c_str();
  traits.log_dir = logs.c_str();
  traits.app_name = "rime.msime-fixture";
  weasel::UI ui;  // Never call Create, the only HWND is message-only.
  RimeWithWeaselHandler handler(&ui, &traits);
  host = &handler;
  WNDCLASS wc = {};
  wc.lpfnWndProc = OnMessage;
  wc.hInstance = GetModuleHandle(nullptr);
  wc.lpszClassName = L"MsimeHandlerFixture";
  RegisterClass(&wc);
  auto window = CreateWindowEx(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0,
                               HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
  if (!window)
    return 4;
  handler.SetAsyncWakeup(
      [window] { return !!PostMessage(window, WM_WEASEL_ASYNC_UI, 0, 0); });
  handler.Initialize();
  int result = 0;
  auto api = rime_get_api();
  try {
    char directory[2048] = {};
    api->get_user_data_dir_s(directory, sizeof(directory));
    Check(fs::equivalent(fs::u8path(directory), root / "user"),
          "unexpected Rime data directory");
    auto module = api->find_module("weasel_async");
    Check(module && module->get_api, "missing Weasel module");
    bridge = reinterpret_cast<WeaselAsyncApi*>(module->get_api());
    Check(RIME_PROVIDED(bridge, post), "incompatible bridge");
    rime::Registry::instance().Register("observe_host",
                                        new rime::Component<Observer>);
    const std::wstring info =
        L"session.client_app=msime-fixture.exe\nsession.notification_window=" +
        std::to_wstring(
            static_cast<UINT32>(reinterpret_cast<UINT_PTR>(window))) +
        L"\n.\n";
    std::vector<wchar_t> buffer(WEASEL_IPC_BUFFER_LENGTH);
    std::copy(info.begin(), info.end(), buffer.begin());
    ipc = handler.AddSession(buffer.data());
    Check(ipc, "unable to create test session");
    Check(LoadedFrom(root / "user" / "lua" / "msime_native_v3.dll"),
          "expected packaged plugin");
    Exercise();
  } catch (const std::exception& e) {
    std::cerr << "FAIL " << e.what() << " wakes=" << wakes
              << " pushes=" << pushes;
    if (observed)
      std::cerr << " status=" << Property("msime_status")
                << " fast=" << Property("msime_fast_status")
                << " input=" << api->get_input(observed);
    std::cerr << '\n';
    result = 1;
  }
  if (ipc)
    handler.RemoveSession(ipc);
  handler.Finalize();
  DestroyWindow(window);
  return result;
}
