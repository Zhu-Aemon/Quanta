#pragma once

#include <string>
#include <vector>

namespace core {

/// 一个目录节点。只做标准库的文件枚举，不碰平台 API。
struct FsNode {
  std::string name;
  std::string path;
  bool dir = false;
  bool loaded = false;    // 目录是否已经读过
  bool expanded = false;  // 展开状态（仅目录有意义）
  std::vector<FsNode> children;
};

/// 读一层目录：目录在前、文件在后，各自按名字不区分大小写排序。
/// 已经读过或不是目录时什么都不做。没有权限的子项直接跳过。
void fs_load(FsNode& node);

/// 由文件或目录路径造根节点：文件取父目录，相对路径先转绝对路径。
FsNode fs_root(const std::string& path);

}  // namespace core
