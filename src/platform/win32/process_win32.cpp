#include "platform/process.h"

#include <windows.h>

#include <stdexcept>
#include <utility>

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

}  // namespace

struct ProcessHost::State {
  HANDLE process = nullptr;
  HANDLE thread = nullptr;
  HANDLE out_read = nullptr;
  HANDLE out_write = nullptr;
  HANDLE in_read = nullptr;
  HANDLE in_write = nullptr;
  int exit_code = -1;
  bool exited = false;
  std::string out;
};

ProcessHost::ProcessHost() : state_(std::make_unique<State>()) {}

ProcessHost::~ProcessHost() { kill(); }

bool ProcessHost::running() const { return state_->process != nullptr; }

int ProcessHost::fd() const { return -1; }  // Windows 没有可 poll 的 fd

void close_pipes(ProcessHost::State& s) {
  for (HANDLE* slot : {&s.out_read, &s.out_write, &s.in_read, &s.in_write}) {
    if (*slot != nullptr) {
      ::CloseHandle(*slot);
      *slot = nullptr;
    }
  }
}

bool ProcessHost::has_output() const {
  if (state_->out_read == nullptr) return false;
  DWORD avail = 0;
  return ::PeekNamedPipe(state_->out_read, nullptr, 0, nullptr, &avail, nullptr) && avail > 0;
}

void ProcessHost::write(std::string_view data) {
  State& s = *state_;
  if (s.in_write == nullptr || data.empty()) return;
  size_t off = 0;
  while (off < data.size()) {
    DWORD n = 0;
    if (!::WriteFile(s.in_write, data.data() + off, static_cast<DWORD>(data.size() - off), &n, nullptr) ||
        n == 0)
      return;
    off += n;
  }
}

void ProcessHost::start(const std::string& command) {
  State& s = *state_;
  if (running()) throw std::runtime_error("上一个命令还在运行");
  close_pipes(s);
  s.out.clear();
  s.exit_code = -1;
  s.exited = false;

  SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  if (!::CreatePipe(&s.out_read, &s.out_write, &sa, 0)) throw std::runtime_error("CreatePipe 失败");
  if (!::CreatePipe(&s.in_read, &s.in_write, &sa, 0)) {
    close_pipes(s);
    throw std::runtime_error("CreatePipe 失败");
  }
  // 父进程这一侧不能被继承，否则子进程会多留一份写端，读不到 EOF
  ::SetHandleInformation(s.out_read, HANDLE_FLAG_INHERIT, 0);
  ::SetHandleInformation(s.in_write, HANDLE_FLAG_INHERIT, 0);

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = s.out_write;
  si.hStdError = s.out_write;  // 合并成一条流
  si.hStdInput = s.in_read;

  // cmd.exe 的 /s 会剥掉最外层引号；命令里的引号规则由 core::shell::quote 负责
  std::wstring cmdline = widen("cmd.exe /d /s /c \"" + command + "\"");
  PROCESS_INFORMATION pi{};
  if (!::CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si,
                        &pi)) {
    close_pipes(s);
    throw std::runtime_error("CreateProcess 失败");
  }
  s.process = pi.hProcess;
  s.thread = pi.hThread;
  // 子进程已经持有管道的另一头，父进程这份必须关掉
  ::CloseHandle(s.out_write);
  s.out_write = nullptr;
  ::CloseHandle(s.in_read);
  s.in_read = nullptr;
}

std::string ProcessHost::take_output() {
  State& s = *state_;
  if (s.out_read == nullptr) return std::exchange(s.out, std::string());
  char buf[4096];
  for (;;) {
    DWORD avail = 0;
    // 先 peek：管道里没数据时 ReadFile 会阻塞到有数据为止
    if (!::PeekNamedPipe(s.out_read, nullptr, 0, nullptr, &avail, nullptr)) break;  // 对端已断
    if (avail == 0) break;
    DWORD got = 0;
    if (!::ReadFile(s.out_read, buf, sizeof(buf), &got, nullptr) || got == 0) break;
    s.out.append(buf, got);
  }
  return std::exchange(s.out, std::string());
}

int ProcessHost::poll() {
  State& s = *state_;
  if (s.process == nullptr) return s.exited ? s.exit_code : -1;
  if (::WaitForSingleObject(s.process, 0) != WAIT_OBJECT_0) return -1;
  DWORD code = 0;
  ::GetExitCodeProcess(s.process, &code);
  ::CloseHandle(s.process);
  s.process = nullptr;
  if (s.thread != nullptr) {
    ::CloseHandle(s.thread);
    s.thread = nullptr;
  }
  s.exited = true;
  s.exit_code = static_cast<int>(code);
  return s.exit_code;
}

void ProcessHost::kill() {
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
  close_pipes(s);
}

}  // namespace platform
