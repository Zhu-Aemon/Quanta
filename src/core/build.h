#pragma once

#include <string>

namespace core {

/// 工作区构建方案：当前支持 CMake 与 Makefile 两种常见工程。
struct ProjectBuild {
  enum class Kind { None, CMake, Make };

  Kind kind = Kind::None;
  std::string name;     // "CMake" / "Make"，用于面板标题
  std::string root;     // 构建根目录（绝对路径）
  std::string command;  // 交给 shell 的完整命令
  std::string error;    // 非空表示无法构建
};

/// 根据工作区里的 CMakeLists.txt / Makefile 生成构建命令。
/// ninja_available 只在全新配置（没有 build/CMakeCache.txt）时决定是否加 -G Ninja；
/// 已经配置过的 build 目录必须沿用原生成器，否则 CMake 会直接报错。
/// 纯逻辑，不执行任何命令；工具是否安装由调用方探测并传入。
ProjectBuild plan_project_build(const std::string& root, bool ninja_available);

/// 清理后再构建的命令（没有构建方案时 error 非空）。
ProjectBuild plan_project_rebuild(const std::string& root, bool ninja_available);

}  // namespace core
