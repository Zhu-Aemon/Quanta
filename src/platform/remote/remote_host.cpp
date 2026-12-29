#include "platform/remote/remote_host.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "core/json.h"
#include "core/paths.h"
#include "core/remote_mux.h"
#include "core/version.h"

namespace platform {
namespace {

std::string sanitize_version_dir(std::string v) {
  if (v.empty()) return "0.6";
  for (char& c : v) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                    (c >= 'a' && c <= 'z') || c == '.' || c == '_' || c == '-';
    if (!ok) c = '-';
  }
  return v;
}

/// 容错解析用户在输入框粘贴或键入的 SSH 目标：
/// 支持 `alias`、`user@host`、`user@host:2222`、`ssh://user@host:2222` 以及 `ssh -p 2222 user@host`。
bool parse_ssh_connect_target(const std::string& raw_input, std::string& out_host,
                              std::vector<std::string>& out_extra_args, std::string& out_err) {
  out_host.clear();
  out_extra_args.clear();
  out_err.clear();

  auto trim = [](std::string s) {
    size_t b = 0;
    while (b < s.size() && static_cast<unsigned char>(s[b]) <= 0x20) ++b;
    size_t e = s.size();
    while (e > b && static_cast<unsigned char>(s[e - 1]) <= 0x20) --e;
    return s.substr(b, e - b);
  };

  std::string s = trim(raw_input);
  if (s.empty()) {
    out_err = "SSH 主机不能为空";
    return false;
  }
  if (s.rfind("ssh://", 0) == 0) s = s.substr(6);

  std::istringstream iss(s);
  std::vector<std::string> tokens;
  std::string tok;
  while (iss >> tok) tokens.push_back(std::move(tok));
  if (tokens.empty()) {
    out_err = "SSH 主机不能为空";
    return false;
  }

  size_t idx = 0;
  if (tokens[0] == "ssh" || tokens[0] == "ssh.exe") idx = 1;
  std::string user_opt;
  for (; idx < tokens.size(); ++idx) {
    const std::string& a = tokens[idx];
    if ((a == "-p" || a == "-i" || a == "-J" || a == "-l" || a == "-o" || a == "-F") &&
        idx + 1 < tokens.size()) {
      if (a == "-l") {
        user_opt = tokens[++idx];
      } else {
        out_extra_args.push_back(a);
        out_extra_args.push_back(tokens[++idx]);
      }
      continue;
    }
    if (a.size() >= 2 && a[0] == '-') {
      out_extra_args.push_back(a);
      continue;
    }
    if (out_host.empty()) {
      out_host = a;
    } else {
      out_err = "无法识别多余的主机参数：" + a + "（可直接填 ~/.ssh/config 别名或 user@host）";
      return false;
    }
  }
  if (out_host.empty()) {
    out_err = "未指定 SSH 主机名";
    return false;
  }
  // 去掉 ssh://user@host/path 末尾路径并拆解 user@host:port（避开 IPv6 [::1]:port）
  const size_t slash = out_host.find('/');
  if (slash != std::string::npos) out_host.resize(slash);
  if (!user_opt.empty() && out_host.find('@') == std::string::npos)
    out_host = user_opt + "@" + out_host;

  const size_t at = out_host.find('@');
  const size_t host_start = (at == std::string::npos) ? 0 : at + 1;
  const size_t colon = out_host.rfind(':');
  if (colon != std::string::npos && colon > host_start && out_host[host_start] != '[') {
    const std::string port_s = out_host.substr(colon + 1);
    const bool digits = !port_s.empty() &&
                        std::all_of(port_s.begin(), port_s.end(),
                                    [](unsigned char c) { return c >= '0' && c <= '9'; });
    if (digits) {
      out_extra_args.emplace_back("-p");
      out_extra_args.push_back(port_s);
      out_host.resize(colon);
    }
  } else if (out_host[host_start] == '[') {
    const size_t rb = out_host.find(']', host_start);
    if (rb != std::string::npos) {
      const std::string inner = out_host.substr(host_start + 1, rb - host_start - 1);
      if (rb + 1 < out_host.size() && out_host[rb + 1] == ':') {
        const std::string port_s = out_host.substr(rb + 2);
        if (!port_s.empty()) {
          out_extra_args.emplace_back("-p");
          out_extra_args.push_back(port_s);
        }
      }
      out_host = out_host.substr(0, host_start) + inner;
    }
  }
  for (unsigned char c : out_host) {
    if (c <= 0x20 || c >= 0x7F) {
      out_err = "SSH 主机名包含非法空白或非 ASCII 字符：" + out_host;
      return false;
    }
  }
  return !out_host.empty();
}

std::string base64_encode_lines(std::string_view raw) {
  static constexpr char kTab[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((raw.size() + 2) / 3) * 4 + raw.size() / 57 + 4);
  int col = 0;
  for (size_t i = 0; i < raw.size(); i += 3) {
    const uint32_t b0 = static_cast<unsigned char>(raw[i]);
    const uint32_t b1 = i + 1 < raw.size() ? static_cast<unsigned char>(raw[i + 1]) : 0;
    const uint32_t b2 = i + 2 < raw.size() ? static_cast<unsigned char>(raw[i + 2]) : 0;
    const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
    out.push_back(kTab[(triple >> 18) & 0x3F]);
    out.push_back(kTab[(triple >> 12) & 0x3F]);
    out.push_back(i + 1 < raw.size() ? kTab[(triple >> 6) & 0x3F] : '=');
    out.push_back(i + 2 < raw.size() ? kTab[triple & 0x3F] : '=');
    col += 4;
    if (col >= 76) {
      out.push_back('\n');
      col = 0;
    }
  }
  if (col > 0) out.push_back('\n');
  return out;
}

#if defined(__linux__)
std::string local_linux_arch() {
  struct utsname u{};
  if (::uname(&u) == 0) return u.machine;
  return {};
}
#endif

std::string find_agent_binary(const std::string& self_exe, const std::string& remote_arch) {
  namespace fs = std::filesystem;
  std::error_code ec;
  if (const char* env_p = std::getenv("QUANTA_AGENT_PATH"); env_p && *env_p) {
    if (fs::is_regular_file(core::to_path(env_p), ec)) return env_p;
  }
  std::vector<fs::path> candidates;
  if (!self_exe.empty()) {
    const fs::path exe_dir = core::to_path(self_exe).parent_path();
    candidates.push_back(exe_dir / ("quanta-agent-linux-" + remote_arch));
    candidates.push_back(exe_dir / "agents" / ("quanta-agent-linux-" + remote_arch));
#if defined(__linux__)
    if (remote_arch == local_linux_arch() || remote_arch.empty()) {
      candidates.push_back(exe_dir / "quanta-agent");
    }
#endif
  }
  candidates.push_back(core::to_path(core::cache_dir()) / "agents" /
                       ("quanta-agent-linux-" + remote_arch));
  candidates.push_back(core::to_path(core::config_dir()) / "agents" /
                       ("quanta-agent-linux-" + remote_arch));
  for (const fs::path& c : candidates) {
    if (fs::is_regular_file(c, ec)) return core::from_path(c);
  }
  return {};
}

int pick_ephemeral_local_port() {
#ifdef _WIN32
  WSADATA w{};
  ::WSAStartup(MAKEWORD(2, 2), &w);
  SOCKET s = ::socket(AF_INET, SOCK_STREAM, 0);
  if (s == INVALID_SOCKET) return 0;
#else
  int s = ::socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0) return 0;
#endif
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = 0;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  int port = 0;
  if (::bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0) {
    socklen_t len = sizeof(addr);
    if (::getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) == 0)
      port = ntohs(addr.sin_port);
  }
#ifdef _WIN32
  ::closesocket(s);
#else
  ::close(s);
#endif
  return port;
}

std::string build_bootstrap_sh(const std::string& ver) {
  const std::string v = sanitize_version_dir(ver);
  // 上传完整（收到 __Q_EOF__、解码后非空）才原子替换；本地缺 agent 时客户端直接 EOF，
  // 远端不能留下 0 字节可执行文件，否则后续连接会一直 exec 空文件失败。
  return "sh -c 'arch=$(uname -m); dir=\"${XDG_CACHE_HOME:-$HOME/.cache}/quanta-agent/" + v +
         "-$arch\"; bin=\"$dir/quanta-agent\"; "
         // 探测旧缓存时必须关掉 stdin 并校验魔法串：老 version agent 不认识 --probe，
         // 会直接起协议循环读 ssh 的 stdin 把引导卡死；且不能只凭退出码 0 判为可用。
         "if [ -s \"$bin\" ] && [ -x \"$bin\" ] && "
         "[ \"$(\"$bin\" --probe </dev/null 2>/dev/null)\" = \"QUANTA_AGENT_PROBE_OK\" ]; then "
         "printf \"__Q_READY__\\n\"; exec \"$bin\"; fi; "
         "printf \"__Q_NEED__ %s %s\\n\" \"$(uname -s)\" \"$arch\"; "
         "mkdir -p \"$dir\" || exit 1; tmp=\"$bin.tmp.$$\"; b64=\"$tmp.b64\"; ok=0; "
         "{ while IFS= read -r l; do case \"$l\" in __Q_EOF__) ok=1; break;; *) printf \"%s\\n\" \"$l\";; "
         "esac; done; } > \"$b64\"; "
         "[ \"$ok\" = 1 ] && [ -s \"$b64\" ] && base64 -d \"$b64\" > \"$tmp\" && [ -s \"$tmp\" ] && "
         "chmod +x \"$tmp\" && mv -f \"$tmp\" \"$bin\" && rm -f \"$b64\" && "
         "printf \"__Q_READY__\\n\" && exec \"$bin\"; "
         "rm -f \"$tmp\" \"$b64\"; exit 1'";
}

struct ChildProc {
#ifdef _WIN32
  HANDLE process = nullptr;
  HANDLE in_wr = nullptr;
  HANDLE out_rd = nullptr;
  HANDLE err_rd = nullptr;
#else
  pid_t pid = -1;
  int in_wr = -1;
  int out_rd = -1;
  int err_rd = -1;
#endif

  bool valid() const {
#ifdef _WIN32
    return process != nullptr;
#else
    return pid > 0;
#endif
  }

  bool start(const std::vector<std::string>& argv,
             const std::vector<std::pair<std::string, std::string>>& extra_env,
             bool detach_tty) {
    stop();
    if (argv.empty()) return false;
#ifdef _WIN32
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE in_rd = nullptr, out_wr = nullptr, err_wr = nullptr;
    if (!::CreatePipe(&in_rd, &in_wr, &sa, 0) || !::CreatePipe(&out_rd, &out_wr, &sa, 0) ||
        !::CreatePipe(&err_rd, &err_wr, &sa, 0)) {
      stop();
      return false;
    }
    ::SetHandleInformation(in_wr, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(out_rd, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(err_rd, HANDLE_FLAG_INHERIT, 0);

    auto quote_win = [](const std::string& a) {
      if (!a.empty() && a.find_first_of(" \t\"") == std::string::npos) return a;
      std::string q = "\"";
      for (size_t i = 0; i < a.size(); ++i) {
        size_t bs = 0;
        while (i < a.size() && a[i] == '\\') {
          ++bs;
          ++i;
        }
        if (i == a.size()) {
          q.append(bs * 2, '\\');
          break;
        }
        if (a[i] == '"') {
          q.append(bs * 2 + 1, '\\');
          q.push_back('"');
        } else {
          q.append(bs, '\\');
          q.push_back(a[i]);
        }
      }
      q.push_back('"');
      return q;
    };
    std::string cmdline;
    for (size_t i = 0; i < argv.size(); ++i) {
      if (i > 0) cmdline.push_back(' ');
      cmdline += quote_win(argv[i]);
    }
    const std::wstring wcmd = core::to_path(cmdline).wstring();

    // 构造继承当前环境并覆盖 extra_env 的 UTF-16 环境块
    std::vector<std::pair<std::wstring, std::wstring>> env_kv;
    if (LPWCH raw_env = ::GetEnvironmentStringsW()) {
      const wchar_t* p = raw_env;
      while (*p) {
        std::wstring entry(p);
        p += entry.size() + 1;
        const size_t eq = entry.find(L'=');
        if (eq == std::wstring::npos || eq == 0) continue;
        env_kv.emplace_back(entry.substr(0, eq), entry.substr(eq + 1));
      }
      ::FreeEnvironmentStringsW(raw_env);
    }
    for (const auto& [k, v] : extra_env) {
      const std::wstring wk = core::to_path(k).wstring();
      const std::wstring wv = core::to_path(v).wstring();
      bool replaced = false;
      for (auto& [ek, ev] : env_kv) {
        if (_wcsicmp(ek.c_str(), wk.c_str()) == 0) {
          ev = wv;
          replaced = true;
          break;
        }
      }
      if (!replaced) env_kv.emplace_back(wk, wv);
    }
    std::wstring env_block;
    for (const auto& [k, v] : env_kv) {
      env_block += k + L"=" + v;
      env_block.push_back(L'\0');
    }
    env_block.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in_rd;
    si.hStdOutput = out_wr;
    si.hStdError = err_wr;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmd_mut(wcmd.begin(), wcmd.end());
    cmd_mut.push_back(L'\0');
    const BOOL ok = ::CreateProcessW(nullptr, cmd_mut.data(), nullptr, nullptr, TRUE,
                                     CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                                     env_block.data(), nullptr, &si, &pi);
    ::CloseHandle(in_rd);
    ::CloseHandle(out_wr);
    ::CloseHandle(err_wr);
    if (!ok) {
      stop();
      return false;
    }
    ::CloseHandle(pi.hThread);
    process = pi.hProcess;
    return true;
#else
    int p_in[2]{-1, -1}, p_out[2]{-1, -1}, p_err[2]{-1, -1};
    if (::pipe(p_in) != 0 || ::pipe(p_out) != 0 || ::pipe(p_err) != 0) {
      for (int* p : {p_in, p_out, p_err}) {
        if (p[0] >= 0) ::close(p[0]);
        if (p[1] >= 0) ::close(p[1]);
      }
      return false;
    }
    std::vector<const char*> c_argv;
    c_argv.reserve(argv.size() + 1);
    for (const std::string& a : argv) c_argv.push_back(a.c_str());
    c_argv.push_back(nullptr);

    const pid_t child = ::fork();
    if (child < 0) {
      for (int* p : {p_in, p_out, p_err}) {
        ::close(p[0]);
        ::close(p[1]);
      }
      return false;
    }
    if (child == 0) {
      if (detach_tty) ::setsid();  // 脱离控制终端确保 OpenSSH 一定走 SSH_ASKPASS
      ::dup2(p_in[0], STDIN_FILENO);
      ::dup2(p_out[1], STDOUT_FILENO);
      ::dup2(p_err[1], STDERR_FILENO);
      ::close(p_in[0]);
      ::close(p_in[1]);
      ::close(p_out[0]);
      ::close(p_out[1]);
      ::close(p_err[0]);
      ::close(p_err[1]);
      for (const auto& [k, v] : extra_env) ::setenv(k.c_str(), v.c_str(), 1);
      ::execvp(c_argv[0], const_cast<char* const*>(c_argv.data()));
      _exit(127);
    }
    ::close(p_in[0]);
    ::close(p_out[1]);
    ::close(p_err[1]);
    pid = child;
    in_wr = p_in[1];
    out_rd = p_out[0];
    err_rd = p_err[0];
    ::fcntl(in_wr, F_SETFL, ::fcntl(in_wr, F_GETFL, 0) | O_NONBLOCK);
    ::fcntl(err_rd, F_SETFL, ::fcntl(err_rd, F_GETFL, 0) | O_NONBLOCK);
    return true;
#endif
  }

  bool write_all(std::string_view data) {
#ifdef _WIN32
    if (!in_wr) return false;
    size_t off = 0;
    while (off < data.size()) {
      DWORD written = 0;
      const DWORD chunk = static_cast<DWORD>(std::min<size_t>(data.size() - off, 65536));
      if (!::WriteFile(in_wr, data.data() + off, chunk, &written, nullptr) || written == 0)
        return false;
      off += written;
    }
    return true;
#else
    if (in_wr < 0) return false;
    size_t off = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(4000);
    while (off < data.size()) {
      const ssize_t n = ::write(in_wr, data.data() + off, data.size() - off);
      if (n > 0) {
        off += static_cast<size_t>(n);
        continue;
      }
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                             deadline - std::chrono::steady_clock::now())
                             .count();
        if (rem <= 0) return false;
        pollfd p{in_wr, POLLOUT, 0};
        const int pr = ::poll(&p, 1, static_cast<int>(std::min<long long>(rem, 200)));
        if (pr < 0 && errno != EINTR) return false;
        if (pr > 0 && (p.revents & (POLLERR | POLLHUP | POLLNVAL))) return false;
        continue;
      }
      return false;
    }
    return true;
#endif
  }

  ssize_t read_stdout(char* buf, size_t cap) {
#ifdef _WIN32
    if (!out_rd) return -1;
    DWORD got = 0;
    if (!::ReadFile(out_rd, buf, static_cast<DWORD>(cap), &got, nullptr)) return 0;
    return static_cast<ssize_t>(got);
#else
    if (out_rd < 0) return -1;
    while (true) {
      const ssize_t n = ::read(out_rd, buf, cap);
      if (n < 0 && errno == EINTR) continue;
      return n;
    }
#endif
  }

  std::string drain_stderr() {
    std::string out;
#ifdef _WIN32
    if (!err_rd) return out;
    DWORD avail = 0;
    while (::PeekNamedPipe(err_rd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
      char buf[4096];
      DWORD got = 0;
      if (!::ReadFile(err_rd, buf, std::min<DWORD>(avail, sizeof(buf)), &got, nullptr) || got == 0)
        break;
      out.append(buf, got);
    }
#else
    if (err_rd < 0) return out;
    char buf[4096];
    while (true) {
      const ssize_t n = ::read(err_rd, buf, sizeof(buf));
      if (n > 0) {
        out.append(buf, static_cast<size_t>(n));
        continue;
      }
      break;
    }
#endif
    return out;
  }

  /// 只终止子进程，保留管道 fd 让读线程自然收到 EOF，避免跨线程关 fd 的竞争。
  void terminate() {
#ifdef _WIN32
    if (process) ::TerminateProcess(process, 1);
#else
    if (pid > 0) ::kill(pid, SIGTERM);
#endif
  }

  void stop() {
#ifdef _WIN32
    if (in_wr) {
      ::CloseHandle(in_wr);
      in_wr = nullptr;
    }
    if (out_rd) {
      ::CloseHandle(out_rd);
      out_rd = nullptr;
    }
    if (err_rd) {
      ::CloseHandle(err_rd);
      err_rd = nullptr;
    }
    if (process) {
      ::TerminateProcess(process, 1);
      ::WaitForSingleObject(process, 500);
      ::CloseHandle(process);
      process = nullptr;
    }
#else
    if (in_wr >= 0) {
      ::close(in_wr);
      in_wr = -1;
    }
    if (out_rd >= 0) {
      ::close(out_rd);
      out_rd = -1;
    }
    if (err_rd >= 0) {
      ::close(err_rd);
      err_rd = -1;
    }
    if (pid > 0) {
      ::kill(pid, SIGTERM);
      int st = 0;
      if (::waitpid(pid, &st, WNOHANG) == 0) {
        ::usleep(50000);
        if (::waitpid(pid, &st, WNOHANG) == 0) {
          ::kill(pid, SIGKILL);
          ::waitpid(pid, &st, 0);
        }
      }
      pid = -1;
    }
#endif
  }
};

}  // namespace

struct RemoteSession::Impl {
  struct PendingRpc {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    bool ok = false;
    core::Json meta;
    std::string raw;
  };

  struct StreamState {
    std::string rx;
    bool closed = false;
    int exit_code = 0;
  };

  class RemoteVfsImpl final : public core::Vfs {
   public:
    explicit RemoteVfsImpl(Impl& owner) : owner_(owner) {}

    bool is_remote() const override { return true; }
    std::string target_label() const override {
      std::lock_guard<std::mutex> lk(owner_.info_mu);
      return owner_.target_host.empty() ? std::string("ssh://remote")
                                        : ("ssh://" + owner_.target_host);
    }
    std::string home_dir() override {
      std::lock_guard<std::mutex> lk(owner_.info_mu);
      return owner_.home;
    }
    std::string normalize_path(const std::string& path, const std::string& base = "") override {
      std::string b = base;
      if (b.empty()) {
        std::lock_guard<std::mutex> lk(owner_.info_mu);
        b = owner_.home;
      }
      return core::posix_normalize(path, b);
    }
    std::string parent_path(const std::string& path) override { return core::posix_parent(path); }
    std::string filename(const std::string& path) override { return core::posix_filename(path); }
    std::string join_path(const std::string& a, const std::string& b) override {
      return core::posix_join(a, b);
    }
    std::string relative_path(const std::string& full, const std::string& root) override {
      return core::posix_relative(full, root);
    }
    bool same_path(const std::string& a, const std::string& b) override {
      return core::posix_normalize(a) == core::posix_normalize(b);
    }
    bool path_inside(const std::string& child, const std::string& root) override {
      return core::posix_path_inside(child, root);
    }
    std::string path_to_uri(const std::string& path) override {
      return core::posix_path_to_uri(path);
    }
    std::string uri_to_path(const std::string& uri) override {
      return core::posix_uri_to_path(uri);
    }
    core::FileStat stat(const std::string& path) override {
      core::FileStat st;
      core::Json req = core::Json::object();
      req.set("op", core::Json("stat"));
      req.set("path", core::Json(path));
      core::Json resp;
      std::string raw;
      if (!owner_.call_rpc(req, {}, resp, raw, 10000)) return st;
      auto b = [&](const char* k) {
        const core::Json* v = resp.find(k);
        return v && v->is_bool() && v->boolean();
      };
      auto u = [&](const char* k) -> uint64_t {
        const core::Json* v = resp.find(k);
        return v && v->is_number() ? static_cast<uint64_t>(v->number()) : 0;
      };
      st.exists = b("exists");
      st.is_dir = b("is_dir");
      st.is_regular = b("is_regular");
      st.size = u("size");
      if (const core::Json* v = resp.find("mtime_ns"); v && v->is_number())
        st.mtime_ns = static_cast<int64_t>(v->number());
      return st;
    }
    bool read_file(const std::string& path, std::string& out, std::string* err) override {
      core::Json req = core::Json::object();
      req.set("op", core::Json("read_file"));
      req.set("path", core::Json(path));
      core::Json resp;
      std::string raw;
      if (!owner_.call_rpc(req, {}, resp, raw, 30000)) {
        if (err) *err = "远端读取失败或连接已断开: " + path;
        return false;
      }
      const core::Json* ok = resp.find("ok");
      if (!ok || !ok->is_bool() || !ok->boolean()) {
        if (err) {
          const core::Json* e = resp.find("error");
          *err = e && e->is_string() ? e->str() : ("读不了: " + path);
        }
        return false;
      }
      out = std::move(raw);
      return true;
    }
    bool write_file_atomic(const std::string& path, std::string_view bytes,
                           std::string* err) override {
      core::Json req = core::Json::object();
      req.set("op", core::Json("write_file"));
      req.set("path", core::Json(path));
      core::Json resp;
      std::string raw;
      if (!owner_.call_rpc(req, bytes, resp, raw, 30000)) {
        if (err) *err = "远端保存失败或连接已断开: " + path;
        return false;
      }
      const core::Json* ok = resp.find("ok");
      if (!ok || !ok->is_bool() || !ok->boolean()) {
        if (err) {
          const core::Json* e = resp.find("error");
          *err = e && e->is_string() ? e->str() : ("写不了: " + path);
        }
        return false;
      }
      return true;
    }
    std::vector<core::DirEntry> list_dir(const std::string& path) override {
      std::vector<core::DirEntry> out;
      core::Json req = core::Json::object();
      req.set("op", core::Json("list_dir"));
      req.set("path", core::Json(path));
      core::Json resp;
      std::string raw;
      if (!owner_.call_rpc(req, {}, resp, raw, 15000)) return out;
      if (const core::Json* arr = resp.find("entries"); arr && arr->array_items()) {
        for (const core::Json& it : *arr->array_items()) {
          const core::Json* nm = it.find("name");
          const core::Json* dr = it.find("dir");
          if (!nm || !nm->is_string()) continue;
          out.push_back(core::DirEntry{nm->str(), dr && dr->is_bool() && dr->boolean()});
        }
      }
      return out;
    }
    bool mkdir_p(const std::string& path) override {
      core::Json req = core::Json::object();
      req.set("op", core::Json("mkdir_p"));
      req.set("path", core::Json(path));
      core::Json resp;
      std::string raw;
      if (!owner_.call_rpc(req, {}, resp, raw, 10000)) return false;
      const core::Json* ok = resp.find("ok");
      return ok && ok->is_bool() && ok->boolean();
    }
    bool remove_file(const std::string& path) override {
      core::Json req = core::Json::object();
      req.set("op", core::Json("remove_file"));
      req.set("path", core::Json(path));
      core::Json resp;
      std::string raw;
      if (!owner_.call_rpc(req, {}, resp, raw, 10000)) return false;
      const core::Json* ok = resp.find("ok");
      return ok && ok->is_bool() && ok->boolean();
    }
    bool remove_tree(const std::string& path) override {
      core::Json req = core::Json::object();
      req.set("op", core::Json("remove_tree"));
      req.set("path", core::Json(path));
      core::Json resp;
      std::string raw;
      if (!owner_.call_rpc(req, {}, resp, raw, 20000)) return false;
      const core::Json* ok = resp.find("ok");
      return ok && ok->is_bool() && ok->boolean();
    }
    bool copy_tree(const std::string& src, const std::string& dst) override {
      core::Json req = core::Json::object();
      req.set("op", core::Json("copy_tree"));
      req.set("src", core::Json(src));
      req.set("dst", core::Json(dst));
      core::Json resp;
      std::string raw;
      if (!owner_.call_rpc(req, {}, resp, raw, 30000)) return false;
      const core::Json* ok = resp.find("ok");
      return ok && ok->is_bool() && ok->boolean();
    }
    bool rename_path(const std::string& src, const std::string& dst) override {
      core::Json req = core::Json::object();
      req.set("op", core::Json("rename"));
      req.set("src", core::Json(src));
      req.set("dst", core::Json(dst));
      core::Json resp;
      std::string raw;
      if (!owner_.call_rpc(req, {}, resp, raw, 10000)) return false;
      const core::Json* ok = resp.find("ok");
      return ok && ok->is_bool() && ok->boolean();
    }

   private:
    Impl& owner_;
  };

  class RemoteShellImpl final : public IShell {
   public:
    explicit RemoteShellImpl(std::weak_ptr<Impl> owner) : owner_(std::move(owner)) {}
    ~RemoteShellImpl() override { stop(); }

    bool start(const std::string& dir) override { return start(dir, 100, 30, {}); }
    bool start(const std::string& dir, int cols, int rows) override {
      return start(dir, cols, rows, {});
    }
    bool start(const std::string& dir, int cols, int rows, const std::string& command) override {
      return open_impl(dir, cols, rows, command, {});
    }
    bool start_with_venv(const std::string& dir, int cols, int rows,
                         const std::string& venv_dir) override {
      return open_impl(dir, cols, rows, {}, venv_dir);
    }
    bool open_impl(const std::string& dir, int cols, int rows, const std::string& command,
                   const std::string& venv_dir) {
      stop();
      auto o = owner_.lock();
      if (!o || !o->alive()) return false;
      const uint32_t sid = o->alloc_stream_id();
      o->register_stream(sid);
      core::Json req = core::Json::object();
      req.set("op", core::Json("pty_open"));
      req.set("stream_id", core::Json(static_cast<double>(sid)));
      req.set("dir", core::Json(dir));
      req.set("cols", core::Json(cols));
      req.set("rows", core::Json(rows));
      if (!command.empty()) req.set("command", core::Json(command));
      if (!venv_dir.empty()) req.set("venv_dir", core::Json(venv_dir));
      core::Json resp;
      std::string raw;
      if (!o->call_rpc(req, {}, resp, raw, 10000) ||
          !(resp.find("ok") && resp.find("ok")->boolean())) {
        o->erase_stream(sid);
        return false;
      }
      sid_ = sid;
      return true;
    }
    void stop() override {
      if (sid_ == 0) return;
      if (auto o = owner_.lock()) {
        o->send_frame(sid_, core::MuxKind::StreamClose, {});
        o->erase_stream(sid_);
      }
      sid_ = 0;
    }
    bool running() const override {
      if (sid_ == 0) return false;
      auto o = owner_.lock();
      if (!o || !o->alive()) return false;
      return o->stream_running_or_pending(sid_);
    }
    int fd() const override { return -1; }
    bool has_output() const override {
      if (sid_ == 0) return false;
      auto o = owner_.lock();
      return o && o->stream_has_output(sid_);
    }
    std::string read(int max) override {
      if (sid_ == 0) return {};
      auto o = owner_.lock();
      return o ? o->stream_read(sid_, max) : std::string{};
    }
    void write(std::string_view s) override {
      if (sid_ == 0 || s.empty()) return;
      if (auto o = owner_.lock()) o->send_frame(sid_, core::MuxKind::StreamData, s);
    }
    void resize(int cols, int rows) override {
      if (sid_ == 0) return;
      if (auto o = owner_.lock())
        o->send_frame(sid_, core::MuxKind::StreamResize, core::encode_resize_payload(cols, rows));
    }

   private:
    std::weak_ptr<Impl> owner_;
    uint32_t sid_ = 0;
  };

  class RemoteProcessHostImpl final : public ui::ProcessHost {
   public:
    explicit RemoteProcessHostImpl(std::weak_ptr<Impl> owner) : owner_(std::move(owner)) {}
    ~RemoteProcessHostImpl() override { kill(); }

    void start(const std::string& command) override {
      kill();
      auto o = owner_.lock();
      if (!o || !o->alive()) return;
      const uint32_t sid = o->alloc_stream_id();
      o->register_stream(sid);
      core::Json req = core::Json::object();
      req.set("op", core::Json("proc_open"));
      req.set("stream_id", core::Json(static_cast<double>(sid)));
      req.set("command", core::Json(command));
      core::Json resp;
      std::string raw;
      if (!o->call_rpc(req, {}, resp, raw, 10000) ||
          !(resp.find("ok") && resp.find("ok")->boolean())) {
        o->erase_stream(sid);
        finished_ = true;
        exit_code_ = -1;
        return;
      }
      sid_ = sid;
      finished_ = false;
      exit_code_ = 0;
    }
    int poll() override {
      if (sid_ == 0) return finished_ ? exit_code_ : -1;
      auto o = owner_.lock();
      if (!o || !o->alive()) {
        finished_ = true;
        exit_code_ = -1;
        return exit_code_;
      }
      int code = 0;
      if (o->stream_is_closed(sid_, code)) {
        finished_ = true;
        exit_code_ = code;
        return exit_code_;
      }
      return -1;
    }
    std::string take_output() override {
      if (sid_ == 0) return {};
      auto o = owner_.lock();
      return o ? o->stream_read(sid_, 262144) : std::string{};
    }
    void write(std::string_view input) override {
      if (sid_ == 0 || input.empty()) return;
      if (auto o = owner_.lock()) o->send_frame(sid_, core::MuxKind::StreamData, input);
    }
    int fd() const override { return -1; }
    void kill() override {
      if (sid_ == 0) return;
      if (auto o = owner_.lock()) {
        o->send_frame(sid_, core::MuxKind::StreamClose, {});
        o->erase_stream(sid_);
      }
      sid_ = 0;
    }
    bool running() const override {
      if (sid_ == 0 || finished_) return false;
      auto o = owner_.lock();
      if (!o || !o->alive()) return false;
      int ignored = 0;
      return !o->stream_is_closed(sid_, ignored);
    }

   private:
    std::weak_ptr<Impl> owner_;
    uint32_t sid_ = 0;
    bool finished_ = false;
    int exit_code_ = 0;
  };

  class RemoteLspTransportImpl final : public core::LspTransport {
   public:
    RemoteLspTransportImpl(std::weak_ptr<Impl> owner, bool is_dap)
        : owner_(std::move(owner)), is_dap_(is_dap) {}
    ~RemoteLspTransportImpl() override { stop(); }

    bool start(const std::string& command, const std::string& cwd) override {
      stop();
      auto o = owner_.lock();
      if (!o || !o->alive()) return false;
      const uint32_t sid = o->alloc_stream_id();
      o->register_stream(sid);
      core::Json req = core::Json::object();
      req.set("op", core::Json(is_dap_ ? "dap_open" : "lsp_open"));
      req.set("stream_id", core::Json(static_cast<double>(sid)));
      req.set("command", core::Json(command));
      req.set("cwd", core::Json(cwd));
      core::Json resp;
      std::string raw;
      if (!o->call_rpc(req, {}, resp, raw, 10000) ||
          !(resp.find("ok") && resp.find("ok")->boolean())) {
        o->erase_stream(sid);
        return false;
      }
      sid_ = sid;
      is_proc_ = true;
      return true;
    }
    bool connect(const std::string& host, int port) override {
      stop();
      auto o = owner_.lock();
      if (!o || !o->alive()) return false;
      const uint32_t sid = o->alloc_stream_id();
      o->register_stream(sid);
      core::Json req = core::Json::object();
      req.set("op", core::Json("dap_tcp_open"));
      req.set("stream_id", core::Json(static_cast<double>(sid)));
      req.set("host", core::Json(host));
      req.set("port", core::Json(port));
      core::Json resp;
      std::string raw;
      if (!o->call_rpc(req, {}, resp, raw, 10000) ||
          !(resp.find("ok") && resp.find("ok")->boolean())) {
        o->erase_stream(sid);
        return false;
      }
      sid_ = sid;
      is_proc_ = false;
      return true;
    }
    void write(std::string_view data) override {
      if (sid_ == 0 || data.empty()) return;
      if (auto o = owner_.lock()) o->send_frame(sid_, core::MuxKind::StreamData, data);
    }
    std::string read_available() override {
      if (sid_ == 0) return {};
      auto o = owner_.lock();
      return o ? o->stream_read(sid_, 524288) : std::string{};
    }
    int fd() const override { return -1; }
    bool is_process() const override { return is_proc_; }
    bool alive() const override {
      if (sid_ == 0) return false;
      auto o = owner_.lock();
      if (!o || !o->alive()) return false;
      return o->stream_running_or_pending(sid_);
    }
    void stop() override {
      if (sid_ == 0) return;
      if (auto o = owner_.lock()) {
        o->send_frame(sid_, core::MuxKind::StreamClose, {});
        o->erase_stream(sid_);
      }
      sid_ = 0;
    }

   private:
    std::weak_ptr<Impl> owner_;
    bool is_dap_ = false;
    bool is_proc_ = true;
    uint32_t sid_ = 0;
  };

  Impl() : vfs(*this) {
#ifndef _WIN32
    if (::pipe(wake_pipe) == 0) {
      ::fcntl(wake_pipe[0], F_SETFL, ::fcntl(wake_pipe[0], F_GETFL, 0) | O_NONBLOCK);
      ::fcntl(wake_pipe[1], F_SETFL, ::fcntl(wake_pipe[1], F_GETFL, 0) | O_NONBLOCK);
    }
#endif
  }

  ~Impl() {
    shutdown();
#ifndef _WIN32
    if (wake_pipe[0] >= 0) ::close(wake_pipe[0]);
    if (wake_pipe[1] >= 0) ::close(wake_pipe[1]);
    wake_pipe[0] = wake_pipe[1] = -1;
#endif
  }

  void wake() {
#ifndef _WIN32
    if (wake_pipe[1] >= 0) {
      const char b = 1;
      const ssize_t ignored = ::write(wake_pipe[1], &b, 1);
      (void)ignored;
    }
#endif
    std::function<void()> cb;
    {
      std::lock_guard<std::mutex> lk(cb_mu);
      cb = on_wake;
    }
    if (cb) cb();
  }

  void drain_wake() {
#ifndef _WIN32
    if (wake_pipe[0] >= 0) {
      char buf[64];
      while (::read(wake_pipe[0], buf, sizeof(buf)) > 0) {
      }
    }
#endif
  }

  bool alive() const {
    const RemoteConnState st = state.load(std::memory_order_acquire);
    return st == RemoteConnState::Ready;
  }

  uint32_t alloc_stream_id() { return next_stream_id.fetch_add(1, std::memory_order_relaxed); }

  void register_stream(uint32_t sid) {
    std::lock_guard<std::mutex> lk(streams_mu);
    streams[sid] = StreamState{};
  }

  void erase_stream(uint32_t sid) {
    std::lock_guard<std::mutex> lk(streams_mu);
    streams.erase(sid);
  }

  bool stream_has_output(uint32_t sid) {
    std::lock_guard<std::mutex> lk(streams_mu);
    auto it = streams.find(sid);
    return it != streams.end() && !it->second.rx.empty();
  }

  bool stream_running_or_pending(uint32_t sid) {
    std::lock_guard<std::mutex> lk(streams_mu);
    auto it = streams.find(sid);
    if (it == streams.end()) return false;
    return !it->second.closed || !it->second.rx.empty();
  }

  bool stream_is_closed(uint32_t sid, int& code) {
    std::lock_guard<std::mutex> lk(streams_mu);
    auto it = streams.find(sid);
    if (it == streams.end()) {
      code = 0;
      return true;
    }
    if (!it->second.closed) return false;
    code = it->second.exit_code;
    return true;
  }

  std::string stream_read(uint32_t sid, int max_bytes) {
    std::lock_guard<std::mutex> lk(streams_mu);
    auto it = streams.find(sid);
    if (it == streams.end() || it->second.rx.empty()) return {};
    const size_t take = std::min(it->second.rx.size(), static_cast<size_t>(std::max(1, max_bytes)));
    std::string out = it->second.rx.substr(0, take);
    it->second.rx.erase(0, take);
    return out;
  }

  bool send_frame(uint32_t sid, core::MuxKind kind, std::string_view payload) {
    const std::string wire = core::encode_mux_frame(sid, kind, payload);
    std::lock_guard<std::mutex> lk(write_mu);
    return child.write_all(wire);
  }

  bool call_rpc(const core::Json& req, std::string_view raw_in, core::Json& resp_out,
                std::string& raw_out, int timeout_ms) {
    const RemoteConnState cur = state.load(std::memory_order_acquire);
    if (cur != RemoteConnState::Ready && cur != RemoteConnState::Connecting) return false;
    const uint32_t req_id = next_req_id.fetch_add(1, std::memory_order_relaxed);
    auto pending = std::make_shared<PendingRpc>();
    {
      std::lock_guard<std::mutex> lk(rpc_mu);
      pending_rpcs[req_id] = pending;
    }
    if (!send_frame(req_id, core::MuxKind::RpcReq, core::encode_rpc_payload(req.dump(), raw_in))) {
      std::lock_guard<std::mutex> lk(rpc_mu);
      pending_rpcs.erase(req_id);
      return false;
    }
    std::unique_lock<std::mutex> ulk(pending->mu);
    if (timeout_ms > 0) {
      pending->cv.wait_for(ulk, std::chrono::milliseconds(timeout_ms),
                           [&] { return pending->done; });
    } else {
      pending->cv.wait(ulk, [&] { return pending->done; });
    }
    if (!pending->done || !pending->ok) {
      std::lock_guard<std::mutex> lk(rpc_mu);
      pending_rpcs.erase(req_id);
      return false;
    }
    resp_out = std::move(pending->meta);
    raw_out = std::move(pending->raw);
    return true;
  }

  void fail_all_pending() {
    std::unordered_map<uint32_t, std::shared_ptr<PendingRpc>> copy;
    {
      std::lock_guard<std::mutex> lk(rpc_mu);
      copy.swap(pending_rpcs);
    }
    for (auto& [id, p] : copy) {
      std::lock_guard<std::mutex> plk(p->mu);
      p->done = true;
      p->ok = false;
      p->cv.notify_all();
    }
    {
      std::lock_guard<std::mutex> lk(streams_mu);
      for (auto& [id, st] : streams) {
        st.closed = true;
        st.exit_code = -1;
      }
    }
  }

  static long long now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  }

  /// 更新当前连接阶段文案并可选设置看门狗超时，随后唤醒 UI。
  void set_progress(const std::string& text, int timeout_sec = 0) {
    {
      std::lock_guard<std::mutex> lk(info_mu);
      progress_text = text;
      stage_timeout_sec = timeout_sec;
      stage_deadline_ms = timeout_sec > 0 ? now_ms() + timeout_sec * 1000LL : 0;
    }
    wake();
  }

  void fail_with(const std::string& msg) {
    std::string err_tail;
    {
      std::lock_guard<std::mutex> lk(err_mu);
      err_tail = child.drain_stderr();
    }
    std::string summary;
    std::string fallback;
    size_t pos = 0;
    while (pos < err_tail.size()) {
      const size_t eol = err_tail.find_first_of("\r\n", pos);
      std::string line =
          err_tail.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
      pos = (eol == std::string::npos) ? err_tail.size() : eol + 1;
      // 剥离 OpenSSH 主机指纹变更告警框的 @ 装饰边框，避免提示框满屏显示 @@@。
      auto is_border = [](char c) { return c == '@' || c == ' ' || c == '\t' || c == '*'; };
      while (!line.empty() && is_border(line.front())) line.erase(line.begin());
      while (!line.empty() && is_border(line.back())) line.pop_back();
      if (line.empty()) continue;
      if (fallback.empty()) fallback = line;
      if (line.find("WARNING:") != std::string::npos ||
          line.find("Host key") != std::string::npos ||
          line.find("Permission denied") != std::string::npos ||
          line.find("Could not resolve") != std::string::npos ||
          line.find("Connection") != std::string::npos ||
          line.find("timed out") != std::string::npos ||
          line.find("fatal:") != std::string::npos ||
          line.find("error:") != std::string::npos) {
        summary = line;
        break;
      }
    }
    if (summary.empty()) summary = fallback;
    std::string full = msg;
    if (!summary.empty()) full += "（" + summary + "）";
    {
      std::lock_guard<std::mutex> lk(info_mu);
      const RemoteConnState prev = state.load(std::memory_order_acquire);
      // 并发路径（读线程/看门狗/握手线程）可能重复报错，保留第一条真实原因。
      if ((prev == RemoteConnState::Failed || prev == RemoteConnState::Disconnected) &&
          !last_error.empty())
        return;
      last_error = full;
      progress_text.clear();
      stage_deadline_ms = 0;
      stage_timeout_sec = 0;
      state.store(prev == RemoteConnState::Ready ? RemoteConnState::Disconnected
                                                 : RemoteConnState::Failed,
                  std::memory_order_release);
    }
    fail_all_pending();
    wake();
  }

  void watchdog_loop() {
    while (!stop_flag.load(std::memory_order_acquire)) {
      for (int i = 0; i < 10; ++i) {
        if (stop_flag.load(std::memory_order_acquire)) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      if (state.load(std::memory_order_acquire) != RemoteConnState::Connecting) continue;
      std::string stage;
      int timeout_sec = 0;
      {
        std::lock_guard<std::mutex> lk(info_mu);
        if (stage_deadline_ms <= 0 || now_ms() <= stage_deadline_ms) continue;
        if (askpass.pending()) continue;  // 用户正在输入口令/确认主机指纹，不计超时
        stage = progress_text;
        timeout_sec = stage_timeout_sec;
      }
      fail_with("连接超时：" + stage + " 超过 " + std::to_string(timeout_sec) +
                " 秒无响应（请检查网络、认证或远端环境）");
      child.terminate();
      return;
    }
  }

  void shutdown() {
    stop_flag.store(true, std::memory_order_release);
    if (watchdog_thread.joinable()) watchdog_thread.join();
    askpass.stop();
    {
      std::lock_guard<std::mutex> lk(fwd_mu);
      for (auto& f : forwards) f.proc.stop();
      forwards.clear();
    }
    child.stop();
    fail_all_pending();
    if (reader_thread.joinable()) reader_thread.join();
    {
      std::lock_guard<std::mutex> lk(info_mu);
      progress_text.clear();
      stage_deadline_ms = 0;
      stage_timeout_sec = 0;
    }
    {
      std::lock_guard<std::mutex> lk(cb_mu);
      on_wake = nullptr;
    }
  }

  void reader_loop(bool expect_bootstrap, std::string self_exe) {
    core::MuxDecoder decoder;
    std::string line_buf;
    bool mux_started = !expect_bootstrap;
    bool hello_sent = false;
    bool need_uploaded = false;

    auto start_mux_handshake = [&]() {
      mux_started = true;
      hello_sent = true;
      set_progress("远端 agent 已就绪，握手中…", 20);
      // 立即异步发送 hello 获取远端 home/arch，不阻塞 reader_thread 读取响应
      std::thread([this]() {
        core::Json req = core::Json::object();
        req.set("op", core::Json("hello"));
        core::Json resp;
        std::string raw;
        if (!call_rpc(req, {}, resp, raw, 10000) ||
            !(resp.find("ok") && resp.find("ok")->boolean())) {
          if (state.load(std::memory_order_acquire) == RemoteConnState::Connecting)
            fail_with("远端 quanta-agent 握手超时");
          return;
        }
        {
          std::lock_guard<std::mutex> lk(info_mu);
          if (const core::Json* h = resp.find("home"); h && h->is_string()) home = h->str();
          if (const core::Json* a = resp.find("arch"); a && a->is_string()) arch = a->str();
          progress_text = "已连接";
          stage_deadline_ms = 0;
          stage_timeout_sec = 0;
          state.store(RemoteConnState::Ready, std::memory_order_release);
        }
        wake();
      }).detach();
    };

    if (mux_started) start_mux_handshake();

    char buf[65536];
    while (!stop_flag.load(std::memory_order_acquire)) {
      const ssize_t n = child.read_stdout(buf, sizeof(buf));
      if (n <= 0) {
        if (!stop_flag.load(std::memory_order_acquire))
          fail_with(mux_started ? "SSH 连接已断开" : "SSH 连接失败");
        return;
      }
      std::string_view chunk(buf, static_cast<size_t>(n));
      if (!mux_started) {
        line_buf.append(chunk.data(), chunk.size());
        while (!mux_started) {
          const size_t nl = line_buf.find('\n');
          if (nl == std::string::npos) break;
          std::string line = line_buf.substr(0, nl);
          line_buf.erase(0, nl + 1);
          if (!line.empty() && line.back() == '\r') line.pop_back();
          if (line == "__Q_READY__") {
            const std::string leftover = std::move(line_buf);
            line_buf.clear();
            start_mux_handshake();
            if (!leftover.empty()) {
              decoder.feed(leftover, [this](const core::MuxFrame& f) { dispatch_frame(f); });
            }
            break;
          }
          if (line.rfind("__Q_NEED__ ", 0) == 0 && !need_uploaded) {
            need_uploaded = true;
            std::istringstream iss(line);
            std::string tag, r_os, r_arch;
            iss >> tag >> r_os >> r_arch;
            if (r_os != "Linux") {
              fail_with("当前仅支持 Linux 远端主机（检测到: " + r_os + "）");
              return;
            }
            const std::string agent_path = find_agent_binary(self_exe, r_arch);
            if (agent_path.empty()) {
              fail_with("未找到对应架构的 quanta-agent-linux-" + r_arch +
                        "，请先构建或放到 ~/.cache/quanta/agents/");
              return;
            }
            std::ifstream in(core::io_path(agent_path), std::ios::binary);
            if (!in) {
              fail_with("打不开本地 agent 文件: " + agent_path);
              return;
            }
            std::ostringstream ss;
            ss << in.rdbuf();
            const std::string agent_bytes = ss.str();
            set_progress("上传 quanta-agent（" +
                             std::to_string((agent_bytes.size() + 1023) / 1024) + " KB）…",
                         60);
            const std::string payload = base64_encode_lines(agent_bytes) + "__Q_EOF__\n";
            if (!child.write_all(payload)) {
              fail_with("向远端传输 quanta-agent 失败");
              return;
            }
            set_progress("等待远端启动 quanta-agent…", 30);
          }
        }
        continue;
      }

      if (!decoder.feed(chunk, [this](const core::MuxFrame& f) { dispatch_frame(f); })) {
        fail_with("远端帧协议校验失败，连接已断开");
        return;
      }
      (void)hello_sent;
    }
  }

  void dispatch_frame(const core::MuxFrame& f) {
    switch (f.kind) {
      case core::MuxKind::RpcResp: {
        std::string_view meta_sv;
        std::string_view raw_sv;
        const bool decoded = core::decode_rpc_payload(f.payload, meta_sv, raw_sv);
        std::shared_ptr<PendingRpc> p;
        {
          std::lock_guard<std::mutex> lk(rpc_mu);
          auto it = pending_rpcs.find(f.stream_id);
          if (it != pending_rpcs.end()) {
            p = it->second;
            pending_rpcs.erase(it);
          }
        }
        if (p) {
          std::lock_guard<std::mutex> plk(p->mu);
          if (decoded) {
            std::string jerr;
            p->meta = core::Json::parse(std::string(meta_sv), &jerr);
            p->ok = jerr.empty() && p->meta.is_object();
            p->raw.assign(raw_sv.data(), raw_sv.size());
          } else {
            p->ok = false;
          }
          p->done = true;
          p->cv.notify_all();
        }
        break;
      }
      case core::MuxKind::Event: {
        std::string_view meta_sv;
        std::string_view raw_sv;
        if (!core::decode_rpc_payload(f.payload, meta_sv, raw_sv)) break;
        std::string jerr;
        const core::Json ev = core::Json::parse(std::string(meta_sv), &jerr);
        if (jerr.empty() && ev.is_object()) {
          const core::Json* name = ev.find("event");
          if (name && name->is_string() && name->str() == "fs_changed") {
            fs_dirty.store(true, std::memory_order_release);
            wake();
          }
        }
        break;
      }
      case core::MuxKind::StreamData: {
        {
          std::lock_guard<std::mutex> lk(streams_mu);
          auto it = streams.find(f.stream_id);
          if (it != streams.end()) it->second.rx.append(f.payload.data(), f.payload.size());
        }
        wake();
        break;
      }
      case core::MuxKind::StreamClose: {
        {
          std::lock_guard<std::mutex> lk(streams_mu);
          auto it = streams.find(f.stream_id);
          if (it != streams.end()) {
            it->second.closed = true;
            it->second.exit_code =
                f.payload.size() >= 4 ? static_cast<int>(core::read_u32_le(f.payload.data())) : 0;
          }
        }
        wake();
        break;
      }
      default:
        break;
    }
  }

  struct ForwardEntry {
    int remote_port = 0;
    int local_port = 0;
    ChildProc proc;
  };

  RemoteVfsImpl vfs;
  SshAskpassServer askpass;
  ChildProc child;
  std::atomic<RemoteConnState> state{RemoteConnState::Idle};
  std::atomic<bool> stop_flag{false};
  std::atomic<bool> fs_dirty{false};
  std::atomic<uint32_t> next_req_id{1};
  std::atomic<uint32_t> next_stream_id{1};
#ifndef _WIN32
  int wake_pipe[2]{-1, -1};
#endif

  std::mutex info_mu;
  std::mutex err_mu;
  std::string target_host;
  std::string home;
  std::string arch;
  std::string last_error;
  std::string progress_text;
  long long stage_deadline_ms = 0;  // steady_clock 毫秒；0 表示当前阶段不设超时
  int stage_timeout_sec = 0;
  std::mutex tool_mu;
  std::unordered_map<std::string, bool> tool_cache;

  std::mutex cb_mu;
  std::function<void()> on_wake;

  std::mutex write_mu;
  std::mutex rpc_mu;
  std::unordered_map<uint32_t, std::shared_ptr<PendingRpc>> pending_rpcs;
  std::mutex streams_mu;
  std::unordered_map<uint32_t, StreamState> streams;

  mutable std::mutex fwd_mu;
  std::vector<ForwardEntry> forwards;

  std::thread reader_thread;
  std::thread watchdog_thread;
};

std::shared_ptr<RemoteSession> RemoteSession::create() {
  return std::shared_ptr<RemoteSession>(new RemoteSession());
}

RemoteSession::RemoteSession() : impl_(std::make_shared<Impl>()) {}
RemoteSession::~RemoteSession() { disconnect(); }

bool RemoteSession::start_connect(const std::string& target_host, const std::string& self_exe_path,
                                  std::function<void()> on_wake) {
  disconnect();
  std::string parsed_host;
  std::vector<std::string> extra_ssh_args;
  std::string parse_err;
  if (!parse_ssh_connect_target(target_host, parsed_host, extra_ssh_args, parse_err)) {
    std::lock_guard<std::mutex> lk(impl_->info_mu);
    impl_->last_error = parse_err;
    impl_->state.store(RemoteConnState::Failed, std::memory_order_release);
    return false;
  }

  Impl& d = *impl_;
  d.stop_flag.store(false, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lk(d.info_mu);
    d.target_host = parsed_host;
    d.home.clear();
    d.arch.clear();
    d.last_error.clear();
    d.progress_text = "启动 OpenSSH…";
    d.stage_deadline_ms = 0;
    d.stage_timeout_sec = 0;
  }
  {
    std::lock_guard<std::mutex> lk(d.cb_mu);
    d.on_wake = std::move(on_wake);
  }
  const std::weak_ptr<Impl> weak_impl = impl_;
  if (!d.askpass.start(self_exe_path, [weak_impl]() {
        if (auto p = weak_impl.lock()) p->wake();
      })) {
    std::lock_guard<std::mutex> lk(d.info_mu);
    d.last_error = "无法启动 SSH_ASKPASS IPC 服务";
    d.state.store(RemoteConnState::Failed, std::memory_order_release);
    return false;
  }

  std::vector<std::string> argv = {
      "ssh", "-T",
      "-o", "BatchMode=no",
      "-o", "ServerAliveInterval=5",
      "-o", "ServerAliveCountMax=2",
      "-o", "ConnectTimeout=15",
  };
  for (const std::string& ea : extra_ssh_args) argv.push_back(ea);
  if (const char* ssh_cfg = std::getenv("QUANTA_SSH_CONFIG"); ssh_cfg && *ssh_cfg) {
    argv.emplace_back("-F");
    argv.emplace_back(ssh_cfg);
  }
  argv.emplace_back("--");
  argv.emplace_back(parsed_host);
  argv.emplace_back(build_bootstrap_sh(core::app_version()));
  std::vector<std::pair<std::string, std::string>> env = {
      {"SSH_ASKPASS", d.askpass.helper_command()},
      {"SSH_ASKPASS_REQUIRE", "force"},
      {"QUANTA_ASKPASS_IPC", d.askpass.ipc_env()},
  };
#ifndef _WIN32
  if (!std::getenv("DISPLAY")) env.emplace_back("DISPLAY", "quanta:0");
#endif
  d.state.store(RemoteConnState::Connecting, std::memory_order_release);
  if (!d.child.start(argv, env, true)) {
    d.askpass.stop();
    std::lock_guard<std::mutex> lk(d.info_mu);
    d.last_error = "无法启动 OpenSSH (ssh)，请确认已安装 OpenSSH 客户端";
    d.progress_text.clear();
    d.stage_deadline_ms = 0;
    d.state.store(RemoteConnState::Failed, std::memory_order_release);
    return false;
  }
  d.set_progress("等待 SSH 认证/远端响应…");
  d.watchdog_thread = std::thread([impl = impl_]() { impl->watchdog_loop(); });
  d.reader_thread = std::thread([impl = impl_, self_exe_path]() {
    impl->reader_loop(true, self_exe_path);
  });
  return true;
}

bool RemoteSession::start_command(const std::vector<std::string>& argv,
                                  const std::string& display_host,
                                  std::function<void()> on_wake) {
  disconnect();
  Impl& d = *impl_;
  d.stop_flag.store(false, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lk(d.info_mu);
    d.target_host = display_host;
    d.home.clear();
    d.arch.clear();
    d.last_error.clear();
    d.progress_text = "启动本地 agent…";
    d.stage_deadline_ms = 0;
    d.stage_timeout_sec = 0;
  }
  {
    std::lock_guard<std::mutex> lk(d.cb_mu);
    d.on_wake = std::move(on_wake);
  }
  d.state.store(RemoteConnState::Connecting, std::memory_order_release);
  if (!d.child.start(argv, {}, false)) {
    std::lock_guard<std::mutex> lk(d.info_mu);
    d.last_error = "无法启动远端测试代理进程";
    d.state.store(RemoteConnState::Failed, std::memory_order_release);
    return false;
  }
  d.reader_thread = std::thread([impl = impl_]() { impl->reader_loop(false, {}); });
  return true;
}

void RemoteSession::clear_wake_callback() {
  std::lock_guard<std::mutex> lk(impl_->cb_mu);
  impl_->on_wake = nullptr;
}

void RemoteSession::disconnect() {
  impl_->shutdown();
  impl_->state.store(RemoteConnState::Idle, std::memory_order_release);
}

RemoteConnState RemoteSession::state() const {
  return impl_->state.load(std::memory_order_acquire);
}

std::string RemoteSession::target_host() const {
  std::lock_guard<std::mutex> lk(impl_->info_mu);
  return impl_->target_host;
}

std::string RemoteSession::home_dir() const {
  std::lock_guard<std::mutex> lk(impl_->info_mu);
  return impl_->home;
}

std::string RemoteSession::remote_arch() const {
  std::lock_guard<std::mutex> lk(impl_->info_mu);
  return impl_->arch;
}

std::string RemoteSession::last_error() const {
  std::lock_guard<std::mutex> lk(impl_->info_mu);
  return impl_->last_error;
}

std::string RemoteSession::progress() const {
  std::lock_guard<std::mutex> lk(impl_->info_mu);
  return impl_->progress_text;
}

SshAskpassServer& RemoteSession::askpass() { return impl_->askpass; }

int RemoteSession::wake_fd() const {
#ifndef _WIN32
  return impl_->wake_pipe[0];
#else
  return -1;
#endif
}

void RemoteSession::drain_wake() { impl_->drain_wake(); }

bool RemoteSession::take_fs_dirty() {
  return impl_->fs_dirty.exchange(false, std::memory_order_acq_rel);
}

core::Vfs& RemoteSession::vfs() { return impl_->vfs; }

std::unique_ptr<IShell> RemoteSession::create_shell() {
  return std::make_unique<Impl::RemoteShellImpl>(impl_);
}

std::unique_ptr<ui::ProcessHost> RemoteSession::create_process_host() {
  return std::make_unique<Impl::RemoteProcessHostImpl>(impl_);
}

std::unique_ptr<core::LspTransport> RemoteSession::create_lsp_transport(bool is_dap) {
  return std::make_unique<Impl::RemoteLspTransportImpl>(impl_, is_dap);
}

std::string RemoteSession::exec(const std::string& cmd, int* exit_code, int timeout_ms) {
  core::Json req = core::Json::object();
  req.set("op", core::Json("exec"));
  req.set("cmd", core::Json(cmd));
  core::Json resp;
  std::string raw;
  // 绝不能无限等待：SSH 链路瞬断或远端命令挂死时必须在超时后释放调用线程。
  if (!impl_->call_rpc(req, {}, resp, raw, timeout_ms > 0 ? timeout_ms : 15000)) {
    if (exit_code) *exit_code = -1;
    return {};
  }
  if (exit_code) {
    const core::Json* c = resp.find("code");
    *exit_code = c && c->is_number() ? static_cast<int>(c->number()) : 0;
  }
  return raw;
}

bool RemoteSession::probe_disk(const std::vector<std::string>& dirs,
                               const std::vector<std::string>& files,
                               std::map<std::string, std::vector<core::DirEntry>>& dirs_out,
                               std::map<std::string, core::FileStat>& files_out) {
  dirs_out.clear();
  files_out.clear();
  if (dirs.empty() && files.empty()) return true;
  core::Json req = core::Json::object();
  req.set("op", core::Json("disk_probe"));
  core::Json da = core::Json::array();
  for (const std::string& d : dirs) da.push(core::Json(d));
  req.set("dirs", std::move(da));
  core::Json fa = core::Json::array();
  for (const std::string& f : files) fa.push(core::Json(f));
  req.set("files", std::move(fa));
  core::Json resp;
  std::string raw;
  if (!impl_->call_rpc(req, {}, resp, raw, 8000)) return false;
  if (const core::Json* dobj = resp.find("dirs"); dobj && dobj->object_items()) {
    for (const auto& [path, arr] : *dobj->object_items()) {
      std::vector<core::DirEntry> list;
      if (arr.array_items()) {
        list.reserve(arr.array_items()->size());
        for (const core::Json& it : *arr.array_items()) {
          const core::Json* nm = it.find("name");
          if (!nm || !nm->is_string() || nm->str().empty()) continue;
          const core::Json* isd = it.find("dir");
          list.push_back(core::DirEntry{nm->str(), isd && isd->is_bool() && isd->boolean()});
        }
      }
      dirs_out[path] = std::move(list);
    }
  }
  if (const core::Json* fobj = resp.find("files"); fobj && fobj->object_items()) {
    for (const auto& [path, it] : *fobj->object_items()) {
      core::FileStat st;
      if (const core::Json* v = it.find("exists"); v && v->is_bool()) st.exists = v->boolean();
      if (const core::Json* v = it.find("is_dir"); v && v->is_bool()) st.is_dir = v->boolean();
      if (const core::Json* v = it.find("is_regular"); v && v->is_bool())
        st.is_regular = v->boolean();
      if (const core::Json* v = it.find("size"); v && v->is_number())
        st.size = static_cast<uint64_t>(v->number());
      if (const core::Json* v = it.find("mtime_ns"); v && v->is_number())
        st.mtime_ns = static_cast<int64_t>(v->number());
      files_out[path] = st;
    }
  }
  return true;
}

bool RemoteSession::tool_available(const std::string& name, bool exists_only) {
  if (!impl_->alive()) return false;
  const std::string cache_key = (exists_only ? "exists:" : "ver:") + name;
  {
    std::lock_guard<std::mutex> lk(impl_->tool_mu);
    auto it = impl_->tool_cache.find(cache_key);
    if (it != impl_->tool_cache.end()) return it->second;
  }
  core::Json req = core::Json::object();
  req.set("op", core::Json("tool_check"));
  req.set("name", core::Json(name));
  if (exists_only) req.set("mode", core::Json("exists"));
  core::Json resp;
  std::string raw;
  if (!impl_->call_rpc(req, {}, resp, raw, 5000)) return false;
  const core::Json* a = resp.find("available");
  const bool ok = a && a->is_bool() && a->boolean();
  std::lock_guard<std::mutex> lk(impl_->tool_mu);
  impl_->tool_cache[cache_key] = ok;
  return ok;
}

std::vector<core::PortInfo> RemoteSession::list_ports() {
  std::vector<core::PortInfo> out;
  core::Json req = core::Json::object();
  req.set("op", core::Json("ports"));
  core::Json resp;
  std::string raw;
  if (!impl_->call_rpc(req, {}, resp, raw, 5000)) return out;
  if (const core::Json* arr = resp.find("ports"); arr && arr->array_items()) {
    for (const core::Json& it : *arr->array_items()) {
      core::PortInfo p;
      if (const core::Json* v = it.find("port"); v && v->is_number())
        p.port = static_cast<int>(v->number());
      if (const core::Json* v = it.find("pid"); v && v->is_number())
        p.pid = static_cast<int>(v->number());
      if (const core::Json* v = it.find("process"); v && v->is_string()) p.process = v->str();
      if (const core::Json* v = it.find("address"); v && v->is_string()) p.address = v->str();
      if (p.port > 0) out.push_back(std::move(p));
    }
  }
  return out;
}

core::SearchResult RemoteSession::search(const std::vector<std::string>& roots,
                                         const std::string& query, size_t max_results,
                                         const std::vector<std::string>& excludes,
                                         const std::vector<std::string>& includes,
                                         const core::SearchOptions& opt) {
  core::SearchResult sr;
  core::Json req = core::Json::object();
  req.set("op", core::Json("search"));
  req.set("query", core::Json(query));
  req.set("max_results", core::Json(static_cast<double>(max_results)));
  req.set("case_sensitive", core::Json(opt.case_sensitive));
  req.set("whole_word", core::Json(opt.whole_word));
  req.set("regex", core::Json(opt.regex));
  req.set("preserve_case", core::Json(opt.preserve_case));
  auto to_arr = [](const std::vector<std::string>& vs) {
    core::Json a = core::Json::array();
    for (const std::string& s : vs) a.push(core::Json(s));
    return a;
  };
  req.set("roots", to_arr(roots));
  req.set("excludes", to_arr(excludes));
  req.set("includes", to_arr(includes));
  core::Json resp;
  std::string raw;
  if (!impl_->call_rpc(req, {}, resp, raw, 30000)) {
    sr.error = "远端搜索超时或连接已断开";
    return sr;
  }
  if (const core::Json* v = resp.find("truncated"); v && v->is_bool()) sr.truncated = v->boolean();
  if (const core::Json* v = resp.find("error"); v && v->is_string()) sr.error = v->str();
  if (const core::Json* hits = resp.find("hits"); hits && hits->array_items()) {
    for (const core::Json& it : *hits->array_items()) {
      core::SearchHit h;
      auto str = [&](const char* k) {
        const core::Json* v = it.find(k);
        return v && v->is_string() ? v->str() : std::string();
      };
      auto num = [&](const char* k, int def = 0) {
        const core::Json* v = it.find(k);
        return v && v->is_number() ? static_cast<int>(v->number()) : def;
      };
      h.path = str("path");
      h.rel = str("rel");
      h.line = num("line");
      h.col = num("col");
      h.text = str("text");
      h.length = static_cast<size_t>(std::max(0, num("length")));
      if (const core::Json* v = it.find("preview_col"); v && v->is_number())
        h.preview_col = static_cast<size_t>(v->number());
      h.matched = str("matched");
      if (const core::Json* gs = it.find("groups"); gs && gs->array_items()) {
        for (const core::Json& g : *gs->array_items())
          if (g.is_string()) h.groups.push_back(g.str());
      }
      sr.hits.push_back(std::move(h));
    }
  }
  return sr;
}

bool RemoteSession::watch_start(const std::string& root) {
  core::Json req = core::Json::object();
  req.set("op", core::Json("watch_start"));
  req.set("root", core::Json(root));
  core::Json resp;
  std::string raw;
  return impl_->call_rpc(req, {}, resp, raw, 10000) &&
         (resp.find("ok") && resp.find("ok")->boolean());
}

void RemoteSession::watch_stop() {
  core::Json req = core::Json::object();
  req.set("op", core::Json("watch_stop"));
  core::Json resp;
  std::string raw;
  impl_->call_rpc(req, {}, resp, raw, 3000);
}

bool RemoteSession::forward_port(int remote_port, int& out_local_port, std::string& err) {
  if (remote_port <= 0 || remote_port > 65535) {
    err = "端口号无效";
    return false;
  }
  std::lock_guard<std::mutex> lk(impl_->fwd_mu);
  for (const auto& f : impl_->forwards) {
    if (f.remote_port == remote_port) {
      out_local_port = f.local_port;
      return true;
    }
  }
  const int local_port = pick_ephemeral_local_port();
  if (local_port <= 0) {
    err = "无法分配本地转发端口";
    return false;
  }
  const std::string host = target_host();
  if (host.empty()) {
    err = "未连接到远端主机";
    return false;
  }
  std::vector<std::string> argv = {
      "ssh", "-N",
      "-o", "BatchMode=no",
      "-o", "ExitOnForwardFailure=yes",
      "-o", "ServerAliveInterval=15",
      "-L", "127.0.0.1:" + std::to_string(local_port) + ":127.0.0.1:" + std::to_string(remote_port),
  };
  if (const char* ssh_cfg = std::getenv("QUANTA_SSH_CONFIG"); ssh_cfg && *ssh_cfg) {
    argv.emplace_back("-F");
    argv.emplace_back(ssh_cfg);
  }
  argv.emplace_back("--");
  argv.emplace_back(host);
  std::vector<std::pair<std::string, std::string>> env = {
      {"SSH_ASKPASS", impl_->askpass.helper_command()},
      {"SSH_ASKPASS_REQUIRE", "force"},
      {"QUANTA_ASKPASS_IPC", impl_->askpass.ipc_env()},
  };
#ifndef _WIN32
  if (!std::getenv("DISPLAY")) env.emplace_back("DISPLAY", "quanta:0");
#endif
  Impl::ForwardEntry entry;
  entry.remote_port = remote_port;
  entry.local_port = local_port;
  if (!entry.proc.start(argv, env, true)) {
    err = "启动 ssh -L 端口转发失败";
    return false;
  }
  impl_->forwards.push_back(std::move(entry));
  out_local_port = local_port;
  return true;
}

void RemoteSession::unforward_port(int remote_port) {
  std::lock_guard<std::mutex> lk(impl_->fwd_mu);
  for (auto it = impl_->forwards.begin(); it != impl_->forwards.end();) {
    if (it->remote_port == remote_port) {
      it->proc.stop();
      it = impl_->forwards.erase(it);
    } else {
      ++it;
    }
  }
}

std::vector<ForwardedPort> RemoteSession::forwarded_ports() const {
  std::vector<ForwardedPort> out;
  std::lock_guard<std::mutex> lk(impl_->fwd_mu);
  for (const auto& f : impl_->forwards) out.push_back(ForwardedPort{f.remote_port, f.local_port});
  return out;
}

}  // namespace platform
