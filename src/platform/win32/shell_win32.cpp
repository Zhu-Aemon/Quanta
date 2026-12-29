#include "platform/shell.h"

#include <windows.h>

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>

#include "core/shell.h"

namespace platform {
namespace {

std::wstring widen(const std::string& utf8) {
  if (utf8.empty()) return {};
  const int n = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  if (n <= 0) return {};
  std::wstring out(static_cast<size_t>(n), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
  return out;
}

/// ConPTY 是 Win10 1809 才有的入口，从 kernel32 动态取，老系统上退回"没有终端"。
using CreatePseudoConsoleFn = HRESULT(WINAPI*)(COORD, HANDLE, HANDLE, DWORD, HPCON*);
using ResizePseudoConsoleFn = HRESULT(WINAPI*)(HPCON, COORD);
using ClosePseudoConsoleFn = void(WINAPI*)(HPCON);

struct ConPtyApi {
  CreatePseudoConsoleFn create = nullptr;
  ResizePseudoConsoleFn resize = nullptr;
  ClosePseudoConsoleFn close = nullptr;

  ConPtyApi() {
    HMODULE k32 = ::GetModuleHandleW(L"kernel32.dll");
    create = reinterpret_cast<CreatePseudoConsoleFn>(
        reinterpret_cast<void*>(::GetProcAddress(k32, "CreatePseudoConsole")));
    resize = reinterpret_cast<ResizePseudoConsoleFn>(
        reinterpret_cast<void*>(::GetProcAddress(k32, "ResizePseudoConsole")));
    close = reinterpret_cast<ClosePseudoConsoleFn>(
        reinterpret_cast<void*>(::GetProcAddress(k32, "ClosePseudoConsole")));
  }
  bool available() const { return create && resize && close; }
};

const ConPtyApi& conpty() {
  static const ConPtyApi api;
  return api;
}

std::string default_shell() {
  // ComSpec 通常是 cmd.exe；用户装了 PowerShell 也不会自动改，保持可预测
  const wchar_t* comspec = _wgetenv(L"COMSPEC");
  if (comspec != nullptr && *comspec != L'\0') {
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, comspec, -1, nullptr, 0, nullptr, nullptr);
    if (n > 1) {
      // 输入长度 -1 时输出也包含终止符；缓冲区必须能装下完整的 n 字节。
      std::string out(static_cast<size_t>(n), '\0');
      if (::WideCharToMultiByte(CP_UTF8, 0, comspec, -1, out.data(), n, nullptr, nullptr) == n) {
        out.resize(static_cast<size_t>(n - 1));
        return out;
      }
    }
  }
  return "C:\\Windows\\System32\\cmd.exe";
}

}  // namespace

struct Shell::State {
  HPCON hpc = nullptr;
  HANDLE out_read = nullptr;   // ConPTY 的输出端
  HANDLE in_write = nullptr;   // 往 ConPTY 里写
  HANDLE process = nullptr;
  HANDLE thread = nullptr;
};

Shell::Shell() : state_(std::make_unique<State>()) {}

Shell::~Shell() { stop(); }

/// 以子进程是否还活着为准：ConPTY 的输出管道在 shell 退出后仍可读，
/// 只看管道会永远认为「终端还开着」。
bool Shell::running() const {
  if (state_->process == nullptr) return false;
  return ::WaitForSingleObject(state_->process, 0) != WAIT_OBJECT_0;
}

int Shell::fd() const { return -1; }

bool Shell::has_output() const {
  if (state_->out_read == nullptr) return false;
  DWORD avail = 0;
  return ::PeekNamedPipe(state_->out_read, nullptr, 0, nullptr, &avail, nullptr) && avail > 0;
}

bool Shell::start(const std::string& dir) { return start(dir, 100, 30, {}); }

bool Shell::start(const std::string& dir, int cols, int rows) {
  return start(dir, cols, rows, {});
}

bool Shell::start(const std::string& dir, int cols, int rows, const std::string& command) {
  return start_impl(dir, cols, rows, command, {});
}

bool Shell::start_with_venv(const std::string& dir, int cols, int rows,
                            const std::string& venv_dir) {
  return start_impl(dir, cols, rows, {}, venv_dir);
}

bool Shell::start_impl(const std::string& dir, int cols, int rows, const std::string& command,
                       const std::string& venv_dir) {
  State& s = *state_;
  stop();
  if (!conpty().available()) return false;

  SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  HANDLE pty_in_read = nullptr, pty_in_write = nullptr;
  HANDLE pty_out_read = nullptr, pty_out_write = nullptr;
  if (!::CreatePipe(&pty_in_read, &pty_in_write, &sa, 0)) return false;
  if (!::CreatePipe(&pty_out_read, &pty_out_write, &sa, 0)) {
    ::CloseHandle(pty_in_read);
    ::CloseHandle(pty_in_write);
    return false;
  }

  HPCON hpc = nullptr;
  const COORD pty_sz{static_cast<short>(cols > 1 ? cols : 2),
                     static_cast<short>(rows > 0 ? rows : 1)};
  if (FAILED(conpty().create(pty_sz, pty_in_read, pty_out_write, 0, &hpc))) {
    ::CloseHandle(pty_in_read);
    ::CloseHandle(pty_in_write);
    ::CloseHandle(pty_out_read);
    ::CloseHandle(pty_out_write);
    return false;
  }
  // ConPTY 自己持有这两端，父进程不留
  ::CloseHandle(pty_in_read);
  ::CloseHandle(pty_out_write);

  STARTUPINFOEXW si{};
  si.StartupInfo.cb = sizeof(si);
  si.StartupInfo.dwFlags = EXTENDED_STARTUPINFO_PRESENT;
  SIZE_T attr_size = 0;
  ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
  si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(std::malloc(attr_size));
  if (si.lpAttributeList == nullptr) {
    conpty().close(hpc);
    ::CloseHandle(pty_in_write);
    ::CloseHandle(pty_out_read);
    return false;
  }
  ::InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attr_size);
  ::UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, hpc, sizeof(hpc),
                              nullptr, nullptr);

  const std::string shell_utf8 = default_shell();
  const std::wstring shell_path = widen(shell_utf8);
  const std::wstring wcwd = widen(dir);
  std::wstring cmdline;
  if (!command.empty()) {
    cmdline = L"\"" + shell_path + L"\" /c " + widen(command);
  } else if (!venv_dir.empty()) {
    const std::string scripts_dir = venv_dir + "\\Scripts";
    const std::string bin_dir = venv_dir + "\\bin";
    std::error_code dir_ec;
    const std::string use_bin =
        std::filesystem::is_directory(widen(scripts_dir), dir_ec) && !dir_ec ? scripts_dir : bin_dir;
    const auto plan = core::shell::build_venv_launch_plan(
        shell_utf8, venv_dir, use_bin, {}, [](const std::string& p) {
          std::error_code ec;
          return std::filesystem::is_regular_file(widen(p), ec) && !ec;
        });
    if (plan.windows_cmd_k) {
      cmdline = L"\"" + shell_path + L"\" /k \"" + widen(plan.activate_script) + L"\"";
    } else if (!plan.args.empty() && !(plan.args.size() == 1 && plan.args[0] == "-i")) {
      cmdline = L"\"" + shell_path + L"\"";
      for (const std::string& a : plan.args) {
        cmdline += L" " + widen(core::shell::quote(a));
      }
    } else {
      cmdline = L"\"" + shell_path + L"\"";
    }
  } else {
    cmdline = L"\"" + shell_path + L"\"";
  }
  // 空的标准句柄阻止子进程继承父进程控制台；输入输出只能走 ConPTY。
  si.StartupInfo.dwFlags |= STARTF_USESTDHANDLES;
  si.StartupInfo.hStdInput = nullptr;
  si.StartupInfo.hStdOutput = nullptr;
  si.StartupInfo.hStdError = nullptr;
  PROCESS_INFORMATION pi{};
  const BOOL ok = ::CreateProcessW(command.empty() ? shell_path.c_str() : nullptr, cmdline.data(),
                                   nullptr, nullptr, TRUE, EXTENDED_STARTUPINFO_PRESENT,
                                   nullptr, wcwd.empty() ? nullptr : wcwd.c_str(), &si.StartupInfo, &pi);
  ::DeleteProcThreadAttributeList(si.lpAttributeList);
  std::free(si.lpAttributeList);
  if (!ok) {
    conpty().close(hpc);
    ::CloseHandle(pty_in_write);
    ::CloseHandle(pty_out_read);
    return false;
  }
  s.hpc = hpc;
  s.in_write = pty_in_write;
  s.out_read = pty_out_read;
  s.process = pi.hProcess;
  s.thread = pi.hThread;
  return true;
}

void Shell::stop() {
  State& s = *state_;
  if (s.process != nullptr) {
    ::TerminateProcess(s.process, 1);
    ::WaitForSingleObject(s.process, 2000);
    ::CloseHandle(s.process);
    s.process = nullptr;
  }
  if (s.thread != nullptr) {
    ::CloseHandle(s.thread);
    s.thread = nullptr;
  }
  if (s.in_write != nullptr) {
    ::CloseHandle(s.in_write);
    s.in_write = nullptr;
  }
  if (s.out_read != nullptr) {
    ::CloseHandle(s.out_read);
    s.out_read = nullptr;
  }
  if (s.hpc != nullptr) {
    conpty().close(s.hpc);
    s.hpc = nullptr;
  }
}

std::string Shell::read(int max) {
  State& s = *state_;
  if (s.out_read == nullptr) return {};
  std::string out;
  char buf[8192];
  while (static_cast<int>(out.size()) < max) {
    DWORD avail = 0;
    if (!::PeekNamedPipe(s.out_read, nullptr, 0, nullptr, &avail, nullptr)) break;  // 对端断开
    if (avail == 0) break;
    DWORD got = 0;
    if (!::ReadFile(s.out_read, buf, sizeof(buf), &got, nullptr) || got == 0) break;
    out.append(buf, got);
  }
  return out;
}

void Shell::write(std::string_view bytes) {
  State& s = *state_;
  if (s.in_write == nullptr || bytes.empty()) return;
  size_t off = 0;
  while (off < bytes.size()) {
    DWORD n = 0;
    if (!::WriteFile(s.in_write, bytes.data() + off, static_cast<DWORD>(bytes.size() - off), &n, nullptr) ||
        n == 0)
      return;
    off += n;
  }
}

void Shell::resize(int cols, int rows) {
  State& s = *state_;
  if (s.hpc == nullptr) return;
  conpty().resize(s.hpc, COORD{static_cast<short>(cols), static_cast<short>(rows)});
}

}  // namespace platform
