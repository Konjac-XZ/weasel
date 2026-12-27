// In-process handler replay, no global IPC, registration or desktop input.
#include <windows.h>
#include <atlbase.h>
#include <atlwin.h>
#include <wtl/atlapp.h>
#include <RimeWithWeasel.h>
#include <ResponseParser.h>
#include <WeaselAsync.h>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <vector>
CAppModule _Module;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
void Check(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}
bool Loaded(const fs::path& expected) {
  wchar_t file[2048] = {};
  auto module = GetModuleHandleW(expected.filename().c_str());
  return module && GetModuleFileNameW(module, file, 2048) && fs::equivalent(file, expected);
}
struct Times {
  std::vector<double> values;
  void add(Clock::time_point t) {
    values.push_back(std::chrono::duration<double, std::milli>(Clock::now()-t).count());
  }
  void print(const char* label) {
    auto n=values.size();
    std::sort(values.begin(), values.end());
    std::cout << label << " n=" << n << " ms (p50 p95 p99 p99.9 max)";
    for (int q : {500,950,990,999,1000})
      std::cout << ' ' << (n ? values[(n*q+999)/1000-1] : 0);
    std::cout << " counts_ge(50 100 200 500 1000)";
    for (int ms : {50,100,200,500,1000})
      std::cout << ' ' << (values.end()-std::lower_bound(values.begin(), values.end(), ms));
    std::cout << std::endl;
  }
};
int main(int argc, char** argv) {
  auto root=fs::current_path();
  if (argc!=3 || !fs::is_regular_file("stall-temp") ||
      !fs::equivalent(fs::temp_directory_path(), root/"temp") ||
      !Loaded(root/"rime.dll")) return 2;
  const int rounds=std::stoi(argv[1]);
  const auto seconds=std::stoi(argv[2]);
  if(seconds) SetPriorityClass(GetCurrentProcess(),BELOW_NORMAL_PRIORITY_CLASS);
  auto user=(root/"user").u8string(), shared=(root/"shared").u8string(), logs=(root/"logs").u8string();
  RIME_STRUCT(RimeTraits, traits);
  traits.user_data_dir=user.c_str();
  traits.shared_data_dir=shared.c_str();
  traits.log_dir=logs.c_str();
  traits.app_name="rime.stall-host-test";
  weasel::UI ui; // No UI::Create.
  RimeWithWeaselHandler host(&ui,&traits);
  auto window = CreateWindowExW(0,L"STATIC",L"",0,0,0,0,0,HWND_MESSAGE,nullptr,GetModuleHandleW(nullptr),nullptr);
  if (!window) return 3;
  host.SetAsyncWakeup([window]{return !!PostMessageW(window,WM_WEASEL_ASYNC_UI,0,0);});
  host.Initialize();
  int result=0;
  std::vector<DWORD> sessions;
  try {
    char dir[2048]={};
    rime_get_api()->get_user_data_dir_s(dir,sizeof(dir));
    Check(fs::equivalent(fs::u8path(dir), root/"user"),"unexpected user dir");
    for(auto app : {L"roxychrome.exe", L"code.exe"}) {
      std::vector<wchar_t> buf(WEASEL_IPC_BUFFER_LENGTH);
      std::wstring info = std::wstring(L"session.client_app=")+app+
          L"\nsession.client_type=tsf\nsession.notification_window="+
          std::to_wstring(static_cast<UINT32>(reinterpret_cast<UINT_PTR>(window)))+L"\n.\n";
      std::copy(info.begin(),info.end(),buf.begin());
      auto id=host.AddSession(buf.data());
      Check(id && host.FindSession(id)==id,"create session");
      sessions.push_back(id);
    }
    Check(Loaded(root/"user/lua/msime_native_v3.dll"),"isolated plugin not loaded");
    Times keys,committed,pairs,focus;
    int pushes=0,wakes=0,ascii=0;
    auto pump=[&] {
      MSG msg;
      while(PeekMessageW(&msg,window,0,0,PM_REMOVE)) {
        if (msg.message==WM_WEASEL_ASYNC_UI) {
          ++wakes;
          host.ProcessAsyncNotifications();
        } else if (msg.message==WM_WEASEL_ASYNC_CLIENT) {
          ++pushes;
          host.RefreshContext(static_cast<DWORD>(msg.wParam),[](std::wstring&){return true;});
        }
      }
    };
    const std::string input="mytmt _abc\bdef_niha\ba wosm jxwf ";
    auto started=Clock::now();
    int i=0;
    auto elapsed=[&]{return std::chrono::duration<double>(Clock::now()-started).count();};
    for (;seconds ? elapsed()<seconds : i<rounds;++i) {
      auto id=sessions[i%2];
      auto ft=Clock::now();
      if (i) host.FocusOut(0,sessions[1-i%2]);
      host.FocusIn(0,id);
      host.ClearComposition(id);
      host.SetOption(id,"ascii_mode",false);
      focus.add(ft);
      int switches=0;
      bool last=false;
      for(char c : input) {
        int code=c=='_' ? ibus::Shift_L : c=='\b' ? ibus::BackSpace : c;
        auto start=Clock::now();
        for(UINT mask : {0u, static_cast<UINT>(ibus::RELEASE_MASK)}) {
          std::wstring data,commit;
          Check(host.FindSession(id)==id,"session gone");
          auto t=Clock::now();
          host.ProcessKeyEvent(weasel::KeyEvent(code,mask),id,
            [&](std::wstring& line){data+=line;return true;});
          keys.add(t);
          weasel::Status status;
          weasel::ResponseParser parser(&commit,nullptr,&status,nullptr,nullptr);
          Check(parser(data.data(),static_cast<UINT>(data.size())),"invalid response");
          if (status.ascii_mode!=last) {++switches; last=status.ascii_mode;}
          if (!commit.empty()) committed.values.push_back(keys.values.back());
          pump();
        }
        pairs.add(start);
      }
      if (switches==2) ++ascii;
      if (seconds) {
        if (!(i%30)) {
          DWORD handles=0;
          GetProcessHandleCount(GetCurrentProcess(), &handles);
          std::cout<<"elapsed_s="<<elapsed()<<" loops="<<i+1<<" handles="<<handles
                   <<" commits="<<committed.values.size()<<" toggles_ok="<<ascii<<std::endl;
        }
        // Mix short typing bursts with idle intervals. Keep the same host,
        // sessions, model caches, dictionaries and queues throughout.
        if (i%3==2) Sleep(2600);
      }
    }
    std::cout<<"elapsed_s="<<elapsed()<<" rounds="<<i<<" two_switches="<<ascii<<" wakes="<<wakes<<" pushes="<<pushes<<std::endl;
    keys.print("key"); committed.print("commit_key"); pairs.print("pair"); focus.print("focus");
    Check(ascii==i && committed.values.size()==static_cast<size_t>(i)*4,"wrong mode or commits");
  } catch(const std::exception& e) {
    std::cerr<<"FAIL "<<e.what()<<std::endl;
    result=1;
  }
  for(auto id:sessions) host.RemoveSession(id);
  host.Finalize();
  DestroyWindow(window);
  return result;
}
