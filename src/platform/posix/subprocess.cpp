#include "platform/subprocess.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <poll.h>
#include <utility>

namespace platform {

struct Subprocess::State {
  int in_[2] = {-1, -1};   // 父写 in_[1]，子读 in_[0]
  int out_[2] = {-1, -1};  // 子写 out_[1]，父读 out_[0]
  int pid = -1;
  // alive() 是 const，但检查退出必须先回收僵尸；回收过就不能再发信号，
  // 否则 pid 可能已被系统复用。
  mutable bool reaped = false;
};

Subprocess::Subprocess() : state_(std::make_unique<State>()) {}

Subprocess::~Subprocess() { stop(); }

int Subprocess::fd() const { return state_->out_[0]; }

bool Subprocess::alive() const {
  State& s = *state_;
  if (s.pid <= 0 || s.reaped) return false;
  // 不回收僵尸就无法区分「还在跑」和「已经退出」；上层靠这里决定是否重启。
  int status = 0;
  const pid_t got = ::waitpid(s.pid, &status, WNOHANG);
  if (got == s.pid) {
    s.reaped = true;
    return false;
  }
  return true;
}

bool Subprocess::has_output() const {
  if (state_->out_[0] < 0) return false;
  pollfd p{state_->out_[0], POLLIN, 0};
  return ::poll(&p, 1, 0) > 0;
}

void close_pipes(Subprocess::State& s) {
  for (int& end : s.in_) {
    if (end >= 0) {
      ::close(end);
      end = -1;
    }
  }
  for (int& end : s.out_) {
    if (end >= 0) {
      ::close(end);
      end = -1;
    }
  }
}

bool Subprocess::start(const std::string& command, const std::string& cwd) {
  State& s = *state_;
  stop();
  if (::pipe(s.in_) != 0) return false;
  if (::pipe(s.out_) != 0) {
    close_pipes(s);
    return false;
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    close_pipes(s);
    return false;
  }
  if (pid == 0) {
    ::dup2(s.in_[0], STDIN_FILENO);
    ::dup2(s.out_[1], STDOUT_FILENO);
    // stderr 不能并进协议流：clangd/gdb 的日志会破坏 Content-Length 组帧。
    const int devnull = ::open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      ::dup2(devnull, STDERR_FILENO);
      ::close(devnull);
    }
    ::close(s.in_[0]);
    ::close(s.in_[1]);
    ::close(s.out_[0]);
    ::close(s.out_[1]);
    if (!cwd.empty()) ::chdir(cwd.c_str());
    ::setpgid(0, 0);
    ::execl("/bin/sh", "sh", "-c", command.c_str(), static_cast<char*>(nullptr));
    ::_exit(127);
  }
  s.pid = pid;
  ::close(s.in_[0]);
  s.in_[0] = -1;
  ::close(s.out_[1]);
  s.out_[1] = -1;
  ::fcntl(s.out_[0], F_SETFL, ::fcntl(s.out_[0], F_GETFL) | O_NONBLOCK);
  return true;
}

void Subprocess::write(std::string_view data) {
  State& s = *state_;
  if (s.in_[1] < 0) return;
  size_t sent = 0;
  // 对端不读时不能无限等：超过 deadline 丢弃本帧（协议层之后会靠超时恢复）。
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
  while (sent < data.size()) {
    const ssize_t n = ::write(s.in_[1], data.data() + sent, data.size() - sent);
    if (n > 0) {
      sent += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (std::chrono::steady_clock::now() >= deadline) return;
      ::usleep(1000);
      continue;
    }
    if (n < 0 && errno == EPIPE) {
      ::close(s.in_[1]);
      s.in_[1] = -1;
    }
    return;  // 对端关掉了，丢弃
  }
}

std::string Subprocess::read_available() {
  State& s = *state_;
  if (s.out_[0] < 0) return {};
  std::string data;
  char buf[8192];
  for (;;) {
    const ssize_t n = ::read(s.out_[0], buf, sizeof(buf));
    if (n > 0) {
      data.append(buf, static_cast<size_t>(n));
      continue;
    }
    if (n == 0) {  // EOF
      ::close(s.out_[0]);
      s.out_[0] = -1;
      break;
    }
    if (errno == EINTR) continue;
    break;
  }
  return data;
}

void Subprocess::stop() {
  State& s = *state_;
  if (s.in_[1] >= 0) {
    ::close(s.in_[1]);
    s.in_[1] = -1;
  }
  if (s.pid > 0) {
    // 已经回收的 pid 不再发信号：它可能已经分配给别的进程。
    if (!s.reaped) {
      ::kill(-s.pid, SIGTERM);
      ::kill(s.pid, SIGTERM);
      // 等不到就升级 SIGKILL：不能让 UI 线程在 waitpid 上无限阻塞。
      bool exited = false;
      for (int i = 0; i < 60; ++i) {
        int status = 0;
        const pid_t got = ::waitpid(s.pid, &status, WNOHANG);
        if (got == s.pid || got < 0) {
          exited = true;
          break;
        }
        ::usleep(5000);
      }
      if (!exited) {
        ::kill(-s.pid, SIGKILL);
        ::kill(s.pid, SIGKILL);
        int status = 0;
        ::waitpid(s.pid, &status, 0);
      }
      s.reaped = true;
    }
    s.pid = -1;
    s.reaped = false;
  }
  close_pipes(s);
}

}  // namespace platform
