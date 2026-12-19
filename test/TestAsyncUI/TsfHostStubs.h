#pragma once

// The scheduling test links production EditSession.cpp and KeyEventSink.cpp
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
  STDMETHODIMP RequestEditSession(TfClientId,
                                  ITfEditSession*,
                                  DWORD,
                                  HRESULT*) override;
  UNUSED_METHOD(InWriteSession(TfClientId, BOOL*))
  UNUSED_METHOD(GetSelection(TfEditCookie, ULONG, ULONG, TF_SELECTION*, ULONG*))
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
  UNUSED_METHOD(GetDocumentMgr(ITfDocumentMgr**))
  UNUSED_METHOD(CreateRangeBackup(TfEditCookie, ITfRange*, ITfRangeBackup**))
};

struct HostDocument : HostStub<ITfDocumentMgr> {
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
UNUSED_METHOD(WeaselTSF::OnInitDocumentMgr(ITfDocumentMgr*))
UNUSED_METHOD(WeaselTSF::OnUninitDocumentMgr(ITfDocumentMgr*))
UNUSED_METHOD(WeaselTSF::OnSetFocus(ITfDocumentMgr*, ITfDocumentMgr*))
UNUSED_METHOD(WeaselTSF::OnPushContext(ITfContext*))
UNUSED_METHOD(WeaselTSF::OnPopContext(ITfContext*))
UNUSED_METHOD(WeaselTSF::OnEndEdit(ITfContext*, TfEditCookie, ITfEditRecord*))
UNUSED_METHOD(WeaselTSF::OnLayoutChange(ITfContext*,
                                        TfLayoutCode,
                                        ITfContextView*))
UNUSED_METHOD(WeaselTSF::OnSetThreadFocus())
UNUSED_METHOD(WeaselTSF::OnKillThreadFocus())
UNUSED_METHOD(WeaselTSF::OnCompositionTerminated(TfEditCookie, ITfComposition*))
UNUSED_METHOD(WeaselTSF::OnActivated(REFCLSID, REFGUID, BOOL))
UNUSED_METHOD(
    WeaselTSF::EnumDisplayAttributeInfo(IEnumTfDisplayAttributeInfo**))
UNUSED_METHOD(WeaselTSF::GetDisplayAttributeInfo(REFGUID,
                                                 ITfDisplayAttributeInfo**))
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
#undef UNUSED_METHOD
