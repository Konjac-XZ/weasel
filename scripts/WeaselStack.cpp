// One-shot, x64 diagnostic helper for native and WOW64 Weasel threads.
// cl /O2 /MT /EHsc /std:c++17 WeaselStack.cpp dbghelp.lib advapi32.lib
// WeaselStack.exe <pid> <tid> writes one JSON record to stdout.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#include <tlhelp32.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

namespace {
static_assert(sizeof(void*) == 8, "Build WeaselStack for x64");

struct Handle {
  HANDLE value;
  ~Handle() {
    if (value && value != INVALID_HANDLE_VALUE)
      CloseHandle(value);
  }
};

bool SameUser(HANDLE process) {
  Handle a{}, b{};
  if (!OpenProcessToken(process, TOKEN_QUERY, &a.value) ||
      !OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &b.value))
    return false;
  alignas(TOKEN_USER) BYTE left[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
  alignas(TOKEN_USER) BYTE right[sizeof(left)];
  DWORD size;
  return GetTokenInformation(a.value, TokenUser, left, sizeof(left), &size) &&
         GetTokenInformation(b.value, TokenUser, right, sizeof(right), &size) &&
         EqualSid(reinterpret_cast<TOKEN_USER*>(left)->User.Sid,
                  reinterpret_cast<TOKEN_USER*>(right)->User.Sid);
}

std::vector<MODULEENTRY32W> modules;
bool FindWeasel(DWORD pid, bool wow) {
  Handle snapshot{CreateToolhelp32Snapshot(
      TH32CS_SNAPMODULE | (wow ? TH32CS_SNAPMODULE32 : 0), pid)};
  MODULEENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  if (snapshot.value == INVALID_HANDLE_VALUE ||
      !Module32FirstW(snapshot.value, &entry))
    return false;
  bool found = !_wcsicmp(entry.szModule, L"WeaselServer.exe");
  do {
    found |= !_wcsicmp(entry.szModule, L"weasel.dll") ||
             !_wcsicmp(entry.szModule, L"weaselx64.dll");
    modules.push_back(entry);
  } while (Module32NextW(snapshot.value, &entry));
  return found;
}

const MODULEENTRY32W* ModuleAt(DWORD64 address, DWORD size = 1) {
  for (const auto& m : modules) {
    const auto base = reinterpret_cast<DWORD64>(m.modBaseAddr);
    if (address >= base && size <= m.modBaseSize &&
        address - base <= m.modBaseSize - size)
      return &m;
  }
  return nullptr;
}

// Only this bounded copy and the register context are captured while paused.
// Never call DbgHelp, collect symbols, print, or allocate before resuming.
BYTE stack[192 * 1024];
SIZE_T length;
DWORD64 start;
CONTEXT native{};
WOW64_CONTEXT x86{};
LONGLONG paused_us;

DWORD Capture(HANDLE process, HANDLE thread, bool wow) {
  native.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
  x86.ContextFlags = WOW64_CONTEXT_CONTROL | WOW64_CONTEXT_INTEGER;
  LARGE_INTEGER before, after, freq;
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&before);
  DWORD previous = wow ? Wow64SuspendThread(thread) : SuspendThread(thread);
  if (previous == (DWORD)-1)
    return GetLastError();
  DWORD error = ERROR_SUCCESS;
  if (!(wow ? Wow64GetThreadContext(thread, &x86)
            : GetThreadContext(thread, &native))) {
    error = GetLastError();
  } else {
    start = wow ? x86.Esp : native.Rsp;
    auto ptr = reinterpret_cast<void*>(start);
    MEMORY_BASIC_INFORMATION region{};
    if (!VirtualQueryEx(process, ptr, &region, sizeof(region)) ||
        region.State != MEM_COMMIT || (region.Protect & PAGE_GUARD)) {
      error = ERROR_INVALID_ADDRESS;
    } else {
      SIZE_T bytes = reinterpret_cast<SIZE_T>(region.BaseAddress) +
                     region.RegionSize - start;
      if (!ReadProcessMemory(process, ptr, stack,
                             std::min(bytes, sizeof(stack)), &length))
        error = GetLastError();
    }
  }
  if (ResumeThread(thread) == (DWORD)-1)
    return GetLastError();
  QueryPerformanceCounter(&after);
  paused_us = (after.QuadPart - before.QuadPart) * 1000000 / freq.QuadPart;
  return error;
}

BOOL CALLBACK ReadFrame(HANDLE process, DWORD64 addr, PVOID dst, DWORD size,
                        LPDWORD read) {
  if (read)
    *read = 0;
  if (addr >= start && size <= length && addr - start <= length - size)
    memcpy(dst, stack + (addr - start), size);
  else if (!ModuleAt(addr, size) ||
           !ReadProcessMemory(process, reinterpret_cast<void*>(addr), dst,
                              size, nullptr))
    return FALSE;
  if (read)
    *read = size;
  return TRUE;
}

void PrintFrame(HANDLE process, DWORD64 pc) {
  const auto* m = ModuleAt(pc);
  if (!m) {
    printf("\"<unmapped>\"");
    return;
  }
  DWORD64 base = reinterpret_cast<DWORD64>(m->modBaseAddr);
  DWORD64 displacement = pc - base;
  alignas(SYMBOL_INFO) BYTE storage[sizeof(SYMBOL_INFO) + MAX_SYM_NAME]{};
  auto symbol = reinterpret_cast<SYMBOL_INFO*>(storage);
  symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
  symbol->MaxNameLen = MAX_SYM_NAME;
  std::wstring label(m->szModule);
  DWORD64 offset;
  // DbgHelp may omit ModBase for symbols resolved via an image's exports.
  if (SymFromAddr(process, pc, &offset, symbol) && offset <= pc - base) {
    label += L'!';
    for (ULONG i = 0; i < std::min<ULONG>(symbol->NameLen, 160); ++i)
      label += static_cast<unsigned char>(symbol->Name[i]);
    displacement = offset;
  }
  putchar('"');
  for (auto ch : label)
    putchar(ch >= 32 && ch < 127 && ch != '"' && ch != '\\' ? ch : '?');
  printf("+0x%llx\"", displacement);
}

void Walk(HANDLE process, HANDLE thread, bool wow) {
  // Never inherit symbol server paths from the user's development shell.
  SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_IGNORE_NT_SYMPATH |
                SYMOPT_NO_PROMPTS | SYMOPT_DISABLE_SYMSRV_AUTODETECT |
                SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_UNDNAME |
                SYMOPT_INCLUDE_32BIT_MODULES);
  wchar_t exe[MAX_PATH]{};
  DWORD len = GetModuleFileNameW(nullptr, exe, MAX_PATH);
  if (len && len < MAX_PATH && wcsrchr(exe, L'\\'))
    *wcsrchr(exe, L'\\') = 0;
  if (SymInitializeW(process, exe, FALSE)) {
    for (const auto& m : modules) {
      if (m.szExePath[1] != L':')
        continue;
      SymLoadModuleExW(process, nullptr, m.szExePath, nullptr,
                       reinterpret_cast<DWORD64>(m.modBaseAddr), m.modBaseSize,
                       nullptr, 0);
    }
  }
  STACKFRAME64 frame{};
  frame.AddrPC.Offset = wow ? x86.Eip : native.Rip;
  frame.AddrStack.Offset = start;
  frame.AddrFrame.Offset = wow ? x86.Ebp : native.Rbp;
  frame.AddrPC.Mode = frame.AddrStack.Mode = frame.AddrFrame.Mode = AddrModeFlat;
  DWORD64 last_pc = 0, last_sp = 0;
  for (int i = 0; i < 64 && frame.AddrPC.Offset; ++i) {
    if (last_pc != frame.AddrPC.Offset || last_sp != frame.AddrStack.Offset) {
      if (last_pc)
        putchar(',');
      last_pc = frame.AddrPC.Offset;
      last_sp = frame.AddrStack.Offset;
      PrintFrame(process, last_pc);
    } else if (i > 1) {
      break;
    }
    if (!StackWalk64(wow ? IMAGE_FILE_MACHINE_I386 : IMAGE_FILE_MACHINE_AMD64,
                     process, thread, &frame, wow ? (void*)&x86 : (void*)&native,
                     ReadFrame, SymFunctionTableAccess64, SymGetModuleBase64,
                     nullptr))
      break;
  }
  SymCleanup(process);
}

DWORD Parse(const char* s) {
  if (!*s || strspn(s, "0123456789") != strlen(s))
    return 0;
  auto id = strtoull(s, nullptr, 10);
  return id <= MAXDWORD ? static_cast<DWORD>(id) : 0;
}
}  // namespace

int main(int argc, char** argv) {
  DWORD pid = argc == 3 ? Parse(argv[1]) : 0;
  DWORD tid = argc == 3 ? Parse(argv[2]) : 0;
  printf("{\"pid\":%lu,\"tid\":%lu,", pid, tid);
  auto fail = [](const char* stage, DWORD error) {
    printf("\"ok\":false,\"error\":\"%s\",\"win32\":%lu}\n", stage, error);
    return 1;
  };
  if (!pid || !tid || pid == GetCurrentProcessId())
    return fail("arguments", ERROR_INVALID_PARAMETER);
  Handle process{OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ,
                             FALSE, pid)};
  if (!process.value)
    return fail("open_process", GetLastError());
  DWORD current, other;
  if (!ProcessIdToSessionId(GetCurrentProcessId(), &current) ||
      !ProcessIdToSessionId(pid, &other) || current != other ||
      !SameUser(process.value))
    return fail("out_of_scope", ERROR_ACCESS_DENIED);
  BOOL wow = FALSE;
  if (!IsWow64Process(process.value, &wow))
    return fail("architecture", GetLastError());
  if (!FindWeasel(pid, !!wow))
    return fail("no_weasel", ERROR_MOD_NOT_FOUND);
  Handle thread{OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME |
                               THREAD_QUERY_INFORMATION, FALSE, tid)};
  if (!thread.value)
    return fail("open_thread", GetLastError());
  if (GetProcessIdOfThread(thread.value) != pid)
    return fail("thread_mismatch", ERROR_INVALID_PARAMETER);
  // A Ctrl+C forwarded from the invoking shell must not strand the thread.
  SetConsoleCtrlHandler(nullptr, TRUE);
  DWORD error = Capture(process.value, thread.value, !!wow);
  if (error)
    return fail("capture", error);
  printf("\"ok\":true,\"paused_us\":%lld,\"frames\":[", paused_us);
  Walk(process.value, thread.value, !!wow);
  puts("]}");
  SecureZeroMemory(stack, sizeof(stack));
  return 0;
}
