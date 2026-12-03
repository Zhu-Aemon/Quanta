#pragma once

#include <string>

namespace platform {

struct ExecResult {
  int code = -1;
  std::string out;
};

/// 同步跑一条命令（经系统 shell），stderr 合并进 out。
/// 一次性的查询（git status、分支列表）用它；长跑的进程走 ProcessHost / Subprocess。
ExecResult exec(const std::string& command);

}  // namespace platform
