#include "platform/posix/process_posix.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <utility>
#include <stdexcept>

namespace platform {

ProcessPosix::~ProcessPosix() { kill(); }

void ProcessPosix::close_pipe() {
  for (int* pair : {pipe_, in_}) {
    for (int i = 0; i < 2; ++i) {
      if (pair[i] >= 0) {
        ::close(pair[i]);
        pair[i] = -1;
      }
    }
  }
}

void ProcessPosix::write(std::string_view data) {
  if (in_[1] < 0 || data.empty()) return;
  size_t off = 0;
  while (off < data.size()) {
    const ssize_t n = ::write(in_[1], data.data() + off, data.size() - off);
    if (n > 0) {
      off += static_cast<size_t>(n);
      continue;
    }
    if (errno == EINTR) continue;
    return;  // 子进程已退出，丢掉剩下的
  }
}

void ProcessPosix::start(const std::string& command) {
  if (running()) throw std::runtime_error("上一个命令还在运行");
  close_pipe();
  out_.clear();
  exit_code_ = -1;
  exited_ = false;

  if (::pipe(pipe_) != 0) throw std::runtime_error(std::string("pipe 失败: ") + std::strerror(errno));
  if (::pipe(in_) != 0) {
    close_pipe();
    throw std::runtime_error(std::string("pipe 失败: ") + std::strerror(errno));
  }
  const int pid = ::fork();
  if (pid < 0) {
    close_pipe();
    throw std::runtime_error(std::string("fork 失败: ") + std::strerror(errno));
  }
  if (pid == 0) {
    ::close(pipe_[0]);
    ::close(in_[1]);
    ::dup2(pipe_[1], STDOUT_FILENO);
    ::dup2(pipe_[1], STDERR_FILENO);
    ::dup2(in_[0], STDIN_FILENO);
    ::close(pipe_[1]);
    ::close(in_[0]);
    ::setpgid(0, 0);  // 独立进程组，杀掉时连带子进程
    ::execl("/bin/sh", "sh", "-c", command.c_str(), static_cast<char*>(nullptr));
    ::_exit(127);
  }
  pid_ = pid;
  ::close(pipe_[1]);
  pipe_[1] = -1;
  ::close(in_[0]);
  in_[0] = -1;
  ::fcntl(pipe_[0], F_SETFL, ::fcntl(pipe_[0], F_GETFL) | O_NONBLOCK);
}

std::string ProcessPosix::take_output() {
  if (pipe_[0] < 0) return std::exchange(out_, std::string());
  char buf[4096];
  for (;;) {
    const ssize_t n = ::read(pipe_[0], buf, sizeof(buf));
    if (n > 0) {
      out_.append(buf, static_cast<size_t>(n));
      continue;
    }
    if (n == 0) {  // EOF：子进程关掉了写端，这里收尾
      close_pipe();
      break;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
    if (errno == EINTR) continue;
    break;
  }
  return std::exchange(out_, std::string());
}

int ProcessPosix::poll() {
  if (pid_ <= 0) return exited_ ? exit_code_ : -1;
  int status = 0;
  const pid_t r = ::waitpid(pid_, &status, WNOHANG);
  if (r == 0) return -1;
  if (r < 0) {
    pid_ = -1;
    exited_ = true;
    exit_code_ = -1;
    return exit_code_;
  }
  pid_ = -1;
  exited_ = true;
  exit_code_ = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return exit_code_;
}

void ProcessPosix::kill() {
  if (pid_ > 0) {
    ::kill(-pid_, SIGTERM);
    ::kill(pid_, SIGTERM);
    int status = 0;
    ::waitpid(pid_, &status, 0);
    pid_ = -1;
  }
  close_pipe();
}

}  // namespace platform
