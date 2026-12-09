#include "platform/subprocess.h"

#include <windows.h>

#include <memory>
#include <utility>
#include <vector>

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

struct Subprocess::State {
  HANDLE process = nullptr;
  HANDLE thread = nullptr;
  HANDLE in_write = nullptr;
  HANDLE out_read = nullptr;
  // 适配器真正跑的是 cmd.exe 的子进程；Job Object 保证停止时整棵进程树一起退出。
  HANDLE job = nullptr;
};

Subprocess::Subprocess() : state_(std::make_unique<State>()) {}

Subprocess::~Subprocess() { stop(); }

int Subprocess::fd() const { return -1; }

bool Subprocess::alive() const {
  const State& s = *state_;
  if (s.process == nullptr) return false;
  // 句柄还在不代表进程还活着：适配器崩溃后必须让上层看到 alive()==false，
  // 否则调试会话永远停在「运行中」，请求全写进断掉的管道。
  return ::WaitForSingleObject(s.process, 0) == WAIT_TIMEOUT;
}

bool Subprocess::has_output() const {
  if (state_->out_read == nullptr) return false;
  DWORD avail = 0;
  return ::PeekNamedPipe(state_->out_read, nullptr, 0, nullptr, &avail, nullptr) && avail > 0;
}

void close_pipes(Subprocess::State& s) {
  for (HANDLE* slot : {&s.in_write, &s.out_read}) {
    if (*slot != nullptr) {
      ::CloseHandle(*slot);
      *slot = nullptr;
    }
  }
}

bool Subprocess::start(const std::string& command, const std::string& cwd) {
  State& s = *state_;
  stop();

  SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  HANDLE in_read = nullptr, in_write = nullptr, out_read = nullptr, out_write = nullptr;
  if (!::CreatePipe(&in_read, &in_write, &sa, 0)) return false;
  if (!::CreatePipe(&out_read, &out_write, &sa, 0)) {
    ::CloseHandle(in_read);
    ::CloseHandle(in_write);
    return false;
  }
  ::SetHandleInformation(in_write, HANDLE_FLAG_INHERIT, 0);
  ::SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);

  // 只把管道两头交给子进程：默认的 bInheritHandles=TRUE 会把本进程所有可继承句柄
  // （文件、socket、其它子进程句柄）一起泄漏给 clangd/gdb/debugpy。
  HANDLE inherit[3] = {in_read, out_write, nullptr};
  DWORD inherit_count = 2;
  HANDLE err = ::GetStdHandle(STD_ERROR_HANDLE);
  DWORD err_flags = 0;
  if (err != nullptr && err != INVALID_HANDLE_VALUE &&
      ::GetHandleInformation(err, &err_flags) && (err_flags & HANDLE_FLAG_INHERIT) != 0) {
    inherit[inherit_count++] = err;
  } else {
    err = nullptr;
  }

  SIZE_T attr_size = 0;
  ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
  std::vector<unsigned char> attr_storage(attr_size);
  auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_storage.data());
  bool extended = attr_size > 0 &&
                  ::InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) != FALSE;
  if (extended) {
    extended = ::UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit,
                                           inherit_count * sizeof(HANDLE), nullptr, nullptr) != FALSE;
  }

  STARTUPINFOEXW six{};
  six.StartupInfo.cb = sizeof(six);
  six.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  six.StartupInfo.hStdInput = in_read;
  six.StartupInfo.hStdOutput = out_write;
  six.StartupInfo.hStdError = err;  // 父进程没有可继承 stderr 时给空，别给一个无效句柄
  six.lpAttributeList = extended ? attrs : nullptr;

  std::wstring cmdline = widen("cmd.exe /d /s /c \"" + command + "\"");
  const std::wstring wcwd = widen(cwd);
  PROCESS_INFORMATION pi{};
  DWORD flags = CREATE_NO_WINDOW;
  if (extended) flags |= EXTENDED_STARTUPINFO_PRESENT;
  const BOOL ok = ::CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE, flags, nullptr,
                                   wcwd.empty() ? nullptr : wcwd.c_str(), &six.StartupInfo, &pi);
  if (extended) ::DeleteProcThreadAttributeList(attrs);
  ::CloseHandle(in_read);
  ::CloseHandle(out_write);
  if (!ok) {
    ::CloseHandle(in_write);
    ::CloseHandle(out_read);
    return false;
  }
  s.process = pi.hProcess;
  s.thread = pi.hThread;
  s.in_write = in_write;
  s.out_read = out_read;
  // 把 cmd.exe 和它拉起的 clangd/gdb/debugpy 放进同一个 Job：关闭 Job 时整棵树一起结束。
  if (HANDLE job = ::CreateJobObjectW(nullptr, nullptr)) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    const BOOL configured =
        ::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    if (configured && ::AssignProcessToJobObject(job, pi.hProcess)) {
      s.job = job;
    } else {
      ::CloseHandle(job);
    }
  }
  return true;
}

void Subprocess::write(std::string_view data) {
  State& s = *state_;
  if (s.in_write == nullptr) return;
  size_t sent = 0;
  while (sent < data.size()) {
    DWORD n = 0;
    if (!::WriteFile(s.in_write, data.data() + sent, static_cast<DWORD>(data.size() - sent), &n, nullptr) ||
        n == 0)
      return;  // 对端关掉了
    sent += n;
  }
}

std::string Subprocess::read_available() {
  State& s = *state_;
  if (s.out_read == nullptr) return {};
  std::string data;
  char buf[8192];
  for (;;) {
    DWORD avail = 0;
    if (!::PeekNamedPipe(s.out_read, nullptr, 0, nullptr, &avail, nullptr)) {
      // 管道断了：语言服务器退出
      close_pipes(s);
      break;
    }
    if (avail == 0) break;
    DWORD got = 0;
    if (!::ReadFile(s.out_read, buf, sizeof(buf), &got, nullptr) || got == 0) break;
    data.append(buf, got);
  }
  return data;
}

void Subprocess::stop() {
  State& s = *state_;
  close_pipes(s);
  if (s.job != nullptr) {
    // 先结束整棵进程树，再等 cmd.exe 句柄；否则 clangd/gdb 子进程会留下来。
    ::TerminateJobObject(s.job, 1);
    ::CloseHandle(s.job);
    s.job = nullptr;
  }
  if (s.process != nullptr) {
    ::TerminateProcess(s.process, 1);
    ::WaitForSingleObject(s.process, 1000);
    ::CloseHandle(s.process);
    s.process = nullptr;
  }
  if (s.thread != nullptr) {
    ::CloseHandle(s.thread);
    s.thread = nullptr;
  }
}

}  // namespace platform
