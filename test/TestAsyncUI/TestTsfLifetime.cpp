// Direct COM factory stress test. No registration, desktop input or
// connection to a running Weasel service is needed.
#include <windows.h>
#include <msctf.h>
#include <cstdio>

namespace {
constexpr CLSID kWeasel = {0xa3f4cded,
                           0xb1e9,
                           0x41ee,
                           {0x9c, 0xa6, 0x7b, 0x4d, 0x0d, 0xe6, 0xcb, 0x0a}};

// Accept one thread-manager event sink and reject the key-event manager.
// This exercises the real partial activation and teardown without language
// bar, keyboard, candidate windows or pipe traffic.
struct Host : ITfThreadMgr, ITfSource {
  ULONG refs = 1;
  IUnknown* advised = nullptr;
  ITfTextInputProcessorEx* interrupt = nullptr;
  unsigned interrupted = 0;
  STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
    *out = nullptr;
    if (iid == IID_ITfSource)
      *out = static_cast<ITfSource*>(this);
    else if (iid == IID_IUnknown || iid == IID_ITfThreadMgr)
      *out = static_cast<ITfThreadMgr*>(this);
    else
      return E_NOINTERFACE;
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++refs; }
  STDMETHODIMP_(ULONG) Release() override { return --refs; }
  STDMETHODIMP AdviseSink(REFIID iid, IUnknown* sink, DWORD* cookie) override {
    if (advised || iid != IID_ITfThreadMgrEventSink)
      return E_FAIL;
    *cookie = 9;
    advised = sink;
    advised->AddRef();
    return S_OK;
  }
  STDMETHODIMP UnadviseSink(DWORD cookie) override {
    if (cookie != 9 || !advised)
      return E_FAIL;
    advised->Release();
    advised = nullptr;
    return S_OK;
  }
  STDMETHODIMP GetFocus(ITfDocumentMgr** focus) override {
    *focus = nullptr;
    if (auto service = interrupt) {
      interrupt = nullptr;
      if (service->Deactivate() != S_OK ||
          service->ActivateEx(this, 3, 0) != E_UNEXPECTED)
        return E_FAIL;
      ++interrupted;
    }
    return S_OK;
  }
#define STUB(f) \
  STDMETHODIMP f override { return E_NOTIMPL; }
  STUB(Activate(TfClientId*))
  STUB(Deactivate())
  STUB(CreateDocumentMgr(ITfDocumentMgr**))
  STUB(EnumDocumentMgrs(IEnumTfDocumentMgrs**))
  STUB(SetFocus(ITfDocumentMgr*))
  STUB(AssociateFocus(HWND, ITfDocumentMgr*, ITfDocumentMgr**))
  STUB(IsThreadFocus(BOOL*))
  STUB(GetFunctionProvider(REFCLSID, ITfFunctionProvider**))
  STUB(EnumFunctionProviders(IEnumTfFunctionProviders**))
  STUB(GetGlobalCompartment(ITfCompartmentMgr**))
#undef STUB
};
}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc != 2 || FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)))
    return 1;
  const auto dll = LoadLibraryExW(
      argv[1], nullptr,
      LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!dll)
    return 2;
  const auto get = reinterpret_cast<decltype(&DllGetClassObject)>(
      GetProcAddress(dll, "DllGetClassObject"));
  const auto unload = reinterpret_cast<decltype(&DllCanUnloadNow)>(
      GetProcAddress(dll, "DllCanUnloadNow"));
  if (!get || !unload || unload() != S_OK)
    return 3;
  IClassFactory* factory = nullptr;
  if (FAILED(get(kWeasel, IID_PPV_ARGS(&factory))) || !factory ||
      unload() != S_FALSE)
    return 4;
  Host host;
  for (unsigned i = 0; i < 256; ++i) {
    ITfTextInputProcessorEx* service = nullptr;
    if (FAILED(factory->CreateInstance(nullptr, IID_PPV_ARGS(&service))) ||
        !service)
      return 5;
    ITfThreadFocusSink* focus = nullptr;
    if (FAILED(service->QueryInterface(IID_PPV_ARGS(&focus))) || !focus ||
        focus->OnKillThreadFocus() != S_OK || focus->OnSetThreadFocus() != S_OK)
      return 10;
    focus->Release();
    if (i % 2) {
      if (i % 4 == 3)
        host.interrupt = service;
      if (service->ActivateEx(&host, 2, 0) != E_FAIL ||
          service->Deactivate() != S_OK || host.refs != 1 || host.advised)
        return 6;
    }
    const auto refs = service->Release();
    if (refs) {
      std::printf("Leaked %lu service references after iteration %u.\n", refs,
                  i);
      return 7;
    }
    factory->AddRef();
    // One factory and one process-level lifetime hold. This constant must
    // not grow as TSF recreates the service.
    if (factory->Release() != 2)
      return 8;
  }
  if (host.interrupted != 64 || factory->Release() != 1 || unload() != S_FALSE)
    return 9;
  CoUninitialize();
  std::printf(
      "PASS: %zu-bit TSF released 256 instances, including 128 "
      "partial activations and 64 reentrant stops, with a single module "
      "lifetime hold.\n",
      sizeof(void*) * 8);
  return 0;
}
