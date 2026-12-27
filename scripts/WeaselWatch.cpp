// Optional, local-only observer. No file or symbol work on the input path.
#define NOMINMAX
#include <WeaselTrace.h>
#include <algorithm>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <future>
#include <vector>
namespace fs = std::filesystem;
using namespace weasel::trace;
using Tick = LONG64;
static Tick freq, base, epoch;
static fs::path helper;
static volatile LONG running = 1;
static BOOL WINAPI Stop(DWORD) { InterlockedExchange(&running,0); return TRUE; }
static double Millis(Tick ticks) { return ticks*1000.0/freq; }
static Tick UnixMs(Tick tick) { return epoch + static_cast<Tick>(Millis(tick-base)); }
struct Log {
  fs::path dir;
  std::ofstream file;
  Tick last = 0;
  size_t bytes = 0;
  void rotate() {
    file.close();
    fs::create_directories(dir);
    std::vector<fs::path> paths;
    for (auto& item:fs::directory_iterator(dir)) {
      auto name=item.path().filename().string();
      if (name.size()==25 && name.substr(0,6)=="stall-" &&
          name.substr(19)==".jsonl" && name.find_first_not_of("0123456789",6)==19 &&
          item.is_regular_file() && !item.is_symlink()) paths.push_back(item.path());
    }
    std::sort(paths.rbegin(),paths.rend());
    uintmax_t total=0;
    last=UnixMs(Now());
    for (auto& p:paths) {
      auto size=fs::file_size(p);
      if (std::stoll(p.filename().string().substr(6,13))<last-7LL*86400000 ||
          total+size>60*1024*1024) fs::remove(p);
      else total+=size;
    }
    bytes=0;
    file.open(dir/("stall-"+std::to_string(last)+".jsonl"),std::ios::binary|std::ios::app);
    if (!file) throw std::runtime_error("cannot open timing log");
  }
  void write(const std::string& line) {
    if (!file.is_open() || bytes+line.size()+1>4*1024*1024 || UnixMs(Now())-last>86400000) rotate();
    file<<line<<'\n';
    if (!file) throw std::runtime_error("cannot write timing log");
    bytes+=line.size()+1;
  }
};
// Fixed sibling executable, no shell, inherited pipe only from this observer.
static std::string Sample(Event e, int threshold) {
  std::ostringstream line;
  line<<"{\"at\":"<<UnixMs(Now())<<",\"id\":"<<e.id<<",\"threshold\":"<<threshold<<",\"stack\":";
  SECURITY_ATTRIBUTES sa{sizeof(sa),nullptr,TRUE};
  static std::mutex inheritance;
  std::unique_lock<std::mutex> serial(inheritance);
  HANDLE rd,wr;
  if (!CreatePipe(&rd,&wr,&sa,0)) return line.str()+"{\"error\":\"pipe\"}}";
  SetHandleInformation(rd,HANDLE_FLAG_INHERIT,0);
  STARTUPINFOW si{sizeof(si)};
  si.dwFlags=STARTF_USESTDHANDLES;
  si.hStdOutput=wr;
  PROCESS_INFORMATION pi{};
  auto cmd=L"\""+helper.wstring()+L"\" "+std::to_wstring(e.pid)+L" "+std::to_wstring(e.tid);
  BOOL ok=CreateProcessW(helper.c_str(),cmd.data(),nullptr,nullptr,TRUE,CREATE_NO_WINDOW,
                         nullptr,nullptr,&si,&pi);
  CloseHandle(wr);
  serial.unlock();
  std::string result;
  if (ok) {
    DWORD n;
    char chunk[4096];
    while (ReadFile(rd,chunk,sizeof(chunk),&n,nullptr) && n)
      if (result.size()<131072) result.append(chunk,n);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
  }
  CloseHandle(rd);
  while (!result.empty() && (result.back()=='\n'||result.back()=='\r')) result.pop_back();
  if (result.empty() || result.front()!='{' || result.back()!='}')
    result="{\"error\":\"helper\"}";
  return line.str()+result+"}";
}
static bool Copy(Ring* r, Tick n, Event& e) {
  auto& s=r->slots[n%capacity];
  if (Read(&s.ticket)!=n) return false;
  e=s.event;
  e.end=Read(&s.event.end);
  if (Read(&s.ticket)!=n || e.start<=0 || e.start>Now() ||
      (e.end && e.end<e.start)) return false;
  e.stage[27]=0;
  return strspn(e.stage,"abcdefghijklmnopqrstuvwxyz_.0123456789")==strlen(e.stage);
}
struct Record { Tick ticket; Event e; };
struct Observer {
  Log log;
  Ring* ring;
  Tick cursor, dropped, captureUntil=0;
  std::deque<Record> recent;
  std::map<Tick,int> active;
  std::vector<std::future<std::string>> samples;
  std::map<DWORD,Tick> sampled;
  size_t queueDepth(const Event& e) const {
    size_t pending=0;
    for (auto& pair:active) {
      Event a;
      if (Copy(ring,pair.first,a) && !a.end && e.pid==a.pid &&
          ((!strcmp(a.stage,"tsf.edit_wait") && e.tid==a.tid) ||
           !strcmp(a.stage,"api.wait"))) ++pending;
    }
    return pending;
  }
  void emit(Record row,const char* kind) {
    auto& e=row.e;
    std::ostringstream out;
    out<<"{\"at\":"<<UnixMs(e.start)<<",\"seq\":"<<row.ticket
       <<",\"id\":"<<e.id<<",\"parent\":"<<e.parent<<",\"pid\":"<<e.pid
       <<",\"tid\":"<<e.tid<<",\"peer\":"<<e.peer<<",\"session\":"<<e.session
       <<",\"depth\":"<<e.depth<<",\"stage\":\""<<e.stage<<"\",\"kind\":\""<<kind
       <<"\",\"ms\":"<<std::fixed<<Millis((e.end?e.end:Now())-e.start)
       <<",\"pending\":"<<(strcmp(kind,"context")?queueDepth(e):0)<<"}";
    log.write(out.str());
  }
  void capture(Tick now) {
    captureUntil=now+freq/2;
    for (auto& row:recent) emit(row,"context");
    recent.clear();
  }
  void poll() {
    auto now=Now();
    if (!active.size() && sampled.size()>256) sampled.clear();
    InterlockedExchange64(&ring->heartbeat,GetTickCount64());
    for (auto it=samples.begin();it!=samples.end();) {
      if (it->wait_for(std::chrono::seconds(0))==std::future_status::ready) {
        log.write(it->get());
        it=samples.erase(it);
      } else ++it;
    }
    auto limit=Read(&ring->next);
    auto lost=Read(&ring->dropped);
    if (limit-cursor>capacity || lost!=dropped) {
      log.write("{\"at\":"+std::to_string(UnixMs(now))+",\"dropped\":"+
                std::to_string(lost-dropped+std::max<Tick>(0,limit-cursor-capacity))+"}");
      cursor=std::max(cursor,limit-capacity);
      dropped=lost;
    }
    while (cursor<limit) active.emplace(++cursor,0);
    while (!recent.empty() && (recent.size()>2048 || recent.front().e.end<now-freq/2))
      recent.pop_front();
    for (auto it=active.begin();it!=active.end();) {
      auto current=it++;
      auto n=current->first;
      Event e;
      if (!Copy(ring,n,e)) {
        // Permit a writer preempted between reserving and publishing a slot.
        if (current->second>0 || --current->second < -5) active.erase(current);
        continue;
      }
      double ms=Millis((e.end?e.end:now)-e.start);
      auto& notified=current->second;
      if (notified<0) notified=0;
      if (e.end) {
        active.erase(current);
        if (ms>=50) capture(now);
        if (ms>=50 || now<=captureUntil) emit({n,e},ms>=50?"complete":"context");
        else recent.push_back({n,e});
        continue;
      }
      int level=ms>=2000?2000:ms>=500?500:ms>=200?200:0;
      if (level>notified) {
        notified=level;
        capture(now);
        emit({n,e},"active");
        if (level>=500 && samples.size()<8 && now-sampled[e.tid]>freq/3) {
          sampled[e.tid]=now;
          samples.emplace_back(std::async(std::launch::async,Sample,e,level));
        }
      }
      if (level==2000 && ms>10000) {
        // A process that exited while publishing will never post its end.
        // Pending TSF edits may be finalized after their submitting
        // thread exits. Only reclaim on process death.
        HANDLE h=OpenProcess(SYNCHRONIZE,FALSE,e.pid);
        bool gone=h ? WaitForSingleObject(h,0)==WAIT_OBJECT_0
                    : GetLastError()==ERROR_INVALID_PARAMETER;
        if (h) CloseHandle(h);
        if (gone) {
          emit({n,e},"abandoned");
          auto& s=ring->slots[n%capacity];
          if (Read(&s.ticket)==n) InterlockedCompareExchange64(&s.event.end,now,0);
          active.erase(current);
        }
      }
    }
    if (log.file.is_open()) log.file.flush();
  }
};
int wmain(int argc,wchar_t** argv) try {
  LARGE_INTEGER f;
  QueryPerformanceFrequency(&f);
  freq=f.QuadPart;
  FILETIME ft;
  GetSystemTimePreciseAsFileTime(&ft);
  base=Now();
  epoch=((Tick(ft.dwHighDateTime)<<32)+ft.dwLowDateTime)/10000-11644473600000LL;
  wchar_t path[32768];
  if (!GetModuleFileNameW(nullptr,path,32768)) return 1;
  helper=fs::path(path).parent_path()/L"WeaselStack.exe";
  if (argc>2 || (argc==1 && !GetEnvironmentVariableW(L"LOCALAPPDATA",path,32768))) return 1;
  Observer obs{};
  obs.log.dir=argc==2 ? fs::path(argv[1]) : fs::path(path)/L"Weasel"/L"Timing";
  auto guard=CreateMutexW(nullptr,TRUE,(std::wstring(mapping)+L".watch").c_str());
  if (!guard || GetLastError()==ERROR_ALREADY_EXISTS) return 2;
  auto h=CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(Ring),mapping);
  if (!h) return 3;
  obs.ring=static_cast<Ring*>(MapViewOfFile(h,FILE_MAP_WRITE,0,0,sizeof(Ring)));
  if (!obs.ring) return 4;
  obs.cursor=Read(&obs.ring->next);
  obs.dropped=Read(&obs.ring->dropped);
  for (auto& slot:obs.ring->slots) {
    auto ticket=Read(&slot.ticket);
    if (ticket>0 && !Read(&slot.event.end)) obs.active.emplace(ticket,0);
  }
  SetConsoleCtrlHandler(Stop,TRUE);
  auto stop=CreateEventW(nullptr,TRUE,FALSE,(std::wstring(mapping)+L".stop").c_str());
  if (!stop) return 6;
  while (running) {
    obs.poll();
    if (WaitForSingleObject(stop,obs.active.empty()?100:25)==WAIT_OBJECT_0) break;
  }
  obs.poll();
  for (auto& sample:obs.samples) obs.log.write(sample.get());
  InterlockedExchange64(&obs.ring->heartbeat,0);
  return 0;
} catch (const std::exception& e) {
  std::cerr<<e.what()<<'\n';
  return 5;
}
