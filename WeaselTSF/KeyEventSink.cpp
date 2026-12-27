#include "stdafx.h"
#include <WeaselTrace.h>
#include "WeaselIPC.h"
#include "WeaselTSF.h"
#include <KeyEvent.h>
#include "CandidateList.h"

static weasel::KeyEvent prevKeyEvent;
static BOOL prevfEaten = FALSE;
static int keyCountToSimulate = 0;

bool WeaselTSF::_PrepareKeyContext(ITfContext* context,
                                   const weasel::KeyEvent& event) {
  weasel::trace::Span stage("tsf.prepare");
  if (!context || !_pThreadMgr || _retiringDocument || _deactivating)
    return false;
  if ((!_pEditSessionContext || _pEditSessionContext == context) &&
      (!_pTextEditSinkContext || _pTextEditSinkContext == context))
    return true;
  const auto owner = _pEditSessionContext;
  const auto sink = _pTextEditSinkContext;

  // Only a genuine change of document can retire a pending composition.
  // A context pushed onto the same document (e.g. a temporary popup) must
  // never receive an edit cookie for the underlying composition.
  const auto queue = _pendingKeyEdits;
  const auto thread = _pThreadMgr;
  const auto focused = _hasFocus;
  const auto current = [&] {
    return !_deactivating && owner == _pEditSessionContext &&
           sink == _pTextEditSinkContext && thread == _pThreadMgr &&
           focused == _hasFocus;
  };
  com_ptr<ITfDocumentMgr> incoming;
  if (context->GetDocumentMgr(&incoming) != S_OK || !incoming)
    return false;
  if (sink && sink != context) {
    com_ptr<ITfDocumentMgr> active;
    if (sink->GetDocumentMgr(&active) != S_OK || !active ||
        !active.IsEqualObject(incoming))
      return false;  // A late key for a document which no longer has focus.
  }
  if (!owner || owner == context)
    return current() && queue == _pendingKeyEdits;

  auto previous = _detachedEditDocument;
  if (!previous && (owner->GetDocumentMgr(&previous) != S_OK || !previous))
    return false;
  com_ptr<IUnknown> previous_id, incoming_id;
  if (previous->QueryInterface(&previous_id) != S_OK || !previous_id ||
      incoming->QueryInterface(&incoming_id) != S_OK || !incoming_id)
    return false;
  if (!current() || queue != _pendingKeyEdits)
    return false;
  if (previous_id == incoming_id)
    return !_IsComposing() && !_status.composing && !queue->Pending();
  if ((event.mask & ibus::RELEASE_MASK) ||
      (event.keycode >= ibus::Shift_L && event.keycode <= ibus::Hyper_R))
    return false;

  // End the old document before sending the new key to Rime, even if its
  // original TSF edit was never granted. An old EndComposition may still
  // run later under its own edit cookie. It cannot own the new composition.
  _retiringDocument = true;
  _AbortComposition(true);
  _retiringDocument = false;
  if (!current() || _IsComposing())
    return false;
  _pEditSessionContext.Release();
  _detachedEditDocument.Release();
  return true;
}

// Return whether this event sent a request. An uneaten key may still have a
// reply, while a bypassed key must never replay the preceding commit.
bool WeaselTSF::_ProcessKeyEvent(ITfContext* context,
                                 WPARAM wParam,
                                 LPARAM lParam,
                                 BOOL* pfEaten) {
  weasel::trace::Span stage("tsf.process");
  // The keyboard check calls the host's GetFocus/GetTop. Do not enqueue
  // this key in a different context if one of those calls moves focus.
  const auto queue = _pendingKeyEdits;
  const auto target = _pTextEditSinkContext;
  const bool focused = _hasFocus;
  // when _IsKeyboardDisabled don't eat the key,
  // when keyboard closable and keyboard closed, don't eat the key
  {
    weasel::trace::Span check("tsf.keyboard");
    if (!context || !_pThreadMgr || _retiringDocument || _deactivating ||
        (_isToOpenClose && !_IsKeyboardOpen()) || _IsKeyboardDisabled()) {
      *pfEaten = FALSE;
      return false;
    }
  }

  // if server connection is Not OK, don't eat it.
  if (queue != _pendingKeyEdits || !_EnsureServerConnected() ||
      target != _pTextEditSinkContext || (focused && !_hasFocus)) {
    *pfEaten = FALSE;
    return false;
  }
  weasel::KeyEvent ke;
  GetKeyboardState(_lpbKeyState);
  if (!ConvertKeyEvent(static_cast<UINT>(wParam), lParam, _lpbKeyState, ke)) {
    /* Unknown key event */
    *pfEaten = FALSE;
    return false;
  } else {
    // cheet key code when vertical auto reverse happened, swap up and down
    if (_cand->GetIsReposition()) {
      if (ke.keycode == ibus::Up)
        ke.keycode = ibus::Down;
      else if (ke.keycode == ibus::Down)
        ke.keycode = ibus::Up;
    }
    const bool sent = !keyCountToSimulate;
    if (sent && !_PrepareKeyContext(context, ke)) {
      *pfEaten = FALSE;
      return false;
    }
    if (sent)
      *pfEaten = (BOOL)m_client.ProcessKeyEvent(ke);

    if (ke.keycode == ibus::Caps_Lock) {
      if (prevKeyEvent.keycode == ibus::Caps_Lock && prevfEaten == TRUE &&
          (ke.mask & ibus::RELEASE_MASK) && (!keyCountToSimulate)) {
        if ((GetKeyState(VK_CAPITAL) & 0x01)) {
          if (_committed || (!*pfEaten && _status.composing)) {
            keyCountToSimulate = 2;
            INPUT inputs[2];
            inputs[0].type = INPUT_KEYBOARD;
            inputs[0].ki = {VK_CAPITAL, 0, 0, 0, 0};
            inputs[1].type = INPUT_KEYBOARD;
            inputs[1].ki = {VK_CAPITAL, 0, KEYEVENTF_KEYUP, 0, 0};
            ::SendInput(sizeof(inputs) / sizeof(INPUT), inputs, sizeof(INPUT));
          }
        }
        *pfEaten = TRUE;
      }
      if (keyCountToSimulate)
        keyCountToSimulate--;
    }

    prevfEaten = *pfEaten;
    prevKeyEvent = ke;
    return sent;
  }
}

STDMETHODIMP WeaselTSF::OnSetFocus(BOOL fForeground) {
  weasel::trace::Span stage("tsf.focus");
  if (!_pThreadMgr || _deactivating)
    return S_OK;
  _hasFocus = !!fForeground;
  if (fForeground)
    m_client.FocusIn();
  else {
    m_client.FocusOut();
    _AbortComposition();
  }

  return S_OK;
}

/* Some apps sends strange OnTestKeyDown/OnKeyDown combinations:
 *  Some sends OnKeyDown() only. (QQ2012)
 *  Some sends multiple OnTestKeyDown() for a single key event. (MS WORD 2010
 * x64)
 *
 * We assume every key event will eventually cause a OnKeyDown() call.
 * We use _fTestKeyDownPending to omit multiple OnTestKeyDown() calls,
 *  and for OnKeyDown() to check if the key has already been sent to the server.
 */

STDMETHODIMP WeaselTSF::OnTestKeyDown(ITfContext* pContext,
                                      WPARAM wParam,
                                      LPARAM lParam,
                                      BOOL* pfEaten) {
  _fTestKeyUpPending = FALSE;
  if (_fTestKeyDownPending) {
    *pfEaten = TRUE;
    return S_OK;
  }
  weasel::trace::Span key("tsf.key", 0);
  const bool sent = _ProcessKeyEvent(pContext, wParam, lParam, pfEaten);
  _fTestKeyDownPending = *pfEaten;
  if (sent)
    _UpdateComposition(pContext);
  return S_OK;
}

STDMETHODIMP WeaselTSF::OnKeyDown(ITfContext* pContext,
                                  WPARAM wParam,
                                  LPARAM lParam,
                                  BOOL* pfEaten) {
  _fTestKeyUpPending = FALSE;
  if (_fTestKeyDownPending) {
    _fTestKeyDownPending = FALSE;
    *pfEaten = TRUE;
  } else {
    weasel::trace::Span key("tsf.key", 0);
    if (_ProcessKeyEvent(pContext, wParam, lParam, pfEaten))
      _UpdateComposition(pContext);
  }
  return S_OK;
}

STDMETHODIMP WeaselTSF::OnTestKeyUp(ITfContext* pContext,
                                    WPARAM wParam,
                                    LPARAM lParam,
                                    BOOL* pfEaten) {
  _fTestKeyDownPending = FALSE;
  if (_fTestKeyUpPending) {
    *pfEaten = TRUE;
    return S_OK;
  }
  weasel::trace::Span key("tsf.key", 0);
  const bool sent = _ProcessKeyEvent(pContext, wParam, lParam, pfEaten);
  _fTestKeyUpPending = *pfEaten;
  if (sent)
    _UpdateComposition(pContext);
  return S_OK;
}

STDMETHODIMP WeaselTSF::OnKeyUp(ITfContext* pContext,
                                WPARAM wParam,
                                LPARAM lParam,
                                BOOL* pfEaten) {
  _fTestKeyDownPending = FALSE;
  if (_fTestKeyUpPending) {
    _fTestKeyUpPending = FALSE;
    *pfEaten = TRUE;
  } else {
    weasel::trace::Span key("tsf.key", 0);
    if (_ProcessKeyEvent(pContext, wParam, lParam, pfEaten))
      _UpdateComposition(pContext);
  }
  return S_OK;
}

STDMETHODIMP WeaselTSF::OnPreservedKey(ITfContext* pContext,
                                       REFGUID rguid,
                                       BOOL* pfEaten) {
  *pfEaten = FALSE;
  return S_OK;
}

BOOL WeaselTSF::_InitKeyEventSink() {
  com_ptr<ITfKeystrokeMgr> pKeystrokeMgr;
  HRESULT hr;

  if (_pThreadMgr->QueryInterface(&pKeystrokeMgr) != S_OK)
    return FALSE;

  hr = pKeystrokeMgr->AdviseKeyEventSink(_tfClientId, (ITfKeyEventSink*)this,
                                         TRUE);

  return (hr == S_OK);
}

void WeaselTSF::_UninitKeyEventSink() {
  com_ptr<ITfKeystrokeMgr> pKeystrokeMgr;

  if (_pThreadMgr->QueryInterface(&pKeystrokeMgr) != S_OK)
    return;

  pKeystrokeMgr->UnadviseKeyEventSink(_tfClientId);
}

BOOL WeaselTSF::_InitPreservedKey() {
  return TRUE;
#if 0
	com_ptr<ITfKeystrokeMgr> pKeystrokeMgr;
	if (_pThreadMgr->QueryInterface(pKeystrokeMgr.GetAddressOf()) != S_OK)
	{
		return FALSE;
	}
	TF_PRESERVEDKEY preservedKeyImeMode;

	/* Define SHIFT ONLY for now */
	preservedKeyImeMode.uVKey = VK_SHIFT;
	preservedKeyImeMode.uModifiers = TF_MOD_ON_KEYUP;

	auto hr = pKeystrokeMgr->PreserveKey(
		_tfClientId,
		GUID_IME_MODE_PRESERVED_KEY,
		&preservedKeyImeMode, L"", 0);
	
	return SUCCEEDED(hr);
#endif
}

void WeaselTSF::_UninitPreservedKey() {}
