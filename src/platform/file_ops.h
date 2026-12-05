#pragma once

#include <string>

namespace platform {

/// 将同目录临时文件替换为正式文件；失败时抛出异常，调用方保留未保存状态。
void replace_file(const std::string& temp, const std::string& target);

}  // namespace platform
