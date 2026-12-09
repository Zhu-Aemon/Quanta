#pragma once

#include <functional>
#include <memory>
#include <string>

namespace platform {

/// 目录变更监听：后台线程监听整个目录树，有变化时回调（在监听线程里调用）。
/// 只适合用来「通知主线程刷新」，回调里不要直接碰 UI。
class DirectoryWatcher {
 public:
  using Callback = std::function<void()>;

  DirectoryWatcher();
  ~DirectoryWatcher();
  DirectoryWatcher(const DirectoryWatcher&) = delete;
  DirectoryWatcher& operator=(const DirectoryWatcher&) = delete;

  /// 开始监听（会先停掉旧监听）。失败返回 false，调用方退回轮询。
  /// 长路径与中文路径都走平台路径转换，不要求 root 是短 ASCII。
  bool start(const std::string& root, Callback callback);
  void stop();
  bool running() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace platform
