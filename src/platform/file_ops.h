#pragma once

#include <string>

namespace platform {

/// 将同目录临时文件替换为正式文件；失败时抛出异常，调用方保留未保存状态。
void replace_file(const std::string& temp, const std::string& target);

/// 把文件内容刷到稳定存储（fsync / FlushFileBuffers）；失败时抛出异常。
/// 编辑器写盘的事务提交前调用，保证 rename 之后不会读到只存在于页缓存的内容。
void sync_file(const std::string& path);

}  // namespace platform
