#include "platform/posix/exec.h"

#include <sys/wait.h>

#include <cstdio>
#include <vector>

namespace platform {

ExecResult exec(const std::string& command) {
  ExecResult r;
  FILE* f = popen((command + " 2>&1").c_str(), "r");
  if (f == nullptr) return r;
  std::vector<char> buf(4096);
  while (std::fgets(buf.data(), static_cast<int>(buf.size()), f) != nullptr) r.out += buf.data();
  const int st = pclose(f);
  r.code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
  return r;
}

}  // namespace platform
