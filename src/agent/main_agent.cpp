#include <unistd.h>

#include <cstring>

#include "agent/agent_server.h"

int main(int argc, char** argv) {
  // 远端缓存的旧 agent 可能因 GLIBC/GLIBCXX 版本不足根本跑不起来；引导脚本先用
  // `--probe` 试跑一次，失败就重新上传当前客户端自带的静态版，避免坏缓存永久卡住连接。
  if (argc > 1 && std::strcmp(argv[1], "--probe") == 0) return 0;
  return agent::run_agent_loop(STDIN_FILENO, STDOUT_FILENO);
}
