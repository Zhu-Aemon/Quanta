#include <unistd.h>

#include <cstdio>
#include <cstring>

#include "agent/agent_server.h"

int main(int argc, char** argv) {
  // 远端缓存的旧 agent 可能因 GLIBC/GLIBCXX 版本不足根本跑不起来，或者是不认识
  // `--probe` 的老版本（它会直接起协议循环读 stdin 把连接卡死）。引导脚本必须能
  // 区分「新版且能跑」——只认这个魔法串，老二进制只会退出、不打印，判为坏缓存重传。
  if (argc > 1 && std::strcmp(argv[1], "--probe") == 0) {
    std::fputs("QUANTA_AGENT_PROBE_OK\n", stdout);
    return 0;
  }
  return agent::run_agent_loop(STDIN_FILENO, STDOUT_FILENO);
}
