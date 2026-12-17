// POSIX 平台层自测：目录监听真的能收到变化。
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>

#include "platform/watch.h"

namespace fs = std::filesystem;

namespace {
int g_failed = 0;

void check(bool ok, const char* what) {
  std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
  if (!ok) ++g_failed;
}
}  // namespace

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  const fs::path root = fs::temp_directory_path() /
                        ("quanta-posix-watch-" + std::to_string(static_cast<long>(::getpid())));
  std::error_code ec;
  fs::remove_all(root, ec);
  fs::create_directories(root / "sub", ec);
  check(!ec, "创建监听测试目录");

  std::atomic<int> changes{0};
  platform::DirectoryWatcher watcher;
  const bool started = watcher.start(root.string(), [&] { changes.fetch_add(1); });
  check(started, "inotify 目录监听启动");
  if (!started) {
    check(false, "目录监听不可用，后续用例无法继续");
    fs::remove_all(root, ec);
    std::printf("POSIX TEST %s\n", g_failed == 0 ? "ALL PASS" : "FAILURES");
    return g_failed == 0 ? 0 : 1;
  }

  {
    std::ofstream(root / "a.txt") << "hello\n";
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (changes.load() == 0 && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  check(changes.load() > 0, "文件创建触发目录监听回调");

  const int before = changes.load();
  {
    std::ofstream(root / "sub" / "b.txt") << "hello\n";
  }
  const auto nested_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (changes.load() == before && std::chrono::steady_clock::now() < nested_deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  check(changes.load() > before, "子目录里的变化同样触发回调");

  // 回归：.git/index.lock 与 __pycache__ 绝不能触发 DirectoryWatcher（否则 SSH 下 scm_refresh 会陷入死循环）。
  fs::create_directories(root / ".git", ec);
  fs::create_directories(root / "__pycache__", ec);
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  const int before_ignored = changes.load();
  {
    std::ofstream(root / ".git" / "index.lock") << "lock\n";
    std::ofstream(root / "__pycache__" / "foo.pyc") << "pyc\n";
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(120));
  check(changes.load() == before_ignored,
        ".git/index.lock 与 __pycache__ 目录事件被屏蔽，不触发 fs_changed 风暴");

  watcher.stop();
  check(!watcher.running(), "stop 后监听线程退出");
  fs::remove_all(root, ec);
  std::printf("POSIX TEST %s (%d failed)\n", g_failed == 0 ? "ALL PASS" : "FAILURES", g_failed);
  return g_failed == 0 ? 0 : 1;
}
