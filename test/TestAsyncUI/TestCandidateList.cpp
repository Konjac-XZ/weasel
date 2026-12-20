#include "stdafx.h"
#include "WeaselTSF.h"
#include "CandidateList.h"
#include "LanguageBar.h"
#include "Compartment.h"
#define WEASEL_REAL_CANDIDATE_LIST
#include "TsfHostStubs.h"

#include <cstdio>
#include <cstdlib>

// This fixture exercises the COM object without a TSF apartment, desktop
// session or UI window. No candidate action may dispatch to a service.
HINSTANCE g_hInst = GetModuleHandle(nullptr);
void WeaselTSF::_AbortComposition(bool) {
  std::abort();
}
void WeaselTSF::_UpdateComposition(com_ptr<ITfContext>) {
  std::abort();
}

// Simulate a host which ends the active service and immediately starts a
// new one from BeginUIElement or UpdateUIElement. The element manager does
// not retain another reference to the old element.
WeaselTSF::WeaselTSF() : _cRef(1) {}
WeaselTSF::~WeaselTSF() {
  if (_cRef != 1)
    std::abort();
}
STDMETHODIMP_(ULONG) WeaselTSF::AddRef() {
  return ++_cRef;
}
STDMETHODIMP_(ULONG) WeaselTSF::Release() {
  return --_cRef;
}
STDMETHODIMP WeaselTSF::Activate(ITfThreadMgr* mgr, TfClientId) {
  _pThreadMgr = mgr;
  _cand.Attach(new CCandidateList(this));
  return S_OK;
}
STDMETHODIMP WeaselTSF::Deactivate() {
  _cand->EndUI();
  _cand->BindService(nullptr);
  _pThreadMgr.Release();
  return S_OK;
}
#define STUB(signature)               \
  STDMETHODIMP WeaselTSF::signature { \
    return E_NOTIMPL;                 \
  }
STUB(OnInitDocumentMgr(ITfDocumentMgr*))
STUB(OnUninitDocumentMgr(ITfDocumentMgr*))
STUB(OnSetFocus(ITfDocumentMgr*, ITfDocumentMgr*))
STUB(OnPushContext(ITfContext*))
STUB(OnPopContext(ITfContext*))
STUB(OnEndEdit(ITfContext*, TfEditCookie, ITfEditRecord*))
STUB(OnLayoutChange(ITfContext*, TfLayoutCode, ITfContextView*))
STUB(OnSetFocus(BOOL))
STUB(OnTestKeyDown(ITfContext*, WPARAM, LPARAM, BOOL*))
STUB(OnTestKeyUp(ITfContext*, WPARAM, LPARAM, BOOL*))
STUB(OnKeyDown(ITfContext*, WPARAM, LPARAM, BOOL*))
STUB(OnKeyUp(ITfContext*, WPARAM, LPARAM, BOOL*))
STUB(OnPreservedKey(ITfContext*, REFGUID, BOOL*))
STUB(DoEditSession(TfEditCookie))
#undef STUB

STDMETHODIMP HostThread::GetFocus(ITfDocumentMgr** out) {
  *out = nullptr;
  return S_OK;
}

struct Menu : HostStub<ITfUIElementMgr> {
  WeaselTSF service;
  HostThread* owner = nullptr;
  DWORD starts = 0, ends = 0, updates = 0;
  void Replace() {
    service.Deactivate();
    service.Activate(owner, 1);
  }
  STDMETHODIMP BeginUIElement(ITfUIElement*, BOOL* show, DWORD* id) override {
    *show = FALSE;
    *id = ++starts;
    if (starts == 1)
      Replace();
    return S_OK;
  }
  STDMETHODIMP EndUIElement(DWORD id) override {
    if (id != ++ends)
      std::abort();
    service._EndUI();
    return S_OK;
  }
  STDMETHODIMP UpdateUIElement(DWORD id) override {
    if (id != 2 || ++updates != 1)
      std::abort();
    Replace();
    return S_OK;
  }
  STDMETHODIMP GetUIElement(DWORD, ITfUIElement**) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP EnumUIElements(IEnumTfUIElements**) override {
    return E_NOTIMPL;
  }
};

struct Thread : HostThread {
  Menu menu;
  bool cancel_first = true;
  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    if (iid != IID_ITfUIElementMgr)
      return E_NOINTERFACE;
    if (cancel_first) {
      cancel_first = false;
      menu.service._StartUI();
      menu.service._EndUI();
    }
    *out = static_cast<ITfUIElementMgr*>(&menu);
    menu.AddRef();
    return S_OK;
  }
};

int main() {
  com_ptr<CCandidateList> list;
  list.Attach(new CCandidateList(nullptr));
  BSTR a = nullptr;
  BSTR b = nullptr;
  if (list->GetDescription(nullptr) != E_POINTER ||
      FAILED(list->GetDescription(&a)) || FAILED(list->GetDescription(&b)) ||
      !a || !b || a == b || SysStringLen(a) != SysStringLen(b))
    return 1;
  SysFreeString(a);
  SysFreeString(b);
  if (list->GetString(0, nullptr) != E_POINTER ||
      list->GetCount(nullptr) != E_POINTER ||
      list->SetSelection(0) != E_INVALIDARG)
    return 2;
  weasel::Context context;
  context.cinfo.candies.resize(1);
  context.cinfo.candies.front().str = L"墨然";
  list->UpdateUI(context, weasel::Status{});
  UINT count = 0;
  BSTR text = nullptr;
  if (list->GetCount(&count) != S_OK || count != 1 ||
      FAILED(list->SetSelection(0)) || list->SetSelection(1) != E_INVALIDARG ||
      list->GetString(0, &text) != S_OK || !text || SysStringLen(text) != 2 ||
      wcscmp(text, L"墨然"))
    return 3;
  SysFreeString(text);
  text = nullptr;
  if (list->GetString(1, &text) != E_INVALIDARG || text)
    return 4;
  BOOL eaten = TRUE;
  if (list->OnKeyDown(0, 0, &eaten) != E_UNEXPECTED || eaten ||
      list->Abort() != E_UNEXPECTED ||
      list->FinalizeExactCompositionString() != E_UNEXPECTED)
    return 5;
  Thread thread;
  auto& menu = thread.menu;
  menu.owner = &thread;
  auto& service = menu.service;
  service.Activate(&thread, 1);
  service._StartUI();
  if (menu.starts)
    return 7;
  service._StartUI();
  service._StartUI();
  service._UpdateUI(context, weasel::Status{});
  service._StartUI();
  service.Deactivate();
  if (menu.starts != 3 || menu.ends != 3 || menu.updates != 1)
    return 6;
  std::puts("PASS: BSTR ownership, UTF-16, detach, reentrant begin/update/end");
  return 0;
}
