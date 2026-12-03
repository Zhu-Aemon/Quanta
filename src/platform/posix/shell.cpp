#include "platform/posix/shell.h"

#include <fcntl.h>
#include <pty.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <vector>

namespace platform {

Shell::~Shell() { stop(); }

bool Shell::start(const std::string& dir) {
  stop();
  int master = -1;
  const pid_t pid = forkpty(&master, nullptr, nullptr, nullptr);
  if (pid < 0) return false;
  if (pid == 0) {
    // 子进程里只能用 async-signal-safe 的调用
    if (!dir.empty() && chdir(dir.c_str()) != 0) _exit(127);
    // 必须覆盖：从桌面继承来的 TERM 可能为空或是 dumb，那样 ls/git 全都不上色
    setenv("TERM", "xterm-256color", 1);
    setenv("COLORTERM", "truecolor", 1);
    const char* sh = getenv("SHELL");
    if (sh == nullptr || *sh == '\0') sh = "/bin/bash";
    execl(sh, sh, "-i", static_cast<char*>(nullptr));
    _exit(127);
  }
  fd_ = master;
  pid_ = pid;
  const int flags = fcntl(fd_, F_GETFL, 0);
  if (flags >= 0) fcntl(fd_, F_SETFL, flags | O_NONBLOCK);
  resize(100, 30);
  return true;
}

void Shell::stop() {
  if (fd_ >= 0) {
    close(fd_);
    fd_ = -1;
  }
  if (pid_ > 0) {
    kill(pid_, SIGHUP);
    int status = 0;
    // shell 可能挡住 HUP：再补一发 KILL，保证「终止终端」真的结束
    if (waitpid(pid_, &status, WNOHANG) != pid_) {
      kill(pid_, SIGKILL);
      waitpid(pid_, &status, 0);
    }
    pid_ = -1;
  }
}

std::string Shell::read(int max) {
  if (fd_ < 0) return {};
  std::string out;
  std::vector<char> buf(8192);
  int total = 0;
  while (total < max) {
    const ssize_t n = ::read(fd_, buf.data(), buf.size());
    if (n > 0) {
      out.append(buf.data(), static_cast<size_t>(n));
      total += static_cast<int>(n);
      continue;
    }
    if (n == 0) {
      // 对端关闭：shell 退出了
      close(fd_);
      fd_ = -1;
      break;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) break;
    break;
  }
  return out;
}

void Shell::write(std::string_view s) {
  if (fd_ < 0 || s.empty()) return;
  size_t off = 0;
  while (off < s.size()) {
    const ssize_t n = ::write(fd_, s.data() + off, s.size() - off);
    if (n > 0) {
      off += static_cast<size_t>(n);
      continue;
    }
    if (errno == EINTR) continue;
    break;
  }
}

void Shell::resize(int cols, int rows) {
  if (fd_ < 0) return;
  winsize ws{};
  ws.ws_col = static_cast<unsigned short>(cols);
  ws.ws_row = static_cast<unsigned short>(rows);
  ioctl(fd_, TIOCSWINSZ, &ws);
}

}  // namespace platform
