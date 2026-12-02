#include "platform/posix/subprocess.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace platform {

Subprocess::~Subprocess() { stop(); }

void Subprocess::close_all() {
  for (int& end : in_) {
    if (end >= 0) {
      ::close(end);
      end = -1;
    }
  }
  for (int& end : out_) {
    if (end >= 0) {
      ::close(end);
      end = -1;
    }
  }
}

bool Subprocess::start(const std::string& command, const std::string& cwd) {
  stop();
  if (::pipe(in_) != 0) return false;
  if (::pipe(out_) != 0) {
    close_all();
    return false;
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    close_all();
    return false;
  }
  if (pid == 0) {
    ::dup2(in_[0], STDIN_FILENO);
    ::dup2(out_[1], STDOUT_FILENO);
    ::dup2(out_[1], STDERR_FILENO);
    ::close(in_[0]);
    ::close(in_[1]);
    ::close(out_[0]);
    ::close(out_[1]);
    if (!cwd.empty()) ::chdir(cwd.c_str());
    ::setpgid(0, 0);
    ::execl("/bin/sh", "sh", "-c", command.c_str(), static_cast<char*>(nullptr));
    ::_exit(127);
  }
  pid_ = pid;
  ::close(in_[0]);
  in_[0] = -1;
  ::close(out_[1]);
  out_[1] = -1;
  ::fcntl(out_[0], F_SETFL, ::fcntl(out_[0], F_GETFL) | O_NONBLOCK);
  return true;
}

void Subprocess::write(std::string_view data) {
  if (in_[1] < 0) return;
  size_t sent = 0;
  while (sent < data.size()) {
    const ssize_t n = ::write(in_[1], data.data() + sent, data.size() - sent);
    if (n > 0) {
      sent += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      // 管道满：短暂等待可写，避免丢消息
      ::usleep(1000);
      continue;
    }
    return;  // 对端关掉了，丢弃
  }
}

std::string Subprocess::read_available() {
  if (out_[0] < 0) return {};
  std::string data;
  char buf[8192];
  for (;;) {
    const ssize_t n = ::read(out_[0], buf, sizeof(buf));
    if (n > 0) {
      data.append(buf, static_cast<size_t>(n));
      continue;
    }
    if (n == 0) {  // EOF
      ::close(out_[0]);
      out_[0] = -1;
      break;
    }
    if (errno == EINTR) continue;
    break;
  }
  return data;
}

void Subprocess::stop() {
  if (in_[1] >= 0) {
    ::close(in_[1]);
    in_[1] = -1;
  }
  if (pid_ > 0) {
    ::kill(-pid_, SIGTERM);
    ::kill(pid_, SIGTERM);
    int status = 0;
    ::waitpid(pid_, &status, 0);
    pid_ = -1;
  }
  close_all();
}

}  // namespace platform
