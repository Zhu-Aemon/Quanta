#pragma once

#include <string>
#include <vector>

namespace core {

/// C/C++ 头文件与源文件互相切换的候选路径（只返回磁盘上真实存在的文件）。
/// 源文件依次找 .h/.hpp/.hh/.hxx，头文件依次找 .cpp/.cc/.cxx/.c。
/// 找不到或不是 C/C++ 扩展名时返回空。
std::vector<std::string> switch_header_candidates(const std::string& path);

}  // namespace core
