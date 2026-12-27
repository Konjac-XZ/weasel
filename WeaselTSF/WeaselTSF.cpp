#include "stdafx.h"
#include <WeaselTrace.h>

#include <WeaselIPCData.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include "WeaselTSF.h"
#include "CandidateList.h"
#include "LanguageBar.h"
#include "Compartment.h"
#include "ResponseParser.h"

static void error_message(const WCHAR* msg) {
  static DWORD next_tick = 0;
  DWORD now = GetTickCount();
  if (now > next_tick) {
    next_tick = now + 10000;  // (ms)
    MessageBox(NULL, msg, get_weasel_ime_name().c_str(), MB_ICONERROR | MB_OK);
  }
}

WeaselTSF::WeaselTSF() {
  _cRef = 1;

  _dwThreadMgrEventSinkCookie = TF_INVALID_COOKIE;

  _dwTextEditSinkCookie = TF_INVALID_COOKIE;
  _dwTextLayoutSinkCookie = TF_INVALID_COOKIE;
  _dwThreadFocusSinkCookie = TF_INVALID_COOKIE;
  _fTestKeyDownPending = FALSE;
  _fTestKeyUpPending = FALSE;

  _fCUASWorkaroundTested = _fCUASWorkaroundEnabled = FALSE;

  // Retain one module reference per process, independent of service objects.
  // Both the exception filter and the registered panel class can outlive
  // any one TSF apartment. Releasing a service must not unload those callbacks.
  static LONG resident = 0;
  if (!InterlockedExchange(&resident, 1))
    DllAddRef();
  DllAddRef();
}

WeaselTSF::~WeaselTSF() {
  _DestroyAsyncWindow();
  DllRelease();
}

STDMETHODIMP WeaselTSF::QueryInterface(REFIID riid, void** ppvObject) {
  if (ppvObject == NULL)
    return E_INVALIDARG;

  *ppvObject = NULL;

  if (IsEqualIID(riid, IID_IUnknown) ||
      IsEqualIID(riid, IID_ITfTextInputProcessor))
    *ppvObject = (ITfTextInputProcessor*)this;
  else if (IsEqualIID(riid, IID_ITfTextInputProcessorEx))
    *ppvObject = (ITfTextInputProcessorEx*)this;
  else if (IsEqualIID(riid, IID_ITfThreadMgrEventSink))
    *ppvObject = (ITfThreadMgrEventSink*)this;
  else if (IsEqualIID(riid, IID_ITfTextEditSink))
    *ppvObject = (ITfTextEditSink*)this;
  else if (IsEqualIID(riid, IID_ITfTextLayoutSink))
    *ppvObject = (ITfTextLayoutSink*)this;
  else if (IsEqualIID(riid, IID_ITfKeyEventSink))
    *ppvObject = (ITfKeyEventSink*)this;
  else if (IsEqualIID(riid, IID_ITfCompositionSink))
    *ppvObject = (ITfCompositionSink*)this;
  else if (IsEqualIID(riid, IID_ITfEditSession))
    *ppvObject = (ITfEditSession*)this;
  else if (IsEqualIID(riid, IID_ITfThreadFocusSink))
    *ppvObject = (ITfThreadFocusSink*)this;
  else if (IsEqualIID(riid, IID_ITfDisplayAttributeProvider))
    *ppvObject = (ITfDisplayAttributeProvider*)this;

  if (*ppvObject) {
    AddRef();
    return S_OK;
  }
  return E_NOINTERFACE;
}

STDMETHODIMP_(ULONG) WeaselTSF::AddRef() {
  return ++_cRef;
}

STDMETHODIMP_(ULONG) WeaselTSF::Release() {
  LONG cr = --_cRef;

  assert(_cRef >= 0);

  if (_cRef == 0)
    delete this;

  return cr;
}

STDMETHODIMP WeaselTSF::Activate(ITfThreadMgr* pThreadMgr,
                                 TfClientId tfClientId) {
  return ActivateEx(pThreadMgr, tfClientId, 0U);
}

STDMETHODIMP WeaselTSF::Deactivate() {
  // A TSF host can deactivate synchronously from GetFocus, AdviseSink or
  // SetValue. Let the outstanding call publish its cookie before teardown.
  if (_activating) {
    _deactivating = true;
    return S_OK;
  }
  if (!_pThreadMgr || _deactivating)
    return S_OK;
  com_ptr<WeaselTSF> keepAlive(this);
  _deactivating = true;
  m_client.SetNotificationWindow(nullptr);
  _DestroyAsyncWindow();
  _hasFocus = false;
  m_client.EndSession();

  _InitTextEditSink(com_ptr<ITfDocumentMgr>());

  _UninitThreadFocusSink();

  _UninitKeyEventSink();
  _UninitPreservedKey();

  _UninitLanguageBar();

  _UninitCompartment();

  _UninitThreadMgrEventSink();

  _cand->EndUI();
  _cand->DestroyAll();
  _pEditSessionContext.Release();
  _detachedEditDocument.Release();
  _FinalizeComposition();
  _status.composing = false;
  _pThreadMgr.Release();
  _tfClientId = TF_CLIENTID_NULL;
  _cand->BindService(nullptr);
  _deactivating = false;

  return S_OK;
}

STDMETHODIMP WeaselTSF::ActivateEx(ITfThreadMgr* pThreadMgr,
                                   TfClientId tfClientId,
                                   DWORD dwFlags) {
  if (!pThreadMgr)
    return E_INVALIDARG;
  if (_pThreadMgr || _deactivating || _activating)
    return E_UNEXPECTED;
  com_ptr<WeaselTSF> keepAlive(this);
  _activating = true;
  // A client can hold the old UI element past Deactivate. Keep that element
  // detached instead of giving it access to the new activation.
  _cand.Attach(new CCandidateList(this));
  LoadWeaselLogLevelFromRegistry();
  com_ptr<ITfDocumentMgr> pDocMgrFocus;
  _activateFlags = dwFlags;

  _pThreadMgr = pThreadMgr;
  _tfClientId = tfClientId;

  if (_deactivating || !_InitThreadMgrEventSink() || _deactivating)
    goto ExitError;

  if ((_pThreadMgr->GetFocus(&pDocMgrFocus) == S_OK) && pDocMgrFocus &&
      !_deactivating) {
    _InitTextEditSink(pDocMgrFocus);
  }

  if (_deactivating || !_InitKeyEventSink() || _deactivating)
    goto ExitError;

  // if (!_InitDisplayAttributeGuidAtom())
  //	goto ExitError;
  //	some app might init failed because it not provide DisplayAttributeInfo,
  // like some opengl stuff
  _InitDisplayAttributeGuidAtom();

  if (_deactivating || !_InitPreservedKey() || _deactivating)
    goto ExitError;

  if (!_InitLanguageBar() || _deactivating)
    goto ExitError;

  if (!_IsKeyboardOpen() && !_deactivating)
    _SetKeyboardOpen(TRUE);

  if (_deactivating || !_InitCompartment() || _deactivating)
    goto ExitError;
  if (!_InitThreadFocusSink() || _deactivating)
    goto ExitError;

  if (!_CreateAsyncWindow() || _deactivating)
    goto ExitError;
  m_client.SetNotificationWindow(_asyncWindow);
  _EnsureServerConnected();
  if (_deactivating)
    goto ExitError;

  _activating = false;
  return S_OK;

ExitError:
  _activating = false;
  _deactivating = false;
  Deactivate();
  return E_FAIL;
}

STDMETHODIMP WeaselTSF::OnSetThreadFocus() {
  if (!_pThreadMgr || _deactivating || !_cand)
    return S_OK;
  _hasFocus = true;
  m_client.FocusIn();
  std::wstring _ToggleImeOnOpenClose{};
  RegGetStringValue(HKEY_CURRENT_USER, L"Software\\Rime\\weasel",
                    L"ToggleImeOnOpenClose", _ToggleImeOnOpenClose);
  _isToOpenClose = (_ToggleImeOnOpenClose == L"yes");
  if (m_client.Echo()) {
    m_client.ProcessKeyEvent(0);
    weasel::ResponseParser parser(NULL, NULL, &_status, NULL, &_cand->style());
    bool ok = m_client.GetResponseData(std::ref(parser));
    if (ok)
      _UpdateLanguageBar(_status);
  }
  return S_OK;
}
STDMETHODIMP WeaselTSF::OnKillThreadFocus() {
  if (!_pThreadMgr || _deactivating || !_cand)
    return S_OK;
  _hasFocus = false;
  m_client.FocusOut();
  _AbortComposition();
  return S_OK;
}
BOOL WeaselTSF::_InitThreadFocusSink() {
  com_ptr<ITfSource> pSource;
  if (FAILED(_pThreadMgr->QueryInterface(&pSource)))
    return FALSE;
  if (FAILED(pSource->AdviseSink(IID_ITfThreadFocusSink,
                                 (ITfThreadFocusSink*)this,
                                 &_dwThreadFocusSinkCookie)))
    return FALSE;
  return TRUE;
}
void WeaselTSF::_UninitThreadFocusSink() {
  if (_dwThreadFocusSinkCookie == TF_INVALID_COOKIE)
    return;
  com_ptr<ITfSource> pSource;
  if (FAILED(_pThreadMgr->QueryInterface(&pSource)))
    return;
  if (FAILED(pSource->UnadviseSink(_dwThreadFocusSinkCookie)))
    return;
  _dwThreadFocusSinkCookie = TF_INVALID_COOKIE;
}

STDMETHODIMP WeaselTSF::OnActivated(REFCLSID clsid,
                                    REFGUID guidProfile,
                                    BOOL isActivated) {
  if (!IsEqualCLSID(clsid, c_clsidTextService)) {
    return S_OK;
  }

  if (isActivated) {
    _ShowLanguageBar(TRUE);
    _UpdateLanguageBar(_status);
  } else {
    _DeleteCandidateList();
    _ShowLanguageBar(FALSE);
  }
  return S_OK;
}

void WeaselTSF::_Reconnect() {
  weasel::trace::Span stage("tsf.reconnect");
  // A new session can reuse the very same server-side numeric ID.
  _ResetPendingEdits();
  m_client.Disconnect();
  if (!m_client.Connect(NULL))
    return;
  m_client.StartSession();
  weasel::ResponseParser parser(NULL, NULL, &_status, NULL, &_cand->style());
  bool ok = m_client.GetResponseData(std::ref(parser));
  if (ok) {
    _UpdateLanguageBar(_status);
  }
}

static unsigned int retry = 0;

bool WeaselTSF::_EnsureServerConnected() {
  weasel::trace::Span stage("tsf.connection");
  if (!m_client.Echo()) {
    _Reconnect();
    retry++;
    if (retry >= 6) {
      HANDLE hMutex = CreateMutex(NULL, TRUE, L"WeaselDeployerExclusiveMutex");
      const auto count_server_process = []() -> int {
        int count = 0;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE)
          return 0;
        PROCESSENTRY32 pe;
        pe.dwSize = sizeof(pe);
        if (Process32First(snap, &pe)) {
          do {
            if (_wcsicmp(pe.szExeFile, L"WeaselServer.exe") == 0)
              count++;
          } while (Process32Next(snap, &pe));
        }
        CloseHandle(snap);
        return count;
      };
      if (!m_client.Echo() && GetLastError() != ERROR_ALREADY_EXISTS &&
          !count_server_process()) {
        const auto dir = _GetRootDir();
        ShellExecuteW(nullptr, L"open", (dir + L"\\start_service.bat").c_str(),
                      nullptr, dir.c_str(), SW_HIDE);
        // The delayed reconnect must not outlive this TSF apartment or DLL.
        if (_asyncWindow &&
            !SetTimer(_asyncWindow, kReconnectTimer, 500, nullptr))
          LOG(WARNING) << "Cannot schedule server reconnect: "
                       << GetLastError();
      }
      if (hMutex) {
        CloseHandle(hMutex);
      }
      retry = 0;
    }
    return (m_client.Echo() != 0);
  } else {
    return true;
  }
}
