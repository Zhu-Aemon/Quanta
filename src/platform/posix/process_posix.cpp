#include "platform/process.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <poll.h>
#include <stdexcept>
#include <utility>

namespace platform {

struct ProcessHost::State {
  int pid = -1;
  int pipe_[2] = {-1, -1};  // 子写 pipe_[1]，父读 pipe_[0]
  int in_[2] = {-1, -1};    // 父写 in_[1]，子读 in_[0]
  int exit_code = -1;
  bool exited = false;
  std::string out;
};

ProcessHost::ProcessHost() : state_(std::make_unique<State>()) {}

ProcessHost::~ProcessHost() { kill(); }

bool ProcessHost::running() const { return state_->pid > 0; }

int ProcessHost::fd() const { return state_->pipe_[0]; }

void close_pipes(ProcessHost::State& s) {
  for (int* pair : {s.pipe_, s.in_}) {
    for (int i = 0; i < 2; ++i) {
      if (pair[i] >= 0) {
        ::close(pair[i]);
        pair[i] = -1;
      }
    }
  }
}

bool ProcessHost::has_output() const {
  if (state_->pipe_[0] < 0) return false;
  pollfd p{state_->pipe_[0], POLLIN, 0};
  return ::poll(&p, 1, 0) > 0;
}

void ProcessHost::write(std::string_view data) {
  if (state_->in_[1] < 0 || data.empty()) return;
  size_t off = 0;
  while (off < data.size()) {
    const ssize_t n = ::write(state_->in_[1], data.data() + off, data.size() - off);
    if (n > 0) {
      off += static_cast<size_t>(n);
      continue;
    }
    if (errno == EINTR) continue;
    return;  // 子进程已退出，丢掉剩下的
  }
}

void ProcessHost::start(const std::string& command) {
  State& s = *state_;
  if (running()) throw std::runtime_error("上一个命令还在运行");
  close_pipes(s);
  s.out.clear();
  s.exit_code = -1;
  s.exited = false;

  if (::pipe(s.pipe_) != 0) throw std::runtime_error(std::string("pipe 失败: ") + std::strerror(errno));
  if (::pipe(s.in_) != 0) {
    close_pipes(s);
    throw std::runtime_error(std::string("pipe 失败: ") + std::strerror(errno));
  }
  const int pid = ::fork();
  if (pid < 0) {
    close_pipes(s);
    throw std::runtime_error(std::string("fork 失败: ") + std::strerror(errno));
  }
  if (pid == 0) {
    ::close(s.pipe_[0]);
    ::close(s.in_[1]);
    ::dup2(s.pipe_[1], STDOUT_FILENO);
    ::dup2(s.pipe_[1], STDERR_FILENO);
    ::dup2(s.in_[0], STDIN_FILENO);
    ::close(s.pipe_[1]);
    ::close(s.in_[0]);
    ::setpgid(0, 0);  // 独立进程组，杀掉时连带子进程
    // stdout/stderr 接的是管道：C/C++ 标准库默认块缓冲，printf 等会等缓冲区满或进程退出才刷。
    // 用 stdbuf 把子进程及后代改成无缓冲，让输出面板实时看到打印；没有 stdbuf 的系统退回原行为。
    if (::execlp("stdbuf", "stdbuf", "-o0", "-e0", "/bin/sh", "-c", command.c_str(),
                 static_cast<char*>(nullptr)) != 0) {
      ::execl("/bin/sh", "sh", "-c", command.c_str(), static_cast<char*>(nullptr));
    }
    ::_exit(127);
  }
  s.pid = pid;
  ::close(s.pipe_[1]);
  s.pipe_[1] = -1;
  ::close(s.in_[0]);
  s.in_[0] = -1;
  ::fcntl(s.pipe_[0], F_SETFL, ::fcntl(s.pipe_[0], F_GETFL) | O_NONBLOCK);
}

std::string ProcessHost::take_output() {
  State& s = *state_;
  if (s.pipe_[0] < 0) return std::exchange(s.out, std::string());
  char buf[4096];
  for (;;) {
    const ssize_t n = ::read(s.pipe_[0], buf, sizeof(buf));
    if (n > 0) {
      s.out.append(buf, static_cast<size_t>(n));
      continue;
    }
    if (n == 0) {  // EOF：子进程关掉了写端，这里收尾
      close_pipes(s);
      break;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
    if (errno == EINTR) continue;
    break;
  }
  return std::exchange(s.out, std::string());
}

int ProcessHost::poll() {
  State& s = *state_;
  if (s.pid <= 0) return s.exited ? s.exit_code : -1;
  int status = 0;
  const pid_t r = ::waitpid(s.pid, &status, WNOHANG);
  if (r == 0) return -1;
  if (r < 0) {
    s.pid = -1;
    s.exited = true;
    s.exit_code = -1;
    return s.exit_code;
  }
  s.pid = -1;
  s.exited = true;
  s.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return s.exit_code;
}

void ProcessHost::kill() {
  State& s = *state_;
  if (s.pid > 0) {
    ::kill(-s.pid, SIGTERM);
    ::kill(s.pid, SIGTERM);
    int status = 0;
    ::waitpid(s.pid, &status, 0);
    s.pid = -1;
  }
  close_pipes(s);
}

}  // namespace platform
