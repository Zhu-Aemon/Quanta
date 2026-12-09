#include "platform/shell.h"

#include <fcntl.h>
#if defined(__APPLE__)
#include <util.h>
#else
#include <pty.h>
#endif
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <poll.h>
#include <vector>

namespace platform {

struct Shell::State {
  int fd = -1;
  int pid = -1;
};

Shell::Shell() : state_(std::make_unique<State>()) {}

Shell::~Shell() { stop(); }

bool Shell::running() const { return state_->fd >= 0; }

int Shell::fd() const { return state_->fd; }

bool Shell::has_output() const {
  if (state_->fd < 0) return false;
  pollfd p{state_->fd, POLLIN, 0};
  return ::poll(&p, 1, 0) > 0;
}

bool Shell::start(const std::string& dir) { return start(dir, 100, 30); }

bool Shell::start(const std::string& dir, int cols, int rows) {
  State& s = *state_;
  stop();
  winsize ws{};
  ws.ws_col = static_cast<unsigned short>(std::max(2, cols));
  ws.ws_row = static_cast<unsigned short>(std::max(1, rows));
  int master = -1;
  const pid_t pid = forkpty(&master, nullptr, nullptr, &ws);
  if (pid < 0) return false;
  if (pid == 0) {
    // 子进程里只能用 async-signal-safe 的调用
    if (!dir.empty() && chdir(dir.c_str()) != 0) _exit(127);
    // 必须覆盖：从桌面继承来的 TERM 可能为空或是 dumb，那样 ls/git 全都不上色
    setenv("TERM", "xterm-256color", 1);
    setenv("COLORTERM", "truecolor", 1);
    setenv("TERM_PROGRAM", "Quanta", 1);
    const char* sh = getenv("SHELL");
    if (sh == nullptr || *sh == '\0') sh = "/bin/bash";
    execl(sh, sh, "-i", static_cast<char*>(nullptr));
    _exit(127);
  }
  s.fd = master;
  s.pid = pid;
  const int flags = fcntl(s.fd, F_GETFL, 0);
  if (flags >= 0) fcntl(s.fd, F_SETFL, flags | O_NONBLOCK);
  return true;
}

void Shell::stop() {
  State& s = *state_;
  if (s.fd >= 0) {
    close(s.fd);
    s.fd = -1;
  }
  if (s.pid > 0) {
    kill(s.pid, SIGHUP);
    int status = 0;
    // shell 可能挡住 HUP：再补一发 KILL，保证「终止终端」真的结束
    if (waitpid(s.pid, &status, WNOHANG) != s.pid) {
      kill(s.pid, SIGKILL);
      waitpid(s.pid, &status, 0);
    }
    s.pid = -1;
  }
}

std::string Shell::read(int max) {
  State& s = *state_;
  if (s.fd < 0) return {};
  std::string out;
  std::vector<char> buf(8192);
  int total = 0;
  ssize_t last_n = 0;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(4);
  while (total < max) {
    const ssize_t n = ::read(s.fd, buf.data(), buf.size());
    if (n > 0) {
      out.append(buf.data(), static_cast<size_t>(n));
      total += static_cast<int>(n);
      last_n = n;
      continue;
    }
    if (n == 0) {
      // 对端关闭：shell 退出了
      close(s.fd);
      s.fd = -1;
      break;
    }
    if (errno == EINTR) continue;
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      // macOS/BSD 的 PTY 内核缓冲只有 1024B（TTYHOG），大帧（如 btop 35KB）会分片卡在内核里等读走再写下一片；
      // 只有上次确实读到半满以上（>=512B，排除单键回显）且未超时才等 1ms 让对端把同一帧吐完。
      if (last_n >= 512 && total < max && std::chrono::steady_clock::now() < deadline) {
        pollfd p{s.fd, POLLIN, 0};
        if (::poll(&p, 1, 1) > 0 && (p.revents & POLLIN)) {
          last_n = 0;
          continue;
        }
      }
      break;
    }
    break;
  }
  return out;
}

void Shell::write(std::string_view bytes) {
  State& s = *state_;
  if (s.fd < 0 || bytes.empty()) return;
  size_t off = 0;
  while (off < bytes.size()) {
    const ssize_t n = ::write(s.fd, bytes.data() + off, bytes.size() - off);
    if (n > 0) {
      off += static_cast<size_t>(n);
      continue;
    }
    if (errno == EINTR) continue;
    break;
  }
}

void Shell::resize(int cols, int rows) {
  State& s = *state_;
  if (s.fd < 0) return;
  winsize ws{};
  ws.ws_col = static_cast<unsigned short>(cols);
  ws.ws_row = static_cast<unsigned short>(rows);
  ioctl(s.fd, TIOCSWINSZ, &ws);
}

}  // namespace platform
