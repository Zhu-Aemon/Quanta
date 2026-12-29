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

/// 给 git 命令串加上后台安全前缀：不抢 index.lock（GIT_OPTIONAL_LOCKS=0）、
/// 不等交互输入（GIT_TERMINAL_PROMPT=0）。只作用于 git 子进程，不改进程环境——
/// 否则内置终端里的 git push/fetch 也会失去密码提示。
std::string git_command(const std::string& command);

/// POSIX shell 版本的前缀（远端 agent 在另一台机器的 /bin/sh 里跑，固定用这一份）。
std::string git_command_posix(const std::string& command);

}  // namespace platform
