#include "platform/file_ops.h"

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

}  // namespace platform
