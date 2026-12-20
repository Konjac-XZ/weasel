#include "stdafx.h"
#include "CompartmentValues.h"
#include <cstdio>
#include <cstdlib>
#include <functional>

namespace {
using namespace weasel::tsf;
constexpr TfClientId kClient = 27;

void Check(bool ok, const char* why) {
  if (!ok) {
    std::fprintf(stderr, "FAIL %s\n", why);
    std::exit(1);
  }
}

template <typename Interface>
struct Stub : Interface {
  ULONG refs = 1;
  bool missing = false;
  STDMETHODIMP QueryInterface(REFIID id, void** result) override {
    *result = nullptr;
    if (id != IID_IUnknown && id != __uuidof(Interface))
      return E_NOINTERFACE;
    if (!missing) {
      *result = static_cast<Interface*>(this);
      AddRef();
    }
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++refs; }
  STDMETHODIMP_(ULONG) Release() override { return --refs; }
};

struct Value : Stub<ITfCompartment> {
  LONG value = 0;
  VARTYPE type = VT_I4;
  unsigned reads = 0, writes = 0;
  HRESULT read = S_OK, write = S_OK;
  std::function<void()> on_read, on_write;
  STDMETHODIMP GetValue(VARIANT* v) override {
    ++reads;
    if (on_read)
      on_read();
    if (read != S_OK)
      return read;
    v->vt = type;
    if (type == VT_I4)
      v->lVal = value;
    if (type == VT_BSTR)
      v->bstrVal = SysAllocString(L"wrong type");
    return S_OK;
  }
  STDMETHODIMP SetValue(TfClientId client, const VARIANT* v) override {
    Check(client == kClient && v->vt == VT_I4, "unexpected SetValue arguments");
    ++writes;
    if (on_write)
      on_write();
    if (write == S_OK)
      value = v->lVal;
    return write;
  }
};

struct Manager : Stub<ITfCompartmentMgr> {
  Value disabled, empty, mode;
  unsigned lookups = 0;
  bool null_output = false;
  HRESULT result = S_OK;
  STDMETHODIMP GetCompartment(REFGUID id, ITfCompartment** comp) override {
    ++lookups;
    *comp = nullptr;
    if (result != S_OK || null_output)
      return result;
    if (id == GUID_COMPARTMENT_KEYBOARD_DISABLED)
      *comp = &disabled;
    else if (id == GUID_COMPARTMENT_EMPTYCONTEXT)
      *comp = &empty;
    else if (id == GUID_COMPARTMENT_KEYBOARD_INPUTMODE_CONVERSION)
      *comp = &mode;
    else
      return E_NOINTERFACE;
    (*comp)->AddRef();
    return S_OK;
  }
  STDMETHODIMP ClearCompartment(TfClientId, REFGUID) override {
    return E_NOTIMPL;
  }
  STDMETHODIMP EnumCompartments(IEnumGUID**) override { return E_NOTIMPL; }
};

struct Status {
  bool ascii_mode, full_shape;
};
struct Button : Stub<IUnknown> {
  bool syncing = false;
  unsigned updates = 0;
  void UpdateWeaselStatus(Status) { ++updates; }
};
}  // namespace

int main() {
  Manager manager;
  auto& mode = manager.mode;
  const auto& guid = GUID_COMPARTMENT_KEYBOARD_INPUTMODE_CONVERSION;
  DWORD output = 55;
  Check(!KeyboardDisabled(&manager), "ordinary input was blocked");
  manager.disabled.value = 1;
  Check(KeyboardDisabled(&manager), "empty=0 overrode disabled=1");
  manager.disabled.value = 0;
  manager.empty.value = 1;
  Check(KeyboardDisabled(&manager), "empty context was enabled");
  manager.disabled.type = VT_EMPTY;
  Check(KeyboardDisabled(&manager), "uninitialized first flag masked empty");

  Check(FAILED(Read(nullptr, guid, output)) && output == 0, "missing manager");
  manager.null_output = true;
  Check(FAILED(Read(&manager, guid, output)) &&
            FAILED(Write(&manager, kClient, guid, 1)),
        "success with a null compartment");
  manager.null_output = false;
  manager.result = E_ACCESSDENIED;
  Check(Read(&manager, guid, output) == E_ACCESSDENIED &&
            Write(&manager, kClient, guid, 1) == E_ACCESSDENIED,
        "manager error was lost");
  manager.result = S_OK;
  mode.write = E_FAIL;
  Check(Write(&manager, kClient, guid, 17) == E_FAIL && mode.refs == 1,
        "SetValue failed or leaked a reference");
  mode.write = S_OK;
  mode.writes = 0;
  Button original, replacement;
  CComPtr<Button> active = &original;
  const Status status{false, true};
  auto sync = [&] { SyncLanguageBar(&manager, kClient, active, status); };
  manager.missing = true;
  sync();
  manager.missing = false;
  mode.type = VT_EMPTY;
  Check(Read(&manager, guid, output) == S_FALSE && !output, "VT_EMPTY read");
  sync();
  mode.type = VT_BSTR;
  sync();
  mode.read = E_FAIL;
  sync();
  Check(mode.writes == 0, "missing/empty/failed read caused a write");
  mode.read = S_OK;
  mode.type = VT_I4;
  mode.value = 0x4000;
  Check(Read(&manager, guid, output) == S_OK && output == 0x4000, "DWORD read");
  mode.on_write = sync;  // reenter before the host stores the new value
  const unsigned prior = original.updates;
  const unsigned before = manager.lookups;
  sync();
  Check(manager.lookups == before + 1, "mode fetched twice for one update");
  Check(mode.writes == 1 && original.updates == prior + 1 &&
            mode.value == (0x4000 | TF_CONVERSIONMODE_NATIVE |
                           TF_CONVERSIONMODE_FULLSHAPE),
        "mode bits or synchronous reentry");
  sync();
  Check(mode.writes == 1, "unchanged mode was written twice");
  mode.value = 0;
  mode.on_write = [&] { active.Release(); };
  sync();
  Check(!active && original.updates == prior + 2 && !original.syncing &&
            original.refs == 1,
        "button was used after SetValue detached it");
  active = &original;
  mode.on_read = [&] { active = &replacement; };
  mode.value = 0;
  sync();
  Check(active == &replacement && !replacement.updates && mode.writes == 2,
        "stale read affected a new button");
  active.Release();
  Check(manager.refs == 1 && mode.refs == 1 && manager.disabled.refs == 1 &&
            manager.empty.refs == 1 && replacement.refs == 1 &&
            original.refs == 1,
        "leaked COM references");
  std::puts(
      "PASS TSF keyboard flags, compartment failures and reentrant language "
      "bar");
  return 0;
}
