#include "platform/exec.h"

#include <sys/wait.h>

#include <cstdio>
#include <vector>

namespace platform {

ExecResult exec(const std::string& command) {
  ExecResult r;
  // 用分组包裹命令再合流 stderr，避免命令尾部自带的 `2>/dev/null` 被追加在后的 `2>&1` 覆盖失效。
  const std::string wrapped = "{\n" + command + "\n} 2>&1";
  FILE* f = popen(wrapped.c_str(), "r");
  if (f == nullptr) return r;
  std::vector<char> buf(4096);
  while (std::fgets(buf.data(), static_cast<int>(buf.size()), f) != nullptr) r.out += buf.data();
  const int st = pclose(f);
  r.code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
  return r;
}

std::string git_command_posix(const std::string& command) {
  // 用 export 覆盖整组命令：`VAR=0 cmd1 && cmd2` 只作用于 cmd1，链式命令（如 pull && push）
  // 的第二段会丢掉保护。exec 用 `{ ... } 2>&1` 包裹，export 只影响这一个临时 shell。
  return "export GIT_OPTIONAL_LOCKS=0 GIT_TERMINAL_PROMPT=0\n" + command;
}

std::string git_command(const std::string& command) { return git_command_posix(command); }

}  // namespace platform
