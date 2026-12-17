#include "platform/watch.h"

#ifdef __linux__
#include <sys/inotify.h>
#include <sys/select.h>
#include <unistd.h>

#include <atomic>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

namespace platform {
namespace {

constexpr uint32_t kWatchMask = IN_CREATE | IN_DELETE | IN_MODIFY | IN_ATTRIB |
                                IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF;

bool should_skip_watch_name(const std::string& name) {
  return name == ".git" || name == ".hg" || name == ".svn" || name == "node_modules" ||
         name == "__pycache__" || name == ".venv" || name == "venv" ||
         name == ".mypy_cache" || name == ".pytest_cache" || name == ".ruff_cache" ||
         name == ".cache" || name == "CMakeFiles";
}

}  // namespace

struct DirectoryWatcher::Impl {
  int inotify_fd = -1;
  int stop_pipe[2] = {-1, -1};
  std::thread thread;
  Callback callback;
  std::atomic<bool> running{false};
  std::mutex mutex;
  std::map<int, std::string> watch_paths;

  void add_tree(const std::string& root) {
    std::error_code ec;
    const int root_wd = inotify_add_watch(inotify_fd, root.c_str(), kWatchMask);
    if (root_wd >= 0) {
      std::lock_guard<std::mutex> lock(mutex);
      watch_paths[root_wd] = root;
    }
    std::filesystem::recursive_directory_iterator it(root, ec);
    const std::filesystem::recursive_directory_iterator end;
    for (; !ec && it != end; it.increment(ec)) {
      std::error_code type_ec;
      if (!it->is_directory(type_ec) || type_ec) continue;
      if (should_skip_watch_name(it->path().filename().string())) {
        // 跳过 .git / .venv / node_modules 等：避免 git status 写 .git/index.lock 触发递归刷新风暴。
        it.disable_recursion_pending();
        continue;
      }
      const std::string path = it->path().string();
      const int wd = inotify_add_watch(inotify_fd, path.c_str(), kWatchMask);
      if (wd < 0) continue;
      std::lock_guard<std::mutex> lock(mutex);
      watch_paths[wd] = path;
    }
  }

  void forget(int wd) {
    std::lock_guard<std::mutex> lock(mutex);
    watch_paths.erase(wd);
  }

  void run() {
    std::vector<char> buffer(64 * 1024);
    while (running.load()) {
      fd_set read_set;
      FD_ZERO(&read_set);
      FD_SET(inotify_fd, &read_set);
      FD_SET(stop_pipe[0], &read_set);
      const int max_fd = std::max(inotify_fd, stop_pipe[0]);
      timeval timeout{0, 200 * 1000};
      const int ready = select(max_fd + 1, &read_set, nullptr, nullptr, &timeout);
      if (ready < 0) {
        if (errno == EINTR) continue;
        std::fprintf(stderr, "目录监听 select 失败：%s\n", std::strerror(errno));
        break;
      }
      if (ready == 0) continue;
      if (FD_ISSET(stop_pipe[0], &read_set)) break;
      if (!FD_ISSET(inotify_fd, &read_set)) continue;
      const ssize_t length = ::read(inotify_fd, buffer.data(), buffer.size());
      if (length <= 0) {
        if (length < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        break;
      }
      bool changed = false;
      for (char* cursor = buffer.data(); cursor < buffer.data() + length;) {
        const inotify_event* event = reinterpret_cast<const inotify_event*>(cursor);
        cursor += sizeof(inotify_event) + event->len;
        if (event->mask & IN_Q_OVERFLOW) {
          changed = true;
          continue;
        }
        if (event->mask & IN_IGNORED) {
          forget(event->wd);
          continue;
        }
        const std::string ev_name = event->len > 0 ? std::string(event->name) : std::string();
        if (!ev_name.empty() && should_skip_watch_name(ev_name)) continue;
        changed = true;
        if ((event->mask & (IN_CREATE | IN_MOVED_TO)) && (event->mask & IN_ISDIR)) {
          std::string parent;
          {
            std::lock_guard<std::mutex> lock(mutex);
            const auto it = watch_paths.find(event->wd);
            if (it != watch_paths.end()) parent = it->second;
          }
          if (!parent.empty() && !ev_name.empty()) {
            add_tree(parent + "/" + ev_name);
          }
        }
      }
      if (changed && callback) callback();
    }
  }
};

DirectoryWatcher::DirectoryWatcher() : impl_(std::make_unique<Impl>()) {}
DirectoryWatcher::~DirectoryWatcher() { stop(); }

bool DirectoryWatcher::start(const std::string& root, Callback callback) {
  stop();
  if (root.empty()) return false;
  impl_->inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
  if (impl_->inotify_fd < 0) {
    std::fprintf(stderr, "inotify_init1 失败：%s\n", std::strerror(errno));
    return false;
  }
  if (pipe(impl_->stop_pipe) != 0) {
    ::close(impl_->inotify_fd);
    impl_->inotify_fd = -1;
    return false;
  }
  impl_->callback = std::move(callback);
  impl_->add_tree(root);
  if (impl_->watch_paths.empty()) {
    std::fprintf(stderr, "无法监听目录 %s（inotify_add_watch 失败）\n", root.c_str());
    stop();
    return false;
  }
  impl_->running.store(true);
  impl_->thread = std::thread([this] { impl_->run(); });
  return true;
}

void DirectoryWatcher::stop() {
  if (!impl_) return;
  impl_->running.store(false);
  if (impl_->stop_pipe[1] >= 0) {
    const char byte = 1;
    (void)::write(impl_->stop_pipe[1], &byte, 1);
  }
  if (impl_->thread.joinable()) impl_->thread.join();
  if (impl_->inotify_fd >= 0) ::close(impl_->inotify_fd);
  impl_->inotify_fd = -1;
  if (impl_->stop_pipe[0] >= 0) ::close(impl_->stop_pipe[0]);
  if (impl_->stop_pipe[1] >= 0) ::close(impl_->stop_pipe[1]);
  impl_->stop_pipe[0] = impl_->stop_pipe[1] = -1;
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->watch_paths.clear();
}

bool DirectoryWatcher::running() const { return impl_ && impl_->running.load(); }

}  // namespace platform
#else
namespace platform {

struct DirectoryWatcher::Impl {};
DirectoryWatcher::DirectoryWatcher() : impl_(std::make_unique<Impl>()) {}
DirectoryWatcher::~DirectoryWatcher() = default;
bool DirectoryWatcher::start(const std::string&, Callback) { return false; }
void DirectoryWatcher::stop() {}
bool DirectoryWatcher::running() const { return false; }

}  // namespace platform
#endif
