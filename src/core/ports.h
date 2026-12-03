#pragma once

#include <string>

namespace core {

/// 一个处于 LISTEN 状态的本地端口。纯数据，平台层负责查、ui 层负责画。
struct PortInfo {
  int port = 0;
  std::string address;  // 监听地址，例如 127.0.0.1 或 0.0.0.0
  std::string process;  // 进程名，查不到时为空
  int pid = 0;          // 进程号，查不到时为 0
};

}  // namespace core
