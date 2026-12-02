#pragma once

#include <string>

namespace platform {

struct ExecResult {
  int code = -1;
  std::string out;
};

/// 同步跑一条命令（经 /bin/sh -c），stderr 合并进 out。
ExecResult exec(const std::string& command);

}  // namespace platform
