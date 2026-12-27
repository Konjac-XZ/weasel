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
#include <set>
#include <vector>

HINSTANCE g_hInst = GetModuleHandle(nullptr);

namespace {
constexpr DWORD kSession = 17;
constexpr TfEditCookie kCookie = 44;
constexpr TfEditCookie kOtherCookie = 45;
constexpr LPARAM kRelease = static_cast<LPARAM>(0x80000000u);
struct SelectionContext : HostContext {
  BOOL our_write = TRUE;
  HRESULT write_status = S_OK;
  TfClientId checked_id = 0;
  std::function<void()> write_hook;
  STDMETHODIMP InWriteSession(TfClientId id, BOOL* owned) override {
    checked_id = id;
    *owned = our_write;
    if (write_hook)
      std::exchange(write_hook, {})();
    return write_status;
  }
};
SelectionContext context;
HostContext other_context, popup_context;
HostDocument document, other_document, same_document;
HostContext* write_target = &context;
HostContext* composition_owner = nullptr;
HostDocument* focused_document = &document;
HostThread manager;
HostRange selection;
HostComposition active, replacement;
HWND window;
int requests = 0, pulls = 0, timers = 0, sent = 0, reconnects = 0;
int document_changes = 0, selection_reads = 0;
std::set<DWORD> sinks;
int cleared = 0, clears_at_last_key = 0;
bool original_disconnected = false;
bool layout_only = false;
std::wstring response, commits, preedit;
bool composing = false, disabled = false, synchronous = false;
bool disconnected = false;
enum Failure { Deny, DenySession, Cancel };
std::deque<Failure> failures;
using Edits = std::vector<com_ptr<ITfEditSession>>;
Edits keys, refreshes;
std::function<void()> language_hook, start_hook, focus_hook, keyboard_hook;
std::function<void()> document_hook, abort_hook;
std::function<void()> top_hook, advise_hook, unadvise_hook;
std::function<void()> selection_hook, compare_hook, notify_hook;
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
  Check(target == write_target &&
            cookie == (write_target == &context ? kCookie : kOtherCookie),
        "wrong context or cookie");
  Check(!composing || composition_owner == target, "mixed document ranges");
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
void Grant(Edits& edits, size_t index = 0, TfEditCookie cookie = kCookie) {
  Check(index < edits.size(), "expected pending edit");
  auto edit = edits[index];
  edits.erase(edits.begin() + index);
  Check(edit->DoEditSession(cookie) == S_OK, "edit failed");
}
}  // namespace

struct HostSource : HostStub<ITfSource> {
  STDMETHODIMP AdviseSink(REFIID iid, IUnknown*, DWORD* cookie) override {
    if (layout_only && iid == IID_ITfTextEditSink)
      return E_NOINTERFACE;
    static DWORD serial = 0;
    sinks.insert(*cookie = ++serial);
    RunOnce(advise_hook);
    return S_OK;
  }
  STDMETHODIMP UnadviseSink(DWORD cookie) override {
    Check(sinks.erase(cookie) == 1, "invalid sink removal");
    RunOnce(unadvise_hook);
    return S_OK;
  }
};
STDMETHODIMP HostContext::QueryInterface(REFIID iid, void** out) {
  static HostSource source;
  if (iid != IID_ITfSource)
    return E_NOINTERFACE;
  *out = static_cast<ITfSource*>(&source);
  source.AddRef();
  return S_OK;
}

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
    *result = edit->DoEditSession(this == &context ? kCookie : kOtherCookie);
    return S_OK;
  } else {
    keys.emplace_back(edit);
  }
  *result = TF_S_ASYNC;
  return S_OK;
}
STDMETHODIMP HostThread::GetFocus(ITfDocumentMgr** target) {
  *target = focused_document;
  RunOnce(focus_hook);
  return S_OK;
}
STDMETHODIMP HostContext::GetDocumentMgr(ITfDocumentMgr** target) {
  RunOnce(document_hook);
  *target = nullptr;
  if (this == &context && original_disconnected)
    return TF_E_DISCONNECTED;
  *target = this == &context         ? &document
            : this == &popup_context ? &same_document
                                     : &other_document;
  (*target)->AddRef();
  return S_OK;
}
STDMETHODIMP HostContext::GetSelection(TfEditCookie ec,
                                       ULONG index,
                                       ULONG count,
                                       TF_SELECTION* out,
                                       ULONG* returned) {
  ++selection_reads;
  Check(this == &context && ec == kCookie && index == TF_DEFAULT_SELECTION &&
            count == 1,
        "selection queried in the wrong context");
  out->range = &selection;
  selection.AddRef();
  *returned = 1;
  return S_OK;
}
STDMETHODIMP HostRange::CompareStart(TfEditCookie ec,
                                     ITfRange* other,
                                     TfAnchor anchor,
                                     LONG* result) {
  Check(ec == kCookie && other == &selection && anchor == TF_ANCHOR_START,
        "invalid start comparison");
  *result = start - selection.start;
  RunOnce(compare_hook);
  return start_status;
}
STDMETHODIMP HostRange::CompareEnd(TfEditCookie ec,
                                   ITfRange* other,
                                   TfAnchor anchor,
                                   LONG* result) {
  Check(ec == kCookie && other == &selection && anchor == TF_ANCHOR_END,
        "invalid end comparison");
  *result = end - selection.end;
  return end_status;
}
STDMETHODIMP HostDocument::QueryInterface(REFIID iid, void** target) {
  *target = nullptr;
  if (iid != IID_IUnknown && iid != IID_ITfDocumentMgr)
    return E_NOINTERFACE;
  auto* doc = this == &same_document && iid == IID_IUnknown ? &document : this;
  *target = static_cast<ITfDocumentMgr*>(doc);
  doc->AddRef();
  return S_OK;
}
STDMETHODIMP HostDocument::GetTop(ITfContext** target) {
  RunOnce(top_hook);
  *target = this == &document        ? &context
            : this == &same_document ? &popup_context
                                     : &other_context;
  return S_OK;
}
struct HostRecord : HostStub<ITfEditRecord> {
  int queried = 0;
  BOOL moved = FALSE;
  STDMETHODIMP GetSelectionStatus(BOOL* changed) override {
    ++queried;
    RunOnce(selection_hook);
    *changed = moved;
    return S_OK;
  }
  STDMETHODIMP GetTextAndPropertyUpdates(DWORD,
                                         const GUID**,
                                         ULONG,
                                         IEnumTfRanges**) override {
    return E_NOTIMPL;
  }
};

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
    : _dwTextEditSinkCookie(TF_INVALID_COOKIE),
      _dwTextLayoutSinkCookie(TF_INVALID_COOKIE),
      _fTestKeyDownPending(FALSE),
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
  _deactivating = true;
  _hasFocus = false;
  _InitTextEditSink(nullptr);
  _DestroyAsyncWindow();
  _pEditSessionContext.Release();
  _detachedEditDocument.Release();
  _pThreadMgr = nullptr;
  _deactivating = false;
  return S_OK;
}
void WeaselTSF::_UpdateLanguageBar(weasel::Status) {
  RunOnce(language_hook);
}
void WeaselTSF::_AbortComposition(bool) {
  _ClearComposition();
  _pComposition.Release();
  composing = false;
  composition_owner = nullptr;
  RunOnce(abort_hook);
}
BOOL WeaselTSF::_IsComposing() {
  return composing;
}
void WeaselTSF::_SetComposition(com_ptr<ITfComposition> composition) {
  _pComposition = composition;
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
  _pComposition = &active;
  composition_owner = static_cast<HostContext*>(target.p);
  RunOnce(start_hook);
}
void WeaselTSF::_EndComposition(com_ptr<ITfContext> target,
                                BOOL,
                                BOOL,
                                TfEditCookie ec) {
  CheckWrite(target, ec);
  composing = false;
  _pComposition.Release();
  composition_owner = nullptr;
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
com_ptr<ITfContext> WeaselTSF::_GetUIContextDocument() {
  return nullptr;
}
void WeaselTSF::_ShowUI() {}
void WeaselTSF::_HideUI() {}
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
void weasel::Client::NotifyDocumentChange() {
  ++document_changes;
  RunOnce(notify_hook);
}
bool weasel::Client::ClearComposition() {
  ++cleared;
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
  clears_at_last_key = cleared;
  response = (event.mask & ibus::RELEASE_MASK) ? kPreedit : kCommit;
  return true;
}
bool ConvertKeyEvent(UINT key,
                     KeyInfo info,
                     const LPBYTE,
                     weasel::KeyEvent& out) {
  out.keycode =
      key == VK_SHIFT ? ibus::Shift_L : static_cast<unsigned short>(key);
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
  // Simulate a host retaining the write lock for an entire typing burst.
  // Grant the last request first and deliver every stale callback afterward.
  std::wstring expected;
  for (int i = 0; i < 128; ++i) {
    auto fragment = std::to_wstring(i) + L"甲";
    expected += fragment;
    key(L"action=commit,status\ncommit=" + fragment +
        L"\nstatus.composing=0\n.\n");
  }
  Check(commits.empty() && keys.size() == 128, "burst escaped edit lock");
  Grant(keys, keys.size() - 1);
  Check(commits == expected, "burst reordered or lost commits");
  while (!keys.empty())
    Grant(keys);
  Check(commits == expected, "late callbacks duplicated commits");
  commits.clear();
  key(kCommit);
  key(kPreedit);
  service.OnSetFocus(&document, nullptr);
  service.OnSetFocus(&document, &document);
  Check(document_changes == 0, "duplicate focus sent a document boundary");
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
  key(kPreedit);
  Grant(keys);
  Check(composing, "preedit before temporary switch");
  Wake();
  before = pulls;
  service.OnSetFocus(&document, &document);
  Grant(refreshes);
  Check(document_changes == 0 && composing && pulls == before + 1,
        "same-document focus discarded live preedit or refresh");
  Wake();
  before = pulls;
  layout_only = true;
  service.OnSetFocus(&other_document, &document);
  Check(sinks.size() == 1, "partial advice should leave a single layout sink");
  layout_only = false;
  service.OnSetFocus(&document, &other_document);
  Grant(refreshes);
  Check(document_changes == 2 && composing && pulls == before &&
            sinks.size() == 2,
        "temporary document change cleared preedit or kept old sinks/refresh");
  key(kCommit);
  service.OnSetFocus(&other_document, &document);
  service.OnSetFocus(&document, &other_document);
  Grant(keys);
  Check(document_changes == 4 && commits == prior && composing,
        "same-thread document switch did not fence the old commit");
  key(kCommit);
  service.OnSetFocus(nullptr, &document);
  service.OnSetFocus(&document, nullptr);
  Grant(keys);
  Check(document_changes == 5 && commits == prior && composing,
        "lost or duplicated a document boundary through null focus");

  const auto switch_to = [&](HostDocument* next) {
    auto previous = std::exchange(focused_document, next);
    service.OnSetFocus(next, previous);
  };
  const auto original_clears = cleared;
  const auto original_keys = sent;
  HostRecord record;
  // A transient popup can supply a different ITfContext and even a different
  // interface pointer for the very same document manager.
  switch_to(&same_document);
  service.OnKeyDown(&popup_context, 'P', 0, &eaten);
  Check(!eaten && composing && cleared == original_clears &&
            sent == original_keys && document_changes == 5,
        "popup replaced the composing document");
  switch_to(&document);
  Wake();
  const auto original_pulls = pulls;
  key(kCommit);
  switch_to(&other_document);
  service.OnEndEdit(&other_context, kOtherCookie, &record);
  service.OnLayoutChange(&other_context, TF_LC_CHANGE, nullptr);
  Check(!record.queried, "layout or selection handler mixed documents");
  service.OnKeyUp(&other_context, 'A', kRelease, &eaten);
  service.OnKeyDown(&other_context, VK_SHIFT, 0, &eaten);
  disabled = true;
  service.OnKeyDown(&other_context, 'D', 0, &eaten);
  disabled = false;
  service.OnKeyDown(&context, 'L', 0, &eaten);
  Check(!eaten && composing && cleared == original_clears &&
            sent == original_keys,
        "release, modifier, disabled or stale key discarded the old preedit");
  document_hook = [&] { switch_to(&document); };
  service.OnKeyDown(&other_context, 'R', 0, &eaten);
  Check(!eaten && sent == original_keys && composing &&
            cleared == original_clears,
        "a focus change inside GetDocumentMgr sent a stale key");
  switch_to(nullptr);
  switch_to(&other_document);
  // The old host may have detached A before B receives its first key.
  original_disconnected = true;
  write_target = &other_context;
  service.OnTestKeyDown(&other_context, 'B', 0, &eaten);
  service.OnKeyDown(&other_context, 'B', 0, &eaten);
  Check(eaten && !composing && cleared == original_clears + 1 &&
            clears_at_last_key == cleared && sent == original_keys + 1 &&
            keys.size() == 2,
        "first real B key was lost, duplicated or sent before clearing A");
  Grant(keys, 1, kOtherCookie);
  Grant(keys);
  Grant(refreshes);
  Check(commits == prior + L"甲" && pulls == original_pulls,
        "old document edit or refresh survived the first B key");
  original_disconnected = false;
  // The engine can already have a composing input before TSF grants the
  // first key edit. Switching back must retire that input as well.
  service.OnKeyUp(&other_context, 'B', kRelease, &eaten);
  switch_to(&document);
  write_target = &context;
  service.OnKeyDown(&context, 'C', 0, &eaten);
  Check(eaten && cleared == original_clears + 2 &&
            clears_at_last_key == cleared && keys.size() == 2,
        "pending ungranted preedit crossed documents");
  Grant(keys, 0, kOtherCookie);
  Grant(keys);
  Check(!composing && commits == prior + L"甲甲",
        "pending cross-document grant polluted the new composition");
  key(kPreedit);
  Grant(keys);
  switch_to(&other_document);
  abort_hook = [&] { switch_to(&document); };
  const auto before_abort = sent;
  service.OnKeyDown(&other_context, 'B', 0, &eaten);
  Check(!eaten && sent == before_abort && keys.empty(),
        "reentrant focus change during abort sent a stale key");

  // A selection change in the same document can also leave the composing
  // range. Only a confirmed exit may retire the old spelling and its jobs.
  key(kPreedit);
  Grant(keys);
  active.range.start = replacement.range.start = 4;
  active.range.end = replacement.range.end = 6;
  const auto move = [&](LONG position) {
    selection.start = selection.end = position;
    service.OnEndEdit(&context, kCookie, &record);
  };
  const auto before_move = cleared;
  const auto before_boundary = document_changes;
  move(3);  // selection unchanged
  record.moved = TRUE;
  move(4);
  move(5);
  move(6);
  active.range.start_status = E_FAIL;
  move(3);
  active.range.start_status = S_OK;
  active.range.end_status = E_FAIL;
  move(7);
  active.range.end_status = S_OK;
  Check(composing && cleared == before_move &&
            document_changes == before_boundary,
        "contained or unknown selection cancelled a live spelling");

  selection_hook = [&] { service._SetComposition(&replacement); };
  move(3);
  service._SetComposition(&active);
  compare_hook = [&] { key(kPreedit); };
  move(3);
  Grant(keys);
  compare_hook = [&] {
    switch_to(&other_document);
    switch_to(&document);
  };
  move(3);
  Check(composing && cleared == before_move &&
            document_changes == before_boundary + 2,
        "a stale selection record cancelled a newer edit or focus");
  notify_hook = [&] { service._SetComposition(&replacement); };
  move(7);
  Check(composing && cleared == before_move &&
            document_changes == before_boundary + 3,
        "boundary notification aborted a replacement composition");
  service._SetComposition(&active);

  const auto before_move_commits = commits;
  const auto before_move_pulls = pulls;
  Wake();
  key(kCommit);
  notify_hook = [&] { move(7); };
  move(7);
  Grant(keys);
  Grant(refreshes);
  Wake();
  Check(!composing && cleared == before_move + 1 &&
            document_changes == before_boundary + 4 &&
            commits == before_move_commits && pulls == before_move_pulls &&
            refreshes.empty(),
        "caret exit retained the old key, composition or asynchronous result");
  key(kPreedit);
  Grant(keys);
  move(3);
  move(3);  // inactive composition
  Check(!composing && cleared == before_move + 2 &&
            document_changes == before_boundary + 5,
        "left exit missed or duplicated the boundary");

  // Our own idle selection update occurs after each commit. A subsequent
  // external edit may move the caret without changing the focused document.
  const auto idle = document_changes;
  key(kCommit);
  Grant(keys);
  const auto reads = selection_reads;
  move(7);
  Check(context.checked_id == 2 && document_changes == idle,
        "a commit discarded its own context");
  context.our_write = FALSE;
  context.write_status = E_FAIL;
  move(7);
  context.write_status = S_OK;
  record.moved = FALSE;
  move(7);
  record.moved = TRUE;
  service.OnEndEdit(&other_context, kOtherCookie, &record);
  Check(document_changes == idle, "uncertain idle edit crossed a boundary");
  context.write_hook = [&] { key(kCommit); };
  move(7);
  move(7);
  Grant(keys);
  Check(document_changes == idle, "stale idle callback invalidated a new key");
  notify_hook = [&] { move(7); };
  move(7);
  move(7);
  Check(document_changes == idle + 1 && cleared == before_move + 2,
        "idle caret move should notify once without aborting a composition");
  key(kCommit);
  Grant(keys);
  move(7);
  Check(document_changes == idle + 2,
        "an unrelated move after a new commit kept stale context");
  Check(selection_reads == reads, "queried an idle document selection");

  const auto before_close = commits;
  key(kCommit);
  top_hook = [&] { service.Deactivate(); };
  switch_to(&other_document);
  Grant(keys);
  Check(commits == before_close && sinks.empty(),
        "late grant applied or leaked a sink after deactivation");
  service.Activate(&manager, 2);
  switch_to(&document);
  unadvise_hook = [&] { switch_to(&document); };
  switch_to(&other_document);
  Check(sinks.size() == 2, "nested focus unadvised another document's sink");
  advise_hook = [&] { service.Deactivate(); };
  switch_to(&other_document);
  Check(sinks.empty(), "partial registration leaked across deactivation");
  std::cout
      << "PASS: TSF edits, delayed grants, retries, focus and cancellation\n";
}
