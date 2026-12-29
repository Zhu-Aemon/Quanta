#include "platform/exec.h"

#include <windows.h>

#include <string>
#include <vector>

namespace platform {
namespace {

std::wstring widen(const std::string& utf8) {
  if (utf8.empty()) return {};
  const int n = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  std::wstring out(static_cast<size_t>(n), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
  return out;
}

}  // namespace

/// 用 cmd.exe /c 跑一条命令，读它的 stdout（stderr 由调用方在命令串里重定向过来）。
/// 一次性查询不长跑；长跑的进程走 ProcessHost / Subprocess。
ExecResult exec(const std::string& command) {
  ExecResult r;
  // CreateProcessW 会就地改写命令行缓冲，所以不能是 const。
  std::wstring cmdline = widen("cmd.exe /d /s /c \"" + command + "\"");

  SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  HANDLE rd = nullptr, wr = nullptr;
  if (!::CreatePipe(&rd, &wr, &sa, 0)) return r;
  // 只让子进程继承写端；读端留给自己，子进程退出时管道自然 EOF。
  ::SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = wr;
  si.hStdError = wr;
  si.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);
  PROCESS_INFORMATION pi{};

  const BOOL started = ::CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                        nullptr, nullptr, &si, &pi);
  ::CloseHandle(wr);  // 我们不再写；子进程退出后读端读到 0 字节
  if (!started) {
    ::CloseHandle(rd);
    return r;
  }

  std::string bytes;
  char buf[4096];
  DWORD got = 0;
  while (::ReadFile(rd, buf, sizeof(buf), &got, nullptr) && got > 0)
    bytes.append(buf, got);
  ::CloseHandle(rd);

  ::WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 1;
  ::GetExitCodeProcess(pi.hProcess, &code);
  ::CloseHandle(pi.hThread);
  ::CloseHandle(pi.hProcess);

  r.code = static_cast<int>(code);
  r.out = std::move(bytes);
  return r;
}

std::string git_command_posix(const std::string& command) {
  return "export GIT_OPTIONAL_LOCKS=0 GIT_TERMINAL_PROMPT=0\n" + command;
}

std::string git_command(const std::string& command) {
  // cmd.exe 不认 `VAR=0 cmd` 前缀，用 set 串起来；不引引号，避免干扰 exec 的 /s /c 包裹。
  return "set GIT_OPTIONAL_LOCKS=0&&set GIT_TERMINAL_PROMPT=0&&" + command;
}

}  // namespace platform
