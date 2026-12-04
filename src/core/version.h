#pragma once

// CMake/CI 会注入 QUANTA_VERSION；直接用 c++.exe 手工编译时退回开发版号。
#ifndef QUANTA_VERSION
#define QUANTA_VERSION "0.2.1-dev"
#endif

namespace core {

inline constexpr const char* kVersion = QUANTA_VERSION;

}  // namespace core
