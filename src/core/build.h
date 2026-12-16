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

/// 指定到具体 CMakeLists.txt 的构建上下文（多 CMake 工程时用来“指哪构建哪”）。
struct CmakeContext {
  std::string cmake_lists;       // CMakeLists.txt 绝对路径
  std::string source_dir;        // 其所在目录
  std::string build_directory;   // 构建目录（绝对；空表示 source_dir/build）
  std::string build_type;        // Debug/Release/...；空表示沿用已有 cache（新目录默认 Debug）
  std::string build_target;      // "ALL" 或指定 target；空/"ALL" 构建整个项目
};

/// 规范化 CMake 上下文；cmake_lists 为空时返回空上下文。build_directory 相对路径按 source_dir 解析。
CmakeContext resolve_cmake_context(const std::string& cmake_lists,
                                   const std::string& build_directory,
                                   const std::string& build_type = {},
                                   const std::string& build_target = {});

/// 读取已有 CMakeCache.txt 里的 CMAKE_BUILD_TYPE（没有则返回空串）。
std::string read_cmake_cache_build_type(const std::string& build_directory);

/// 按指定 CMake 上下文生成构建命令；cmake_lists 缺失时 error 非空。
ProjectBuild plan_cmake_build(const CmakeContext& context, bool ninja_available, bool clean);

/// 便捷入口：指定 CMakeLists 与（可空）构建目录。
ProjectBuild plan_project_build_at(const std::string& cmake_lists,
                                   const std::string& build_directory, bool ninja_available,
                                   bool clean, const std::string& build_type = {},
                                   const std::string& build_target = {});

}  // namespace core
