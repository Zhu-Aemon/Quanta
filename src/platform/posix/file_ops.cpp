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

}  // namespace platform
