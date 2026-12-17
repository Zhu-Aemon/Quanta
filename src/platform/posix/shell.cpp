#include "platform/shell.h"

#include <fcntl.h>
#if defined(__APPLE__)
#include <util.h>
#else
#include <pty.h>
#endif
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <thread>

namespace platform {

namespace {

bool make_pipe_pair(int p[2], bool nonblock_write) {
  if (::pipe(p) != 0) {
    p[0] = -1;
    p[1] = -1;
    return false;
  }
  for (int i = 0; i < 2; ++i) {
    const int fd_flags = ::fcntl(p[i], F_GETFD, 0);
    if (fd_flags >= 0) ::fcntl(p[i], F_SETFD, fd_flags | FD_CLOEXEC);
  }
  const int r_flags = ::fcntl(p[0], F_GETFL, 0);
  if (r_flags >= 0) ::fcntl(p[0], F_SETFL, r_flags | O_NONBLOCK);
  if (nonblock_write) {
    const int w_flags = ::fcntl(p[1], F_GETFL, 0);
    if (w_flags >= 0) ::fcntl(p[1], F_SETFL, w_flags | O_NONBLOCK);
  }
  return true;
}

void close_pipe_pair(int p[2]) {
  for (int i = 0; i < 2; ++i) {
    if (p[i] >= 0) {
      ::close(p[i]);
      p[i] = -1;
    }
  }
}

void signal_pipe(int wr_fd) {
  if (wr_fd < 0) return;
  const char b = 1;
  (void)::write(wr_fd, &b, 1);
}

void drain_pipe(int rd_fd) {
  if (rd_fd < 0) return;
  char buf[64];
  while (::read(rd_fd, buf, sizeof(buf)) > 0) {
  }
}

}  // namespace

struct Shell::State {
  int fd = -1;
  int pid = -1;
  int notify_pipe[2] = {-1, -1};
  int stop_pipe[2] = {-1, -1};
  std::mutex mu;
  std::string pending;
  std::atomic<bool> eof{false};
  std::thread reader;
};

Shell::Shell() : state_(std::make_unique<State>()) {}

Shell::~Shell() { stop(); }

bool Shell::running() const {
  const State& s = *state_;
  if (s.fd < 0) return false;
  if (!s.eof.load(std::memory_order_acquire)) return true;
  return has_output();
}

int Shell::fd() const {
  const State& s = *state_;
  if (s.fd < 0 || s.eof.load(std::memory_order_acquire)) return -1;
  return s.notify_pipe[0];
}

bool Shell::has_output() const {
  State& s = *state_;
  std::lock_guard<std::mutex> lock(s.mu);
  return !s.pending.empty();
}

bool Shell::start(const std::string& dir) { return start(dir, 100, 30, {}); }

bool Shell::start(const std::string& dir, int cols, int rows) {
  return start(dir, cols, rows, {});
}

bool Shell::start(const std::string& dir, int cols, int rows, const std::string& command) {
  State& s = *state_;
  stop();
  if (!make_pipe_pair(s.notify_pipe, true) || !make_pipe_pair(s.stop_pipe, true)) {
    close_pipe_pair(s.notify_pipe);
    close_pipe_pair(s.stop_pipe);
    return false;
  }

  winsize ws{};
  ws.ws_col = static_cast<unsigned short>(std::max(2, cols));
  ws.ws_row = static_cast<unsigned short>(std::max(1, rows));
  int master = -1;
  const pid_t pid = forkpty(&master, nullptr, nullptr, &ws);
  if (pid < 0) {
    close_pipe_pair(s.notify_pipe);
    close_pipe_pair(s.stop_pipe);
    return false;
  }
  if (pid == 0) {
    // 子进程里只能用 async-signal-safe 的调用
    if (!dir.empty() && chdir(dir.c_str()) != 0) _exit(127);
    // 必须覆盖：从桌面继承来的 TERM 可能为空或是 dumb，那样 ls/git 全都不上色
    setenv("TERM", "xterm-256color", 1);
    setenv("COLORTERM", "truecolor", 1);
    setenv("TERM_PROGRAM", "Quanta", 1);
    if (!command.empty()) {
      execl("/bin/sh", "sh", "-c", command.c_str(), static_cast<char*>(nullptr));
      _exit(127);
    }
    const char* sh = getenv("SHELL");
    if (sh == nullptr || *sh == '\0') sh = "/bin/bash";
    execl(sh, sh, "-i", static_cast<char*>(nullptr));
    _exit(127);
  }
  s.fd = master;
  s.pid = pid;
  s.eof.store(false, std::memory_order_release);
  const int fd_flags = ::fcntl(s.fd, F_GETFD, 0);
  if (fd_flags >= 0) ::fcntl(s.fd, F_SETFD, fd_flags | FD_CLOEXEC);
  const int flags = ::fcntl(s.fd, F_GETFL, 0);
  if (flags >= 0) ::fcntl(s.fd, F_SETFL, flags | O_NONBLOCK);

  // 独立 PTY 后台读线程：在 I/O 线程内把 macOS 1024B (TTYHOG) 或高吞吐突发帧彻底排空再一次唤醒 UI，
  // 避免主线程同步阻塞 poll() 或被碎包拆成数十次 RunLoop 往返。
  const int pty_fd = s.fd;
  const int stop_rd = s.stop_pipe[0];
  const int notify_wr = s.notify_pipe[1];
  s.reader = std::thread([&s, pty_fd, stop_rd, notify_wr] {
    static constexpr size_t kMaxBuffered = 4u * 1024u * 1024u;
    char buf[16384];
    for (;;) {
      pollfd pfds[2] = {{pty_fd, POLLIN, 0}, {stop_rd, POLLIN, 0}};
      const int rc = ::poll(pfds, 2, -1);
      if (rc < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (pfds[1].revents & (POLLIN | POLLERR | POLLHUP)) break;
      if (pfds[0].revents == 0) continue;

      std::string chunk;
      bool hit_eof = false;
      for (;;) {
        const ssize_t n = ::read(pty_fd, buf, sizeof(buf));
        if (n > 0) {
          chunk.append(buf, static_cast<size_t>(n));
          if (chunk.size() >= 262144) break;
          continue;
        }
        if (n == 0) {
          hit_eof = true;
          break;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        hit_eof = true;
        break;
      }

      if (!chunk.empty()) {
        bool need_signal = false;
        {
          std::lock_guard<std::mutex> lock(s.mu);
          const bool was_empty = s.pending.empty();
          if (s.pending.size() < kMaxBuffered) {
            const size_t avail = kMaxBuffered - s.pending.size();
            s.pending.append(chunk.data(), std::min(avail, chunk.size()));
          }
          need_signal = was_empty && !s.pending.empty();
        }
        if (need_signal) signal_pipe(notify_wr);
      }

      if (hit_eof) {
        s.eof.store(true, std::memory_order_release);
        signal_pipe(notify_wr);
        break;
      }
    }
  });
  return true;
}

void Shell::stop() {
  State& s = *state_;
  signal_pipe(s.stop_pipe[1]);
  if (s.reader.joinable()) s.reader.join();
  if (s.fd >= 0) {
    ::close(s.fd);
    s.fd = -1;
  }
  close_pipe_pair(s.notify_pipe);
  close_pipe_pair(s.stop_pipe);
  {
    std::lock_guard<std::mutex> lock(s.mu);
    s.pending.clear();
  }
  s.eof.store(false, std::memory_order_release);
  if (s.pid > 0) {
    ::kill(s.pid, SIGHUP);
    int status = 0;
    // shell 可能挡住 HUP：再补一发 KILL，保证「终止终端」真的结束
    if (::waitpid(s.pid, &status, WNOHANG) != s.pid) {
      ::kill(s.pid, SIGKILL);
      ::waitpid(s.pid, &status, 0);
    }
    s.pid = -1;
  }
}

std::string Shell::read(int max) {
  State& s = *state_;
  if (s.fd < 0 || max <= 0) return {};
  drain_pipe(s.notify_pipe[0]);
  std::string out;
  bool still_more = false;
  {
    std::lock_guard<std::mutex> lock(s.mu);
    if (s.pending.empty()) return {};
    const size_t take = std::min<size_t>(s.pending.size(), static_cast<size_t>(max));
    if (take == s.pending.size()) {
      out.swap(s.pending);
    } else {
      out.assign(s.pending, 0, take);
      s.pending.erase(0, take);
      still_more = !s.pending.empty();
    }
  }
  if (still_more) signal_pipe(s.notify_pipe[1]);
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
    if (n < 0 && errno == EINTR) continue;
    break;
  }
}

void Shell::resize(int cols, int rows) {
  State& s = *state_;
  if (s.fd < 0) return;
  winsize ws{};
  ws.ws_col = static_cast<unsigned short>(std::max(2, cols));
  ws.ws_row = static_cast<unsigned short>(std::max(1, rows));
  ::ioctl(s.fd, TIOCSWINSZ, &ws);
}

}  // namespace platform
