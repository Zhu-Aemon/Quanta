#include "platform/remote/ssh_askpass.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <random>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

#include "core/file.h"

namespace platform {
namespace {

#ifdef _WIN32
using SockT = SOCKET;
constexpr SockT kInvalidSock = INVALID_SOCKET;
void close_sock(SockT s) {
  if (s != INVALID_SOCKET) ::closesocket(s);
}
void ensure_wsa() {
  static struct Init {
    Init() {
      WSADATA w{};
      ::WSAStartup(MAKEWORD(2, 2), &w);
    }
  } init;
}
#else
using SockT = int;
constexpr SockT kInvalidSock = -1;
void close_sock(SockT s) {
  if (s >= 0) ::close(s);
}
void ensure_wsa() {}
#endif

bool send_all(SockT s, std::string_view data) {
  size_t off = 0;
  while (off < data.size()) {
#ifdef _WIN32
    const int n = ::send(s, data.data() + off, static_cast<int>(data.size() - off), 0);
#else
    const ssize_t n = ::send(s, data.data() + off, data.size() - off, 0);
#endif
    if (n > 0) {
      off += static_cast<size_t>(n);
      continue;
    }
#ifndef _WIN32
    if (n < 0 && errno == EINTR) continue;
#endif
    return false;
  }
  return true;
}

std::string recv_until_eof_or_lines(SockT s, int max_lines) {
  std::string out;
  char buf[4096];
  while (out.size() < 65536) {
#ifdef _WIN32
    const int n = ::recv(s, buf, sizeof(buf), 0);
#else
    const ssize_t n = ::recv(s, buf, sizeof(buf), 0);
#endif
    if (n > 0) {
      out.append(buf, static_cast<size_t>(n));
      if (max_lines > 0 && std::count(out.begin(), out.end(), '\n') >= max_lines) break;
      continue;
    }
#ifndef _WIN32
    if (n < 0 && errno == EINTR) continue;
#endif
    break;
  }
  return out;
}

bool should_mask_prompt(std::string_view prompt) {
  std::string low;
  low.reserve(prompt.size());
  for (unsigned char c : prompt) low.push_back(static_cast<char>(std::tolower(c)));
  if (low.find("(yes/no") != std::string::npos || low.find("fingerprint") != std::string::npos)
    return false;
  return true;
}

std::string random_hex_token() {
  std::random_device rd;
  uint64_t a = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
  uint64_t b = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
  char buf[33] = {};
  std::snprintf(buf, sizeof(buf), "%016llx%016llx", static_cast<unsigned long long>(a),
                static_cast<unsigned long long>(b));
  return buf;
}

}  // namespace

std::string current_executable_path(const char* argv0) {
#ifdef _WIN32
  wchar_t buf[32768] = {};
  const DWORD n = ::GetModuleFileNameW(nullptr, buf, 32768);
  if (n > 0 && n < 32768) return core::from_path(std::filesystem::path(buf));
#elif defined(__APPLE__)
  char buf[4096] = {};
  uint32_t sz = sizeof(buf);
  if (_NSGetExecutablePath(buf, &sz) == 0) {
    std::error_code ec;
    const auto can = std::filesystem::canonical(buf, ec);
    return ec ? std::string(buf) : can.string();
  }
#else
  std::error_code ec;
  const auto p = std::filesystem::read_symlink("/proc/self/exe", ec);
  if (!ec && !p.empty()) return p.string();
#endif
  if (argv0 && *argv0) {
    std::error_code ec;
    const auto p = std::filesystem::weakly_canonical(core::to_path(argv0), ec);
    return ec ? std::string(argv0) : core::from_path(p);
  }
  return {};
}

std::optional<int> maybe_run_ssh_askpass_helper(int argc, char** argv) {
  std::vector<std::string> args;
  args.reserve(argc > 0 ? static_cast<size_t>(argc) : 0);
  for (int i = 0; i < argc && argv && argv[i]; ++i) args.emplace_back(argv[i]);
  return maybe_run_ssh_askpass_helper(args);
}

std::optional<int> maybe_run_ssh_askpass_helper(const std::vector<std::string>& args) {
  const char* ipc = std::getenv("QUANTA_ASKPASS_IPC");
  if (!ipc || !*ipc) return std::nullopt;

  const std::string env_s(ipc);
  const size_t colon = env_s.find(':');
  if (colon == std::string::npos || colon == 0 || colon + 1 >= env_s.size()) return 1;
  const int port = std::atoi(env_s.substr(0, colon).c_str());
  const std::string token = env_s.substr(colon + 1);
  if (port <= 0 || port > 65535) return 1;

  std::string prompt = args.size() >= 2 ? args[1] : std::string("SSH 认证");
  std::replace(prompt.begin(), prompt.end(), '\r', ' ');
  std::replace(prompt.begin(), prompt.end(), '\n', ' ');

  ensure_wsa();
  SockT s = ::socket(AF_INET, SOCK_STREAM, 0);
  if (s == kInvalidSock) return 1;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(port));
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
    close_sock(s);
    return 1;
  }

  const std::string req = token + "\n" + prompt + "\n";
  if (!send_all(s, req)) {
    close_sock(s);
    return 1;
  }

  const std::string resp = recv_until_eof_or_lines(s, 2);
  close_sock(s);
  const size_t nl = resp.find('\n');
  if (nl == std::string::npos) return 1;
  const std::string status = resp.substr(0, nl);
  if (status != "0") return 1;
  std::string secret = resp.substr(nl + 1);
  if (!secret.empty() && secret.back() == '\n') secret.pop_back();
  if (!secret.empty() && secret.back() == '\r') secret.pop_back();
  const std::string line = secret + "\n";
#ifdef _WIN32
  // Windows GUI 子系统未绑定 C stdout，直接写继承的标准输出管道句柄以确保 ssh.exe 收到口令
  HANDLE h_out = ::GetStdHandle(STD_OUTPUT_HANDLE);
  if (h_out && h_out != INVALID_HANDLE_VALUE) {
    DWORD written = 0;
    ::WriteFile(h_out, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
    return 0;
  }
#endif
  std::fwrite(line.data(), 1, line.size(), stdout);
  std::fflush(stdout);
  return 0;
}

struct SshAskpassServer::State {
  SockT listen_sock = kInvalidSock;
  int port = 0;
  std::string token;
  std::string wrapper_file;
  std::string helper_cmd;
  std::function<void()> on_wake;
  std::atomic<bool> stop{false};
  std::thread accept_thread;
  std::mutex mu;
  uint64_t next_id = 1;
  std::deque<AskpassPrompt> queue;
  std::unordered_map<uint64_t, SockT> waiting;
};

SshAskpassServer::SshAskpassServer() : state_(std::make_unique<State>()) {}

SshAskpassServer::~SshAskpassServer() { stop(); }

bool SshAskpassServer::start(const std::string& self_exe_path, std::function<void()> on_wake) {
  stop();
  ensure_wsa();
  State& s = *state_;
  s.stop.store(false);
  s.on_wake = std::move(on_wake);
  s.token = random_hex_token();

  SockT ls = ::socket(AF_INET, SOCK_STREAM, 0);
  if (ls == kInvalidSock) return false;
  int one = 1;
#ifdef _WIN32
  ::setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
#else
  ::setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#endif
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = 0;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::bind(ls, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
      ::listen(ls, 8) != 0) {
    close_sock(ls);
    return false;
  }
  socklen_t alen = sizeof(addr);
  if (::getsockname(ls, reinterpret_cast<sockaddr*>(&addr), &alen) != 0) {
    close_sock(ls);
    return false;
  }
  s.listen_sock = ls;
  s.port = ntohs(addr.sin_port);

  // 用绝对路径包装脚本避免路径含空格（如 macOS .app / Windows Program Files）时 OpenSSH 解析失败
  std::error_code ec;
  const std::filesystem::path tmpdir = std::filesystem::temp_directory_path(ec);
  if (!tmpdir.empty() && !self_exe_path.empty()) {
#ifdef _WIN32
    const std::string fname =
        "quanta-askpass-" + std::to_string(::GetCurrentProcessId()) + "-" + s.token.substr(0, 8) +
        ".cmd";
    const std::filesystem::path wp = tmpdir / fname;
    std::ofstream out(wp, std::ios::binary | std::ios::trunc);
    if (out) {
      out << "@echo off\r\n\"" << self_exe_path << "\" %*\r\n";
      out.close();
      s.wrapper_file = core::from_path(wp);
      s.helper_cmd = s.wrapper_file;
    }
#else
    if (self_exe_path.find(' ') == std::string::npos) {
      s.helper_cmd = self_exe_path;
    } else {
      const std::string fname =
          "quanta-askpass-" + std::to_string(::getpid()) + "-" + s.token.substr(0, 8) + ".sh";
      const std::filesystem::path wp = tmpdir / fname;
      std::ofstream out(wp, std::ios::binary | std::ios::trunc);
      if (out) {
        out << "#!/bin/sh\nexec \"" << self_exe_path << "\" \"$@\"\n";
        out.close();
        ::chmod(wp.c_str(), 0700);
        s.wrapper_file = wp.string();
        s.helper_cmd = s.wrapper_file;
      }
    }
#endif
  }
  if (s.helper_cmd.empty()) s.helper_cmd = self_exe_path;

  s.accept_thread = std::thread([this] {
    State& st = *state_;
    while (!st.stop.load(std::memory_order_acquire)) {
#ifdef _WIN32
      fd_set fds;
      FD_ZERO(&fds);
      FD_SET(st.listen_sock, &fds);
      timeval tv{0, 100000};
      const int pr = ::select(0, &fds, nullptr, nullptr, &tv);
      if (pr <= 0) continue;
#else
      pollfd pfd{st.listen_sock, POLLIN, 0};
      const int pr = ::poll(&pfd, 1, 100);
      if (pr <= 0) continue;
#endif
      if (st.stop.load(std::memory_order_acquire)) break;
      SockT cs = ::accept(st.listen_sock, nullptr, nullptr);
      if (cs == kInvalidSock) continue;
      const std::string msg = recv_until_eof_or_lines(cs, 2);
      const size_t nl1 = msg.find('\n');
      if (nl1 == std::string::npos || msg.substr(0, nl1) != st.token) {
        close_sock(cs);
        continue;
      }
      size_t nl2 = msg.find('\n', nl1 + 1);
      if (nl2 == std::string::npos) nl2 = msg.size();
      std::string prompt = msg.substr(nl1 + 1, nl2 - nl1 - 1);
      {
        std::lock_guard<std::mutex> lk(st.mu);
        const uint64_t id = st.next_id++;
        st.waiting[id] = cs;
        st.queue.push_back(AskpassPrompt{id, std::move(prompt), should_mask_prompt(prompt)});
      }
      if (st.on_wake) st.on_wake();
    }
  });
  return true;
}

void SshAskpassServer::stop() {
  State& s = *state_;
  s.stop.store(true, std::memory_order_release);
  if (s.listen_sock != kInvalidSock) {
    close_sock(s.listen_sock);
    s.listen_sock = kInvalidSock;
  }
  if (s.accept_thread.joinable()) s.accept_thread.join();
  {
    std::lock_guard<std::mutex> lk(s.mu);
    for (auto& [id, cs] : s.waiting) {
      send_all(cs, "1\n\n");
      close_sock(cs);
    }
    s.waiting.clear();
    s.queue.clear();
  }
  if (!s.wrapper_file.empty()) {
    std::error_code ec;
    std::filesystem::remove(core::to_path(s.wrapper_file), ec);
    s.wrapper_file.clear();
  }
  s.port = 0;
  s.helper_cmd.clear();
}

bool SshAskpassServer::running() const { return state_->listen_sock != kInvalidSock; }

std::string SshAskpassServer::ipc_env() const {
  if (!running()) return {};
  return std::to_string(state_->port) + ":" + state_->token;
}

std::string SshAskpassServer::helper_command() const { return state_->helper_cmd; }

bool SshAskpassServer::poll_request(AskpassPrompt& out) {
  std::lock_guard<std::mutex> lk(state_->mu);
  if (state_->queue.empty()) return false;
  out = std::move(state_->queue.front());
  state_->queue.pop_front();
  return true;
}

void SshAskpassServer::respond(uint64_t id, bool accepted, const std::string& secret) {
  SockT cs = kInvalidSock;
  {
    std::lock_guard<std::mutex> lk(state_->mu);
    auto it = state_->waiting.find(id);
    if (it == state_->waiting.end()) return;
    cs = it->second;
    state_->waiting.erase(it);
  }
  std::string clean = secret;
  std::replace(clean.begin(), clean.end(), '\r', ' ');
  std::replace(clean.begin(), clean.end(), '\n', ' ');
  send_all(cs, (accepted ? std::string("0\n") : std::string("1\n")) + clean + "\n");
  close_sock(cs);
}

}  // namespace platform
