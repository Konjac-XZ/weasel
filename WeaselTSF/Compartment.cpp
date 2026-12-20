#include "stdafx.h"
#include "WeaselTSF.h"
#include "Compartment.h"
#include "CompartmentValues.h"
#include <resource.h>
#include <functional>
#include <utility>
#include "ResponseParser.h"
#include "CandidateList.h"
#include "LanguageBar.h"

STDMETHODIMP CCompartmentEventSink::QueryInterface(REFIID riid,
                                                   _Outptr_ void** ppvObj) {
  if (ppvObj == nullptr)
    return E_INVALIDARG;

  *ppvObj = nullptr;

  if (IsEqualIID(riid, IID_IUnknown) ||
      IsEqualIID(riid, IID_ITfCompartmentEventSink)) {
    *ppvObj = (CCompartmentEventSink*)this;
  }

  if (*ppvObj) {
    AddRef();
    return S_OK;
  }

  return E_NOINTERFACE;
}

STDMETHODIMP_(ULONG) CCompartmentEventSink::AddRef() {
  return ++_refCount;
}

STDMETHODIMP_(ULONG) CCompartmentEventSink::Release() {
  LONG cr = --_refCount;

  assert(_refCount >= 0);

  if (_refCount == 0) {
    delete this;
  }

  return cr;
}

STDMETHODIMP CCompartmentEventSink::OnChange(_In_ REFGUID guidCompartment) {
  if (!_callback || _handling)
    return S_OK;
  // Unadvise can run synchronously during a notification.
  const com_ptr<CCompartmentEventSink> self(this);
  const weasel::tsf::NotificationGuard guard(_handling);
  const auto callback = _callback;
  return callback(guidCompartment);
}

HRESULT CCompartmentEventSink::_Advise(_In_ com_ptr<IUnknown> punk,
                                       _In_ REFGUID guidCompartment) {
  const com_ptr<CCompartmentEventSink> self(this);
  com_ptr<ITfCompartmentMgr> manager;
  auto hr = weasel::tsf::GetManager(punk, manager);
  if (FAILED(hr))
    return hr;
  com_ptr<ITfCompartment> compartment;
  hr = weasel::tsf::GetCompartment(manager, guidCompartment, compartment);
  if (FAILED(hr))
    return hr;
  com_ptr<ITfSource> source;
  hr = compartment->QueryInterface(&source);
  if (FAILED(hr) || !source)
    return FAILED(hr) ? hr : E_NOINTERFACE;
  DWORD cookie = TF_INVALID_COOKIE;
  hr = source->AdviseSink(IID_ITfCompartmentEventSink, this, &cookie);
  if (FAILED(hr) || cookie == TF_INVALID_COOKIE)
    return FAILED(hr) ? hr : E_UNEXPECTED;
  if (!_callback) {
    source->UnadviseSink(cookie);
    return E_UNEXPECTED;
  }
  _compartment = compartment;
  _cookie = cookie;
  return S_OK;
}

HRESULT CCompartmentEventSink::_Unadvise() {
  _callback = {};
  if (!_compartment || _cookie == TF_INVALID_COOKIE)
    return S_OK;
  com_ptr<ITfCompartment> compartment;
  compartment.Attach(_compartment.Detach());
  const DWORD cookie = std::exchange(_cookie, TF_INVALID_COOKIE);
  com_ptr<ITfSource> source;
  const auto hr = compartment->QueryInterface(&source);
  if (FAILED(hr) || !source)
    return FAILED(hr) ? hr : E_NOINTERFACE;
  return source->UnadviseSink(cookie);
}

BOOL WeaselTSF::_IsKeyboardDisabled() {
  const auto thread = _pThreadMgr;
  com_ptr<ITfDocumentMgr> document;
  com_ptr<ITfContext> context;
  if (!thread || _deactivating || thread->GetFocus(&document) != S_OK ||
      !document || document->GetTop(&context) != S_OK || !context)
    return TRUE;
  // Some hosts have no context compartments. An explicit disable flag
  // always wins, even if EMPTYCONTEXT is present and false.
  com_ptr<ITfCompartmentMgr> manager;
  return weasel::tsf::GetManager(context, manager) == S_OK &&
         weasel::tsf::KeyboardDisabled(manager);
}

BOOL WeaselTSF::_IsKeyboardOpen() {
  DWORD value = 0;
  return _GetCompartmentDWORD(value, GUID_COMPARTMENT_KEYBOARD_OPENCLOSE) ==
             S_OK &&
         value != 0;
}

HRESULT WeaselTSF::_SetKeyboardOpen(BOOL fOpen) {
  return _SetCompartmentDWORD(fOpen ? 1 : 0,
                              GUID_COMPARTMENT_KEYBOARD_OPENCLOSE);
}

HRESULT WeaselTSF::_GetCompartmentDWORD(DWORD& value, const GUID guid) {
  value = 0;
  const auto thread = _pThreadMgr;
  com_ptr<ITfCompartmentMgr> manager;
  const auto hr = weasel::tsf::GetManager(thread, manager);
  if (FAILED(hr))
    return hr;
  return weasel::tsf::Read(manager, guid, value);
}

HRESULT WeaselTSF::_SetCompartmentDWORD(const DWORD& value, const GUID guid) {
  const auto thread = _pThreadMgr;
  com_ptr<ITfCompartmentMgr> manager;
  const auto hr = weasel::tsf::GetManager(thread, manager);
  if (FAILED(hr))
    return hr;
  if (thread != _pThreadMgr)
    return E_UNEXPECTED;
  return weasel::tsf::Write(manager, _tfClientId, guid, value);
}

BOOL WeaselTSF::_InitCompartment() {
  using namespace std::placeholders;

  auto callback = std::bind(&WeaselTSF::_HandleCompartment, this, _1);
  _pKeyboardCompartmentSink.Attach(new CCompartmentEventSink(callback));
  if (!_pKeyboardCompartmentSink)
    return FALSE;
  const auto thread = _pThreadMgr;
  if (!thread)
    return FALSE;
  // The open/close compartment is optional in some hosts.
  _pKeyboardCompartmentSink->_Advise((IUnknown*)_pThreadMgr,
                                     GUID_COMPARTMENT_KEYBOARD_OPENCLOSE);
  if (thread != _pThreadMgr)
    return FALSE;

  _pConvertionCompartmentSink.Attach(new CCompartmentEventSink(callback));
  if (!_pConvertionCompartmentSink)
    return FALSE;
  const auto hr = _pConvertionCompartmentSink->_Advise(
      (IUnknown*)_pThreadMgr, GUID_COMPARTMENT_KEYBOARD_INPUTMODE_CONVERSION);
  return SUCCEEDED(hr) && thread == _pThreadMgr;
}

void WeaselTSF::_UninitCompartment() {
  if (_pKeyboardCompartmentSink) {
    com_ptr<CCompartmentEventSink> sink;
    sink.Attach(_pKeyboardCompartmentSink.Detach());
    sink->_Unadvise();
  }
  if (_pConvertionCompartmentSink) {
    com_ptr<CCompartmentEventSink> sink;
    sink.Attach(_pConvertionCompartmentSink.Detach());
    sink->_Unadvise();
  }
}

HRESULT WeaselTSF::_HandleCompartment(REFGUID guidCompartment) {
  const com_ptr<WeaselTSF> self(this);
  const auto thread = _pThreadMgr;
  if (!thread || _deactivating)
    return S_OK;
  if (IsEqualGUID(guidCompartment, GUID_COMPARTMENT_KEYBOARD_OPENCLOSE)) {
    if (_isToOpenClose) {
      BOOL isOpen = _IsKeyboardOpen();
      if (thread != _pThreadMgr)
        return S_OK;
      // clear composition when close keyboard
      if (!isOpen && _pEditSessionContext) {
        _ClearComposition();
        _EndComposition(_pEditSessionContext, true);
      }
      _EnableLanguageBar(isOpen);
      _UpdateLanguageBar(_status);
    } else {
      _status.ascii_mode = !_status.ascii_mode;
      _SetKeyboardOpen(true);
      if (thread != _pThreadMgr)
        return S_OK;
      if (_pLangBarButton && _pLangBarButton->IsLangBarDisabled())
        _EnableLanguageBar(true);
      _HandleLangBarMenuSelect(_status.ascii_mode
                                   ? ID_WEASELTRAY_ENABLE_ASCII
                                   : ID_WEASELTRAY_DISABLE_ASCII);
      if (_pEditSessionContext)
        _ClearComposition();
      _UpdateLanguageBar(_status);
    }
  } else if (IsEqualGUID(guidCompartment,
                         GUID_COMPARTMENT_KEYBOARD_INPUTMODE_CONVERSION)) {
    // Updating the language bar can synchronously report our own conversion
    // mode write. The pipe may already contain a later key's reply.
    if ((_pLangBarButton && _pLangBarButton->syncing) ||
        _pendingKeyEdits->Pending() || _pendingAsyncEdits->refreshing)
      return S_OK;
    BOOL isOpen = _IsKeyboardOpen();
    if (isOpen && thread == _pThreadMgr) {
      weasel::ResponseParser parser(NULL, NULL, &_status, NULL,
                                    &_cand->style());
      bool ok = m_client.GetResponseData(std::ref(parser));
      _UpdateLanguageBar(_status);
    }
  }
  return S_OK;
}
