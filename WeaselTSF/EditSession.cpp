#include "stdafx.h"
#include "WeaselTSF.h"
#include "CandidateList.h"
#include "ResponseParser.h"
#include "EditSession.h"

namespace {
class TrackedKeyEditSession : public CEditSession {
 public:
  TrackedKeyEditSession(WeaselTSF* service,
                        ITfContext* context,
                        std::shared_ptr<weasel::PendingEditState> state)
      : CEditSession(service, context), pending_(std::move(state)) {}
  STDMETHODIMP DoEditSession(TfEditCookie ec) override {
    pending_.Complete();
    return _pTextService->_DoTrackedKeyEdit(ec, _pContext, pending_.state());
  }

 private:
  weasel::PendingEditGuard pending_;
};

class AsyncRefreshEditSession : public CEditSession {
 public:
  AsyncRefreshEditSession(WeaselTSF* service,
                          ITfContext* context,
                          DWORD session,
                          std::shared_ptr<weasel::PendingEditState> state)
      : CEditSession(service, context),
        session_(session),
        pending_(std::move(state)) {}
  STDMETHODIMP DoEditSession(TfEditCookie ec) override {
    pending_.Complete();
    return _pTextService->_ApplyAsyncUI(ec, _pContext, session_,
                                        pending_.state());
  }

 private:
  DWORD session_;
  weasel::PendingEditGuard pending_;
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
    DestroyWindow(_asyncWindow);
    _asyncWindow = nullptr;
  }
  if (_asyncWindowClass) {
    UnregisterClass(MAKEINTATOM(_asyncWindowClass), g_hInst);
    _asyncWindowClass = 0;
  }
}

void WeaselTSF::_UpdateComposition(com_ptr<ITfContext> context) {
  HRESULT result = E_FAIL;
  if (context != _pEditSessionContext) {
    _pendingKeyEdits = std::make_shared<weasel::PendingEditState>();
    _pendingAsyncEdits = std::make_shared<weasel::PendingEditState>();
  }
  _pEditSessionContext = context;
  com_ptr<ITfEditSession> edit;
  edit.Attach(new TrackedKeyEditSession(this, context, _pendingKeyEdits));
  context->RequestEditSession(_tfClientId, edit,
                              TF_ES_ASYNCDONTCARE | TF_ES_READWRITE, &result);
  _async_edit = result == TF_S_ASYNC;
  // Failure/cancellation releases the wrapper and therefore its pending count.
}

HRESULT WeaselTSF::_DoTrackedKeyEdit(
    TfEditCookie ec,
    ITfContext* context,
    const std::shared_ptr<weasel::PendingEditState>& state) {
  if (state != _pendingKeyEdits || context != _pEditSessionContext ||
      !_pThreadMgr)
    return S_OK;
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
  if (self && message == WM_WEASEL_ASYNC_CLIENT) {
    if (self->m_client.IsSession(static_cast<DWORD>(wparam)))
      self->_RefreshAsyncUI(static_cast<DWORD>(wparam));
    return 0;
  }
  if (self && message == WM_TIMER && wparam == WM_WEASEL_ASYNC_CLIENT) {
    KillTimer(window, WM_WEASEL_ASYNC_CLIENT);
    auto session = self->_asyncRetrySession;
    self->_asyncRetrySession = 0;
    self->_RefreshAsyncUI(session);
    return 0;
  }
  if (message == WM_NCDESTROY)
    SetWindowLongPtr(window, GWLP_USERDATA, 0);
  return DefWindowProc(window, message, wparam, lparam);
}

void WeaselTSF::_RefreshAsyncUI(DWORD session) {
  const auto action = weasel::PlanAsyncRefresh(
      _hasFocus && _pTextEditSinkContext && m_client.IsSession(session) &&
          !_pendingAsyncEdits->count,
      _pendingKeyEdits->count || _normalEditDepth || _asyncRefreshing,
      _status.composing);
  if (action == weasel::AsyncRefreshAction::Ignore)
    return;
  if (action == weasel::AsyncRefreshAction::Defer) {
    _asyncRetrySession = session;
    SetTimer(_asyncWindow, WM_WEASEL_ASYNC_CLIENT, 10, nullptr);
    return;
  }
  com_ptr<ITfEditSession> edit;
  edit.Attach(new AsyncRefreshEditSession(this, _pTextEditSinkContext, session,
                                          _pendingAsyncEdits));
  HRESULT result = E_FAIL;
  _pTextEditSinkContext->RequestEditSession(
      _tfClientId, edit, TF_ES_ASYNC | TF_ES_READWRITE, &result);
}

HRESULT WeaselTSF::_ApplyAsyncUI(
    TfEditCookie ec,
    ITfContext* edit_context,
    DWORD session,
    const std::shared_ptr<weasel::PendingEditState>& state) {
  const auto action = weasel::PlanAsyncRefresh(
      state == _pendingAsyncEdits && _hasFocus &&
          edit_context == _pTextEditSinkContext && m_client.IsSession(session),
      _pendingKeyEdits->count || _normalEditDepth || _asyncRefreshing,
      _status.composing);
  if (action == weasel::AsyncRefreshAction::Ignore)
    return S_OK;
  if (action == weasel::AsyncRefreshAction::Defer) {
    _asyncRetrySession = session;
    SetTimer(_asyncWindow, WM_WEASEL_ASYNC_CLIENT, 10, nullptr);
    return S_OK;
  }
  com_ptr<ITfDocumentMgr> document;
  com_ptr<ITfContext> focused;
  if (!_pThreadMgr || FAILED(_pThreadMgr->GetFocus(&document)) || !document ||
      FAILED(document->GetTop(&focused)) || focused.p != edit_context)
    return S_OK;
  // Pull after the edit lock is granted. No candidate snapshot can outlive a
  // pending TSF edit session or overwrite a newer key's response buffer.
  _asyncRefreshing = true;
  if (m_client.RefreshContext()) {
    auto context = std::make_shared<weasel::Context>();
    weasel::Status status;
    weasel::Config config;
    weasel::ResponseParser parser(nullptr, context.get(), &status, &config,
                                  &_cand->style());
    if (m_client.GetResponseData(std::ref(parser)) && status.composing) {
      _status = status;
      _UpdateLanguageBar(status);
      _pendingUIContext = context;
      _pendingUIStatus = status;
      _hasPendingUI = true;
      if (config.inline_preedit && _IsComposing())
        _ShowInlinePreedit(edit_context, context, ec);
      _UpdateCompositionWindow(edit_context, ec);
      // Candidate text is also available to TSF UI-less hosts immediately.
      _FlushPendingUI();
    }
  }
  _asyncRefreshing = false;
  return S_OK;
}

STDMETHODIMP WeaselTSF::DoEditSession(TfEditCookie ec) {
  struct NormalEditScope {
    explicit NormalEditScope(unsigned int& depth) : depth(depth) { ++depth; }
    ~NormalEditScope() { --depth; }
    unsigned int& depth;
  } normal_edit(_normalEditDepth);
  // get commit string from server
  std::wstring commit;
  weasel::Config config;
  auto context = std::make_shared<weasel::Context>();
  weasel::ResponseParser parser(&commit, context.get(), &_status, &config,
                                &_cand->style());

  bool ok = m_client.GetResponseData(std::ref(parser));

  _UpdateLanguageBar(_status);

  bool compositionEnded = false;
  if (ok && _status.composing) {
    _pendingUIContext = context;
    _pendingUIStatus = _status;
    _hasPendingUI = true;
  }
  if (ok) {
    compositionEnded = false;
    if (!commit.empty()) {
      // For auto-selecting, commit and preedit can both exist.
      // Commit the old TSF composition. If Rime immediately has a new
      // preedit (top-word input), _EndComposition() drops the local pointer
      // synchronously, so the following state check starts a new TSF
      // composition instead of observing the old one.
      if (!_IsComposing()) {
        _StartComposition(_pEditSessionContext,
                          _fCUASWorkaroundEnabled && !config.inline_preedit,
                          ec);
      }
      _InsertText(_pEditSessionContext, commit, ec);
      // Keep the candidate UI alive while the replacement composition is
      // being created; otherwise the key-down path destroys the old window
      // and the new one cannot be positioned until key-up.
      _EndComposition(_pEditSessionContext, false, !_status.composing, ec);
      compositionEnded = true;
      _committed = TRUE;
    } else {
      _committed = FALSE;
    }
    if (_status.composing && (compositionEnded || !_IsComposing())) {
      _StartComposition(_pEditSessionContext,
                        _fCUASWorkaroundEnabled && !config.inline_preedit, ec);
    } else if (!_status.composing && _IsComposing()) {
      _EndComposition(_pEditSessionContext, true, true, ec);
    }
    if (_IsComposing() && config.inline_preedit) {
      _ShowInlinePreedit(_pEditSessionContext, context, ec);
    }
  }

  // For a normal update, position the panel before publishing new candidates.
  // After a commit, the replacement composition's extent session flushes the
  // pending UI from _SetCompositionPosition().
  if (ok && _IsComposing() && !compositionEnded)
    _UpdateCompositionWindow(_pEditSessionContext, ec);

  // Wait for the current composition's real text extent before painting new
  // candidates. This avoids one frame at the previous caret position.
  if (!(_status.composing && _IsComposing())) {
    _UpdateUI(*context, _status);
  }

  return TRUE;
}
