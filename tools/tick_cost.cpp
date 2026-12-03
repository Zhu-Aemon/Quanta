// 量一量 tick 里那几项的单项耗时：端口扫描、进程启动失败、render。
#include <chrono>
#include <cstdio>
#include <thread>

#include "platform/exec.h"
#include "platform/ports.h"
#include "platform/process.h"

static double ms_since(std::chrono::steady_clock::time_point t) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

int main() {
  {
    const auto t = std::chrono::steady_clock::now();
    for (int i = 0; i < 10; ++i) platform::list_listen_ports();
    std::printf("list_listen_ports: %.2f ms/次\n", ms_since(t) / 10);
  }
  {
    // 复刻 clangd 不存在时的路径：CreateProcess 失败
    const auto t = std::chrono::steady_clock::now();
    int fails = 0;
    for (int i = 0; i < 10; ++i) {
      platform::ProcessHost p;
      try {
        p.start("clangd --background-index=false --log=error");
      } catch (...) {
        ++fails;
      }
    }
    std::printf("start(不存在的 clangd): %.2f ms/次, 抛异常 %d/10\n", ms_since(t) / 10, fails);
  }
  {
    // 正常跑一条命令的完整生命周期
    const auto t = std::chrono::steady_clock::now();
    for (int i = 0; i < 10; ++i) {
      platform::ProcessHost p;
      p.start("echo hi");
      for (int k = 0; k < 100 && p.poll() < 0; ++k) std::this_thread::sleep_for(std::chrono::milliseconds(1));
      p.take_output();
    }
    std::printf("echo 全生命周期: %.2f ms/次\n", ms_since(t) / 10);
  }
  return 0;
}
