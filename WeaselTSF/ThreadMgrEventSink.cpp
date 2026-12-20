#include "stdafx.h"
#include "WeaselTSF.h"

STDMETHODIMP WeaselTSF::OnInitDocumentMgr(ITfDocumentMgr* pDocMgr) {
  return S_OK;
}

STDMETHODIMP WeaselTSF::OnUninitDocumentMgr(ITfDocumentMgr* pDocMgr) {
  return S_OK;
}

STDMETHODIMP WeaselTSF::OnSetFocus(ITfDocumentMgr* pDocMgrFocus,
                                   ITfDocumentMgr* pDocMgrPrevFocus) {
  if (!_pThreadMgr || _deactivating)
    return S_OK;
  const auto revision = _sinkRevision;
  // Switching documents in a single TSF thread need not cause a keyboard
  // focus or thread focus event. Never synthesize a FocusIn for this case.
  const bool changed =
      pDocMgrPrevFocus && pDocMgrFocus != pDocMgrPrevFocus &&
      (!pDocMgrFocus ||
       !com_ptr<ITfDocumentMgr>(pDocMgrPrevFocus).IsEqualObject(pDocMgrFocus));
  if (revision != _sinkRevision)
    return S_OK;
  if (changed) {
    if (_pEditSessionContext && _pEditSessionContext == _pTextEditSinkContext)
      _detachedEditDocument = pDocMgrPrevFocus;
    _ResetPendingEdits();
    m_client.NotifyDocumentChange();
  }
  if (revision != _sinkRevision)
    return S_OK;
  _InitTextEditSink(pDocMgrFocus);
  // A nested focus change or Deactivate owns any subsequent registration.
  if (revision + 1 != _sinkRevision || !_pThreadMgr || _deactivating)
    return S_OK;
  if (_pEditSessionContext && _pEditSessionContext == _pTextEditSinkContext)
    _detachedEditDocument.Release();

  com_ptr<ITfDocumentMgr> pCandidateListDocumentMgr;
  com_ptr<ITfContext> pTfContext = _GetUIContextDocument();
  if ((nullptr != pTfContext) &&
      SUCCEEDED(pTfContext->GetDocumentMgr(&pCandidateListDocumentMgr)) &&
      pCandidateListDocumentMgr && revision + 1 == _sinkRevision) {
    if (!pDocMgrFocus ||
        !pCandidateListDocumentMgr.IsEqualObject(pDocMgrFocus)) {
      _HideUI();
    } else {
      _ShowUI();
    }
  }

  return S_OK;
}

STDMETHODIMP WeaselTSF::OnPushContext(ITfContext* pContext) {
  return S_OK;
}

STDMETHODIMP WeaselTSF::OnPopContext(ITfContext* pContext) {
  return S_OK;
}

BOOL WeaselTSF::_InitThreadMgrEventSink() {
  ITfSource* pSource;
  if (_pThreadMgr->QueryInterface(IID_ITfSource, (void**)&pSource) != S_OK)
    return FALSE;
  if (pSource->AdviseSink(IID_ITfThreadMgrEventSink,
                          (ITfThreadMgrEventSink*)this,
                          &_dwThreadMgrEventSinkCookie) != S_OK) {
    _dwThreadMgrEventSinkCookie = TF_INVALID_COOKIE;
    pSource->Release();
    return FALSE;
  }
  pSource->Release();
  return TRUE;
}

void WeaselTSF::_UninitThreadMgrEventSink() {
  ITfSource* pSource;
  if (_dwThreadMgrEventSinkCookie == TF_INVALID_COOKIE)
    return;
  if (SUCCEEDED(_pThreadMgr->QueryInterface(IID_ITfSource, (void**)&pSource))) {
    pSource->UnadviseSink(_dwThreadMgrEventSinkCookie);
    pSource->Release();
  }
  _dwThreadMgrEventSinkCookie = TF_INVALID_COOKIE;
}
