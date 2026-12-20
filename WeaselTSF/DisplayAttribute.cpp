#include "stdafx.h"

#include "WeaselTSF.h"

void WeaselTSF::_ClearCompositionDisplayAttributes(TfEditCookie ec,
                                                   _In_ ITfContext* pContext,
                                                   _In_ ITfRange* range) {
  com_ptr<ITfProperty> property;
  if (pContext && range &&
      pContext->GetProperty(GUID_PROP_ATTRIBUTE, &property) == S_OK && property)
    property->Clear(ec, range);
}

BOOL WeaselTSF::_SetCompositionDisplayAttributes(TfEditCookie ec,
                                                 _In_ ITfContext* pContext,
                                                 ITfRange* pRangeComposition) {
  com_ptr<ITfProperty> property;
  if (!pContext || !pRangeComposition ||
      pContext->GetProperty(GUID_PROP_ATTRIBUTE, &property) != S_OK ||
      !property)
    return FALSE;
  VARIANT var{};
  var.vt = VT_I4;
  var.lVal = _gaDisplayAttributeInput;
  return property->SetValue(ec, pRangeComposition, &var) == S_OK;
}

BOOL WeaselTSF::_InitDisplayAttributeGuidAtom() {
  ITfCategoryMgr* pCategoryMgr = nullptr;
  HRESULT hr =
      CoCreateInstance(CLSID_TF_CategoryMgr, nullptr, CLSCTX_INPROC_SERVER,
                       IID_ITfCategoryMgr, (void**)&pCategoryMgr);

  if (FAILED(hr)) {
    return FALSE;
  }

  hr = pCategoryMgr->RegisterGUID(c_guidDisplayAttributeInput,
                                  &_gaDisplayAttributeInput);
  if (FAILED(hr)) {
    goto Exit;
  }

Exit:
  pCategoryMgr->Release();

  return (hr == S_OK);
}
