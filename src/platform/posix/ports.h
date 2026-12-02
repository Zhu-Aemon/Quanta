#pragma once

#include <string>
#include <vector>

namespace platform {

/// 一个处于 LISTEN 状态的本地端口。
struct PortInfo {
  int port = 0;
  std::string address;  // 监听地址，例如 127.0.0.1 或 0.0.0.0
  std::string process;  // 进程名，查不到时为空
  int pid = 0;          // 进程号，查不到时为 0
};

/// 列出本机正在监听的 TCP 端口（按端口号升序）。非 Linux 平台返回空。
std::vector<PortInfo> list_listen_ports();

}  // namespace platform
