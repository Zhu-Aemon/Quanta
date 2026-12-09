#include "platform/path_alias.h"

namespace platform {

// Linux/macOS 的工具链都按 UTF-8 处理路径，不需要影子目录。
std::string ascii_alias_dir(const std::string&) { return {}; }

std::string alias_to_real(const std::string& path) { return path; }

}  // namespace platform
