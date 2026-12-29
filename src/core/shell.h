#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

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

/// Nushell 字面量引用：普通路径用单引号；若包含单引号则切换为双引号并转义反斜杠与双引号。
inline std::string nu_quote(std::string_view s) {
  if (s.find('\'') == std::string_view::npos) return "'" + std::string(s) + "'";
  std::string out = "\"";
  for (const char c : s) {
    if (c == '\\' || c == '"') out.push_back('\\');
    out.push_back(c);
  }
  out += "\"";
  return out;
}

enum class ShellKind { PosixSh, Bash, Zsh, Fish, Nushell, Cmd, PowerShell };

inline ShellKind detect_shell_kind(std::string_view shell_path) {
  size_t pos = shell_path.find_last_of("/\\");
  std::string name(pos == std::string_view::npos ? shell_path : shell_path.substr(pos + 1));
  for (char& c : name) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  if (name.size() > 4 && name.substr(name.size() - 4) == ".exe") name.resize(name.size() - 4);
  if (name == "nu" || name == "nushell") return ShellKind::Nushell;
  if (name == "bash") return ShellKind::Bash;
  if (name == "zsh") return ShellKind::Zsh;
  if (name == "fish") return ShellKind::Fish;
  if (name == "cmd") return ShellKind::Cmd;
  if (name == "pwsh" || name == "powershell") return ShellKind::PowerShell;
  return ShellKind::PosixSh;
}

/// 生成 Nushell 启动虚拟环境的命令：有 activate.nu 时原生用 `overlay use`，否则直接设环境与 PATH。
inline std::string nu_venv_activate_cmd(std::string_view venv_dir, std::string_view bin_dir,
                                        std::string_view activate_nu, bool has_activate_nu) {
  if (has_activate_nu && !activate_nu.empty()) return "overlay use " + nu_quote(activate_nu);
  return "$env.VIRTUAL_ENV = " + nu_quote(venv_dir) +
         "; $env.PATH = ($env.PATH | prepend " + nu_quote(bin_dir) + ")";
}

/// 生成 fish 启动虚拟环境的命令（配合 `fish -i -C`）。
inline std::string fish_venv_activate_cmd(std::string_view activate_fish) {
  return "source " + posix_quote(activate_fish);
}

/// 生成 PowerShell 单引号字符串（内部单引号翻倍）。
inline std::string ps_quote(std::string_view s) {
  std::string out = "'";
  for (const char c : s) {
    if (c == '\'') out += "''";
    else out.push_back(c);
  }
  out += "'";
  return out;
}

enum class ShellTempKind { NoTemp, BashRc, ZshZdotDir };

/// 跨平台纯数据虚拟环境终端启动计划：平台层只负责按计划建临时文件与拉起进程，不再各写一套 if/else。
struct ShellLaunchPlan {
  std::vector<std::string> args;  // 传给 shell 可执行文件的参数（不含 argv[0]）
  std::vector<std::pair<std::string, std::string>> env_set;
  ShellTempKind temp_kind = ShellTempKind::NoTemp;
  std::string activate_script;
  bool windows_cmd_k = false;     // cmd.exe 需要 `/k "<activate.bat>"` 整串拼装
};

template <typename FileExistsFn>
inline ShellLaunchPlan build_venv_launch_plan(std::string_view shell_path,
                                              std::string_view venv_dir,
                                              std::string_view bin_dir,
                                              std::string_view cur_path,
                                              FileExistsFn&& exists) {
  ShellLaunchPlan plan;
  if (venv_dir.empty()) {
    plan.args.push_back("-i");
    return plan;
  }
  const ShellKind kind = detect_shell_kind(shell_path);
  const bool is_win_layout = kind == ShellKind::Cmd || kind == ShellKind::PowerShell;
  const std::string sep = is_win_layout ? "\\" : "/";
  const std::string bdir(bin_dir);
  const std::string act_sh = bdir + sep + "activate";
  const std::string act_nu = bdir + sep + "activate.nu";
  const std::string act_fish = bdir + sep + "activate.fish";
  const std::string act_ps1 = bdir + sep + "Activate.ps1";
  const std::string act_bat = bdir + sep + "activate.bat";

  if (kind == ShellKind::Nushell) {
    plan.args = {"-i", "-e", nu_venv_activate_cmd(venv_dir, bin_dir, act_nu, exists(act_nu))};
    return plan;
  }
  if (kind == ShellKind::Fish && exists(act_fish)) {
    plan.args = {"-i", "-C", fish_venv_activate_cmd(act_fish)};
    return plan;
  }
  if (kind == ShellKind::Bash && exists(act_sh)) {
    plan.temp_kind = ShellTempKind::BashRc;
    plan.activate_script = act_sh;
    plan.args = {"--rcfile", "", "-i"};  // args[1] 由平台层填入生成的 rc 文件路径
    return plan;
  }
  if (kind == ShellKind::Zsh && exists(act_sh)) {
    plan.temp_kind = ShellTempKind::ZshZdotDir;
    plan.activate_script = act_sh;
    plan.args = {"-i"};
    return plan;
  }
  if (kind == ShellKind::PowerShell && exists(act_ps1)) {
    plan.args = {"-NoExit", "-Command", "& " + ps_quote(act_ps1)};
    return plan;
  }
  if (kind == ShellKind::Cmd && exists(act_bat)) {
    plan.windows_cmd_k = true;
    plan.activate_script = act_bat;
    return plan;
  }
  // 兜底：无 activate 脚本或通用 POSIX sh，直接注入 VIRTUAL_ENV + PATH。
  plan.args = {"-i"};
  plan.env_set.emplace_back("VIRTUAL_ENV", std::string(venv_dir));
  if (!bdir.empty()) {
    const std::string path_sep = is_win_layout ? ";" : ":";
    std::string next_path = bdir;
    if (!cur_path.empty()) next_path += path_sep + std::string(cur_path);
    plan.env_set.emplace_back("PATH", std::move(next_path));
  }
  return plan;
}

}  // namespace shell
}  // namespace core
