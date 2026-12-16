#pragma once

#include <string>
#include <string_view>

namespace core {

/// 拼「交给系统 shell 解释」的命令行。纯字符串逻辑，不含平台头文件。
/// POSIX 走 sh 语法，Windows 走 cmd.exe 语法，两边的引用规则不一样，
/// 所以 ui 层不要自己写引号，统一从这里出。
namespace shell {

#ifdef _WIN32
inline constexpr std::string_view kPython = "python";
inline constexpr std::string_view kIpython = "ipython";
inline constexpr std::string_view kCxx = "g++";
inline constexpr std::string_view kGdb = "gdb";
inline constexpr std::string_view kDevNull = "NUL";
#else
inline constexpr std::string_view kPython = "python3";
inline constexpr std::string_view kIpython = "ipython3";
inline constexpr std::string_view kCxx = "g++";
inline constexpr std::string_view kGdb = "gdb";
inline constexpr std::string_view kDevNull = "/dev/null";
#endif

/// 把一个参数包成 shell 眼里「一整块」的字面量。
inline std::string quote(std::string_view s) {
#ifdef _WIN32
  // cmd.exe：双引号包起来；内部的 " 折成两个（MSVCRT 的参数解析会还原回一个）。
  std::string out = "\"";
  for (const char c : s) {
    if (c == '"') out += "\"\"";
    else out.push_back(c);
  }
  out += "\"";
  return out;
#else
  std::string out = "'";
  for (const char c : s) {
    if (c == '\'') out += "'\\''";
    else out.push_back(c);
  }
  out += "'";
  return out;
#endif
}

/// 命令前置的环境变量赋值：POSIX 是 `K=V cmd`，cmd.exe 得先 set 再串。
inline std::string env_prefix(std::string_view name, std::string_view value) {
#ifdef _WIN32
  return "set \"" + std::string(name) + "=" + std::string(value) + "\" && ";
#else
  return std::string(name) + "=" + quote(value) + " ";
#endif
}

/// 让命令和终端 shell 同生共死：POSIX 用 exec 顶替 shell，环境变量交给 env
/// （交互式 zsh 对 `K=V exec cmd` 处理不可靠，`exec K=V cmd` 更会被当成命令名）；
/// cmd.exe 没有 exec，命令结束后 & exit 退出 shell。
/// 平台层依赖 Shell::running() 判断终端是否已结束，所以不能只启动子进程就完事。
inline std::string exec_or_exit(std::string_view env, std::string_view command) {
#ifdef _WIN32
  return std::string(env) + std::string(command) + " & exit";
#else
  if (env.empty()) return "exec " + std::string(command);
  return "exec env " + std::string(env) + std::string(command);
#endif
}

/// 在指定目录运行命令；空目录不改变原命令。调用方仍用同一系统 shell 执行。
inline std::string in_dir(std::string_view dir, std::string_view command) {
  if (dir.empty()) return std::string(command);
#ifdef _WIN32
  return "cd /d " + quote(dir) + " && " + std::string(command);
#else
  return "cd " + quote(dir) + " && " + std::string(command);
#endif
}

/// 把命令的输出（含 stderr）合并进 stdout；两边语法一致，单独列出来是为了可读性。
inline constexpr std::string_view kMergeStderr = " 2>&1";

/// 可执行文件名：Windows 上编出来的产物带 .exe，调试器按字面路径找文件，
/// 少这个后缀 gdb 会说「找不到可执行文件」。
inline std::string exe_name(std::string_view stem) {
#ifdef _WIN32
  return std::string(stem) + ".exe";
#else
  return std::string(stem);
#endif
}

/// 远端 Linux 始终使用 POSIX sh 语法，即使本机是 Windows 客户端也必须走这套拼装。
inline std::string posix_quote(std::string_view s) {
  std::string out = "'";
  for (const char c : s) {
    if (c == '\'') out += "'\\''";
    else out.push_back(c);
  }
  out += "'";
  return out;
}

inline std::string posix_env_prefix(std::string_view name, std::string_view value) {
  return std::string(name) + "=" + posix_quote(value) + " ";
}

inline std::string posix_in_dir(std::string_view dir, std::string_view command) {
  if (dir.empty()) return std::string(command);
  return "cd " + posix_quote(dir) + " && " + std::string(command);
}

inline std::string target_quote(bool remote, std::string_view s) {
  return remote ? posix_quote(s) : quote(s);
}

inline std::string target_env_prefix(bool remote, std::string_view name, std::string_view value) {
  return remote ? posix_env_prefix(name, value) : env_prefix(name, value);
}

inline std::string target_in_dir(bool remote, std::string_view dir, std::string_view command) {
  return remote ? posix_in_dir(dir, command) : in_dir(dir, command);
}

inline std::string target_exe_name(bool remote, std::string_view stem) {
  return remote ? std::string(stem) : exe_name(stem);
}

}  // namespace shell
}  // namespace core
