#include "stdafx.h"
#include "WeaselTSF.h"

STDMETHODIMP WeaselTSF::OnEndEdit(ITfContext* pContext,
                                  TfEditCookie ecReadOnly,
                                  ITfEditRecord* pEditRecord) {
  if (!pContext || !pEditRecord || _retiringDocument ||
      pContext != _pTextEditSinkContext || pContext != _pEditSessionContext)
    return S_OK;
  if (!_pComposition && (!_hasCommittedContext || !_hasFocus ||
                         _status.composing || _pendingKeyEdits->Pending()))
    return S_OK;

  // A host query can switch focus, replace the composition, or process a
  // new key in the same context before returning the old selection.
  com_ptr<WeaselTSF> keepAlive(this);
  const auto queue = _pendingKeyEdits;
  const auto revision = queue->revision();
  const auto sink = _sinkRevision;
  const auto composition = _pComposition;
  const auto current = [&] {
    return _pThreadMgr && !_deactivating && sink == _sinkRevision &&
           queue == _pendingKeyEdits && revision == queue->revision() &&
           composition == _pComposition && pContext == _pTextEditSinkContext &&
           pContext == _pEditSessionContext;
  };
  BOOL changed = FALSE;
  if (pEditRecord->GetSelectionStatus(&changed) != S_OK || !changed ||
      !current())
    return S_OK;

  if (!composition) {
    // OnEndEdit also runs after our own SetSelection on commit. Only
    // invalidate on a confirmed external change, once per committed run.
    // This path never requests the selection or reads any document text.
    BOOL ours = TRUE;
    if (pContext->InWriteSession(_tfClientId, &ours) == S_OK && !ours &&
        current() && _hasFocus && _hasCommittedContext && !_status.composing &&
        !queue->Pending()) {
      _hasCommittedContext = false;
      m_client.NotifyDocumentChange();
    }
    return S_OK;
  }

  TF_SELECTION selection{};
  ULONG count = 0;
  const auto hr = pContext->GetSelection(ecReadOnly, TF_DEFAULT_SELECTION, 1,
                                         &selection, &count);
  com_ptr<ITfRange> selected, covered;
  selected.Attach(selection.range);
  if (hr != S_OK || count != 1 || !selected || !current() ||
      composition->GetRange(&covered) != S_OK || !covered || !current())
    return S_OK;

  // A failed comparison is not evidence of a caret exit. Preserve both
  // endpoints of the composition as valid insertion positions.
  LONG start = 0, end = 0;
  if (covered->CompareStart(ecReadOnly, selected, TF_ANCHOR_START, &start) !=
          S_OK ||
      !current() ||
      covered->CompareEnd(ecReadOnly, selected, TF_ANCHOR_END, &end) != S_OK ||
      !current() || (start <= 0 && end >= 0))
    return S_OK;

  // End the spelling and invalidate its queued edits and model context.
  // _AbortComposition requests a separate write cookie to clear the range.
  _retiringDocument = true;
  m_client.NotifyDocumentChange();
  if (current())
    _AbortComposition(true);
  _retiringDocument = false;
  return S_OK;
}

STDMETHODIMP WeaselTSF::OnLayoutChange(ITfContext* pContext,
                                       TfLayoutCode lcode,
                                       ITfContextView* pContextView) {
  if (!_IsComposing())
    return S_OK;

  if (!pContext || pContext != _pTextEditSinkContext ||
      pContext != _pEditSessionContext)
    return S_OK;

  if (lcode == TF_LC_CHANGE)
    _UpdateCompositionWindow(pContext);
  return S_OK;
}

BOOL WeaselTSF::_InitTextEditSink(com_ptr<ITfDocumentMgr> pDocMgr) {
  const auto revision = ++_sinkRevision;
  // UnadviseSink, GetTop and AdviseSink can all reenter OnSetFocus or
  // Deactivate. A nested call must see no old cookies and own any new ones.
  com_ptr<ITfContext> previous;
  previous.Attach(_pTextEditSinkContext.Detach());
  const auto old_edit = std::exchange(_dwTextEditSinkCookie, TF_INVALID_COOKIE);
  const auto old_layout =
      std::exchange(_dwTextLayoutSinkCookie, TF_INVALID_COOKIE);
  const auto unadvise = [](ITfSource* source, DWORD edit, DWORD layout) {
    if (edit != TF_INVALID_COOKIE)
      source->UnadviseSink(edit);
    if (layout != TF_INVALID_COOKIE)
      source->UnadviseSink(layout);
  };
  if (previous &&
      (old_edit != TF_INVALID_COOKIE || old_layout != TF_INVALID_COOKIE)) {
    com_ptr<ITfSource> source;
    if (previous->QueryInterface(&source) == S_OK && source)
      unadvise(source, old_edit, old_layout);
  }
  if (revision != _sinkRevision)
    return FALSE;

  com_ptr<ITfContext> next;
  const auto hr = pDocMgr ? pDocMgr->GetTop(&next) : S_OK;
  if (revision != _sinkRevision)
    return FALSE;
  if (hr != S_OK || !next) {
    _ResetPendingEdits();
    return hr == S_OK;
  }
  if (previous != next)
    _ResetPendingEdits();

  com_ptr<ITfSource> source;
  DWORD edit = TF_INVALID_COOKIE, layout = TF_INVALID_COOKIE;
  if (next->QueryInterface(&source) == S_OK && source &&
      revision == _sinkRevision) {
    if (source->AdviseSink(IID_ITfTextEditSink, (ITfTextEditSink*)this,
                           &edit) != S_OK)
      edit = TF_INVALID_COOKIE;
    if (revision == _sinkRevision &&
        source->AdviseSink(IID_ITfTextLayoutSink, (ITfTextLayoutSink*)this,
                           &layout) != S_OK)
      layout = TF_INVALID_COOKIE;
    if (revision != _sinkRevision) {
      unadvise(source, edit, layout);
      return FALSE;
    }
  }
  if (revision != _sinkRevision)
    return FALSE;
  if (edit == TF_INVALID_COOKIE && layout == TF_INVALID_COOKIE) {
    _ResetPendingEdits();
    return FALSE;
  }
  _pTextEditSinkContext.Attach(next.Detach());
  _dwTextEditSinkCookie = edit;
  _dwTextLayoutSinkCookie = layout;
  return TRUE;
}
