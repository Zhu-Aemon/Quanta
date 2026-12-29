#pragma once

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#include "core/file.h"
#include "core/json.h"
#include "core/paths.h"
#include "core/python_env.h"
#include "core/shell.h"
#include "core/text.h"
#include "core/vfs.h"
#include "ui/workspace.h"

#ifndef _WIN32
#include <unistd.h>
#endif

namespace ui::ws_detail {

using core::from_path;
using core::io_path;
using core::shell::env_prefix;
using core::shell::quote;
using core::to_path;

inline constexpr double kActivityW = 48;
inline constexpr double kTabPad = 12;
inline constexpr double kTabMin = 110;
inline constexpr double kTabMax = 380;
inline constexpr int kFoldLineLimit = 20000;  // 再大就为了滚动帧率先不画折叠

inline double baseline_in(double top, double h, double lh, double asc) {
  return top + (h - lh) / 2 + asc;
}

inline bool inside(const Rect& r, double x, double y) {
  return x >= r.x && x <= r.right() && y >= r.y && y <= r.bottom();
}

inline std::string shell_quote(const std::string& s) {
  return std::string(core::shell::quote(s));
}

/// 取 `spec`（`<rev>:./<rel>` 或 `:./<rel>`）的版本内容。空输出既可能是「该版本没有这个文件」、
/// 0 字节文件，也可能是 git 读失败；用同一 spec 的 `cat-file -s` 区分，否则一次瞬时失败会把
/// 整个文件渲染成新增。返回 false 表示确认是读失败（复查一次仍读不出来）。
/// 注意：runner 只拿得到 stdout，git 根本跑不起来时 cat-file 同样没输出，会落到「不存在」这一支。
/// 调用方都在 UI 线程，这里不睡眠重试，最多多花一次 git 调用。
inline bool git_show_version(const std::function<std::string(const std::string&)>& runner,
                             const std::string& qroot, const std::string& spec,
                             const std::string& err_null, std::string& out) {
  for (int attempt = 0; attempt < 2; ++attempt) {
    out = runner("git -C " + qroot + " show " + shell_quote(spec) + err_null);
    if (!out.empty()) return true;
    std::string size_text =
        runner("git -C " + qroot + " cat-file -s " + shell_quote(spec) + err_null);
    while (!size_text.empty() && (size_text.back() == '\n' || size_text.back() == '\r')) {
      size_text.pop_back();
    }
    if (size_text.empty() || size_text == "0") return true;  // 不存在，或确实是空文件
  }
  return false;
}

inline void ensure_dir(const std::filesystem::path& dir) {
  std::error_code ec;
  // 长路径必须走 io_path，否则 .quanta 输出目录建不出来。
  std::filesystem::create_directories(core::io_path(core::from_path(dir)), ec);
}

inline double now_ms() {
  using namespace std::chrono;
  return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

inline std::string absolute_path(const std::string& p) {
  if (p.empty()) return {};
  std::error_code ec;
  const std::string full =
      core::from_path(std::filesystem::absolute(to_path(p), ec).lexically_normal());
  return ec ? p : full;
}

inline bool has_non_ascii(const std::string& text) {
  return std::any_of(text.begin(), text.end(),
                     [](unsigned char c) { return static_cast<unsigned char>(c) >= 0x80; });
}

inline std::string slash_path(std::string path) {
  std::replace(path.begin(), path.end(), '\\', '/');
  return path;
}

inline bool path_prefix_ci(const std::string& path, const std::string& root) {
  if (root.empty() || path.size() < root.size()) return false;
  for (size_t i = 0; i < root.size(); ++i) {
    char a = path[i];
    char b = root[i];
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
    if (a != b) return false;
  }
  return path.size() == root.size() || path[root.size()] == '/' || path[root.size()] == '\\' ||
         root.back() == '/';
}

inline bool same_path(const std::string& a, const std::string& b) {
  if (a.empty() || b.empty()) return a.empty() && b.empty();
  std::string full_a = absolute_path(a);
  std::string full_b = absolute_path(b);
#ifdef _WIN32
  std::transform(full_a.begin(), full_a.end(), full_a.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  std::transform(full_b.begin(), full_b.end(), full_b.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
#endif
  if (full_a == full_b) return true;
  std::error_code ec;
  return std::filesystem::equivalent(to_path(full_a), to_path(full_b), ec) && !ec;
}

inline bool path_within(const std::filesystem::path& target,
                        const std::filesystem::path& source) {
  namespace fs = std::filesystem;
  const auto resolved = [](fs::path path) {
    std::error_code ec;
    fs::path full = fs::weakly_canonical(path, ec);
    if (!ec) return full;
    ec.clear();
    return fs::absolute(path, ec).lexically_normal();
  };
  fs::path current = resolved(target);
  const fs::path root = resolved(source);
  while (!current.empty()) {
    if (same_path(core::from_path(current), core::from_path(root))) return true;
    const fs::path parent = current.parent_path();
    if (parent == current) break;
    current = parent;
  }

  std::error_code target_ec;
  const fs::path physical_target = fs::absolute(target, target_ec).lexically_normal();
  if (target_ec) return false;
  std::error_code ec;
  fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
  const fs::recursive_directory_iterator end;
  for (; !ec && it != end; it.increment(ec)) {
    std::error_code type_ec;
    if (!it->is_directory(type_ec) || type_ec) continue;
    std::error_code same_ec;
    if (fs::equivalent(physical_target, it->path(), same_ec) && !same_ec) return true;
  }
  return false;
}

inline bool path_inside(const std::string& path, const std::string& root) {
  std::error_code ec;
  const std::filesystem::path full = std::filesystem::absolute(to_path(path), ec).lexically_normal();
  if (ec) return false;
  const std::filesystem::path base = std::filesystem::absolute(to_path(root), ec).lexically_normal();
  if (ec) return false;
  const std::filesystem::path relative = full.lexically_relative(base);
  return !relative.empty() && !relative.is_absolute() && *relative.begin() != "..";
}

inline void erase_same_path(std::vector<std::string>& paths, const std::string& path) {
  paths.erase(std::remove_if(paths.begin(), paths.end(),
                             [&](const std::string& item) { return same_path(item, path); }),
              paths.end());
}

inline int byte_to_utf16(const std::string& line, size_t bytes) {
  int units = 0;
  for (size_t i = 0; i < bytes && i < line.size();) {
    const unsigned char c = static_cast<unsigned char>(line[i]);
    size_t len = 1;
    if ((c & 0xE0) == 0xC0) {
      len = 2;
    } else if ((c & 0xF0) == 0xE0) {
      len = 3;
    } else if ((c & 0xF8) == 0xF0) {
      len = 4;
    }
    i += len;
    units += len == 4 ? 2 : 1;
  }
  return units;
}

inline size_t utf16_to_byte(const std::string& line, int character) {
  return core::lsp_utf16_to_byte(line, character);
}

inline std::string global_state_path() {
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg)
    return std::string(xdg) + "/quanta/state.json";
  if (const char* home = std::getenv("HOME")) return std::string(home) + "/.config/quanta/state.json";
  return ".quanta-state.json";
}

inline std::string lower_ext(const std::string& path) {
  const size_t dot = path.rfind('.');
  if (dot == std::string::npos) return {};
  std::string ext = path.substr(dot);
  for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  return ext;
}

inline std::string python_expand_value(const std::string& folder, std::string value,
                                       core::Vfs* vfs = nullptr) {
  value.erase(0, value.find_first_not_of(" \t\r\n"));
  if (value.empty()) return {};
  value.erase(value.find_last_not_of(" \t\r\n") + 1);
  for (size_t at = value.find("${workspaceFolder}"); at != std::string::npos;
       at = value.find("${workspaceFolder}"))
    value.replace(at, std::string("${workspaceFolder}").size(), folder);
  if (value.empty()) return {};
  if (value.find('/') == std::string::npos && value.find('\\') == std::string::npos)
    return value;  // 允许直接写 PATH 中的解释器名。
  core::Vfs& v = vfs ? *vfs : core::local_vfs();
  if (v.is_remote()) return v.normalize_path(value, folder);
  if (!to_path(value).is_absolute()) value = from_path(to_path(folder) / to_path(value));
  return from_path(to_path(value).lexically_normal());
}

/// `.quanta/launch.json` 顶层 pythonInterpreter 覆盖（最高优先级）。
inline std::string python_launch_interpreter(const std::string& folder,
                                             core::Vfs* vfs = nullptr) {
  core::Vfs& v = vfs ? *vfs : core::local_vfs();
  std::string text;
  if (!v.read_file(v.join_path(folder, ".quanta/launch.json"), text)) return {};
  std::string err;
  const core::Json doc = core::Json::parse(text, &err);
  if (!err.empty() || !doc.is_object()) return {};
  const core::Json* configured = doc.find("pythonInterpreter");
  if (!configured || !configured->is_string()) return {};
  return python_expand_value(folder, configured->str(), &v);
}

inline std::string python_settings_interpreter(const std::string& folder,
                                               core::Vfs* vfs = nullptr) {
  core::Vfs& v = vfs ? *vfs : core::local_vfs();
  std::string text;
  if (!v.read_file(v.join_path(folder, ".vscode/settings.json"), text)) return {};
  std::string err;
  const core::Json settings = core::Json::parse(text, &err);
  if (!err.empty() || !settings.is_object()) return {};
  const core::Json* configured = settings.find("python.defaultInterpreterPath");
  if (!configured || !configured->is_string()) return {};
  return python_expand_value(folder, configured->str(), &v);
}

inline std::vector<std::string> python_local_venv_candidates(const std::string& folder,
                                                            core::Vfs* vfs = nullptr) {
  std::vector<std::string> out;
  auto add = [&](const std::string& p) {
    if (!p.empty() && std::find(out.begin(), out.end(), p) == out.end()) out.push_back(p);
  };
  core::Vfs& v = vfs ? *vfs : core::local_vfs();
  if (v.is_remote()) {
    for (const char* env_dir : core::kVenvDirNames) {
      const std::string dir_path = v.join_path(folder, env_dir);
      for (const char* bin : {"bin/python", "bin/python3"}) {
        const std::string cand = v.join_path(dir_path, bin);
        if (v.stat(cand).is_regular) {
          add(cand);
          break;
        }
      }
    }
    return out;
  }
  const std::filesystem::path base = to_path(folder);
  for (const char* env_dir : core::kVenvDirNames) {
    const std::filesystem::path dir = base / env_dir;
#ifdef _WIN32
    const std::vector<std::filesystem::path> candidates = {
        dir / "Scripts" / "python.exe",
        dir / "bin" / "python.exe",  // MSYS/MinGW 也使用 POSIX 布局。
        dir / "bin" / "python"};
#else
    const std::vector<std::filesystem::path> candidates = {
        dir / "bin" / "python",
        dir / "bin" / "python3"};
#endif
    for (const auto& candidate : candidates) {
      std::error_code ec;
      if (std::filesystem::is_regular_file(candidate, ec) && !ec) {
        add(from_path(candidate.lexically_normal()));
        break;
      }
    }
  }
  return out;
}

inline std::string python_env_var_interpreter(const char* var_name) {
  const char* raw = std::getenv(var_name);
  if (!raw || !*raw) return {};
  const std::filesystem::path env_dir = to_path(raw);
#ifdef _WIN32
  const std::vector<std::filesystem::path> rels = {
      env_dir / "Scripts" / "python.exe",
      env_dir / "bin" / "python.exe",
      env_dir / "bin" / "python"};
#else
  const std::vector<std::filesystem::path> rels = {
      env_dir / "bin" / "python",
      env_dir / "bin" / "python3"};
#endif
  for (const auto& candidate : rels) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(candidate, ec) && !ec) return from_path(candidate);
  }
  return {};
}

inline std::string python_venv_interpreter(const std::string& folder,
                                           core::Vfs* vfs = nullptr) {
  const std::vector<std::string> found = python_local_venv_candidates(folder, vfs);
  if (!found.empty()) return found.front();
  if (!(vfs && vfs->is_remote())) {
    if (std::string p = python_env_var_interpreter("VIRTUAL_ENV"); !p.empty()) return p;
    if (std::string p = python_env_var_interpreter("CONDA_PREFIX"); !p.empty()) return p;
  }
  return {};
}

inline std::string python_find_in_path(const std::string& name) {
  if (name.empty()) return {};
  const char* raw_path = std::getenv("PATH");
  if (!raw_path || !*raw_path) return {};
#ifdef _WIN32
  constexpr char kSep = ';';
#else
  constexpr char kSep = ':';
#endif
  std::string path = raw_path;
  size_t pos = 0;
  while (pos <= path.size()) {
    size_t end = path.find(kSep, pos);
    if (end == std::string::npos) end = path.size();
    std::string dir = path.substr(pos, end - pos);
    if (!dir.empty()) {
      std::vector<std::string> names{name};
#ifdef _WIN32
      if (lower_ext(name).empty()) {
        names.push_back(name + ".exe");
        names.push_back(name + ".bat");
        names.push_back(name + ".cmd");
      }
#endif
      for (const std::string& candidate_name : names) {
        const std::filesystem::path candidate = to_path(dir) / to_path(candidate_name);
        std::error_code ec;
        if (std::filesystem::is_regular_file(candidate, ec) && !ec) {
#ifndef _WIN32
          // 只接受带可执行位的候选，避免把同名目录/文档当解释器。
          if (::access(candidate.c_str(), X_OK) != 0) continue;
#endif
          return from_path(candidate);
        }
      }
    }
    if (end == path.size()) break;
    pos = end + 1;
  }
  return {};
}

/// 生效的 Python 解释器（未加引号）：launch.json pythonInterpreter > settings > .venv > PATH python3。
inline std::string python_interpreter_value(const std::string& root, core::Vfs* vfs = nullptr) {
  core::Vfs& v = vfs ? *vfs : core::local_vfs();
  const std::string folder =
      v.is_remote()
          ? v.normalize_path(root.empty() ? v.home_dir() : root)
          : from_path(
                std::filesystem::absolute(to_path(root.empty() ? "." : root)).lexically_normal());
  if (std::string value = python_launch_interpreter(folder, &v); !value.empty()) return value;
  if (std::string value = python_settings_interpreter(folder, &v); !value.empty()) return value;
  if (std::string value = python_venv_interpreter(folder, &v); !value.empty()) return value;
  return std::string(v.is_remote() ? "python3" : core::shell::kPython);
}

inline std::string python_launcher(const std::string& root, core::Vfs* vfs = nullptr) {
  const std::string value = python_interpreter_value(root, vfs);
  if (value.find('/') == std::string::npos && value.find('\\') == std::string::npos) return value;
  if (vfs && vfs->is_remote()) return core::shell::posix_quote(value);
  return quote(value);
}

/// 状态栏显示用：PATH 中的裸命令名尽量解析成绝对路径，方便用户看清实际解释器。
inline std::string python_interpreter_display(const std::string& root, core::Vfs* vfs = nullptr) {
  const std::string value = python_interpreter_value(root, vfs);
  if (!(vfs && vfs->is_remote()) && value.find('/') == std::string::npos &&
      value.find('\\') == std::string::npos) {
    const std::string found = python_find_in_path(value);
    if (!found.empty()) return found;
  }
  return value;
}

inline std::vector<std::string> python_interpreter_suggestions(const std::string& root,
                                                             core::Vfs* vfs = nullptr) {
  core::Vfs& v = vfs ? *vfs : core::local_vfs();
  const std::string folder =
      v.is_remote()
          ? v.normalize_path(root.empty() ? v.home_dir() : root)
          : from_path(
                std::filesystem::absolute(to_path(root.empty() ? "." : root)).lexically_normal());
  std::vector<std::string> out;
  auto add = [&](const std::string& item) {
    if (item.empty()) return;
    if (std::find(out.begin(), out.end(), item) == out.end()) out.push_back(item);
  };
  add(python_interpreter_display(folder, &v));
  add(python_launch_interpreter(folder, &v));
  add(python_settings_interpreter(folder, &v));
  for (const std::string& cand : python_local_venv_candidates(folder, &v)) add(cand);
  if (!v.is_remote()) {
    add(python_env_var_interpreter("VIRTUAL_ENV"));
    add(python_env_var_interpreter("CONDA_PREFIX"));
  }
  if (v.is_remote()) {
    add("python3");
    add("python");
  } else {
    add(python_find_in_path(std::string(core::shell::kPython)));
    if (std::string(core::shell::kPython) != "python") add(python_find_in_path("python"));
  }
  return out;
}

}  // namespace ui::ws_detail
