#include "stdafx.h"
#include <WeaselTrace.h>
#include "WeaselTSF.h"
#include "CandidateList.h"
#include "ResponseParser.h"
#include "EditSession.h"

namespace {
constexpr UINT kResumeAsync = WM_APP + 0x346;

class TrackedKeyEditSession : public CEditSession {
 public:
  TrackedKeyEditSession(WeaselTSF* service,
                        ITfContext* context,
                        std::shared_ptr<weasel::KeyEditQueue> queue,
                        weasel::KeyEditQueue::Id id)
      : CEditSession(service, context), queue_(std::move(queue)), id_(id) {}
  ~TrackedKeyEditSession() override { Cancel(); }
  void Cancel() {
    if (id_) {
      queue_->Cancel(std::exchange(id_, 0));
      _pTextService->_ResumeDeferredRefresh();
    }
  }
  STDMETHODIMP DoEditSession(TfEditCookie ec) override {
    if (!id_)
      return S_OK;
    weasel::trace::Span granted("tsf.edit_grant", correlation_);
    return _pTextService->_DoTrackedKeyEdit(ec, _pContext, queue_,
                                            std::exchange(id_, 0));
  }

 private:
  std::shared_ptr<weasel::KeyEditQueue> queue_;
  weasel::KeyEditQueue::Id id_;
  const uint64_t correlation_ = weasel::trace::CurrentId();
};

class AsyncRefreshEditSession : public CEditSession {
 public:
  AsyncRefreshEditSession(WeaselTSF* service,
                          ITfContext* context,
                          DWORD session,
                          std::shared_ptr<weasel::PendingEditState> state)
      : CEditSession(service, context),
        session_(session),
        pending_(std::move(state)) {
    pending_.state()->refresh_wait.Start("tsf.refresh_wait", correlation_);
  }
  ~AsyncRefreshEditSession() override { Cancel(); }
  void Cancel() {
    if (pending_.Complete()) {
      pending_.state()->refresh_wait.End();
      weasel::trace::Span cancelled("tsf.refresh_cancel", correlation_);
      _pTextService->_RetryAsyncRefresh(session_, pending_.state());
    }
  }
  STDMETHODIMP DoEditSession(TfEditCookie ec) override {
    if (!pending_.Complete())
      return S_OK;
    pending_.state()->refresh_wait.End();
    weasel::trace::Span apply("tsf.refresh_apply", correlation_);
    return _pTextService->_ApplyAsyncUI(ec, _pContext, session_,
                                        pending_.state());
  }

 private:
  DWORD session_;
  weasel::PendingEditGuard pending_;
  const uint64_t correlation_ = weasel::trace::CurrentId();
};
}  // namespace

bool WeaselTSF::_CreateAsyncWindow() {
  const auto name = L"WeaselTSFAsyncWindow." +
                    std::to_wstring(reinterpret_cast<UINT_PTR>(this));
  WNDCLASS wc = {};
  wc.lpfnWndProc = _AsyncWindowProc;
  wc.hInstance = g_hInst;
  wc.lpszClassName = name.c_str();
  _asyncWindowClass = RegisterClass(&wc);
  if (!_asyncWindowClass)
    return false;
  _asyncWindow = CreateWindowEx(0, MAKEINTATOM(_asyncWindowClass), L"", 0, 0, 0,
                                0, 0, HWND_MESSAGE, nullptr, g_hInst, this);
  if (!_asyncWindow)
    _DestroyAsyncWindow();
  else if (!ChangeWindowMessageFilterEx(_asyncWindow, WM_WEASEL_ASYNC_CLIENT,
                                        MSGFLT_ALLOW, nullptr))
    LOG(WARNING) << "Could not allow async candidate notifications: "
                 << GetLastError();
  return _asyncWindow != nullptr;
}

void WeaselTSF::_DestroyAsyncWindow() {
  if (_asyncWindow) {
    KillTimer(_asyncWindow, kReconnectTimer);
    DestroyWindow(_asyncWindow);
    _asyncWindow = nullptr;
  }
  if (_asyncWindowClass) {
    UnregisterClass(MAKEINTATOM(_asyncWindowClass), g_hInst);
    _asyncWindowClass = 0;
  }
}

void WeaselTSF::_ResetPendingEdits(bool preserve_key_test) {
  _hasCommittedContext = false;
  if (_asyncWindow && _pendingAsyncEdits->retry)
    KillTimer(_asyncWindow, _asyncGeneration);
  if (++_asyncGeneration == kReconnectTimer)
    ++_asyncGeneration;
  _pendingKeyEdits->Clear();
  _pendingAsyncEdits->refresh_wait.End();
  _pendingKeyEdits = std::make_shared<weasel::KeyEditQueue>();
  _pendingAsyncEdits = std::make_shared<weasel::PendingEditState>();
  if (!preserve_key_test)
    _fTestKeyDownPending = _fTestKeyUpPending = FALSE;
  _hasPendingUI = false;
  _pendingUIContext.reset();
}

void WeaselTSF::_ClearComposition() {
  _ResetPendingEdits();
  _status.composing = false;
  m_client.ClearComposition();
}

void WeaselTSF::_UpdateComposition(com_ptr<ITfContext> context) {
  weasel::trace::Span snapshot("tsf.composition");
  if (!context || !_pThreadMgr || _retiringDocument || _deactivating ||
      (_IsComposing() && context != _pEditSessionContext))
    return;
  // Snapshot before RequestEditSession can reenter TSF or another key can
  // reuse this thread's pipe buffer. A header-only IPC response has no edit.
  if (context != _pEditSessionContext)
    _ResetPendingEdits(true);
  weasel::KeyEditQueue::Id id = 0;
  if (!m_client.GetResponseData([&](LPWSTR data, DWORD length) {
        id = _pendingKeyEdits->Append(data, wcsnlen_s(data, length));
        return true;
      }))
    return;
  _pEditSessionContext = context;
  _detachedEditDocument.Release();
  com_ptr<TrackedKeyEditSession> edit;
  edit.Attach(new TrackedKeyEditSession(this, context, _pendingKeyEdits, id));
  HRESULT result = E_FAIL;
  weasel::trace::Span request("tsf.edit_request");
  HRESULT hr = context->RequestEditSession(
      _tfClientId, edit, TF_ES_ASYNCDONTCARE | TF_ES_READWRITE, &result);
  if (FAILED(hr) || FAILED(result))
    edit->Cancel();
}

HRESULT WeaselTSF::_DoTrackedKeyEdit(
    TfEditCookie ec,
    ITfContext* context,
    const std::shared_ptr<weasel::KeyEditQueue>& queue,
    weasel::KeyEditQueue::Id id) {
  if (queue != _pendingKeyEdits || context != _pEditSessionContext ||
      !_pThreadMgr || _deactivating) {
    queue->Cancel(id);
    return S_OK;
  }
  queue->Grant(id);
  return DoEditSession(ec);
}

LRESULT CALLBACK WeaselTSF::_AsyncWindowProc(HWND window,
                                             UINT message,
                                             WPARAM wparam,
                                             LPARAM lparam) {
  if (message == WM_NCCREATE) {
    auto create = reinterpret_cast<CREATESTRUCT*>(lparam);
    SetWindowLongPtr(window, GWLP_USERDATA,
                     reinterpret_cast<LONG_PTR>(create->lpCreateParams));
  }
  auto self =
      reinterpret_cast<WeaselTSF*>(GetWindowLongPtr(window, GWLP_USERDATA));
  if (self && message == WM_TIMER && wparam == kReconnectTimer) {
    KillTimer(window, kReconnectTimer);
    if (!self->m_client.Echo())
      self->_Reconnect();
    return 0;
  }
  if (self && message == WM_WEASEL_ASYNC_CLIENT) {
    if (self->m_client.IsSession(static_cast<DWORD>(wparam))) {
      if (self->_pendingAsyncEdits->retry)
        KillTimer(window, self->_asyncGeneration);
      self->_pendingAsyncEdits->NewNotification();
      self->_RefreshAsyncUI(static_cast<DWORD>(wparam));
    }
    return 0;
  }
  if (self && message == kResumeAsync && wparam == self->_asyncGeneration) {
    self->_pendingAsyncEdits->resume_posted = false;
    auto session = std::exchange(self->_pendingAsyncEdits->deferred, 0);
    if (session)
      self->_RefreshAsyncUI(session);
    return 0;
  }
  if (self && message == WM_TIMER && wparam == self->_asyncGeneration) {
    KillTimer(window, wparam);
    auto session = std::exchange(self->_pendingAsyncEdits->retry, 0);
    if (session)
      self->_RefreshAsyncUI(session);
    return 0;
  }
  if (message == WM_NCDESTROY)
    SetWindowLongPtr(window, GWLP_USERDATA, 0);
  return DefWindowProc(window, message, wparam, lparam);
}

void WeaselTSF::_ResumeDeferredRefresh() {
  auto& state = *_pendingAsyncEdits;
  if (!_asyncWindow || !state.ShouldResume(_pendingKeyEdits->Pending()))
    return;
  // Never request another TSF lock from inside the just-completed edit.
  state.resume_posted =
      !!PostMessage(_asyncWindow, kResumeAsync, _asyncGeneration, 0);
  if (!state.resume_posted)
    _RetryAsyncRefresh(std::exchange(state.deferred, 0), _pendingAsyncEdits);
}

void WeaselTSF::_RetryAsyncRefresh(
    DWORD session,
    const std::shared_ptr<weasel::PendingEditState>& state) {
  if (state != _pendingAsyncEdits || !_asyncWindow || !_hasFocus ||
      !m_client.IsSession(session))
    return;
  const auto delay = state->RetryDelay(session);
  if (delay && !SetTimer(_asyncWindow, _asyncGeneration, delay, nullptr)) {
    state->retry = 0;
    LOG(WARNING) << "Cannot schedule async edit retry: " << GetLastError();
  }
}

void WeaselTSF::_RefreshAsyncUI(DWORD session) {
  const auto action = weasel::PlanAsyncRefresh(
      !_deactivating && _hasFocus && _pTextEditSinkContext &&
          m_client.IsSession(session) &&
          (!_pEditSessionContext ||
           _pEditSessionContext == _pTextEditSinkContext) &&
          !_pendingAsyncEdits->count,
      _pendingKeyEdits->Pending() || _pendingAsyncEdits->refreshing,
      _status.composing);
  if (action == weasel::AsyncRefreshAction::Ignore)
    return;
  if (action == weasel::AsyncRefreshAction::Defer) {
    _pendingAsyncEdits->deferred = session;
    return;
  }
  const auto context = _pTextEditSinkContext;
  weasel::trace::Span request("tsf.refresh_request", 0);
  weasel::trace::Session(session);
  com_ptr<AsyncRefreshEditSession> edit;
  edit.Attach(
      new AsyncRefreshEditSession(this, context, session, _pendingAsyncEdits));
  HRESULT result = E_FAIL;
  HRESULT hr = context->RequestEditSession(
      _tfClientId, edit, TF_ES_ASYNC | TF_ES_READWRITE, &result);
  if (FAILED(hr) || FAILED(result))
    edit->Cancel();
}

HRESULT WeaselTSF::_ApplyAsyncUI(
    TfEditCookie ec,
    ITfContext* edit_context,
    DWORD session,
    const std::shared_ptr<weasel::PendingEditState>& state) {
  const auto current = [&] {
    return !_deactivating && state == _pendingAsyncEdits && _hasFocus &&
           _pThreadMgr && edit_context == _pTextEditSinkContext &&
           (!_pEditSessionContext || edit_context == _pEditSessionContext) &&
           m_client.IsSession(session);
  };
  const auto action = weasel::PlanAsyncRefresh(
      current(), _pendingKeyEdits->Pending() || state->refreshing,
      _status.composing);
  if (action == weasel::AsyncRefreshAction::Ignore)
    return S_OK;
  if (action == weasel::AsyncRefreshAction::Defer) {
    state->deferred = session;
    return S_OK;
  }
  // GetFocus, the language bar and edit helpers can reenter the text service.
  // Their caller must not publish old data after a context switch or new key.
  state->refreshing = true;
  struct RefreshScope {
    WeaselTSF* service;
    weasel::PendingEditState& state;
    ~RefreshScope() {
      state.refreshing = false;
      service->_ResumeDeferredRefresh();
    }
  } refresh_scope{this, *state};
  const auto thread_mgr = _pThreadMgr;
  com_ptr<ITfDocumentMgr> document;
  com_ptr<ITfContext> focused;
  if (FAILED(thread_mgr->GetFocus(&document)) || !document || !current() ||
      FAILED(document->GetTop(&focused)) || focused.p != edit_context ||
      !current())
    return S_OK;
  if (_pendingKeyEdits->Pending()) {
    state->deferred = session;
    return S_OK;
  }
  const auto revision = _pendingKeyEdits->revision();
  const auto unchanged = [&] {
    return current() && _pendingKeyEdits->revision() == revision;
  };
  // Pull after the edit lock is granted. No candidate snapshot can outlive a
  // pending TSF edit session or overwrite a newer key's response buffer.
  if (_status.composing && m_client.RefreshContext() && unchanged()) {
    auto context = std::make_shared<weasel::Context>();
    weasel::Status status;
    weasel::Config config;
    weasel::ResponseParser parser(nullptr, context.get(), &status, &config,
                                  &_cand->style());
    if (m_client.GetResponseData(std::ref(parser)) && status.composing) {
      _status = status;
      _UpdateLanguageBar(status);
      if (!unchanged())
        return S_OK;
      _pendingUIContext = context;
      _pendingUIStatus = status;
      _hasPendingUI = true;
      if (config.inline_preedit && _IsComposing())
        _ShowInlinePreedit(edit_context, context, ec);
      if (unchanged())
        _UpdateCompositionWindow(edit_context, ec);
      // Candidate text is also available to TSF UI-less hosts immediately.
      if (unchanged())
        _FlushPendingUI();
    }
  }
  return S_OK;
}

STDMETHODIMP WeaselTSF::DoEditSession(TfEditCookie ec) {
  const auto queue = _pendingKeyEdits;
  queue->Drain(
      [&](std::wstring& response) { _ApplyKeyResponse(ec, response); });
  _ResumeDeferredRefresh();
  return S_OK;
}

void WeaselTSF::_ApplyKeyResponse(TfEditCookie ec, std::wstring& response) {
  // Never pair an old write cookie with a context installed via a nested
  // focus/key callback. The queue identity also distinguishes focus returning
  // to the very same ITfContext pointer.
  const auto queue = _pendingKeyEdits;
  const auto edit_context = _pEditSessionContext;
  const auto current = [&] {
    return queue == _pendingKeyEdits && edit_context == _pEditSessionContext &&
           _pThreadMgr && !_deactivating;
  };
  std::wstring commit;
  weasel::Config config;
  auto context = std::make_shared<weasel::Context>();
  weasel::ResponseParser parser(&commit, context.get(), &_status, &config,
                                &_cand->style());

  if (!current() ||
      !parser(response.data(), static_cast<UINT>(response.size())))
    return;

  _UpdateLanguageBar(_status);
  if (!current())
    return;

  bool compositionEnded = false;
  if (_status.composing) {
    _pendingUIContext = context;
    _pendingUIStatus = _status;
    _hasPendingUI = true;
  } else {
    _hasPendingUI = false;
    _pendingUIContext.reset();
  }
  if (!commit.empty()) {
    // Auto-selection can commit the old composition and immediately start a
    // replacement preedit. Keep its candidate window alive across the switch.
    if (!_IsComposing()) {
      _StartComposition(edit_context,
                        _fCUASWorkaroundEnabled && !config.inline_preedit, ec);
      if (!current())
        return;
    }
    _InsertText(edit_context, commit, ec);
    if (!current())
      return;
    _EndComposition(edit_context, false, !_status.composing, ec);
    if (!current())
      return;
    compositionEnded = true;
    _hasCommittedContext = true;
    _committed = TRUE;
  } else {
    _committed = FALSE;
  }
  if (_status.composing && (compositionEnded || !_IsComposing())) {
    _StartComposition(edit_context,
                      _fCUASWorkaroundEnabled && !config.inline_preedit, ec);
  } else if (!_status.composing && _IsComposing()) {
    _EndComposition(edit_context, true, true, ec);
  }
  if (current() && _IsComposing() && config.inline_preedit)
    _ShowInlinePreedit(edit_context, context, ec);

  // For a normal update, position the panel before publishing new candidates.
  // After a commit, the replacement composition's extent session flushes the
  // pending UI from _SetCompositionPosition().
  if (current() && _IsComposing() && !compositionEnded)
    _UpdateCompositionWindow(edit_context, ec);

  // Wait for the current composition's real text extent before painting new
  // candidates. This avoids one frame at the previous caret position.
  if (current() && !(_status.composing && _IsComposing())) {
    _UpdateUI(*context, _status);
  }
}
