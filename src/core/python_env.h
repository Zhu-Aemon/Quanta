#pragma once

#include <algorithm>
#include <array>
#include <functional>
#include <string>
#include <string_view>

namespace core {

/// 工具可用性探测策略：显式声明，避免平台层用字符串启发式猜命令是否支持 --version。
enum class ToolProbeMode {
  VersionFlag,   // 执行 `<cmd> --version` 判定可用（如 python -m pylsp / ruff / ty）
  ExistsInPath,  // 仅校验可执行文件在 PATH 中存在（如 basedpyright-langserver 无参数会报错退出）
};

/// Python LSP 后端单一描述表（持久化字段为 settings.json 的 `python_lsp`）。
/// 新增后端只需在 kPythonLspChoices 表中登记一行，无需修改 Workspace / Settings / 平台层。
struct PythonLspChoice {
  const char* id;
  const char* label;
  const char* short_label;
  const char* install_hint;
  const char* probe_cmd;
  const char* launch_cmd;
  const char* module_name;    // 非空时优先尝试 `<project_python> -m <module_name>`
  ToolProbeMode probe_mode;
  int auto_priority;          // > 0 表示参与 auto 自动探测，数值越小优先级越高
};

inline constexpr PythonLspChoice kPythonLspChoices[] = {
    {"auto", "自动检测", "自动", "uv tool install basedpyright 或 ty / ruff", "", "", "",
     ToolProbeMode::VersionFlag, 0},
    {"ty", "ty (Rust)", "ty", "uv tool install ty", "ty", "ty server", "",
     ToolProbeMode::VersionFlag, 30},
    {"ruff", "ruff (Rust)", "ruff", "uv tool install ruff", "ruff", "ruff server", "",
     ToolProbeMode::VersionFlag, 50},
    {"basedpyright", "basedpyright", "basedpyright", "uv tool install basedpyright",
     "basedpyright-langserver", "basedpyright-langserver --stdio", "",
     ToolProbeMode::ExistsInPath, 10},
    {"pyright", "pyright", "pyright", "npm install -g pyright",
     "pyright-langserver", "pyright-langserver --stdio", "",
     ToolProbeMode::ExistsInPath, 20},
    {"pylsp", "pylsp", "pylsp", "pip install python-lsp-server", "pylsp", "pylsp", "pylsp",
     ToolProbeMode::VersionFlag, 40},
    {"custom", "自定义命令", "自定义", "填写任意 stdio LSP 启动命令", "", "", "",
     ToolProbeMode::VersionFlag, 0},
};

inline constexpr int kPythonLspChoiceCount =
    static_cast<int>(sizeof(kPythonLspChoices) / sizeof(kPythonLspChoices[0]));

inline std::string normalize_python_lsp_id(std::string_view raw) {
  for (const PythonLspChoice& c : kPythonLspChoices) {
    if (raw == c.id) return c.id;
  }
  return "auto";
}

inline const PythonLspChoice& python_lsp_choice(std::string_view id) {
  for (const PythonLspChoice& c : kPythonLspChoices) {
    if (id == c.id) return c;
  }
  return kPythonLspChoices[0];
}

/// 由选中的后端 id 生成实际显示名称；custom 返回命令首个词或 "custom-lsp"。
inline std::string python_lsp_display_name(std::string_view id, std::string_view custom_cmd = {}) {
  if (id == "custom") {
    size_t b = 0;
    while (b < custom_cmd.size() && (custom_cmd[b] == ' ' || custom_cmd[b] == '\t')) ++b;
    size_t e = b;
    while (e < custom_cmd.size() && custom_cmd[e] != ' ' && custom_cmd[e] != '\t') ++e;
    if (e > b) return std::string(custom_cmd.substr(b, e - b));
    return "custom-lsp";
  }
  if (id == "auto") return "Python LSP";
  return python_lsp_choice(id).short_label;
}

inline std::string python_lsp_auto_order_text(std::string_view sep = " > ") {
  std::array<const PythonLspChoice*, kPythonLspChoiceCount> ordered{};
  int count = 0;
  for (int i = 0; i < kPythonLspChoiceCount; ++i) {
    if (kPythonLspChoices[i].auto_priority > 0) ordered[count++] = &kPythonLspChoices[i];
  }
  for (int i = 1; i < count; ++i) {
    const PythonLspChoice* cur = ordered[i];
    int j = i - 1;
    while (j >= 0 && ordered[j]->auto_priority > cur->auto_priority) {
      ordered[j + 1] = ordered[j];
      --j;
    }
    ordered[j + 1] = cur;
  }
  std::string out;
  for (int i = 0; i < count; ++i) {
    if (i > 0) out += sep;
    out += ordered[i]->short_label;
  }
  return out;
}

/// 判定给定解释器路径对应的虚拟环境是否包含任意标准标记文件（统一本地与远端 VFS）。
inline constexpr const char* kVenvMarkers[] = {
    "pyvenv.cfg", "conda-meta", "bin/activate", "bin/activate.nu",
    "Scripts/activate.bat", "Scripts/Activate.ps1",
};

/// Python LSP 运行期单一事实源，防止 Workspace / Settings / 状态栏之间状态漂移。
struct PythonLspStatus {
  std::string configured_id = "auto";
  std::string configured_custom_cmd;
  std::string active_label = "Python LSP";
  std::string active_command;
  std::string status_text;
};

struct PythonLspResolution {
  bool ok = false;
  bool used_fallback = false;
  std::string id;
  std::string label;
  std::string command;
  std::string status_text;
  std::string fallback_toast;
  std::string error_toast;
};

namespace detail {

inline std::string trim_lsp_cmd(std::string_view raw) {
  const size_t b = raw.find_first_not_of(" \t\r\n");
  if (b == std::string_view::npos) return {};
  const size_t e = raw.find_last_not_of(" \t\r\n");
  return std::string(raw.substr(b, e - b + 1));
}

inline bool try_resolve_spec(
    const PythonLspChoice& spec, const std::string& py_launcher,
    const std::function<bool(const std::string&, ToolProbeMode)>& probe,
    bool emit_module_fallback, PythonLspResolution& out) {
  if (spec.module_name && *spec.module_name != '\0' && !py_launcher.empty()) {
    const std::string mod_cmd = py_launcher + " -m " + spec.module_name;
    if (probe(mod_cmd, ToolProbeMode::VersionFlag)) {
      out.ok = true;
      out.id = spec.id;
      out.label = spec.short_label;
      out.command = mod_cmd;
      out.status_text = "当前生效：" + mod_cmd;
      return true;
    }
  }
  if (spec.probe_cmd && *spec.probe_cmd != '\0' && probe(spec.probe_cmd, spec.probe_mode)) {
    out.ok = true;
    out.id = spec.id;
    out.label = spec.short_label;
    out.command = spec.launch_cmd;
    out.status_text = "当前生效：" + out.command;
    if (emit_module_fallback && spec.module_name && *spec.module_name != '\0' &&
        !py_launcher.empty()) {
      out.used_fallback = true;
      out.fallback_toast =
          "项目解释器未安装 " + std::string(spec.short_label) + "，已回退系统 " +
          std::string(spec.short_label) + "；建议在项目环境执行 " + py_launcher + " -m " +
          spec.install_hint;
    }
    return true;
  }
  return false;
}

}  // namespace detail

/// 纯后端解析器：完全数据驱动地按 kPythonLspChoices 与 auto_priority 选择可用后端。
/// `has_probe` 为 false 时表示调用方未注入预检器（单测/直启场景），auto 模式默认回落 pylsp。
inline PythonLspResolution resolve_python_lsp(
    std::string_view pref_raw, std::string_view custom_cmd_raw,
    const std::string& py_launcher, bool has_probe,
    const std::function<bool(const std::string&, ToolProbeMode)>& probe_fn) {
  PythonLspResolution out;
  const std::string pref = normalize_python_lsp_id(pref_raw);
  out.id = pref;
  if (pref == "custom") {
    const std::string cmd = detail::trim_lsp_cmd(custom_cmd_raw);
    if (cmd.empty()) {
      out.label = "自定义 LSP";
      out.status_text = "未配置自定义命令，请点击右侧「编辑…」填写 stdio 启动命令";
      out.error_toast = "Python LSP 设为自定义命令，但命令为空；请在设置面板填写启动命令";
      return out;
    }
    out.ok = true;
    out.label = python_lsp_display_name(pref, cmd);
    out.command = cmd;
    out.status_text = "当前生效：" + cmd;
    return out;
  }

  auto probe = [&](const std::string& cmd, ToolProbeMode mode) {
    return !has_probe || (probe_fn && probe_fn(cmd, mode));
  };

  if (pref == "auto") {
    if (!has_probe) {
      const PythonLspChoice& def = python_lsp_choice("pylsp");
      out.ok = true;
      out.id = def.id;
      out.label = def.short_label;
      out.command = py_launcher + " -m " + def.module_name;
      out.status_text = "当前生效：" + out.command;
      return out;
    }
    std::array<const PythonLspChoice*, kPythonLspChoiceCount> ordered{};
    int count = 0;
    for (int i = 0; i < kPythonLspChoiceCount; ++i) {
      if (kPythonLspChoices[i].auto_priority > 0) ordered[count++] = &kPythonLspChoices[i];
    }
    for (int i = 1; i < count; ++i) {
      const PythonLspChoice* cur = ordered[i];
      int j = i - 1;
      while (j >= 0 && ordered[j]->auto_priority > cur->auto_priority) {
        ordered[j + 1] = ordered[j];
        --j;
      }
      ordered[j + 1] = cur;
    }
    for (int i = 0; i < count; ++i) {
      if (detail::try_resolve_spec(*ordered[i], py_launcher, probe, true, out)) return out;
    }
  } else {
    const PythonLspChoice& spec = python_lsp_choice(pref);
    if (detail::try_resolve_spec(spec, py_launcher, probe, true, out)) return out;
  }

  const PythonLspChoice& ch = python_lsp_choice(pref);
  out.label = python_lsp_display_name(pref);
  out.status_text = std::string("未检测到 ") + ch.label + " · 参考安装：" + ch.install_hint;
  if (pref == "auto" || pref == "pylsp") {
    out.error_toast =
        "Python 语言服务器不可用：项目解释器 " + py_launcher +
        " 未安装 pylsp，PATH 中也没有 " + python_lsp_auto_order_text(" / ") + "；可运行 " +
        py_launcher +
        " -m pip install python-lsp-server 或 uv tool install basedpyright，"
        "或在 .vscode/settings.json 设置 python.defaultInterpreterPath";
  } else {
    out.error_toast = std::string("Python 语言服务器不可用：未找到 ") + ch.label + "（" +
                      ch.install_hint + "）；可在设置面板切换后端";
  }
  return out;
}

/// 工作区根下按 VS Code 习惯自动探测的虚拟环境目录名（顺序即优先级）。
inline constexpr const char* kVenvDirNames[] = {
    ".venv", "venv", ".conda", "env", ".env", ".virtualenv", "virtualenv",
};

/// 判定给定解释器路径是否来自虚拟环境/Conda，并返回环境根目录（否则返回空）。
/// 例：`/repo/.venv/bin/python` → `/repo/.venv`；`C:\repo\.venv\Scripts\python.exe` → `C:\repo\.venv`。
inline std::string venv_dir_from_python_path(std::string_view python_path) {
  if (python_path.empty()) return {};
  const auto is_sep = [](char c) { return c == '/' || c == '\\'; };
  size_t end = python_path.size();
  while (end > 0 && is_sep(python_path[end - 1])) --end;
  const size_t last_sep = python_path.find_last_of("/\\", end > 0 ? end - 1 : 0);
  if (last_sep == std::string_view::npos || last_sep == 0) return {};
  const size_t dir_sep = python_path.find_last_of("/\\", last_sep - 1);
  if (dir_sep == std::string_view::npos) return {};
  std::string_view parent = python_path.substr(dir_sep + 1, last_sep - dir_sep - 1);
  std::string parent_lower(parent);
  for (char& ch : parent_lower) {
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  }
  if (parent_lower != "bin" && parent_lower != "scripts") return {};
  std::string_view env_dir = python_path.substr(0, dir_sep);
  // 排除系统 Python 前缀，绝不把 /usr/bin/python3 或 /opt/homebrew/bin/python3 误判成虚拟环境。
  std::string env_norm(env_dir);
  for (char& ch : env_norm) {
    if (ch == '\\') ch = '/';
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  }
  while (env_norm.size() > 1 && env_norm.back() == '/') env_norm.pop_back();
  if (env_norm.empty() || env_norm == "/" || env_norm == "/usr" || env_norm == "/usr/local" ||
      env_norm == "/opt/homebrew" || env_norm == "/opt/local" ||
      env_norm == "/library/developer/commandlinetools/usr" ||
      (env_norm.size() >= 7 && env_norm.substr(env_norm.size() - 7) == "/.local")) {
    return {};
  }
  return std::string(env_dir);
}

}  // namespace core
