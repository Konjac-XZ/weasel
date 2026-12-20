#pragma once
#include <msctf.h>
#include <atlcomcli.h>

namespace weasel::tsf {

// TSF runs these callbacks on the apartment thread. GetValue and SetValue
// can synchronously reenter the sink, including during deactivation.
class NotificationGuard {
 public:
  explicit NotificationGuard(bool& active) : active_(active) { active_ = true; }
  ~NotificationGuard() { active_ = false; }
  NotificationGuard(const NotificationGuard&) = delete;
  NotificationGuard& operator=(const NotificationGuard&) = delete;

 private:
  bool& active_;
};

inline HRESULT GetManager(IUnknown* owner,
                          CComPtr<ITfCompartmentMgr>& manager) {
  if (!owner)
    return E_UNEXPECTED;
  const auto hr = owner->QueryInterface(IID_PPV_ARGS(&manager));
  if (FAILED(hr))
    return hr;
  return hr == S_OK && manager ? S_OK : E_NOINTERFACE;
}

inline HRESULT GetCompartment(ITfCompartmentMgr* manager,
                              REFGUID guid,
                              CComPtr<ITfCompartment>& compartment) {
  if (!manager)
    return E_UNEXPECTED;
  const auto hr = manager->GetCompartment(guid, &compartment);
  if (FAILED(hr))
    return hr;
  return hr == S_OK && compartment ? S_OK : E_UNEXPECTED;
}

inline HRESULT Read(ITfCompartment* compartment, DWORD& value) {
  value = 0;
  if (!compartment)
    return E_UNEXPECTED;
  CComVariant data;
  const auto hr = compartment->GetValue(&data);
  if (hr != S_OK)
    return hr;
  if (data.vt == VT_EMPTY)
    return S_FALSE;
  if (data.vt != VT_I4)
    return DISP_E_TYPEMISMATCH;
  value = static_cast<DWORD>(data.lVal);
  return S_OK;
}

inline HRESULT Read(ITfCompartmentMgr* manager, REFGUID guid, DWORD& value) {
  value = 0;
  CComPtr<ITfCompartment> compartment;
  const auto hr = GetCompartment(manager, guid, compartment);
  return FAILED(hr) ? hr : Read(compartment, value);
}

inline HRESULT Write(ITfCompartment* compartment,
                     TfClientId client,
                     DWORD value) {
  if (!compartment)
    return E_UNEXPECTED;
  CComVariant data(static_cast<LONG>(value));
  return compartment->SetValue(client, &data);
}

inline HRESULT Write(ITfCompartmentMgr* manager,
                     TfClientId client,
                     REFGUID guid,
                     DWORD value) {
  CComPtr<ITfCompartment> compartment;
  const auto hr = GetCompartment(manager, guid, compartment);
  return FAILED(hr) ? hr : Write(compartment, client, value);
}

inline bool KeyboardDisabled(ITfCompartmentMgr* manager) {
  DWORD value = 0;
  return (Read(manager, GUID_COMPARTMENT_KEYBOARD_DISABLED, value) == S_OK &&
          value != 0) ||
         (Read(manager, GUID_COMPARTMENT_EMPTYCONTEXT, value) == S_OK &&
          value != 0);
}

template <typename Button, typename Status>
void SyncLanguageBar(IUnknown* owner,
                     TfClientId client,
                     const CComPtr<Button>& current,
                     const Status& status) {
  const auto button = current;
  if (!owner || !button || button->syncing)
    return;
  const NotificationGuard guard(button->syncing);
  CComPtr<ITfCompartmentMgr> manager;
  CComPtr<ITfCompartment> compartment;
  const auto& mode = GUID_COMPARTMENT_KEYBOARD_INPUTMODE_CONVERSION;
  DWORD flags = 0;
  if (GetManager(owner, manager) == S_OK && current == button &&
      GetCompartment(manager, mode, compartment) == S_OK && current == button &&
      Read(compartment, flags) == S_OK && current == button) {
    DWORD next =
        flags & ~(TF_CONVERSIONMODE_NATIVE | TF_CONVERSIONMODE_FULLSHAPE);
    if (!status.ascii_mode)
      next |= TF_CONVERSIONMODE_NATIVE;
    if (status.full_shape)
      next |= TF_CONVERSIONMODE_FULLSHAPE;
    if (next != flags)
      Write(compartment, client, next);
  }
  // SetValue may have detached this button or installed a new one.
  if (current == button)
    button->UpdateWeaselStatus(status);
}
}  // namespace weasel::tsf
