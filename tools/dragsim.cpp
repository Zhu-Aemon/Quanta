// 模拟拖动：往窗口投 1000 条 WM_MOUSEMOVE，量处理耗时与 CPU。
// 用 C++ 而不是 PowerShell，避免 here-string 编码问题。
#include <windows.h>

#include <chrono>
#include <cstdio>
#include <thread>

int main(int argc, char** argv) {
  if (argc < 2) {
    std::printf("用法: dragsim <exe> [file]\n");
    return 2;
  }
  std::string cmd = std::string("\"") + argv[1] + "\"";
  if (argc > 2) cmd += std::string(" \"") + argv[2] + "\"";

  STARTUPINFOA si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (!CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
    std::printf("启动失败 %lu\n", GetLastError());
    return 1;
  }
  Sleep(5000);

  HWND hwnd = nullptr;
  for (int i = 0; i < 40 && hwnd == nullptr; ++i) {
    hwnd = FindWindowW(L"QuantaWindow", nullptr);
    if (!hwnd) Sleep(250);
  }
  std::printf("hwnd=%p\n", static_cast<void*>(hwnd));
  if (!hwnd) {
    TerminateProcess(pi.hProcess, 9);
    return 1;
  }

  auto cpu_ms = [&]() {
    FILETIME c, e, k, u;
    if (!GetProcessTimes(pi.hProcess, &c, &e, &k, &u)) return 0.0;
    ULARGE_INTEGER kk, uu;
    kk.LowPart = k.dwLowDateTime; kk.HighPart = k.dwHighDateTime;
    uu.LowPart = u.dwLowDateTime; uu.HighPart = u.dwHighDateTime;
    return static_cast<double>(kk.QuadPart + uu.QuadPart) / 10000.0;
  };

  const double base = cpu_ms();
  const auto t0 = std::chrono::steady_clock::now();
  constexpr int kN = 1000;
  for (int i = 0; i < kN; ++i) {
    const int x = 700 + (i % 40);
    const int y = 200 + static_cast<int>(std::sin(i / 20.0) * 300);
    const LPARAM lp = (static_cast<LPARAM>(y) << 16) | (x & 0xFFFF);
    PostMessageW(hwnd, WM_MOUSEMOVE, 0, lp);
    if (i % 100 == 0) Sleep(20);
  }
  const double post_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  Sleep(600);
  const double used = cpu_ms() - base;

  std::printf("投递 %d 条耗时=%.0fms  进程CPU=%.0fms  每条=%.3fms\n", kN, post_ms, used, used / kN);

  const double c1 = cpu_ms();
  Sleep(2000);
  std::printf("空闲 2 秒 CPU=%.0fms\n", cpu_ms() - c1);

  TerminateProcess(pi.hProcess, 0);
  WaitForSingleObject(pi.hProcess, 3000);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return 0;
}
