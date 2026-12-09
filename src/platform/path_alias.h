#pragma once

#include <string>

namespace platform {

/// 为目录创建/复用一个纯 ASCII 的影子路径，供只认系统代码页的工具（gdb 18.1 的 DAP、
/// MinGW 的 ld）使用。Windows 用 junction 实现并缓存在 %TEMP%；全 ASCII 路径或无法
/// 创建时返回空串（调用方继续用真实路径）。
std::string ascii_alias_dir(const std::string& dir);

/// 影子路径 → 真实路径；不属于任何已创建影子路径时原样返回。
std::string alias_to_real(const std::string& path);

}  // namespace platform
