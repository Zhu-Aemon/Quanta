#pragma once

namespace core {

/// 返回由 CMake/CI 注入的版本串（集中定义在 version.cpp，避免 git 描述变化触发全量重编）。
const char* app_version();

}  // namespace core
