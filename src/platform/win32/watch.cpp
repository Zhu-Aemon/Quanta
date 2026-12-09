#include "platform/watch.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <thread>
#include <utility>

#include "core/file.h"

namespace platform {

struct DirectoryWatcher::Impl {
  HANDLE dir = INVALID_HANDLE_VALUE;
  HANDLE stop_event = nullptr;
  HANDLE io_event = nullptr;
  std::thread thread;
  Callback callback;
  std::atomic<bool> running{false};
  // ReadDirectoryChangesW 要求 DWORD 对齐；缓冲区放堆上由 Impl 持有。
  alignas(8) unsigned char buffer[32768]{};

  void run() {
    while (::WaitForSingleObject(stop_event, 0) != WAIT_OBJECT_0) {
      ::ResetEvent(io_event);
      OVERLAPPED overlapped{};
      overlapped.hEvent = io_event;
      const BOOL started = ::ReadDirectoryChangesW(
          dir, buffer, static_cast<DWORD>(sizeof(buffer)), TRUE,
          FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
              FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE,
          nullptr, &overlapped, nullptr);
      if (!started) {
        const DWORD error = ::GetLastError();
        if (error == ERROR_OPERATION_ABORTED || error == ERROR_INVALID_HANDLE) return;
        // 句柄暂时不可用（例如网络盘抖动）：稍后重试，别把线程打死。
        std::fprintf(stderr, "目录监听读失败（错误 %lu），100ms 后重试\n", error);
        ::Sleep(100);
        continue;
      }
      HANDLE handles[2] = {io_event, stop_event};
      const DWORD wait = ::WaitForMultipleObjects(2, handles, FALSE, INFINITE);
      if (wait == WAIT_OBJECT_0 + 1) {
        ::CancelIoEx(dir, &overlapped);
        return;
      }
      if (wait != WAIT_OBJECT_0) return;
      DWORD transferred = 0;
      const BOOL ok = ::GetOverlappedResult(dir, &overlapped, &transferred, FALSE);
      if (!ok) {
        const DWORD error = ::GetLastError();
        if (error == ERROR_OPERATION_ABORTED) return;
        // 缓冲区溢出时 ReadDirectoryChangesW 以 0 字节成功返回，也要通知刷新。
      }
      if (callback) callback();
    }
  }
};

DirectoryWatcher::DirectoryWatcher() : impl_(std::make_unique<Impl>()) {}

DirectoryWatcher::~DirectoryWatcher() { stop(); }

bool DirectoryWatcher::start(const std::string& root, Callback callback) {
  stop();
  if (root.empty()) return false;
  // 长路径/中文路径统一走 io_path。
  const std::wstring wide = core::io_path(root).native();
  impl_->dir =
      ::CreateFileW(wide.c_str(), FILE_LIST_DIRECTORY,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
  if (impl_->dir == INVALID_HANDLE_VALUE) {
    std::fprintf(stderr, "无法监听目录 %s（错误 %lu）\n", root.c_str(), ::GetLastError());
    return false;
  }
  impl_->stop_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
  impl_->io_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!impl_->stop_event || !impl_->io_event) {
    stop();
    return false;
  }
  impl_->callback = std::move(callback);
  impl_->running = true;
  impl_->thread = std::thread([this] { impl_->run(); });
  return true;
}

void DirectoryWatcher::stop() {
  if (!impl_) return;
  impl_->running = false;
  if (impl_->stop_event) ::SetEvent(impl_->stop_event);
  if (impl_->thread.joinable()) impl_->thread.join();
  if (impl_->io_event) {
    ::CloseHandle(impl_->io_event);
    impl_->io_event = nullptr;
  }
  if (impl_->dir != INVALID_HANDLE_VALUE) {
    ::CloseHandle(impl_->dir);
    impl_->dir = INVALID_HANDLE_VALUE;
  }
  if (impl_->stop_event) {
    ::CloseHandle(impl_->stop_event);
    impl_->stop_event = nullptr;
  }
  impl_->callback = nullptr;
}

bool DirectoryWatcher::running() const { return impl_ && impl_->running.load(); }

}  // namespace platform
