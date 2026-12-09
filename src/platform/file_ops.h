#pragma once

#include <string>
#include <vector>

#include "core/file.h"

namespace platform {

/// 将同目录临时文件替换为正式文件；失败时抛出异常，调用方保留未保存状态。
void replace_file(const std::string& temp, const std::string& target);

/// 把文件内容刷到稳定存储（fsync / FlushFileBuffers）；失败时抛出异常。
/// 编辑器写盘的事务提交前调用，保证 rename 之后不会读到只存在于页缓存的内容。
void sync_file(const std::string& path);

/// 目录枚举：Windows 用 FindFirstFileW，长路径也走 \\?\；不抛异常，读不了返回空。
std::vector<core::DirEntry> list_dir(const std::string& path);

/// 递归删除文件或目录（长路径安全、不跟随 junction/符号链接）；成功/不存在返回 true。
bool remove_tree(const std::string& path);

/// 递归复制文件或目录（长路径安全）；目标已存在时覆盖文件。成功返回 true。
bool copy_tree(const std::string& source, const std::string& target);

}  // namespace platform
