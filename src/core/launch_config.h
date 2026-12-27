#pragma once

#include <string>
#include <utility>
#include <vector>

#include "core/json.h"

namespace core {

class Vfs;

/// 运行/调试配置（来自 `.quanta/launch.json`，兼容旧 `.vscode/launch.json`；同时兼容 cppdbg 与 debugpy）。
struct LaunchConfig {
  std::string name;
  std::string type;
  std::string request = "launch";
  std::string program;
  std::string cwd;
  std::string pre_launch_task;
  std::string cmake_lists;
  std::string build_directory;
  std::string target;
  std::string build_target;  // "ALL" 或某个 CMake target 名（F7 构建对象）
  std::string build_type;    // "Debug" / "Release" / ...；空表示沿用已有 cache
  std::string attach_host = "127.0.0.1";
  int attach_port = 0;
  std::string env_file;
  std::string mi_mode;
  bool stop_on_entry = false;
  bool just_my_code = true;
  bool has_setup_commands = false;
  std::vector<std::string> args;
  std::vector<std::pair<std::string, std::string>> env;

  bool is_python() const { return type == "python" || type == "debugpy"; }
  bool is_cpp() const { return type == "cppdbg" || type == "gdb" || type == "cppvsdbg"; }
};

struct LaunchLoadResult {
  bool exists = false;
  bool from_legacy = false;  // 仅读到旧 .vscode/launch.json 时为 true
  bool ok = true;
  std::string error;
  std::string path;  // 实际读到的配置文件绝对路径
  std::string python_interpreter;  // 顶层 pythonInterpreter（运行/调试/LSP/IPython 默认解释器）
  Json root;
  std::vector<LaunchConfig> configs;
};

/// Quanta 自己的运行/调试配置路径：`<workspace_root>/.quanta/launch.json`。
std::string launch_config_path(const std::string& workspace_root);
/// 路径是否指向 Quanta 自己的 `.quanta/launch.json`（用于仅对该文件自动格式化）。
bool is_quanta_launch_config_path(const std::string& path);

/// 读取配置：优先 `.quanta/launch.json`，不存在时兼容读取旧 `.vscode/launch.json`；
/// JSONC 注释由 core::Json::parse 处理。
LaunchLoadResult load_launch_config(const std::string& workspace_root);
/// 从已读到的 JSON 文本解析 launch 配置（远端工作区通过 Vfs 读到文本后用这个）。
LaunchLoadResult parse_launch_config_text(const std::string& text, const std::string& path,
                                          bool from_legacy = false);
/// 通过 Vfs 读取远端工作区的 `.quanta/launch.json`（兼容 `.vscode/launch.json`）。
LaunchLoadResult load_launch_config(Vfs& vfs, const std::string& workspace_root);

struct LaunchResolveOptions {
  std::string workspace_root;
  std::string active_file;
  std::string selected_name;
  Vfs* vfs = nullptr;  ///< 远端工作区传入，用于解析远端路径/目标二进制
};

struct ResolvedLaunch {
  LaunchConfig config;
  bool python = false;
  bool cpp = false;
  std::string program;
  std::string cwd;
  std::string cmake_lists;
  std::string build_directory;
  std::string target_path;
};

/// 选择并解析一条配置：selected_name 精确匹配优先，其次按活动文件语言挑第一条，再退到第一条。
bool resolve_launch_config(const LaunchLoadResult& doc, const LaunchResolveOptions& opts,
                           ResolvedLaunch& out, std::string* error = nullptr);

/// 递归扫描 CMakeLists.txt 里的 option(NAME ...)，返回变量名（去重、保序）。
std::vector<std::string> discover_cmake_option_names(const std::string& cmake_lists);
/// 同上，但通过 Vfs 读取，供远端 SSH 工作区使用。
std::vector<std::string> discover_cmake_option_names(Vfs& vfs, const std::string& cmake_lists);

/// 从 CMakeLists.txt 的 add_executable / add_subdirectory 中探测可执行目标名（去重、保序）。
/// 给了 build_directory 且里面已有生成的构建系统时，只保留真正会被构建的目标
/// （被 if()/option() 关掉的 add_executable 不会出现在 Makefile / build.ninja 里）。
std::vector<std::string> discover_cmake_executables(const std::string& cmake_lists,
                                                    const std::string& build_directory = {});
/// 同上，通过 Vfs 扫描（远端工作区用）。
std::vector<std::string> discover_cmake_executables(Vfs& vfs, const std::string& cmake_lists,
                                                    const std::string& build_directory = {});

/// 在工作区里查找 CMakeLists.txt（跳过 build/.git/out 等目录，根优先）。
std::vector<std::string> find_cmake_projects(const std::string& root);

struct LaunchAddRequest {
  bool add_cpp = false;
  bool add_python = false;
  bool ensure_other = true;
  std::string cmake_lists;
  std::string target;
  std::string build_directory;
  std::string python_program;
  std::string active_file;
};

/// 追加或原位更新 `.quanta/launch.json` 中的 C++ / Python 配置（若只有旧 .vscode/launch.json 则以其为底
/// 迁移到 .quanta，绝不改旧文件）；保留其它配置与未知字段。
/// 成功时 written_path 为绝对路径，added_names 为本次新增或更新的配置名。
/// warning 用于“部分自动补全失败但仍写入了主配置”的提示（成功时也可能非空）。
bool upsert_launch_config(const std::string& workspace_root, const LaunchAddRequest& req,
                          std::string* written_path = nullptr,
                          std::vector<std::string>* added_names = nullptr,
                          std::string* error = nullptr, std::string* warning = nullptr);

/// 修改已有 C++ 配置的受管字段（状态栏用）；只改指定项，保留 name/args/env/preLaunchTask 等。
/// update_target 时同步把 program 指回 `${command:cmake.launchTargetPath}`；若配置名仍是
/// 自动生成的 `C++: <target> (Debug)` 形式且不冲突，会随 target 更新名称。
struct LaunchConfigPatch {
  bool update_cmake_lists = false;
  std::string cmake_lists;
  bool update_build_directory = false;
  std::string build_directory;
  bool update_target = false;
  std::string target;
  bool update_build_target = false;
  std::string build_target;
  bool update_build_type = false;
  std::string build_type;
  bool update_program = false;
  std::string program;
};

bool update_launch_config(const std::string& workspace_root, const std::string& name,
                          const LaunchConfigPatch& patch, std::string* error = nullptr,
                          std::string* resulting_name = nullptr);

/// 设置/清除 `.quanta/launch.json` 顶层 pythonInterpreter（空串=清除覆盖，恢复自动发现）。
bool set_python_interpreter(const std::string& workspace_root, const std::string& path,
                            std::string* error = nullptr);
/// 同上，但通过 Vfs 读写远端工作区配置。
bool set_python_interpreter(Vfs& vfs, const std::string& workspace_root, const std::string& path,
                            std::string* error = nullptr);

}  // namespace core
