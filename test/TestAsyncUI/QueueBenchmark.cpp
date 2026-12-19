#include <windows.h>
#include <WeaselAsync.h>
#include <algorithm>
#include <chrono>
#include <iostream>
#include <vector>

// Same-thread Windows message queue, no keyboard injection or user data.
// Measure the complete burst, including handling every posted wakeup. No
// wall-clock assertion is used by the regression suite.
int main() {
  constexpr UINT message = WM_APP + 1;
  constexpr int warmup = 100, samples = 500;
  MSG msg;
  PeekMessage(&msg, nullptr, 0, 0, PM_NOREMOVE);
  const DWORD thread = GetCurrentThreadId();
  weasel::AsyncUI queue;
  queue.Start([&] { return !!PostThreadMessage(thread, message, 0, 0); });
  queue.Track(1);
  const auto ticket = queue.Capture(1);
  auto apply = [](RimeSessionId, void* payload) -> Bool {
    ++*static_cast<int*>(payload);
    return True;
  };
  std::cout << "burst,wakeups_per_burst,p50_us,p95_us\n";
  for (int burst : {1, 8, 32, 256}) {
    int wakes = 0;
    std::vector<double> times;
    times.reserve(samples);
    for (int i = -warmup; i < samples; ++i) {
      int applied = 0, paints = 0;
      using Clock = std::chrono::steady_clock;
      auto start = Clock::now();
      for (int j = 0; j < burst; ++j)
        if (!queue.Post({1, ticket}, apply, [](void*) {}, &applied))
          return 1;
      while (PeekMessage(&msg, nullptr, message, message, PM_REMOVE)) {
        if (i >= 0)
          ++wakes;
        queue.Dispatch([](auto) { return true; }, [&](auto) { ++paints; });
      }
      auto elapsed = Clock::now() - start;
      if (applied != burst || paints != 1)
        return 2;
      if (i >= 0)
        times.push_back(
            std::chrono::duration<double, std::micro>(elapsed).count());
    }
    std::sort(times.begin(), times.end());
    std::cout << burst << ',' << double(wakes) / samples << ','
              << times[samples / 2] << ',' << times[samples * 95 / 100] << '\n';
  }
  queue.Stop();
}
