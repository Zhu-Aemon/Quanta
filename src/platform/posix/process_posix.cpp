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
  for (int& end : pipe_) {
    if (end >= 0) {
      ::close(end);
      end = -1;
    }
  }
}

void ProcessPosix::start(const std::string& command) {
  if (running()) throw std::runtime_error("上一个命令还在运行");
  close_pipe();
  out_.clear();
  exit_code_ = -1;
  exited_ = false;

  if (::pipe(pipe_) != 0) throw std::runtime_error(std::string("pipe 失败: ") + std::strerror(errno));
  const int pid = ::fork();
  if (pid < 0) {
    close_pipe();
    throw std::runtime_error(std::string("fork 失败: ") + std::strerror(errno));
  }
  if (pid == 0) {
    ::close(pipe_[0]);
    ::dup2(pipe_[1], STDOUT_FILENO);
    ::dup2(pipe_[1], STDERR_FILENO);
    ::close(pipe_[1]);
    ::setpgid(0, 0);  // 独立进程组，杀掉时连带子进程
    ::execl("/bin/sh", "sh", "-c", command.c_str(), static_cast<char*>(nullptr));
    ::_exit(127);
  }
  pid_ = pid;
  ::close(pipe_[1]);
  pipe_[1] = -1;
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
