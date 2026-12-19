#include "stdafx.h"
#include "WeaselTSF.h"
#include "CandidateList.h"
#include "LanguageBar.h"
#include "Compartment.h"
#include "TsfHostStubs.h"

#include <cstdlib>
#include <deque>
#include <functional>
#include <iostream>
#include <vector>

HINSTANCE g_hInst = GetModuleHandle(nullptr);

namespace {
constexpr DWORD kSession = 17;
constexpr TfEditCookie kCookie = 44;
constexpr LPARAM kRelease = static_cast<LPARAM>(0x80000000u);
HostContext context;
HostDocument document;
HostThread manager;
HWND window;
int requests = 0, pulls = 0, timers = 0, sent = 0, reconnects = 0;
std::wstring response, commits, preedit;
bool composing = false, disabled = false, synchronous = false;
bool disconnected = false;
enum Failure { Deny, DenySession, Cancel };
std::deque<Failure> failures;
using Edits = std::vector<com_ptr<ITfEditSession>>;
Edits keys, refreshes;
std::function<void()> language_hook, start_hook, focus_hook, keyboard_hook;
const std::wstring kCommit =
    L"action=commit,status\ncommit=甲\nstatus.composing=0\n.\n";
const std::wstring kPreedit =
    L"action=ctx,status,config\nctx.preedit=yi\nstatus.composing=1\n"
    L"config.inline_preedit=1\n.\n";

void Check(bool value, const char* message) {
  if (!value) {
    std::cerr << "FAIL: " << message << std::endl;
    std::exit(1);
  }
}
void CheckWrite(ITfContext* target, TfEditCookie cookie) {
  Check(target == &context && cookie == kCookie, "wrong context or cookie");
}
void RunOnce(std::function<void()>& hook) {
  if (hook)
    std::exchange(hook, {})();
}
void Pump(DWORD ms = 0) {
  const auto start = GetTickCount64();
  do {
    MSG msg;
    while (PeekMessage(&msg, window, 0, 0, PM_REMOVE)) {
      if (msg.message == WM_TIMER)
        ++timers;
      DispatchMessage(&msg);
    }
    if (!ms)
      break;
    Sleep(1);
  } while (GetTickCount64() - start < ms);
}
void Wake(DWORD id = kSession) {
  Check(PostMessage(window, WM_WEASEL_ASYNC_CLIENT, id, 0), "post refresh");
  Pump();
}
void Grant(Edits& edits, size_t index = 0) {
  Check(index < edits.size(), "expected pending edit");
  auto edit = edits[index];
  edits.erase(edits.begin() + index);
  Check(edit->DoEditSession(kCookie) == S_OK, "edit failed");
}
}  // namespace

STDMETHODIMP HostContext::RequestEditSession(TfClientId id,
                                             ITfEditSession* edit,
                                             DWORD flags,
                                             HRESULT* result) {
  Check(id == 2 && (flags & TF_ES_READWRITE), "unexpected lock type");
  if (flags & TF_ES_ASYNC) {
    ++requests;
    if (!failures.empty()) {
      auto mode = failures.front();
      failures.pop_front();
      *result = mode == DenySession ? E_FAIL : TF_S_ASYNC;
      // No AddRef simulates a host cancelling the pending session.
      return mode == Deny ? E_FAIL : S_OK;
    }
    refreshes.emplace_back(edit);
  } else if (synchronous) {
    *result = edit->DoEditSession(kCookie);
    return S_OK;
  } else {
    keys.emplace_back(edit);
  }
  *result = TF_S_ASYNC;
  return S_OK;
}
STDMETHODIMP HostThread::GetFocus(ITfDocumentMgr** target) {
  *target = &document;
  RunOnce(focus_hook);
  return S_OK;
}
STDMETHODIMP HostDocument::GetTop(ITfContext** target) {
  *target = &context;
  return S_OK;
}

// Supply an apartment, fake edit effects and an in-memory IPC peer. The
// actual message-only window, TSF requests, key handling and response parser
// are production code. No registered text service or desktop input is used.
CCandidateList::CCandidateList(com_ptr<WeaselTSF>) : _cRef(1) {}
CCandidateList::~CCandidateList() = default;
STDMETHODIMP_(ULONG) CCandidateList::AddRef() {
  return ++_cRef;
}
STDMETHODIMP_(ULONG) CCandidateList::Release() {
  auto count = --_cRef;
  if (!count)
    delete this;
  return count;
}
weasel::UIStyle& CCandidateList::style() {
  return _style;
}

WeaselTSF::WeaselTSF()
    : _fTestKeyDownPending(FALSE),
      _fTestKeyUpPending(FALSE),
      _cRef(1),
      _fCUASWorkaroundEnabled(FALSE) {
  _cand.Attach(new CCandidateList(nullptr));
}
WeaselTSF::~WeaselTSF() {
  Check(_cRef == 1, "leaked session reference");
}
STDMETHODIMP_(ULONG) WeaselTSF::AddRef() {
  return ++_cRef;
}
STDMETHODIMP_(ULONG) WeaselTSF::Release() {
  return --_cRef;
}
STDMETHODIMP WeaselTSF::Activate(ITfThreadMgr* mgr, TfClientId id) {
  _tfClientId = id;
  _pThreadMgr = mgr;
  _pTextEditSinkContext = &context;
  _hasFocus = true;
  Check(_CreateAsyncWindow(), "create message-only window");
  window = _asyncWindow;
  return S_OK;
}
STDMETHODIMP WeaselTSF::Deactivate() {
  _hasFocus = false;
  _ResetPendingEdits();
  _DestroyAsyncWindow();
  _pThreadMgr = nullptr;
  return S_OK;
}
void WeaselTSF::_UpdateLanguageBar(weasel::Status) {
  RunOnce(language_hook);
}
void WeaselTSF::_AbortComposition(bool) {
  _ClearComposition();
  composing = false;
}
BOOL WeaselTSF::_IsComposing() {
  return composing;
}
BOOL WeaselTSF::_IsKeyboardOpen() {
  return TRUE;
}
BOOL WeaselTSF::_IsKeyboardDisabled() {
  RunOnce(keyboard_hook);
  return disabled;
}
bool WeaselTSF::_EnsureServerConnected() {
  if (disconnected)
    Check(SetTimer(_asyncWindow, kReconnectTimer, 10, nullptr) != 0,
          "schedule delayed reconnect");
  return !disconnected;
}
void WeaselTSF::_Reconnect() {
  _ResetPendingEdits();
  ++reconnects;
  disconnected = false;
}
void WeaselTSF::_StartComposition(com_ptr<ITfContext> target,
                                  BOOL,
                                  TfEditCookie ec) {
  CheckWrite(target, ec);
  composing = true;
  RunOnce(start_hook);
}
void WeaselTSF::_EndComposition(com_ptr<ITfContext> target,
                                BOOL,
                                BOOL,
                                TfEditCookie ec) {
  CheckWrite(target, ec);
  composing = false;
}
BOOL WeaselTSF::_ShowInlinePreedit(com_ptr<ITfContext> target,
                                   const std::shared_ptr<weasel::Context> data,
                                   TfEditCookie ec) {
  CheckWrite(target, ec);
  preedit = data->preedit.str;
  return TRUE;
}
BOOL WeaselTSF::_UpdateCompositionWindow(com_ptr<ITfContext> target,
                                         TfEditCookie ec) {
  CheckWrite(target, ec);
  _FlushPendingUI();
  return TRUE;
}
void WeaselTSF::_FlushPendingUI() {
  if (_hasPendingUI && _pendingUIContext) {
    preedit = _pendingUIContext->preedit.str;
    _hasPendingUI = false;
    _pendingUIContext.reset();
  }
}
void WeaselTSF::_UpdateUI(const weasel::Context&, const weasel::Status&) {}
BOOL WeaselTSF::_InsertText(com_ptr<ITfContext> target,
                            const std::wstring& text,
                            TfEditCookie ec) {
  CheckWrite(target, ec);
  commits += text;
  return TRUE;
}

weasel::Client::Client() : m_pImpl(nullptr) {}
weasel::Client::~Client() = default;
bool weasel::Client::GetResponseData(ResponseHandler fn) {
  return !response.empty() &&
         fn(response.data(), static_cast<DWORD>(response.size()));
}
bool weasel::Client::Echo() {
  return !disconnected;
}
bool weasel::Client::IsSession(DWORD id) const {
  return id == kSession;
}
void weasel::Client::FocusOut() {}
void weasel::Client::FocusIn() {}
bool weasel::Client::ClearComposition() {
  response.clear();
  return true;
}
bool weasel::Client::RefreshContext() {
  ++pulls;
  response =
      L"action=status,ctx,config\nstatus.composing=1\n"
      L"ctx.preedit=refreshed\nconfig.inline_preedit=1\n.\n";
  return true;
}
bool weasel::Client::ProcessKeyEvent(weasel::KeyEvent const& event) {
  ++sent;
  response = (event.mask & ibus::RELEASE_MASK) ? kPreedit : kCommit;
  return true;
}
bool ConvertKeyEvent(UINT key,
                     KeyInfo info,
                     const LPBYTE,
                     weasel::KeyEvent& out) {
  out.keycode = static_cast<unsigned short>(key);
  out.mask = info.isKeyUp ? ibus::RELEASE_MASK : 0;
  return key != 0;
}

int main() {
  WeaselTSF service;
  service.Activate(&manager, 2);
  auto key = [&](const std::wstring& data) {
    response = data;
    service._UpdateComposition(&context);
  };
  auto refocus = [&] {
    service.OnSetFocus(FALSE);
    service.OnSetFocus(TRUE);
  };
  key(kCommit);
  key(kPreedit);
  Wake();
  Wake();
  Pump(100);
  Check(!timers && !pulls && !requests, "polled while keys pending");
  Grant(keys, 1);
  Grant(keys);
  Pump();
  Check(commits == L"甲" && preedit == L"yi" && requests == 1,
        "reverse grants lost an edit or refresh");
  Wake();
  Check(requests == 1, "duplicate pending refresh");
  Grant(refreshes);
  Check(pulls == 1 && preedit == L"refreshed", "no pull after grant");
  Wake();
  key(kPreedit);
  Grant(refreshes);
  Check(pulls == 1, "refresh overtook normal key");
  Grant(keys);
  Pump();
  Grant(refreshes);
  Check(pulls == 2, "delayed async edit not resumed");
  key(kCommit);
  Wake();
  keys.clear();
  Pump();
  Check(refreshes.size() == 1 && commits == L"甲", "cancelled key lost wakeup");
  Grant(refreshes);

  for (bool recover : {true, false}) {
    failures = {Deny, DenySession, Cancel};
    if (!recover)
      failures.push_back(Deny);
    int start = requests, before = timers;
    Wake();
    const auto deadline = GetTickCount64() + 3000;
    while (requests < start + 4 && GetTickCount64() < deadline)
      Pump(5);
    Pump(100);
    Check(requests == start + 4 && timers == before + 3 &&
              !refreshes.empty() == recover,
          "incorrect retry limit, result or backoff");
    if (recover)
      Grant(refreshes);
  }
  Wake(999);
  Check(refreshes.empty(), "wrong session accepted");
  Wake();
  int before = pulls;
  refocus();
  Grant(refreshes);
  Check(pulls == before, "old context refreshed after focus loss");

  BOOL eaten = FALSE;
  service.OnTestKeyDown(&context, 'A', 0, &eaten);
  service.OnTestKeyDown(&context, 'A', 0, &eaten);
  service.OnKeyDown(&context, 'A', 0, &eaten);
  service.OnTestKeyUp(&context, 'A', kRelease, &eaten);
  service.OnKeyUp(&context, 'A', kRelease, &eaten);
  Check(sent == 2 && keys.size() == 2, "duplicate tested key");
  Grant(keys);
  Grant(keys);
  Check(commits == L"甲甲" && preedit == L"yi", "tested key reply loss");
  service.OnKeyDown(&context, 'A', 0, &eaten);
  service.OnKeyUp(&context, 'A', kRelease, &eaten);
  Check(sent == 4 && keys.size() == 2, "keyup lost behind pending keydown");
  Grant(keys, 1);
  Grant(keys);
  Check(commits == L"甲甲甲" && preedit == L"yi", "standalone key reply loss");
  disabled = true;
  service.OnKeyDown(&context, 'A', 0, &eaten);
  disabled = false;
  service.OnKeyDown(&context, 0, 0, &eaten);
  keyboard_hook = refocus;
  service.OnKeyDown(&context, 'A', 0, &eaten);
  Check(sent == 4 && keys.empty(), "bypassed key replayed a response");
  synchronous = true;
  language_hook = refocus;
  service.OnTestKeyDown(&context, 'A', 0, &eaten);
  service.OnKeyDown(&context, 'B', 0, &eaten);
  service.OnKeyUp(&context, 'B', kRelease, &eaten);
  synchronous = false;
  Check(sent == 7 && commits == L"甲甲甲甲" && preedit == L"yi" && keys.empty(),
        "synchronous focus change swallowed the next key");

  key(kCommit);
  key(kPreedit);
  const auto prior = commits;
  language_hook = refocus;
  Grant(keys, 1);
  Grant(keys);
  Check(commits == prior, "language bar reentry applied obsolete commit");
  key(kPreedit);
  Grant(keys);
  Wake();
  before = pulls;
  focus_hook = refocus;
  Grant(refreshes);
  Check(pulls == before, "GetFocus reentry allowed obsolete pull");
  key(kCommit);
  start_hook = refocus;
  Grant(keys);
  Check(commits == prior, "composition start reentry inserted stale text");
  key(kPreedit);
  service._AbortComposition();
  Grant(keys);
  Check(!composing, "explicit cancellation resurrected preedit");
  key(kCommit);
  disconnected = true;
  service.OnKeyDown(&context, 'A', 0, &eaten);
  const auto deadline = GetTickCount64() + 3000;
  while (!reconnects && GetTickCount64() < deadline)
    Pump(5);
  Grant(keys);
  Check(reconnects == 1 && commits == prior, "reused session applied old key");
  key(kCommit);
  service.Deactivate();
  Grant(keys);
  Check(commits == prior, "late grant applied after deactivation");
  std::cout
      << "PASS: TSF edits, delayed grants, retries, focus and cancellation\n";
}
