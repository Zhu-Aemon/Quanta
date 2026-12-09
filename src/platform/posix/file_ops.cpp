#include "platform/file_ops.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>

#include "core/file.h"

namespace platform {

void replace_file(const std::string& temp, const std::string& target) {
  std::error_code ec;
  std::filesystem::rename(core::to_path(temp), core::to_path(target), ec);
  if (ec) throw std::runtime_error("系统替换文件失败: " + target);
}

void sync_file(const std::string& path) {
  const int fd = ::open(path.c_str(), O_RDWR);
  if (fd < 0) throw std::runtime_error("打开文件做持久化失败: " + path);
  // 某些伪文件系统不支持 fsync（EINVAL）；真正的 IO 错误必须让保存失败。
  if (::fsync(fd) != 0 && errno != EINVAL) {
    const int error = errno;
    ::close(fd);
    throw std::runtime_error("刷盘失败: " + path + "（" + std::strerror(error) + "）");
  }
  ::close(fd);
}

std::vector<core::DirEntry> list_dir(const std::string& path) {
  std::vector<core::DirEntry> out;
  std::error_code ec;
  std::filesystem::directory_iterator it(core::to_path(path), ec);
  if (ec) return out;
  for (; it != std::filesystem::directory_iterator(); it.increment(ec)) {
    if (ec) {
      ec.clear();
      continue;
    }
    core::DirEntry entry;
    entry.name = core::from_path(it->path().filename());
    entry.dir = it->is_directory(ec);
    ec.clear();
    if (!entry.name.empty()) out.push_back(std::move(entry));
  }
  return out;
}

bool remove_tree(const std::string& path) {
  std::error_code ec;
  std::filesystem::remove_all(core::to_path(path), ec);
  return !ec;
}

bool copy_tree(const std::string& source, const std::string& target) {
  std::error_code ec;
  std::filesystem::copy(core::to_path(source), core::to_path(target),
                        std::filesystem::copy_options::recursive |
                            std::filesystem::copy_options::overwrite_existing,
                        ec);
  return !ec;
}

}  // namespace platform
