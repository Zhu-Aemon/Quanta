#include "platform/watch.h"

namespace platform {

// POSIX 侧仍用轮询：inotify 需要为每个目录建 watch 且重命名/新目录要重挂，
// 目前还没做。start 直接返回 false，调用方保留 2s 轮询的旧行为。
struct DirectoryWatcher::Impl {};

DirectoryWatcher::DirectoryWatcher() : impl_(std::make_unique<Impl>()) {}
DirectoryWatcher::~DirectoryWatcher() = default;

bool DirectoryWatcher::start(const std::string& root, Callback callback) {
  (void)root;
  (void)callback;
  return false;
}

void DirectoryWatcher::stop() {}
bool DirectoryWatcher::running() const { return false; }

}  // namespace platform
