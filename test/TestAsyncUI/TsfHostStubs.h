#pragma once

// The scheduling test links the production edit, focus and keyboard sinks
// without loading a text service or registering it with the operating system.
// Only the COM surface those files call needs behavior. The remaining methods
// below complete the interface vtables.
#define UNUSED_METHOD(signature) \
  STDMETHODIMP signature {       \
    return E_NOTIMPL;            \
  }

template <typename Interface>
struct HostStub : Interface {
  STDMETHODIMP_(ULONG) AddRef() override { return 2; }
  STDMETHODIMP_(ULONG) Release() override { return 1; }
  STDMETHODIMP QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
};

struct HostContext : HostStub<ITfContext> {
  STDMETHODIMP QueryInterface(REFIID, void**) override;
  STDMETHODIMP RequestEditSession(TfClientId,
                                  ITfEditSession*,
                                  DWORD,
                                  HRESULT*) override;
  UNUSED_METHOD(InWriteSession(TfClientId, BOOL*))
  STDMETHODIMP GetSelection(TfEditCookie,
                            ULONG,
                            ULONG,
                            TF_SELECTION*,
                            ULONG*) override;
  UNUSED_METHOD(SetSelection(TfEditCookie, ULONG, const TF_SELECTION*))
  UNUSED_METHOD(GetStart(TfEditCookie, ITfRange**))
  UNUSED_METHOD(GetEnd(TfEditCookie, ITfRange**))
  UNUSED_METHOD(GetActiveView(ITfContextView**))
  UNUSED_METHOD(EnumViews(IEnumTfContextViews**))
  UNUSED_METHOD(GetStatus(TF_STATUS*))
  UNUSED_METHOD(GetProperty(REFGUID, ITfProperty**))
  UNUSED_METHOD(GetAppProperty(REFGUID, ITfReadOnlyProperty**))
  UNUSED_METHOD(TrackProperties(const GUID**,
                                ULONG,
                                const GUID**,
                                ULONG,
                                ITfReadOnlyProperty**))
  UNUSED_METHOD(EnumProperties(IEnumTfProperties**))
  STDMETHODIMP GetDocumentMgr(ITfDocumentMgr**) override;
  UNUSED_METHOD(CreateRangeBackup(TfEditCookie, ITfRange*, ITfRangeBackup**))
};

struct HostRange : HostStub<ITfRange> {
  LONG start = 0, end = 0;
  HRESULT start_status = S_OK, end_status = S_OK;
  STDMETHODIMP CompareStart(TfEditCookie, ITfRange*, TfAnchor, LONG*) override;
  STDMETHODIMP CompareEnd(TfEditCookie, ITfRange*, TfAnchor, LONG*) override;
  UNUSED_METHOD(GetText(TfEditCookie, DWORD, WCHAR*, ULONG, ULONG*))
  UNUSED_METHOD(SetText(TfEditCookie, DWORD, const WCHAR*, LONG))
  UNUSED_METHOD(GetFormattedText(TfEditCookie, IDataObject**))
  UNUSED_METHOD(GetEmbedded(TfEditCookie, REFGUID, REFIID, IUnknown**))
  UNUSED_METHOD(InsertEmbedded(TfEditCookie, DWORD, IDataObject*))
  UNUSED_METHOD(ShiftStart(TfEditCookie, LONG, LONG*, const TF_HALTCOND*))
  UNUSED_METHOD(ShiftEnd(TfEditCookie, LONG, LONG*, const TF_HALTCOND*))
  UNUSED_METHOD(ShiftStartToRange(TfEditCookie, ITfRange*, TfAnchor))
  UNUSED_METHOD(ShiftEndToRange(TfEditCookie, ITfRange*, TfAnchor))
  UNUSED_METHOD(ShiftStartRegion(TfEditCookie, TfShiftDir, BOOL*))
  UNUSED_METHOD(ShiftEndRegion(TfEditCookie, TfShiftDir, BOOL*))
  UNUSED_METHOD(IsEmpty(TfEditCookie, BOOL*))
  UNUSED_METHOD(Collapse(TfEditCookie, TfAnchor))
  UNUSED_METHOD(IsEqualStart(TfEditCookie, ITfRange*, TfAnchor, BOOL*))
  UNUSED_METHOD(IsEqualEnd(TfEditCookie, ITfRange*, TfAnchor, BOOL*))
  UNUSED_METHOD(AdjustForInsert(TfEditCookie, ULONG, BOOL*))
  UNUSED_METHOD(GetGravity(TfGravity*, TfGravity*))
  UNUSED_METHOD(SetGravity(TfEditCookie, TfGravity, TfGravity))
  UNUSED_METHOD(Clone(ITfRange**))
  UNUSED_METHOD(GetContext(ITfContext**))
};

struct HostComposition : HostStub<ITfComposition> {
  HostRange range;
  STDMETHODIMP GetRange(ITfRange** out) override {
    *out = &range;
    range.AddRef();
    return S_OK;
  }
  UNUSED_METHOD(ShiftStart(TfEditCookie, ITfRange*))
  UNUSED_METHOD(ShiftEnd(TfEditCookie, ITfRange*))
  UNUSED_METHOD(EndComposition(TfEditCookie))
};

struct HostDocument : HostStub<ITfDocumentMgr> {
  STDMETHODIMP QueryInterface(REFIID, void**) override;
  STDMETHODIMP GetTop(ITfContext**) override;
  UNUSED_METHOD(
      CreateContext(TfClientId, DWORD, IUnknown*, ITfContext**, TfEditCookie*))
  UNUSED_METHOD(Push(ITfContext*))
  UNUSED_METHOD(Pop(DWORD))
  UNUSED_METHOD(GetBase(ITfContext**))
  UNUSED_METHOD(EnumContexts(IEnumTfContexts**))
};

struct HostThread : HostStub<ITfThreadMgr> {
  STDMETHODIMP GetFocus(ITfDocumentMgr**) override;
  UNUSED_METHOD(Activate(TfClientId*))
  UNUSED_METHOD(Deactivate())
  UNUSED_METHOD(CreateDocumentMgr(ITfDocumentMgr**))
  UNUSED_METHOD(EnumDocumentMgrs(IEnumTfDocumentMgrs**))
  UNUSED_METHOD(SetFocus(ITfDocumentMgr*))
  UNUSED_METHOD(AssociateFocus(HWND, ITfDocumentMgr*, ITfDocumentMgr**))
  UNUSED_METHOD(IsThreadFocus(BOOL*))
  UNUSED_METHOD(GetFunctionProvider(REFCLSID, ITfFunctionProvider**))
  UNUSED_METHOD(EnumFunctionProviders(IEnumTfFunctionProviders**))
  UNUSED_METHOD(GetGlobalCompartment(ITfCompartmentMgr**))
};

UNUSED_METHOD(WeaselTSF::QueryInterface(REFIID, void**))
UNUSED_METHOD(WeaselTSF::ActivateEx(ITfThreadMgr*, TfClientId, DWORD))
UNUSED_METHOD(WeaselTSF::OnSetThreadFocus())
UNUSED_METHOD(WeaselTSF::OnKillThreadFocus())
UNUSED_METHOD(WeaselTSF::OnCompositionTerminated(TfEditCookie, ITfComposition*))
UNUSED_METHOD(WeaselTSF::OnActivated(REFCLSID, REFGUID, BOOL))
UNUSED_METHOD(
    WeaselTSF::EnumDisplayAttributeInfo(IEnumTfDisplayAttributeInfo**))
UNUSED_METHOD(WeaselTSF::GetDisplayAttributeInfo(REFGUID,
                                                 ITfDisplayAttributeInfo**))
#ifndef WEASEL_REAL_CANDIDATE_LIST
UNUSED_METHOD(CCandidateList::QueryInterface(REFIID, void**))
UNUSED_METHOD(CCandidateList::GetDescription(BSTR*))
UNUSED_METHOD(CCandidateList::GetGUID(GUID*))
UNUSED_METHOD(CCandidateList::Show(BOOL))
UNUSED_METHOD(CCandidateList::IsShown(BOOL*))
UNUSED_METHOD(CCandidateList::GetUpdatedFlags(DWORD*))
UNUSED_METHOD(CCandidateList::GetDocumentMgr(ITfDocumentMgr**))
UNUSED_METHOD(CCandidateList::GetCount(UINT*))
UNUSED_METHOD(CCandidateList::GetSelection(UINT*))
UNUSED_METHOD(CCandidateList::GetString(UINT, BSTR*))
UNUSED_METHOD(CCandidateList::GetPageIndex(UINT*, UINT, UINT*))
UNUSED_METHOD(CCandidateList::SetPageIndex(UINT*, UINT))
UNUSED_METHOD(CCandidateList::GetCurrentPage(UINT*))
UNUSED_METHOD(CCandidateList::SetSelection(UINT))
UNUSED_METHOD(CCandidateList::Finalize())
UNUSED_METHOD(CCandidateList::Abort())
UNUSED_METHOD(CCandidateList::SetIntegrationStyle(GUID))
UNUSED_METHOD(CCandidateList::GetSelectionStyle(
    TfIntegratableCandidateListSelectionStyle*))
UNUSED_METHOD(CCandidateList::OnKeyDown(WPARAM, LPARAM, BOOL*))
UNUSED_METHOD(CCandidateList::ShowCandidateNumbers(BOOL*))
UNUSED_METHOD(CCandidateList::FinalizeExactCompositionString())
#endif
#undef UNUSED_METHOD
