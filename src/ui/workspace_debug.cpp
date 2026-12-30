#include "ui/workspace_internal.h"

#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <utility>

#include "core/build.h"
#include "core/file.h"
#include "core/ipython_bridge.h"
#include "core/languages/language.h"
#include "core/launch_config.h"
#include "core/ports.h"

namespace ui {
using namespace ws_detail;

namespace {
std::string compiler_temp_env(const std::string& directory, bool remote) {
  return core::shell::target_env_prefix(remote, "TMPDIR", directory) +
         core::shell::target_env_prefix(remote, "TEMP", directory) +
         core::shell::target_env_prefix(remote, "TMP", directory);
}

std::string make_task_command(const core::Json& task, const std::string& root,
                              const std::string& file_path, core::Vfs& vfs,
                              const std::map<std::string, std::string>* inputs = nullptr) {
  const core::Json* command = task.find("command");
  if (!command || !command->is_string()) return {};
  const bool remote = vfs.is_remote();
  const std::string folder = vfs.normalize_path(root);
  const std::string folder_name = vfs.filename(folder);
  const std::string file_dir = vfs.parent_path(file_path);
  const std::string file_base = vfs.filename(file_path);
  const size_t dot = file_base.rfind('.');
  const std::string file_stem =
      (dot == std::string::npos || dot == 0) ? file_base : file_base.substr(0, dot);
  const std::string file_ext =
      (dot == std::string::npos || dot == 0) ? std::string() : file_base.substr(dot);
  auto expand = [&](std::string v) {
    const std::pair<const char*, const std::string*> vars[] = {
        {"${workspaceFolder}", &folder},
        {"${workspaceFolderBasename}", &folder_name},
        {"${fileDirname}", &file_dir},
        {"${fileBasenameNoExtension}", &file_stem},
        {"${fileBasename}", &file_base},
        {"${fileExtname}", &file_ext},
        {"${file}", &file_path}};
    for (const auto& [key, value] : vars) {
      for (size_t at = v.find(key); at != std::string::npos; at = v.find(key))
        v.replace(at, std::string(key).size(), *value);
    }
    if (inputs) {
      for (const auto& [id, value] : *inputs) {
        const std::string key = "${input:" + id + "}";
        for (size_t at = v.find(key); at != std::string::npos; at = v.find(key))
          v.replace(at, key.size(), value);
      }
    }
    return v;
  };
  std::string cmd = expand(command->str());
  if (const core::Json* args = task.find("args"); args && args->array_items()) {
    for (const core::Json& arg : *args->array_items())
      if (arg.is_string()) cmd += " " + core::shell::target_quote(remote, expand(arg.str()));
  }
  std::string task_cwd = folder;  // VS Code 未指定 cwd 时默认在工作区根执行。
  std::string task_env;
  if (const core::Json* options = task.find("options")) {
    if (const core::Json* cwd = options->find("cwd"); cwd && cwd->is_string()) {
      task_cwd = vfs.normalize_path(expand(cwd->str()), folder);
    }
    // envFile 里的变量先垫底，options.env 再覆盖（和 VS Code 一致）。
    if (const core::Json* env_file = options->find("envFile");
        env_file && env_file->is_string()) {
      const std::string path = vfs.normalize_path(expand(env_file->str()), folder);
      std::string content;
      if (vfs.read_file(path, content)) {
        size_t pos = 0;
        while (pos < content.size()) {
          const size_t eol = content.find('\n', pos);
          std::string line = content.substr(
              pos, eol == std::string::npos ? std::string::npos : eol - pos);
          pos = eol == std::string::npos ? content.size() : eol + 1;
          if (!line.empty() && line.back() == '\r') line.pop_back();
          const size_t begin = line.find_first_not_of(" \t");
          if (begin == std::string::npos || line[begin] == '#') continue;
          const size_t eq = line.find('=', begin);
          if (eq == std::string::npos) continue;
          std::string name = line.substr(begin, eq - begin);
          const size_t name_end = name.find_last_not_of(" \t");
          if (name_end == std::string::npos) continue;
          name.resize(name_end + 1);
          std::string value = line.substr(eq + 1);
          const size_t value_begin = value.find_first_not_of(" \t");
          value = value_begin == std::string::npos ? std::string() : value.substr(value_begin);
          if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') &&
              value.back() == value.front())
            value = value.substr(1, value.size() - 2);
          task_env += core::shell::target_env_prefix(remote, name, value);
        }
      }
    }
    if (const core::Json* env = options->find("env"); env && env->object_items()) {
      for (const auto& [name, value] : *env->object_items())
        if (value.is_string())
          task_env += core::shell::target_env_prefix(remote, name, expand(value.str()));
    }
  }
  return core::shell::target_in_dir(remote, task_cwd, task_env + cmd);
}
/// Python 连管道时按系统代码页输出（中文 Windows 上是 GBK），而输出面板和 REPL
/// 全程按 UTF-8 处理；显式要求解释器输出 UTF-8，否则 print 中文全是乱码。
std::string python_utf8_env(bool remote) {
  return core::shell::target_env_prefix(remote, "PYTHONIOENCODING", "utf-8");
}

std::string lower_copy(std::string value) {
  for (char& c : value) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return value;
}

std::string trim_simple(const std::string& v) {
  const size_t a = v.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return {};
  const size_t b = v.find_last_not_of(" \t\r\n");
  return v.substr(a, b - a + 1);
}

bool is_python_path(const std::string& path) {
  const std::string ext = lower_copy(lower_ext(path));
  return ext == ".py" || ext == ".ipy";
}

std::string expand_workspace_vars(std::string value, const std::string& root,
                                  core::Vfs* vfs = nullptr) {
  const std::string folder =
      vfs ? vfs->normalize_path(root.empty() ? vfs->home_dir() : root)
          : absolute_path(root.empty() ? "." : root);
  const std::string folder_name = vfs ? vfs->filename(folder)
                                      : from_path(to_path(folder).filename());
  const std::pair<const char*, const std::string*> vars[] = {
      {"${workspaceFolderBasename}", &folder_name},
      {"${workspaceFolder}", &folder},
  };
  for (const auto& [key, replacement] : vars) {
    const std::string needle(key);
    for (size_t at = value.find(needle); at != std::string::npos; at = value.find(needle))
      value.replace(at, needle.size(), *replacement);
  }
  return value;
}

std::string resolve_config_path(const std::string& root, const std::string& raw,
                                core::Vfs* vfs = nullptr) {
  if (raw.empty()) return {};
  const std::string expanded = expand_workspace_vars(raw, root, vfs);
  if (vfs) return vfs->normalize_path(expanded, root.empty() ? vfs->home_dir() : root);
  std::filesystem::path path = to_path(expanded);
  if (path.is_relative()) path = to_path(root.empty() ? "." : root) / path;
  return absolute_path(from_path(path.lexically_normal()));
}

std::string config_cmake_lists_path(const std::string& root, const std::string& raw,
                                    core::Vfs* vfs = nullptr) {
  std::string path = resolve_config_path(root, raw, vfs);
  if (path.empty()) return {};
  if (vfs) {
    if (vfs->stat(path).is_dir) path = vfs->join_path(path, "CMakeLists.txt");
    return vfs->normalize_path(path);
  }
  std::error_code ec;
  if (std::filesystem::is_directory(io_path(path), ec) && !ec)
    path = from_path(to_path(path) / "CMakeLists.txt");
  return absolute_path(path);
}

std::string path_change_stamp(const std::string& path) {
  // 用小文件内容哈希做变更戳：Windows/部分文件系统的 mtime 粒度较粗，
  // 同长度快速改写时仅看 size:mtime 会漏掉变化，导致状态栏不刷新。
  std::ifstream in(io_path(path), std::ios::binary);
  if (!in) return "-";
  const std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  uint64_t hash = 1469598103934665603ull;
  for (const unsigned char c : data) {
    hash ^= c;
    hash *= 1099511628211ull;
  }
  return std::to_string(data.size()) + ":" + std::to_string(hash);
}

std::string generic_path_label(const std::filesystem::path& path) {
  const std::u8string u8 = path.generic_u8string();
  return std::string(u8.begin(), u8.end());
}

std::string dir_change_stamp(const std::string& path) {
  std::error_code ec;
  const auto mtime = std::filesystem::last_write_time(io_path(path), ec);
  if (ec) return "-";
  return std::to_string(static_cast<long long>(mtime.time_since_epoch().count()));
}

std::string cmake_project_label(const std::string& root, const std::string& cmake_lists) {
  if (cmake_lists.empty()) return ".";
  // POSIX 绝对路径（含远端 SSH 路径，Windows 客户端也走这里）不能交给本地 fs，避免盘符/反斜杠。
  if (!root.empty() && root.front() == '/' && cmake_lists.front() == '/') {
    const std::string rel = core::posix_relative(core::posix_parent(cmake_lists), root);
    if (!rel.empty() && rel != ".") return rel;
    const std::string base = core::posix_filename(root);
    return base.empty() ? "." : base;
  }
  const std::filesystem::path rel =
      to_path(cmake_lists).parent_path().lexically_relative(to_path(root));
  std::string text = generic_path_label(rel);
  if (text.empty() || text == ".") {
    const std::string base = from_path(to_path(root).filename());
    return base.empty() ? "." : base;
  }
  return text;
}

std::vector<std::pair<std::string, std::string>> parse_env_file(const std::string& path) {
  std::vector<std::pair<std::string, std::string>> env;
  if (path.empty()) return env;
  std::ifstream in(io_path(path));
  if (!in) return env;
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const size_t begin = line.find_first_not_of(" \t");
    if (begin == std::string::npos || line[begin] == '#') continue;
    const size_t eq = line.find('=', begin);
    if (eq == std::string::npos) continue;
    std::string key = line.substr(begin, eq - begin);
    const size_t key_end = key.find_last_not_of(" \t");
    if (key_end == std::string::npos) continue;
    key.resize(key_end + 1);
    std::string value = line.substr(eq + 1);
    const size_t value_begin = value.find_first_not_of(" \t");
    value = value_begin == std::string::npos ? std::string() : value.substr(value_begin);
    if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') &&
        value.back() == value.front())
      value = value.substr(1, value.size() - 2);
    env.emplace_back(std::move(key), std::move(value));
  }
  return env;
}

void set_env_entry(std::vector<std::pair<std::string, std::string>>& env,
                   const std::string& name, const std::string& value) {
  for (auto& item : env) {
    if (item.first == name) {
      item.second = value;
      return;
    }
  }
  env.emplace_back(name, value);
}

void collect_python_files(const std::string& dir, int depth, std::vector<std::string>& out) {
  if (depth > 8 || out.size() >= 200) return;
  std::error_code ec;
  std::filesystem::directory_iterator it(io_path(dir),
                                         std::filesystem::directory_options::skip_permission_denied,
                                         ec), end;
  for (; !ec && it != end; it.increment(ec)) {
    std::error_code entry_ec;
    const std::string name = from_path(it->path().filename());
    if (it->is_directory(entry_ec) && !entry_ec) {
      if (name.empty() || name[0] == '.') continue;
      const std::string low = lower_copy(name);
      if (low == "build" || low == "out" || low == "node_modules" || low == "__pycache__" ||
          low == "venv" || low == "cmakefiles" || low.rfind("build-", 0) == 0 ||
          low.rfind("build_", 0) == 0 || low.rfind("cmake-build-", 0) == 0)
        continue;
      collect_python_files(from_path(it->path()), depth + 1, out);
    } else if (it->is_regular_file(entry_ec) && !entry_ec && is_python_path(name)) {
      out.push_back(absolute_path(from_path(it->path())));
    }
  }
}

}  // namespace


namespace {
// JSON 字符串字面量和 Python 的字符串字面量基本兼容，够 exec() 用
std::string quote_for_python(const std::string& text) {
  std::string out = "\"";
  for (const char c : text) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(c);
    } else if (c == '\n') {
      out += "\\n";
    } else if (c == '\r') {
      out += "\\r";
    } else if (c == '\t') {
      out += "\\t";
    } else {
      out.push_back(c);
    }
  }
  out.push_back('"');
  return out;
}
}  // namespace


void Workspace::restart_terminal_if_dead(int idx) {
  if (idx < 0 || idx >= static_cast<int>(terms_.size())) return;
  Terminal& tm = *terms_[static_cast<size_t>(idx)];
  if (tm.running()) return;
  // 旧 shell 没读走的输入先扔掉，绝不能喂给重启后的 shell。
  std::string discarded;
  tm.take_input(discarded);
  if (idx < static_cast<int>(term_pending_.size()))
    term_pending_[static_cast<size_t>(idx)] = 1;
}


void Workspace::activate_bottom(int which) {
  if (which == 1006) {  // 新建终端
    term_new_tab();
    return;
  }
  if (which == 1007) {  // 拆分 / 合并终端
    toggle_term_split();
    return;
  }
  if (which == 1005) {  // 窄面板下的终端下拉列表
    term_list_open_ = !term_list_open_;
    return;
  }
  if (which == 1003) {  // 最大化 / 还原面板
    panel_max_ = !panel_max_;
    layout_views();
    return;
  }
  if (which == 1004) {  // 收起面板
    hide_bottom();
    return;
  }
  const int terms = term_tab_count();
  if (which < terms) {
    if (term_split_on() && (which == term_active_ || which == term_split_)) {
      // 分屏状态下点左或右窗格只切焦点，绝不左右对调位置。
      term_focus_right_ = (which == term_split_);
    } else if (which != term_active_) {
      term_active_ = which;
      term_split_ = -1;
      term_focus_right_ = false;
    }
    sync_term_views();
    restart_terminal_if_dead(which);
    if (term_split_on()) restart_terminal_if_dead(term_split_);
    panel_.set_visible(false);
    debug_out_.set_visible(false);
    problems_view_.set_visible(false);
    ports_view_.set_visible(false);
    set_focus(FocusArea::Terminal);
  } else if (which == 1000) {
    const bool already = panel_.visible();
    term().set_visible(false);
    if (term_focused()) set_focus(FocusArea::Editor);
    if (debug_console_focused()) set_focus(FocusArea::Editor);
    debug_out_.set_visible(false);
    problems_view_.set_visible(false);
    ports_view_.set_visible(false);
    panel_.set_visible(!already);
  } else if (which == 1001) {
    const bool already = problems_view_.visible();
    term().set_visible(false);
    if (term_focused()) set_focus(FocusArea::Editor);
    if (debug_console_focused()) set_focus(FocusArea::Editor);
    panel_.set_visible(false);
    debug_out_.set_visible(false);
    ports_view_.set_visible(false);
    problems_view_.set_visible(!already);
    if (!already) refresh_problems();
  } else if (which == 1002) {
    const bool already = ports_view_.visible();
    term().set_visible(false);
    if (term_focused()) set_focus(FocusArea::Editor);
    if (debug_console_focused()) set_focus(FocusArea::Editor);
    panel_.set_visible(false);
    debug_out_.set_visible(false);
    problems_view_.set_visible(false);
    ports_view_.set_visible(!already);
    if (!already) refresh_ports();
  } else if (which == 1008) {
    const bool already = debug_out_.visible();
    term().set_visible(false);
    if (term_focused()) set_focus(FocusArea::Editor);
    panel_.set_visible(false);
    problems_view_.set_visible(false);
    ports_view_.set_visible(false);
    debug_out_.set_visible(!already);
    if (!already)
      set_focus(FocusArea::DebugConsole);
    else if (debug_console_focused())
      set_focus(FocusArea::Editor);
  }
  layout_views();
}


Workspace::ReplLaunch Workspace::repl_launch_command(bool simple_prompt,
                                                    const std::string& bridge_override) {
  const std::string python = python_launcher(root_dir_, vfs_);
  std::string bin;
  bool ipython = false;
  // 运行/调试/pylsp 都走项目解释器（settings/launch.json/.venv）；IPython 也必须一致，
  // 否则项目 .venv 里的 pandas 等包在控制台里 import 不到。
  if (tool_checker && tool_checker(python + " -m IPython")) {
    bin = python + " -m IPython";
    ipython = true;
  } else {
    std::vector<std::string> candidates;
    const std::string ipy_pref = std::string(is_remote() ? "ipython3" : core::shell::kIpython);
    for (const std::string& candidate : {ipy_pref, std::string("ipython"), std::string("ipython3")}) {
      if (std::find(candidates.begin(), candidates.end(), candidate) != candidates.end()) continue;
      candidates.push_back(candidate);
      if (tool_checker && tool_checker(candidate)) {
        bin = candidate;
        ipython = true;
        break;
      }
    }
    if (ipython) notify("项目解释器未安装 IPython，回退到系统 IPython");
  }
  if (!ipython) {
    // 没有 IPython 时退回纯 Python 交互模式，绝不能附加 --no-banner 之类魔法参数。
    bin = python + " -i";
    notify("未找到 IPython，使用项目解释器交互模式");
  }
  const std::string ipydir = is_remote()
                                 ? vfs_ref().join_path(vfs_ref().home_dir(), ".cache/quanta/ipython")
                                 : core::cache_dir() + "/ipython";
  std::string bridge_dir;
  // 纯 Python -i 回退没有 IPython 启动脚本可加载，不安装桥接也不留 bridge 目录给 UI 空等。
  if (ipython) {
    std::string bridge_error;
    if (!core::install_ipython_bridge(root_dir_, ipydir, bridge_dir, &bridge_error, &vfs_ref(),
                                      bridge_override)) {
      bridge_dir.clear();
      const std::string message = "IPython 数据桥接安装失败：" + bridge_error;
      std::fprintf(stderr, "%s\n", message.c_str());
      notify(message);
    }
  }
  std::string env = python_utf8_env(is_remote()) +
                    core::shell::target_env_prefix(is_remote(), "IPYTHONDIR", ipydir);
  if (ipython) {
    if (!bridge_dir.empty())
      env += core::shell::target_env_prefix(is_remote(), "QUANTA_BRIDGE_DIR", bridge_dir);
    const std::string mpldir =
        is_remote() ? vfs_ref().join_path(vfs_ref().home_dir(), ".cache/quanta/matplotlib")
                    : core::cache_dir() + "/matplotlib";
    env += core::shell::target_env_prefix(is_remote(), "MPLCONFIGDIR", mpldir);
    const bool popup_plots = settings_.ipython_plot_mode() == "popup";
    if (!popup_plots) env += core::shell::target_env_prefix(is_remote(), "MPLBACKEND", "Agg");
    env += core::shell::target_env_prefix(
        is_remote(), "QUANTA_IPYTHON_PLOT_MODE", popup_plots ? "popup" : "inline");
#ifndef _WIN32
    // 非 Windows 通过 ACK 等 Quanta 行内插图完成后再放行下一个提示符。
    env += core::shell::target_env_prefix(is_remote(), "QUANTA_INLINE_ACK", "1");
#endif
  }
  if (ipython) {
    // 显式指定配置目录并用 exec_files 加载桥接脚本：不依赖 Windows/IPython 版本对
    // IPYTHONDIR/profile_default/startup 的自动发现，保证 Agg/图捕获/变量快照一定生效。
    bin += " --ipython-dir=" +
           core::shell::target_quote(is_remote(), ipydir);
    if (!bridge_dir.empty()) {
      bin += " --InteractiveShellApp.exec_files=" +
             core::shell::target_quote(
                 is_remote(), ipydir + "/profile_default/startup/00_quanta_bridge.py");
    }
#ifdef _WIN32
    // Windows 本地 ConPTY 下 prompt_toolkit 会整屏重绘历史，把插在 Out 与提示符之间的行内图覆盖掉；
    // 改用 --simple-prompt 后 IPython 逐行输出，图片可正常留在 console 输出里并随历史滚动。
    const bool use_simple_prompt = simple_prompt || !is_remote();
#else
    const bool use_simple_prompt = simple_prompt;
#endif
    bin += use_simple_prompt ? " --simple-prompt --no-banner --no-confirm-exit"
                             : " --no-banner --no-confirm-exit";
  }
  // 让 IPython 退出时 shell 也一起退出，平台层才能用 running() 可靠检测控制台已结束。
  return ReplLaunch{core::shell::exec_or_exit(env, bin), ipython, bridge_dir};
}


void Workspace::ensure_ipy_console_terminal(IpythonConsole& console) {
  if (!console.term) {
    console.term = std::make_unique<Terminal>();
    console.term->set_clipboard(clipboard_);
    console.term->set_show_header(false);
    console.term->set_suppress_row_resize(true);
    console.term->set_metrics(adv_, adv_wide_, lh_, asc_);
  }
  if (console.shell_id <= 0) console.shell_id = term_next_id_++;
}

Workspace::IpythonConsole* Workspace::ipy_at(int index) {
  if (index < 0 || index >= static_cast<int>(ipython_consoles_.size())) return nullptr;
  return ipython_consoles_[static_cast<size_t>(index)].get();
}

const Workspace::IpythonConsole* Workspace::ipy_at(int index) const {
  if (index < 0 || index >= static_cast<int>(ipython_consoles_.size())) return nullptr;
  return ipython_consoles_[static_cast<size_t>(index)].get();
}

void Workspace::sync_active_ipython() {
  IpythonConsole* console = ipy_active();
  ipython_term_ = console ? console->term.get() : nullptr;
  ipython_bridge_dir_ = console ? console->bridge_dir : std::string();
  repl_ipython_ = console ? console->ipython_mode : false;
}

void Workspace::ensure_ipython_terminal() {
  if (ipython_consoles_.empty()) {
    auto console = std::make_unique<IpythonConsole>();
    if (ipython_title_seq_ <= 0) ipython_title_seq_ = 1;
    console->title = "IPython";
    ensure_ipy_console_terminal(*console);
    ipython_consoles_.push_back(std::move(console));
    active_ipython_ = 0;
    sync_active_ipython();
  } else if (!ipy_active()) {
    active_ipython_ = 0;
    sync_active_ipython();
  }
  for (auto& console : ipython_consoles_) ensure_ipy_console_terminal(*console);
  layout_views();
}


void Workspace::new_ipython_console() {
  if (panel_right_) panel_right_ = false;
  if (sidebar_right_) sidebar_right_ = false;
  ipython_panel_open_ = true;
  auto console = std::make_unique<IpythonConsole>();
  ++ipython_title_seq_;
  console->title = "IPython " + std::to_string(ipython_title_seq_);
  ensure_ipy_console_terminal(*console);
  // 第一个控制台沿用工作区默认桥接目录（兼容既有数据面板路径）；其余控制台各用独立子目录。
  const std::string base =
      core::ipython_bridge_dir(root_dir_.empty() ? "." : root_dir_, &vfs_ref());
  console->bridge_override = base + "/console_" + std::to_string(console->shell_id);
  ipython_consoles_.push_back(std::move(console));
  active_ipython_ = static_cast<int>(ipython_consoles_.size()) - 1;
  ++ipy_comp_seq_;
  close_ipython_completion();
  ipython_selecting_ = false;
  sync_active_ipython();
  data_tick_dir_.clear();
  data_panel_.clear();
  data_tick_content_.clear();
  data_tick_content_valid_ = false;
  data_tick_oversize_ = false;
  start_ipython_console(true);
  set_focus(FocusArea::Ipython);
  full_repaint_ = true;
  layout_views();
}


void Workspace::switch_ipython_console(int index) {
  if (index < 0 || index >= static_cast<int>(ipython_consoles_.size()) ||
      index == active_ipython_)
    return;
  ++ipy_comp_seq_;
  close_ipython_completion();
  ipython_selecting_ = false;
  active_ipython_ = index;
  sync_active_ipython();
  data_tick_dir_.clear();
  ++data_poll_gen_;
  data_poll_needed_ = true;
  data_poll_next_ms_ = 0.0;
  data_tick_content_.clear();
  data_tick_content_valid_ = false;
  data_tick_oversize_ = false;
  data_panel_.clear();
  full_repaint_ = true;
  layout_views();
}


void Workspace::close_ipython_console(int index) {
  if (index < 0 || index >= static_cast<int>(ipython_consoles_.size())) return;
  IpythonConsole& closing = *ipython_consoles_[static_cast<size_t>(index)];
  if (closing.term) {
    std::string discarded;
    closing.term->take_input(discarded);
    closing.term->clear();
    closing.term->set_running(false);
    closing.term->set_visible(false);
  }
  ipython_consoles_.erase(ipython_consoles_.begin() + index);
  ++ipy_comp_seq_;
  close_ipython_completion();
  ipython_selecting_ = false;
  if (ipython_consoles_.empty()) {
    active_ipython_ = -1;
    sync_active_ipython();
    data_tick_dir_.clear();
    ++data_poll_gen_;
    data_poll_needed_ = true;
    data_panel_.clear();
    data_tick_content_.clear();
    data_tick_content_valid_ = false;
    data_tick_oversize_ = false;
    if (ipython_panel_open_)
      close_ipython_panel();
    else
      layout_views();
  } else {
    if (active_ipython_ < 0 || active_ipython_ >= static_cast<int>(ipython_consoles_.size()))
      active_ipython_ = 0;
    else if (index < active_ipython_)
      --active_ipython_;
    else if (index == active_ipython_)
      active_ipython_ =
          std::min(active_ipython_, static_cast<int>(ipython_consoles_.size()) - 1);
    sync_active_ipython();
    data_tick_dir_.clear();
    ++data_poll_gen_;
    data_poll_needed_ = true;
    data_poll_next_ms_ = 0.0;
    data_tick_content_.clear();
    data_tick_content_valid_ = false;
    data_tick_oversize_ = false;
    data_panel_.clear();
    full_repaint_ = true;
    layout_views();
  }
}


void Workspace::rename_ipython_console(int index, const std::string& title) {
  IpythonConsole* console = ipy_at(index);
  if (!console) return;
  const size_t first = title.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) return;
  const size_t last = title.find_last_not_of(" \t\r\n");
  console->title = title.substr(first, last - first + 1);
  full_repaint_ = true;
  layout_views();
}


const std::string& Workspace::ipython_console_title(int index) const {
  static const std::string empty;
  const IpythonConsole* console = ipy_at(index);
  return console ? console->title : empty;
}


void Workspace::start_ipython_console(bool clear_terminal) {
  ensure_ipython_terminal();
  IpythonConsole* console = ipy_active();
  if (!console || !console->term) return;
  if (clear_terminal) {
    // 旧 shell 没读走的输入/旧 payload 必须先丢掉，避免喂给重启后的新 shell。
    std::string discarded;
    console->term->take_input(discarded);
    console->term->clear();
    console->inline_files.clear();
  }
  console->term->set_metrics(adv_, adv_wide_, lh_, asc_);
  const ReplLaunch launch = repl_launch_command(false, console->bridge_override);
  console->ipython_mode = launch.ipython;
  console->bridge_dir = launch.bridge_dir;
  console->marker_buf.clear();
  sync_active_ipython();
  // 重启会清掉桥接目录里的旧快照，界面上的旧变量和图不能继续留着。
  ++data_poll_gen_;
  data_poll_needed_ = true;
  data_panel_.clear();
  data_tick_dir_.clear();
  data_tick_content_.clear();
  data_tick_content_valid_ = false;
  data_tick_oversize_ = false;
  console->term->feed("\x1b]0;" + console->title + "\x07");
  // 启动命令走 IShell::start(..., command) 直接以 /bin/sh -c 启动，避免交互式 shell 把整行命令与提示符回显两次。
  console->launch_command = launch.command;
  console->term->set_running(false);
  console->kill_requested = true;  // 平台层先停掉可能仍在跑的旧 shell，再启动新会话
  console->pending_start = true;
  ipython_selecting_ = false;
  full_repaint_ = true;
  layout_views();
}


void Workspace::open_ipython_panel(bool focus_console) {
  // 右侧 dock 与底部面板/侧边栏停靠右侧互斥，避免同一列叠两层。
  if (panel_right_) panel_right_ = false;
  if (sidebar_right_) sidebar_right_ = false;
  ipython_panel_open_ = true;
  ensure_ipython_terminal();
  layout_views();
  if (!ipython_term_ || !ipython_term_->running()) start_ipython_console(true);
  if (focus_console) {
    set_focus(FocusArea::Ipython);
  } else if (focus_area_ == FocusArea::Ipython) {
    set_focus(FocusArea::Editor);
  }
  full_repaint_ = true;
  layout_views();
}


void Workspace::queue_ipython_payload(const std::string& payload) {
  ensure_ipython_terminal();
#ifdef _WIN32
  // Windows 的 --simple-prompt 用 input() 读行，必须发 CR 才会提交（LF 在 ConPTY 输入里可能只是换行）。
  ipython_term_->text(payload + "\r");
#else
  ipython_term_->text(payload + "\n");
#endif
  full_repaint_ = true;
}


void Workspace::toggle_ipython_panel() {
  if (ipython_panel_open_) {
    close_ipython_panel();
    return;
  }
  open_ipython_panel(true);
}


void Workspace::close_ipython_panel() {
  if (!ipython_panel_open_) return;
  close_ipython_completion();
  ipython_panel_open_ = false;
  ipython_selecting_ = false;
  for (auto& console : ipython_consoles_)
    if (console->term) console->term->set_visible(false);
  if (ipython_focused()) set_focus(FocusArea::Editor);
  full_repaint_ = true;
  layout_views();
}


void Workspace::restart_ipython() {
  close_ipython_completion();
  if (!ipython_panel_open_) {
    if (panel_right_) panel_right_ = false;
    if (sidebar_right_) sidebar_right_ = false;
    ipython_panel_open_ = true;
    ensure_ipython_terminal();
    layout_views();
  }
  start_ipython_console(true);
}


void Workspace::clear_ipython() {
  if (!ipython_term_) return;
  close_ipython_completion();
  ipython_term_->clear();
  full_repaint_ = true;
}

void Workspace::toggle_ipython_data_panel() {
  ipython_data_visible_ = !ipython_data_visible_;
  full_repaint_ = true;
  layout_views();
}


int Workspace::ipython_shell_id_at(int index) const {
  const IpythonConsole* console = ipy_at(index);
  return console ? console->shell_id : 0;
}

bool Workspace::ipython_wants_start_at(int index, std::string& dir, std::string& command) {
  IpythonConsole* console = ipy_at(index);
  if (!console || !console->pending_start) return false;
  console->pending_start = false;
  dir = root_dir_.empty() ? "." : root_dir_;
  command = std::move(console->launch_command);
  console->launch_command.clear();
  return true;
}

void Workspace::ipython_feed_at(int index, std::string_view bytes) {
  IpythonConsole* console = ipy_at(index);
  if (!console || !console->term) return;
  Terminal& term = *console->term;
  std::string data = console->marker_buf;
  console->marker_buf.clear();
  data.append(bytes.data(), bytes.size());
  const std::string osc_prefix = "\x1b]7777;quanta-image;";
  const std::string plain_prefix = "@@QUANTA_IMAGE@@";
  auto feed_raw = [&](size_t from, size_t count) {
    if (count > 0) term.feed(std::string_view(data).substr(from, count));
  };
  auto add_image = [&](const std::string& file, int want_w, int want_h) {
    if (console->bridge_dir.empty() || want_w <= 0 || want_h <= 0) return;
    if (console->inline_files.count(file)) return;
    std::vector<unsigned char> pixels;
    int iw = 0, ih = 0;
    const std::string full = vfs_ref().join_path(console->bridge_dir, file);
    if (read_png_argb(full, pixels, iw, ih)) {
      term.add_inline_image(file, std::move(pixels), iw, ih);
      console->inline_files.insert(file);
      // 桥接的 post_run_cell 等这个确认后才返回，让 IPython 在图片下方起新提示符。
      ws_write_file(vfs_ref().join_path(console->bridge_dir, "inline_ack.txt"), file);
      full_repaint_ = true;
    }
  };
  size_t pos = 0;
  while (pos < data.size()) {
    const size_t osc = data.find(osc_prefix, pos);
    const size_t plain = data.find(plain_prefix, pos);
    const size_t start = std::min(osc, plain);
    if (start == std::string::npos) {
      size_t keep = 0;
      for (const std::string& p : {osc_prefix, plain_prefix}) {
        const size_t max_keep = std::min(p.size() - 1, data.size() - pos);
        for (size_t k = max_keep; k > 0; --k) {
          if (data.compare(data.size() - k, k, p, 0, k) == 0) {
            keep = std::max(keep, k);
            break;
          }
        }
      }
      feed_raw(pos, data.size() - pos - keep);
      if (keep > 0) console->marker_buf = data.substr(data.size() - keep);
      break;
    }
    feed_raw(pos, start - pos);
    if (start == osc) {
      const size_t bel = data.find('\x07', start + osc_prefix.size());
      if (bel == std::string::npos) {
        console->marker_buf = data.substr(start);
        break;
      }
      const std::string payload = data.substr(start + osc_prefix.size(), bel - start - osc_prefix.size());
      const size_t sep1 = payload.find('\x1f');
      const size_t sep2 = sep1 == std::string::npos ? std::string::npos : payload.find('\x1f', sep1 + 1);
      if (sep1 != std::string::npos && sep2 != std::string::npos) {
        add_image(payload.substr(0, sep1), std::atoi(payload.substr(sep1 + 1, sep2 - sep1 - 1).c_str()),
                  std::atoi(payload.substr(sep2 + 1).c_str()));
      }
      pos = bel + 1;
      continue;
    }
    const size_t eol = data.find('\n', start + plain_prefix.size());
    if (eol == std::string::npos) {
      // 不完整的纯文本标记等下一个 chunk；缓冲异常增长时原样放行，绝不能让提示符永久卡住。
      if (data.size() - start > 512) {
        feed_raw(start, data.size() - start);
        pos = data.size();
        break;
      }
      console->marker_buf = data.substr(start);
      break;
    }
    std::string payload =
        data.substr(start + plain_prefix.size(), eol - start - plain_prefix.size());
    if (!payload.empty() && payload.back() == '\r') payload.pop_back();
    std::vector<std::string> fields;
    for (size_t f = 0; f <= payload.size();) {
      size_t e = payload.find("@@", f);
      if (e == std::string::npos) e = payload.size();
      fields.push_back(payload.substr(f, e - f));
      if (e == payload.size()) break;
      f = e + 2;
    }
    if (fields.size() >= 3) add_image(fields[0], std::atoi(fields[1].c_str()), std::atoi(fields[2].c_str()));
    pos = eol + 1;
  }
  data_poll_needed_ = true;
  if (index == active_ipython_ && ipython_panel_open_ && !zen_ &&
      !ipython_console_body_rect_.empty())
    mark_region(kRegIpython);
  std::string clip;
  if (clipboard_ && term.take_clipboard_write(clip)) clipboard_->set(clip);
}



bool Workspace::ipython_take_input_at(int index, std::string& out) {
  IpythonConsole* console = ipy_at(index);
  return console && console->term && console->term->take_input(out);
}

bool Workspace::ipython_take_resize_at(int index, int& cols, int& rows) {
  IpythonConsole* console = ipy_at(index);
  return console && console->term && console->term->take_resize(cols, rows);
}

int Workspace::ipython_cols_at(int index) const {
  const IpythonConsole* console = ipy_at(index);
  return console && console->term ? console->term->cols() : 80;
}

int Workspace::ipython_rows_at(int index) const {
  const IpythonConsole* console = ipy_at(index);
  return console && console->term ? console->term->rows() : 24;
}

void Workspace::ipython_set_running_at(int index, bool v) {
  IpythonConsole* console = ipy_at(index);
  if (!console || !console->term) return;
  console->term->set_running(v);
  if (index == active_ipython_) full_repaint_ = true;
}

bool Workspace::ipython_running_at(int index) const {
  const IpythonConsole* console = ipy_at(index);
  return console && console->term && console->term->running();
}

bool Workspace::ipython_wants_kill_at(int index) {
  IpythonConsole* console = ipy_at(index);
  if (!console) return false;
  const bool want = console->kill_requested;
  console->kill_requested = false;
  return want;
}


void Workspace::toggle_repl() {
  if (!repl_) {
    open_ipython_panel(true);
    return;
  }
  if (!repl_->running()) {
    // --simple-prompt 才用纯文本提示符；不确认退出，关窗口时直接杀
    const ReplLaunch launch = repl_launch_command(true);
    repl_ipython_ = launch.ipython;
    panel_.set_title("Python 交互");
    panel_.clear();
    panel_.set_visible(true);
    panel_.append("$ " + launch.command + "\n\n");
    repl_->start(launch.command);
  }
  repl_on_ = true;
  set_focus(FocusArea::Repl);  // 显式打开 REPL 才接管键盘；发送选中代码不会抢焦点
  repl_input_.clear();
  repl_hist_ = -1;
  lsp_dirty_ = true;
}


void Workspace::repl_tick() {
  if (!repl_) return;
  const std::string out = repl_->take_output();
  if (!out.empty()) {
    panel_.append(out);
    lsp_dirty_ = true;
  }
  const int code = repl_->poll();
  if (code >= 0 && repl_on_) {
    panel_.append("\n[进程已退出，退出码 " + std::to_string(code) + "]\n");
    repl_on_ = false;
    if (repl_focused()) set_focus(FocusArea::Editor);
    lsp_dirty_ = true;
  }
}


void Workspace::send_to_repl() {
  Tab* t = active();
  if (!t || t->is_virtual()) return;
  std::string text = t->view->selection_text();
  if (text.empty()) {
    const int row = t->view->cursor_row();
    const size_t begin = t->doc->line_begin(row);
    const size_t end = t->doc->line_end(row);
    text = t->doc->text().substr(begin, end - begin);
  }
  if (text.empty()) return;
  // 多行交给 exec()，保留缩进和换行；单行原样发送。
  const std::string payload =
      text.find('\n') != std::string::npos ? "exec(" + quote_for_python(text) + ")" : text;
  if (!repl_) {
    // 自动展开右侧 dock，但不抢走编辑器焦点。
    open_ipython_panel(false);
    queue_ipython_payload(payload);
    return;
  }
  if (!repl_->running()) {
    toggle_repl();
    if (!repl_->running()) return;
  }
  // 发送代码是为了继续在编辑器里写，不把键盘焦点切到 REPL。
  if (repl_focused()) set_focus(FocusArea::Editor);
  // 多行交给 exec()，省得往交互式解释器里一行行喂缩进
  repl_input_ = payload;
  repl_submit();
}


void Workspace::run_file_in_ipython() {
  Tab* t = active();
  if (!t || t->is_virtual() || t->doc->path().empty()) {
    notify("当前文件没有磁盘路径，无法在 IPython 中运行");
    return;
  }
  const std::string ext = lower_ext(t->doc->path());
  if (ext != ".py" && ext != ".ipy") {
    notify("只支持在 IPython 中运行 .py / .ipy 文件");
    return;
  }
  // 运行的是磁盘上的当前内容：先落盘，保存失败绝不继续跑旧代码。
  if (t->doc->dirty() && !save_document(*t)) return;
  const std::string path = ws_abs(t->doc->path());
  const auto payload = [&]() {
    if (repl_ipython_) return "%run -i " + quote_for_python(path);
    // 回退到纯 Python -i 时没有 %run 魔法：把脚本 exec 进当前交互命名空间。
    // 模仿 %run：补 __file__，脚本执行期间把所在目录加入 sys.path。
    const std::string script_dir = from_path(to_path(path).parent_path());
    const std::string code =
        "__file__ = " + quote_for_python(path) + "\n"
        "import sys\n"
        "_quanta_dir = " + quote_for_python(script_dir) + "\n"
        "sys.path.insert(0, _quanta_dir)\n"
        "try:\n"
        "    exec(compile(open(__file__, encoding=\"utf-8\").read(), __file__, \"exec\"),"
        " globals())\n"
        "finally:\n"
        "    if _quanta_dir in sys.path:\n"
        "        sys.path.remove(_quanta_dir)\n";
    return "exec(" + quote_for_python(code) + ")";
  };
  if (!repl_) {
    // 先确保控制台已启动，repl_ipython_ 才能决定走 %run 还是纯 Python 回退。
    open_ipython_panel(false);
    queue_ipython_payload(payload());
    return;
  }
  if (!repl_->running()) {
    toggle_repl();
    if (!repl_->running()) return;
  }
  if (repl_focused()) set_focus(FocusArea::Editor);
  repl_input_ = payload();
  repl_submit();
}


void Workspace::repl_submit() {
  const std::string line = repl_input_;
  repl_input_.clear();
  repl_hist_ = -1;
  if (line.empty()) {
    if (repl_) repl_->write("\n");
    return;
  }
  if (repl_history_.empty() || repl_history_.back() != line) repl_history_.push_back(line);
  panel_.append(">> " + line + "\n");
  if (repl_) repl_->write(line + "\n");
  lsp_dirty_ = true;
}


void Workspace::repl_key(const KeyEvent& ev) {
  switch (ev.key) {
    case Key::Enter:
      repl_submit();
      return;
    case Key::Backspace:
      if (!repl_input_.empty()) {
        size_t cut = repl_input_.size() - 1;
        while (cut > 0 && (static_cast<unsigned char>(repl_input_[cut]) & 0xC0) == 0x80) --cut;
        repl_input_.erase(cut);
        lsp_dirty_ = true;
      }
      return;
    case Key::Up:
      if (repl_history_.empty()) return;
      if (repl_hist_ < 0) repl_hist_ = static_cast<int>(repl_history_.size()) - 1;
      else repl_hist_ = std::max(0, repl_hist_ - 1);
      repl_input_ = repl_history_[static_cast<size_t>(repl_hist_)];
      lsp_dirty_ = true;
      return;
    case Key::Down:
      if (repl_hist_ < 0) return;
      if (repl_hist_ + 1 >= static_cast<int>(repl_history_.size())) {
        repl_hist_ = -1;
        repl_input_.clear();
      } else {
        ++repl_hist_;
        repl_input_ = repl_history_[static_cast<size_t>(repl_hist_)];
      }
      lsp_dirty_ = true;
      return;
    case Key::Escape:
      repl_on_ = false;
      if (repl_focused()) set_focus(FocusArea::Editor);
      lsp_dirty_ = true;
      return;
    default:
      if (!ev.text.empty()) {
        repl_input_ += ev.text;
        lsp_dirty_ = true;
      }
      return;
  }
}


std::vector<core::DapBreakpoint> Workspace::dap_points(const std::string& path) const {
  std::vector<core::DapBreakpoint> points;
  const auto it = breakpoints_.find(path);
  if (it == breakpoints_.end()) return points;
  const auto cit = bp_conditions_.find(path);
  const auto lit_all = bp_logs_.find(path);
  for (const int line : it->second) {
    core::DapBreakpoint point;
    point.line = line;
    if (cit != bp_conditions_.end()) {
      const auto lit = cit->second.find(line);
      if (lit != cit->second.end()) point.condition = lit->second;
    }
    if (lit_all != bp_logs_.end()) {
      const auto lit = lit_all->second.find(line);
      if (lit != lit_all->second.end()) point.log_message = lit->second;
    }
    points.push_back(std::move(point));
  }
  return points;
}


void Workspace::refresh_breakpoints() {
  std::vector<BreakpointRow> rows;
  for (const auto& [path, lines] : breakpoints_) {
    for (const int line : lines) {
      BreakpointRow row;
      row.path = path;
      row.name = ws_filename(path);
      row.line = line;
      const auto cit = bp_conditions_.find(path);
      if (cit != bp_conditions_.end()) {
        const auto lit = cit->second.find(line);
        if (lit != cit->second.end()) row.condition = lit->second;
      }
      const auto lits = bp_logs_.find(path);
      if (lits != bp_logs_.end()) {
        const auto lit = lits->second.find(line);
        if (lit != lits->second.end()) row.log_message = lit->second;
      }
      rows.push_back(std::move(row));
    }
  }
  bp_rows_ = rows;
  debug_panel_.set_breakpoints(std::move(rows));
}


void Workspace::toggle_breakpoint() {
  Tab* t = active();
  if (!t || t->is_virtual()) return;
  toggle_breakpoint_at(t->view->cursor_row() + 1);
}


void Workspace::toggle_breakpoint_at(int line) {
  Tab* t = active();
  if (!t || t->is_virtual()) return;
  const std::string path = ws_abs(t->doc->path());
  std::set<int>& lines = breakpoints_[path];
  if (lines.count(line)) {
    lines.erase(line);
    if (lines.empty()) breakpoints_.erase(path);
    const auto cit = bp_conditions_.find(path);
    if (cit != bp_conditions_.end()) cit->second.erase(line);
    const auto lits = bp_logs_.find(path);
    if (lits != bp_logs_.end()) lits->second.erase(line);
  } else {
    lines.insert(line);
  }
  if (debug_active_) dap_->set_breakpoints(to_shadow_path(path), dap_points(path));
  refresh_breakpoints();
  lsp_dirty_ = true;
  if (!root_dir_.empty()) save_settings();
}


void Workspace::delete_breakpoint(const std::string& path, int line) {
  auto it = breakpoints_.find(path);
  if (it == breakpoints_.end()) return;
  it->second.erase(line);
  if (it->second.empty()) breakpoints_.erase(it);
  const auto cit = bp_conditions_.find(path);
  if (cit != bp_conditions_.end()) {
    cit->second.erase(line);
    if (cit->second.empty()) bp_conditions_.erase(cit);
  }
  const auto lits = bp_logs_.find(path);
  if (lits != bp_logs_.end()) {
    lits->second.erase(line);
    if (lits->second.empty()) bp_logs_.erase(lits);
  }
  if (debug_active_ && dap_) dap_->set_breakpoints(to_shadow_path(path), dap_points(path));
  refresh_breakpoints();
  lsp_dirty_ = true;
  if (!root_dir_.empty()) save_settings();
}

void Workspace::delete_all_breakpoints() {
  if (breakpoints_.empty()) return;
  std::vector<std::string> paths;
  paths.reserve(breakpoints_.size());
  for (const auto& [path, lines] : breakpoints_) paths.push_back(path);
  breakpoints_.clear();
  bp_conditions_.clear();
  bp_logs_.clear();
  if (debug_active_ && dap_)
    for (const std::string& path : paths)
      dap_->set_breakpoints(to_shadow_path(path), {});
  refresh_breakpoints();
  lsp_dirty_ = true;
  if (!root_dir_.empty()) save_settings();
}


void Workspace::set_condition_breakpoint() {
  Tab* t = active();
  if (!t || t->is_virtual()) return;
  const std::string path = ws_abs(t->doc->path());
  const int line = t->view->cursor_row() + 1;
  prompt_.open("断点条件", "", [this, path, line](const std::string& cond) {
    breakpoints_[path].insert(line);
    if (cond.empty()) {
      const auto cit = bp_conditions_.find(path);
      if (cit != bp_conditions_.end()) cit->second.erase(line);
    } else {
      bp_conditions_[path][line] = cond;
    }
    if (debug_active_) dap_->set_breakpoints(to_shadow_path(path), dap_points(path));
    refresh_breakpoints();
    lsp_dirty_ = true;
    if (!root_dir_.empty()) save_settings();
  });
}


void Workspace::toggle_exception_breakpoints(int which) {
  bool& flag = which == 1 ? exc_caught_ : exc_uncaught_;
  flag = !flag;
  debug_panel_.set_exception_flags(exc_uncaught_, exc_caught_);
  if (dap_ && debug_active_) dispatch_exception_breakpoints();
  show_debug_output();
  debug_out_.append(std::string(which == 1 ? "已捕获" : "未捕获") + "异常断点：" +
                (flag ? "开\n" : "关\n"));
  layout_views();
}

void Workspace::dispatch_exception_breakpoints() {
  if (!dap_) return;
  // initialize 响应还没回来，过滤器声明未知；此时不能误报“不支持”。
  if (!dap_->exception_filters_known()) return;
  const auto& declared = dap_->exception_filters();
  if (declared.empty()) {
    // 不知道过滤器名字时不能猜：发非法 id 会被真实适配器拒绝，异常断点全失效。
    dap_->set_exception_breakpoints({});
    if (exc_uncaught_ || exc_caught_) {
      show_debug_output();
      debug_out_.append("当前调试适配器未声明异常断点过滤器，无法启用\n");
      layout_views();
    }
    return;
  }
  auto pick = [&](std::initializer_list<const char*> ids) -> std::string {
    for (const char* id : ids)
      if (dap_->supports_exception_filter(id)) return id;
    return {};
  };
  std::vector<std::string> filters;
  auto add = [&](const std::string& id) {
    if (!id.empty() && std::find(filters.begin(), filters.end(), id) == filters.end())
      filters.push_back(id);
  };
  if (exc_uncaught_) {
    // 未捕获：debugpy 用 uncaught（旧版 userUncaught）；gdb 没有对应项，用 throw 近似。
    add(pick({"uncaught", "userUncaught", "throw"}));
  }
  if (exc_caught_) {
    // 已捕获：debugpy 用 raised；gdb 的 catch 语义最接近，不回退到 throw/rethrow。
    add(pick({"raised", "catch"}));
  }
  dap_->set_exception_breakpoints(filters);
  if (filters.empty() && (exc_uncaught_ || exc_caught_)) {
    show_debug_output();
    debug_out_.append("当前调试适配器未声明受支持的异常过滤器，无法启用\n");
    layout_views();
  }
}


void Workspace::set_logpoint() {
  Tab* t = active();
  if (!t || t->is_virtual()) return;
  const std::string path = ws_abs(t->doc->path());
  const int line = t->view->cursor_row() + 1;
  prompt_.open("日志点消息（用 {表达式} 插值）", "", [this, path, line](const std::string& msg) {
    if (msg.empty()) return;
    breakpoints_[path].insert(line);
    bp_logs_[path][line] = msg;
    if (debug_active_) dap_->set_breakpoints(to_shadow_path(path), dap_points(path));
    refresh_breakpoints();
    lsp_dirty_ = true;
    if (!root_dir_.empty()) save_settings();
  });
}


void Workspace::setup_ascii_alias(const std::string& real_root) {
  alias_real_root_.clear();
  alias_shadow_root_.clear();
  // 远端路径只用 POSIX 字符串处理，不能套本地 std::filesystem（Windows 会把 /home 变成盘符路径）。
  if (is_remote()) return;
  // 平台决定是否需要影子：非 ASCII 或超长路径都会建，短 ASCII 返回空。
  if (!ascii_alias_factory || real_root.empty()) return;
  const std::string shadow = ascii_alias_factory(real_root);
  if (shadow.empty()) return;
  const std::string real_full = slash_path(absolute_path(real_root));
  const std::string shadow_full = slash_path(absolute_path(shadow));
  if (real_full.empty() || shadow_full.empty()) return;
  alias_real_root_ = real_full;
  alias_shadow_root_ = shadow_full;
}


std::string Workspace::to_shadow_path(const std::string& path) const {
  if (is_remote() || alias_shadow_root_.empty() || path.empty()) return path;
  const std::string full = slash_path(absolute_path(path));
  if (!path_prefix_ci(full, alias_real_root_)) return path;
  return alias_shadow_root_ + full.substr(alias_real_root_.size());
}


std::string Workspace::from_shadow_path(const std::string& path) const {
  if (is_remote() || alias_shadow_root_.empty() || path.empty()) return path;
  const std::string full = slash_path(path);
  if (!path_prefix_ci(full, alias_shadow_root_)) return path;
  return alias_real_root_ + full.substr(alias_shadow_root_.size());
}


void Workspace::debug_attach_python(const std::string& endpoint) {
  if (!dap_) {
    notify("当前平台没有接调试客户端");
    return;
  }
  std::string host = "127.0.0.1";
  std::string port_text = endpoint;
  const size_t colon = endpoint.rfind(':');
  if (colon != std::string::npos) {
    host = endpoint.substr(0, colon);
    port_text = endpoint.substr(colon + 1);
  }
  if (host.empty()) host = "127.0.0.1";
  int port = 0;
  try {
    port = std::stoi(port_text);
  } catch (...) {
    notify("附加地址格式应为 host:port 或 port");
    return;
  }
  if (port <= 0 || port > 65535) {
    notify("调试端口超出范围");
    return;
  }
  if (debug_active_) debug_stop();
  if (!dap_attach_) {
    notify("当前平台没有接 TCP 调试传输");
    return;
  }
  show_debug_output();
  debug_out_.set_title("调试");
  debug_out_.clear();
  debug_out_.append("附加到 " + host + ":" + std::to_string(port) + "\n");
  if (!dap_attach_(*dap_, host, port)) {
    debug_out_.append("连接失败：目标是否已 debugpy.listen？\n");
    if (dap_reset_transport_) dap_reset_transport_(*dap_);
    layout_views();
    return;
  }
  Tab* t = active();
  const std::string path = t ? ws_abs(t->doc->path()) : std::string();
  debug_adapter_command_.clear();
  debug_active_ = true;
  debug_paused_ = false;
  debug_path_ = path;
  debug_source_path_ = path;
  if (!debug_panel_.visible()) {
    sidebar_open_ = true;
    side_tab_ = SideTab::Debug;
    layout_views();
  }
  debug_row_ = -1;
  lsp_dirty_ = true;
}

void Workspace::choose_debug_configuration() {
  const Tab* t = active();
  std::string root = root_dir_;
  if (root.empty() && t && !t->is_virtual() && !t->doc->path().empty())
    root = ws_parent(ws_abs(t->doc->path()));
  if (root.empty()) {
    notify("没有工作区，无法读取 .quanta/launch.json");
    return;
  }
  const core::LaunchLoadResult doc = load_launch_config_ws(root);
  if (!doc.exists) {
    notify("没有找到 .quanta/launch.json（兼容旧 .vscode/launch.json）");
    return;
  }
  if (!doc.ok) {
    notify(doc.error.empty() ? "launch.json 没有可用配置" : doc.error);
    return;
  }
  if (doc.configs.empty()) {
    notify("launch.json 没有可用配置");
    return;
  }
  std::vector<Picker::Item> items;
  int unnamed = 0;
  for (const core::LaunchConfig& cfg : doc.configs) {
    const bool named = !cfg.name.empty();
    const std::string label = named ? cfg.name : "未命名配置 " + std::to_string(++unnamed);
    std::string detail = cfg.type.empty() ? "未指定 type" : cfg.type;
    if (!cfg.program.empty()) detail += " · " + cfg.program;
    const std::string chosen = named ? cfg.name : std::string();
    items.push_back({label, detail, [this, chosen] {
                       debug_config_name_ = chosen;
                       debug_start_or_continue();
                     }});
  }
  picker_.open("选择调试配置", std::move(items));
}

void Workspace::choose_run_project() {
  const std::string root = workspace_launch_root();
  if (root.empty()) {
    notify("没有工作区，无法读取 .quanta/launch.json");
    return;
  }
  const core::LaunchLoadResult doc = load_launch_config_ws(root);
  if (!doc.exists) {
    notify("没有找到 .quanta/launch.json，请先在 生成 菜单新增 C++ 或 Python 配置");
    return;
  }
  if (!doc.ok) {
    notify(doc.error.empty() ? "launch.json 解析失败" : doc.error);
    return;
  }
  if (doc.configs.empty()) {
    notify("launch.json 里还没有配置，请先在 生成 菜单新增 C++ 或 Python 配置");
    return;
  }
  const auto apply_patch = [this, root](const std::string& name,
                                        const core::LaunchConfigPatch& patch,
                                        std::string* resulting) {
    std::string error;
    std::string result;
    const bool ok = is_remote() ? update_remote_launch_config(name, patch, &error, &result)
                                : core::update_launch_config(root, name, patch, &error, &result);
    if (!ok) {
      notify("更新 launch.json 失败：" + (error.empty() ? std::string("未知错误") : error));
      return false;
    }
    if (resulting) *resulting = result.empty() ? name : result;
    return true;
  };
  const core::LaunchConfig* current_cpp = nullptr;
  if (!debug_config_name_.empty()) {
    for (const auto& cfg : doc.configs)
      if (cfg.name == debug_config_name_ && cfg.is_cpp()) {
        current_cpp = &cfg;
        break;
      }
  }
  if (!current_cpp && !active_cpp_config_.empty()) {
    for (const auto& cfg : doc.configs)
      if (cfg.name == active_cpp_config_ && cfg.is_cpp()) {
        current_cpp = &cfg;
        break;
      }
  }
  if (!current_cpp) {
    for (const auto& cfg : doc.configs)
      if (cfg.is_cpp() && !cfg.cmake_lists.empty()) {
        current_cpp = &cfg;
        break;
      }
  }
  const core::LaunchConfig* current_py = nullptr;
  if (!debug_config_name_.empty()) {
    for (const auto& cfg : doc.configs)
      if (cfg.name == debug_config_name_ && cfg.is_python() && !cfg.program.empty()) {
        current_py = &cfg;
        break;
      }
  }
  if (!current_py) {
    for (const auto& cfg : doc.configs)
      if (cfg.is_python() && !cfg.program.empty()) {
        current_py = &cfg;
        break;
      }
  }
  std::vector<Picker::Item> items;
  // 已有配置：切换当前运行项目
  for (const auto& cfg : doc.configs) {
    if (cfg.name.empty()) continue;
    if (cfg.is_cpp()) {
      std::string detail = "切换运行配置";
      if (!cfg.target.empty()) detail += " · target " + cfg.target;
      else if (!cfg.cmake_lists.empty()) detail += " · " + cfg.cmake_lists;
      else if (!cfg.program.empty()) detail += " · " + cfg.program;
      const std::string name = cfg.name;
      const std::string lists_raw = cfg.cmake_lists;
      const std::string build_raw = cfg.build_directory;
      items.push_back({"C++ 配置 · " + name, detail,
                       [this, root, name, lists_raw, build_raw] {
                         debug_config_name_ = name;
                         active_cpp_config_ = name;
                         const std::string lists =
                             config_cmake_lists_path(root, lists_raw, &vfs_ref());
                         if (!lists.empty()) {
                           std::string build =
                               resolve_config_path(root, build_raw, &vfs_ref());
                           if (build.empty()) build = ws_join(ws_parent(lists), "build");
                           active_cmake_lists_ = lists;
                           active_build_dir_ = ws_abs(build);
                         }
                         invalidate_cmake_bar();
                         refresh_cmake_bar(true);
                         notify("当前运行项目：" + name);
                       }});
    } else if (cfg.is_python()) {
      const std::string name = cfg.name;
      const std::string program = cfg.program;
      items.push_back({"Python 配置 · " + name, "切换运行配置 · " + program,
                       [this, name, program] {
                         debug_config_name_ = name;
                         notify("当前运行项目：" + name + " · " + program);
                       }});
    }
  }
  // 当前 C++ 配置可切换/修改 CMake 目标
  if (current_cpp) {
    const std::string config_name = current_cpp->name;
    const std::string current_lists =
        config_cmake_lists_path(root, current_cpp->cmake_lists, &vfs_ref());
    const std::string current_build =
        resolve_config_path(root, current_cpp->build_directory, &vfs_ref());
    std::vector<std::string> projects;
    if (is_remote()) {
      const std::string root_lists = ws_join(root, "CMakeLists.txt");
      if (vfs_ref().stat(root_lists).is_regular) projects.push_back(root_lists);
      for (const core::DirEntry& e : vfs_ref().list_dir(root)) {
        if (!e.dir || e.name.empty() || e.name[0] == '.' || e.name == "build" ||
            e.name.rfind("build-", 0) == 0 || e.name.rfind("build_", 0) == 0 ||
            e.name.rfind("cmake-build", 0) == 0)
          continue;
        const std::string sub = ws_join(ws_join(root, e.name), "CMakeLists.txt");
        if (vfs_ref().stat(sub).is_regular) projects.push_back(sub);
      }
    } else {
      projects = core::find_cmake_projects(root);
    }
    for (const std::string& project : projects) {
      const std::string lists = canonical_cmake_lists(project);
      std::string build = ws_join(ws_parent(lists), "build");
      if (!current_lists.empty() && same_path(lists, current_lists) && !current_build.empty())
        build = current_build;
      const std::vector<std::string> targets = discover_cmake_targets_ws(lists, build);
      std::string rel_label;
      if (!is_remote()) {
        std::error_code ec;
        const std::filesystem::path rel =
            std::filesystem::relative(to_path(lists), to_path(root), ec);
        rel_label = ec || rel.empty() ? lists : generic_path_label(rel);
      } else {
        rel_label = ws_rel(lists, root);
        if (rel_label.empty()) rel_label = lists;
      }
      for (const std::string& target : targets) {
        if (target.empty()) continue;
        const std::string detail =
            "更新 " + config_name + " · " + rel_label;
        items.push_back({"C++ 目标 · " + target, detail,
                         [this, config_name, lists, build, target, apply_patch] {
                           core::LaunchConfigPatch patch;
                           patch.update_cmake_lists = true;
                           patch.cmake_lists = lists;
                           patch.update_build_directory = true;
                           patch.build_directory = build;
                           patch.update_target = true;
                           patch.target = target;
                           std::string resulting;
                           if (!apply_patch(config_name, patch, &resulting)) return;
                           debug_config_name_ = resulting;
                           active_cpp_config_ = resulting;
                           active_cmake_lists_ = lists;
                           active_build_dir_ = ws_abs(build);
                           invalidate_cmake_bar();
                           refresh_cmake_bar(true);
                           notify("当前 C++ 配置已更新：" + resulting + " · target " + target);
                         }});
      }
    }
  }
  // 当前 Python 配置可切换/修改运行的 .py 文件
  if (current_py) {
    const std::string config_name = current_py->name;
    std::vector<std::string> files;
    collect_python_files(root, 0, files);
    std::sort(files.begin(), files.end());
    files.erase(std::unique(files.begin(), files.end()), files.end());
    for (const std::string& file : files) {
      std::string rel_label;
      if (!is_remote()) {
        std::error_code ec;
        const std::filesystem::path rel =
            std::filesystem::relative(to_path(file), to_path(root), ec);
        rel_label = ec || rel.empty() ? file : generic_path_label(rel);
      } else {
        rel_label = ws_rel(file, root);
        if (rel_label.empty()) rel_label = file;
      }
      items.push_back({"Python 文件 · " + rel_label, "更新 " + config_name,
                       [this, config_name, file, apply_patch] {
                         core::LaunchConfigPatch patch;
                         patch.update_program = true;
                         patch.program = file;
                         std::string resulting;
                         if (!apply_patch(config_name, patch, &resulting)) return;
                         debug_config_name_ = resulting;
                         notify("当前 Python 配置已更新：" + resulting + " · " + file);
                       }});
    }
  }
  if (items.empty()) {
    notify("launch.json 没有可选择的 C++/Python 配置，请先在 生成 菜单新增配置");
    return;
  }
  picker_.open("选择运行项目", std::move(items));
}

void Workspace::show_debug_output() {
  debug_out_.set_visible(true);
  panel_.set_visible(false);
  problems_view_.set_visible(false);
  ports_view_.set_visible(false);
  bool hid_term = false;
  for (auto& tm : terms_) {
    if (tm->visible()) hid_term = true;
    tm->set_visible(false);
  }
  if (hid_term && term_focused()) set_focus(FocusArea::Editor);
  lsp_dirty_ = true;
}

void Workspace::debug_pause() {
  if (dap_ && debug_active_ && !debug_paused_) dap_->pause();
}

void Workspace::debug_start_or_continue() {
  if (debug_active_ && dap_) {
    if (debug_paused_) {
      debug_paused_ = false;
      dap_->continue_();
    }
    return;
  }
  debug_program_output_ = false;
  // gdb 的 inferior stdout 接的是管道：C/C++ printf 默认块缓冲到进程退出才刷。
  // 通过 DAP launch 的 env 给被调程序注入 stdbuf 的 libstdbuf（不改变 gdb 命令行/附加工序），
  // 这样各版本 gdb 都能把调试程序的无缓冲输出实时送到「输出」。
  const std::string default_gdb_base = std::string(core::shell::kGdb) + " -q --interpreter=dap";
  const auto gdb_launch_command = [&]() {
    if (!cpp_dap_command_.empty() && cpp_dap_command_ != default_gdb_base)
      return cpp_dap_command_;
    return default_gdb_base;
  };
  std::string stdbuf_preload;
#ifndef _WIN32
  for (const char* candidate :
       {"/usr/libexec/coreutils/libstdbuf.so",
        "/usr/lib/x86_64-linux-gnu/coreutils/libstdbuf.so",
        "/usr/lib/aarch64-linux-gnu/coreutils/libstdbuf.so",
        "/usr/lib/coreutils/libstdbuf.so", "/usr/lib64/coreutils/libstdbuf.so"}) {
    if (std::filesystem::exists(candidate)) {
      stdbuf_preload = candidate;
      break;
    }
  }
#endif
  if (debug_after_build_) {
    show_debug_output();
    debug_out_.append("调试前置任务或编译仍在运行，请先等待完成或停止\n");
    layout_views();
    return;
  }
  if (!dap_) {
    show_debug_output();
    debug_out_.set_title("调试");
    debug_out_.append("当前平台没有接调试客户端\n");
    return;
  }
  Tab* t = active();
  const bool skip_prelaunch = debug_skip_prelaunch_;
  debug_skip_prelaunch_ = false;
  // 调试跑的是磁盘上的文件，先落盘，免得调的是旧代码（和 Ctrl+F5 一个规矩）
  if (t && !t->is_virtual() && !t->doc->path().empty() && t->doc->dirty() &&
      !save_document(*t))
    return;
  const std::string path = active_file_for_tools();
  const std::string ext = path.empty() ? std::string() : ws_ext(path);
  const std::string fdir = path.empty() ? std::string() : ws_parent(path);
  const std::string lroot =
      !root_dir_.empty() ? root_dir_ : (fdir.empty() ? ws_abs(".") : fdir);
  const core::LaunchLoadResult doc = load_launch_config_ws(lroot);
  if (doc.exists && !doc.ok) {
    show_debug_output();
    debug_out_.set_title("调试");
    debug_out_.clear();
    debug_out_.append((doc.error.empty() ? "launch.json 解析失败" : doc.error) + "\n");
    notify("launch.json 解析失败，请修正后再启动调试");
    layout_views();
    return;
  }
  const bool has_config = doc.exists && doc.ok && !doc.configs.empty();

  auto python_preflight = [&](const std::string& python) -> bool {
    if (tool_checker && !tool_checker(python + " -m debugpy")) {
      // 不换成系统解释器：项目依赖在项目环境里，换解释器会让调试跑错依赖。
      show_debug_output();
      debug_out_.set_title("调试");
      debug_out_.clear();
      debug_out_.append("调试未启动：项目解释器 " + python + " 未安装 debugpy\n");
      debug_out_.append("请在项目环境安装：" + python + " -m pip install debugpy\n");
      debug_out_.append(
          "或修改 .vscode/settings.json 的 python.defaultInterpreterPath "
          "指向已安装 debugpy 的解释器\n");
      notify("项目解释器未安装 debugpy，调试未启动");
      layout_views();
      return false;
    }
    return true;
  };
  auto gdb_preflight = [&]() -> bool {
    const std::string default_gdb = std::string(core::shell::kGdb) + " -q --interpreter=dap";
    const bool default_gdb_cmd = cpp_dap_command_.empty() || cpp_dap_command_ == default_gdb;
    if (tool_checker && default_gdb_cmd && !tool_checker(std::string(core::shell::kGdb))) {
      show_debug_output();
      debug_out_.set_title("调试");
      debug_out_.clear();
      debug_out_.append("调试未启动：未找到 gdb（当前命令：" + default_gdb + "）\n");
      debug_out_.append("请安装 gdb（Linux: apt install gdb；"
                    "Windows: MSYS2 pacman -S mingw-w64-ucrt-x86_64-gdb）\n");
      notify("未找到 gdb，调试未启动");
      layout_views();
      return false;
    }
    return true;
  };
  auto launch_session = [&](bool is_python, const std::string& command,
                            const std::string& program, const std::string& cwd,
                            const std::string& stop_on_entry,
                            const std::vector<std::string>& args,
                            const std::vector<std::pair<std::string, std::string>>& env,
                            bool just_my_code, bool has_setup_commands) -> bool {
    show_debug_output();
    debug_out_.set_title("调试");
    debug_out_.clear();
    debug_out_.append("$ " + command + "\n");
    debug_out_.append("启动 " + program + "\n\n");
    if (has_setup_commands)
      debug_out_.append("提示：已忽略配置里的 setupCommands（Quanta 使用内置 gdb 初始化）\n");
    std::string launch_program = program;
    std::string launch_cwd = cwd;
    if (!alias_shadow_root_.empty()) {
      launch_program = to_shadow_path(program);
      launch_cwd = to_shadow_path(cwd);
      debug_out_.append("非 ASCII 路径：通过 ASCII 影子目录启动调试\n");
    }
    if (!is_python && cpp_dap_warn_non_ascii_ &&
        (has_non_ascii(launch_program) || has_non_ascii(launch_cwd))) {
      debug_out_.append("提示：无法为非 ASCII 路径创建 ASCII 影子，gdb 可能启动失败；"
                    "把工程或可执行文件移到纯 ASCII 路径可绕开。\n");
    }
    // 默认 gdb DAP 推迟 launch 到断点装好之后（兼顾 gdb 15 立即运行被调程序的行为）。
    dap_->set_defer_launch(!is_python && command == default_gdb_base &&
                           dap_->has_real_process());
    if (!dap_->start(command, launch_cwd)) {
      debug_out_.append("启动调试适配器失败：" + command + "\n");
      if (is_python)
        debug_out_.append("请检查项目解释器是否可用，或运行 " + python_launcher(lroot, vfs_) +
                      " -m debugpy --version\n");
      else
        debug_out_.append("请检查 gdb／lldb-dap 是否可用\n");
      debug_stop();
      return false;
    }
    debug_adapter_command_ = command;
    std::vector<std::pair<std::string, std::string>> launch_env = env;
    if (!is_python && !stdbuf_preload.empty() && command == default_gdb_base) {
      std::string preload = stdbuf_preload;
      for (const auto& [name, value] : env)
        if (name == "LD_PRELOAD" && !value.empty()) preload = value + ":" + preload;
      set_env_entry(launch_env, "LD_PRELOAD", preload);
      set_env_entry(launch_env, "_STDBUF_O", "0");
      set_env_entry(launch_env, "_STDBUF_E", "0");
    }
    dap_->launch(launch_program, launch_cwd, stop_on_entry, args, launch_env, just_my_code);
    debug_active_ = true;
    debug_paused_ = false;
    debug_path_ = path;
    debug_source_path_ = path;
    // 和 VS Code 一样：起调试就把侧栏切到运行视图，变量/监视/调用栈才看得见
    if (!debug_panel_.visible()) {
      sidebar_open_ = true;
      side_tab_ = SideTab::Debug;
      layout_views();
    }
    debug_row_ = -1;
    lsp_dirty_ = true;
    return true;
  };

  if (has_config) {
    core::ResolvedLaunch resolved;
    core::LaunchResolveOptions opts;
    opts.workspace_root = lroot;
    opts.active_file = path;
    opts.selected_name = debug_config_name_;
    opts.vfs = is_remote() ? &vfs_ref() : nullptr;
    if (opts.selected_name.empty() && !active_cpp_config_.empty() &&
        (path.empty() || core::lang_of(path) == core::Lang::Cpp)) {
      for (const core::LaunchConfig& cfg : doc.configs) {
        if (cfg.name == active_cpp_config_) {
          opts.selected_name = active_cpp_config_;
          break;
        }
      }
    }
    std::string err;
    if (!core::resolve_launch_config(doc, opts, resolved, &err)) {
      show_debug_output();
      debug_out_.set_title("调试");
      debug_out_.clear();
      debug_out_.append(err + "\n");
      notify(err);
      layout_views();
      return;
    }
    const core::LaunchConfig& cfg = resolved.config;
    if (resolved.python && cfg.request == "attach") {
      if (cfg.attach_port <= 0) {
        show_debug_output();
        debug_out_.set_title("调试");
        debug_out_.clear();
        debug_out_.append("launch.json 的 attach 配置缺少 connect.port（或 port）\n");
        layout_views();
        return;
      }
      debug_attach_python(cfg.attach_host + ":" + std::to_string(cfg.attach_port));
      return;
    }
    const bool is_python = resolved.python;
    const std::string python = is_python ? python_launcher(lroot, vfs_) : std::string();
    if (is_python) {
      if (!python_preflight(python)) return;
      setup_ascii_alias("");
    } else {
      if (!gdb_preflight()) return;
      std::string alias_base = root_dir_.empty() ? lroot : root_dir_;
      if (!is_remote()) {
        if (!resolved.program.empty() && !ws_inside(resolved.program, alias_base)) {
          const std::string pdir = ws_parent(resolved.program);
          if (!pdir.empty()) alias_base = pdir;
        }
        setup_ascii_alias(alias_base);
      } else {
        setup_ascii_alias("");
      }
    }
    if (!cfg.pre_launch_task.empty() && !skip_prelaunch) {
      if (!start_prelaunch_task(cfg.pre_launch_task)) return;
      debug_after_build_ = true;
      debug_skip_prelaunch_ = true;
      return;
    }
    std::string command;
    const std::string program = resolved.program;
    if (!is_python) {
      command = gdb_launch_command();
      if (program.empty() || !ws_stat(program).exists) {
        show_debug_output();
        debug_out_.set_title("调试");
        debug_out_.clear();
        debug_out_.append("找不到可执行文件 " + program +
                      "\n请先构建项目（F7）或为配置添加 preLaunchTask\n");
        layout_views();
        return;
      }
    } else {
      command = python + " -m debugpy.adapter";
    }
    if (!is_python) {
      if (!resolved.cmake_lists.empty()) active_cmake_lists_ = resolved.cmake_lists;
      if (!resolved.build_directory.empty()) active_build_dir_ = resolved.build_directory;
      if (!cfg.name.empty()) active_cpp_config_ = cfg.name;
      invalidate_cmake_bar();
    }
    std::vector<std::pair<std::string, std::string>> env = parse_env_file(cfg.env_file);
    for (const auto& [name, value] : cfg.env) set_env_entry(env, name, value);
    const std::string stop = cfg.stop_on_entry ? "true" : "false";
    const std::string cwd = resolved.cwd.empty() ? lroot : resolved.cwd;
    launch_session(is_python, command, program, cwd, stop, cfg.args, env, cfg.just_my_code,
                   cfg.has_setup_commands);
    return;
  }

  // 没有 launch.json 配置：沿用单文件调试回退逻辑。
  if (path.empty()) {
    show_debug_output();
    debug_out_.set_title("调试");
    debug_out_.clear();
      debug_out_.append(
        "没有可调试的文件：请先打开源文件，或在 .quanta/launch.json 中配置 program\n");
    notify("没有打开的文件，无法启动调试");
    layout_views();
    return;
  }
  const bool cpp_source = ext == ".cpp" || ext == ".cc" || ext == ".cxx" || ext == ".c";
  const bool cpp_header = ext == ".h" || ext == ".hpp" || ext == ".hh" || ext == ".hxx";
  if (!(ext == ".py" || cpp_source)) {
    show_debug_output();
    debug_out_.set_title("调试");
    debug_out_.clear();
    debug_out_.append("暂不支持调试 " + ext + " 文件" +
                  (cpp_header ? "；可在 launch.json 中配置 program 后启动调试" : "") + "\n");
    layout_views();
    return;
  }
  const bool is_python = ext == ".py";
  const std::string python = is_python ? python_launcher(lroot, vfs_) : std::string();
  if (is_python) {
    if (!python_preflight(python)) return;
    setup_ascii_alias("");
  } else {
    if (!gdb_preflight()) return;
    if (!is_remote())
      setup_ascii_alias(ws_inside(path, root_dir_) ? root_dir_ : fdir);
    else
      setup_ascii_alias("");
  }
  std::string command;
  std::string program = path;
  if (is_python) {
    command = python + " -m debugpy.adapter";
  } else if (cpp_source) {
    const std::string stem = ws_stem(path);
    const std::string bin_dir = single_file_bin_dir(fdir);
    // 和 Ctrl+B 一致：单文件可执行文件放到用户缓存目录，不再在源码目录建 .quanta/。
    program = ws_join(bin_dir, core::shell::target_exe_name(is_remote(), stem));
    // 没有可执行文件、或者它比源文件还旧：先编译，成功后再起调试（相当于 preLaunchTask）
    const core::FileStat src_st = ws_stat(path);
    const core::FileStat bin_st = ws_stat(program);
    const bool missing = !bin_st.exists;
    const bool stale = !missing && src_st.mtime_ns > bin_st.mtime_ns;
    if (missing || stale) {
      const std::string qp = core::shell::target_quote(is_remote(), path);
      if (process_running()) {
        show_debug_output();
        debug_out_.append("已有命令仍在运行，请先停止后再启动调试\n");
        layout_views();
        return;
      }
      if (!proc_) {
        show_debug_output();
        debug_out_.set_title("调试");
        debug_out_.append("找不到可执行文件 " + program + "\n请先用 Ctrl+B 编译（带调试符号）\n");
        return;
      }
      vfs_ref().mkdir_p(bin_dir);
      std::string cmd;
      const std::string shadow_dir = to_shadow_path(fdir);
      if (!alias_shadow_root_.empty() && slash_path(shadow_dir) != slash_path(fdir) &&
          !has_non_ascii(program)) {
        // 在 ASCII 影子目录里编译，输出到纯 ASCII 缓存路径：g++/ld 与 gdb 均不会拿到非 ASCII 参数。
        const std::string rel_src = ws_filename(path);
        cmd = compiler_temp_env(bin_dir, false) + std::string(core::shell::kCxx) +
              " -std=c++20 -O0 -g -Wall -Wextra -fdiagnostics-color=always -o " +
              shell_quote(program) + " " + shell_quote(rel_src);
        cmd = core::shell::in_dir(shadow_dir, cmd);
      } else {
        cmd = compiler_temp_env(bin_dir, is_remote()) + std::string(core::shell::kCxx) +
              " -std=c++20 -O0 -g -Wall -Wextra -fdiagnostics-color=always -o " +
              core::shell::target_quote(is_remote(), program) + " " + qp;
      }
      last_compile_real_dir_ = fdir;
      show_debug_output();
      debug_out_.set_title("编译 · " + ws_filename(path));
      debug_out_.clear();
      last_exit_ = -1;
      problem_carry_.clear();
      debug_out_.append("$ " + cmd + "\n\n");
      debug_after_build_ = true;
      debug_skip_prelaunch_ = false;
      try {
        proc_->start(cmd);
      } catch (const std::exception& e) {
        debug_after_build_ = false;
        debug_skip_prelaunch_ = false;
        debug_out_.append(std::string("启动编译失败: ") + e.what() + "\n");
      }
      layout_views();
      lsp_dirty_ = true;
      return;
    }
    command = gdb_launch_command();
  }
  launch_session(is_python, command, program, fdir, "false", {}, {}, true, false);
}

void Workspace::debug_step_over() {
  if (dap_ && debug_active_ && debug_paused_) dap_->next();
}


void Workspace::debug_step_in() {
  if (dap_ && debug_active_ && debug_paused_) dap_->step_in();
}


void Workspace::debug_step_out() {
  if (dap_ && debug_active_ && debug_paused_) dap_->step_out();
}

void Workspace::on_debug_toolbar_click(int id) {
  if (!debug_active_) return;
  switch (id) {
    case 0:
      if (debug_paused_) debug_start_or_continue();
      break;
    case 1:
      debug_step_over();
      break;
    case 2:
      debug_step_in();
      break;
    case 3:
      debug_step_out();
      break;
    case 4:
      debug_restart();
      break;
    case 5:
      debug_stop();
      break;
    case 6:
      debug_pause();
      break;
    default:
      break;
  }
}


void Workspace::debug_stop() {
  if (dap_ && debug_active_) dap_->stop();
  end_debug_session("");
}


void Workspace::debug_restart() {
  // 没在调试就等同 F5；在调试则停掉、切回那次的文件再重起（VS Code 的 Ctrl+Shift+F5）
  if (!debug_active_) {
    debug_start_or_continue();
    return;
  }
  if (debug_source_path_.empty()) {
    // 没有活动文件、仅按 launch.json 配置启动时，重启仍沿用同一配置（debug_config_name_）。
    debug_stop();
    debug_start_or_continue();
    return;
  }
  const std::string path = debug_source_path_;
  debug_stop();
  // 堆栈可能停在其他文件甚至标准库里；重启必须回到原始启动文件。
  open_or_focus(path);
  debug_start_or_continue();
}


void Workspace::debug_on_ready() {
  if (!dap_) return;
  for (const auto& [path, lines] : breakpoints_) {
    dap_->set_breakpoints(to_shadow_path(path), dap_points(path));
  }
  dispatch_exception_breakpoints();
  dap_->configuration_done();
}


void Workspace::debug_on_stopped(const std::string& reason) {
  debug_paused_ = true;
  clear_debug_hover();
  // 新 stop 的变量/监视/调用栈都还没回来，先清掉上一帧，避免新帧 scopes 为空或
  // 求值失败时旧父帧的值挂在新栈顶下面。
  vars_.clear();
  ++var_tree_gen_;
  var_children_.clear();
  var_nodes_.clear();
  pending_vars_.clear();
  debug_decls_.clear();
  debug_bindings_.clear();
  debug_panel_.set_variable_rows({});
  frames_.clear();
  debug_panel_.set_frames({});
  watch_vals_.clear();
  refresh_watches();
  eval_queue_.clear();
  manual_evals_ = 0;
  for (Tab& t : tabs_) {
    t.view->set_debug_row(-1);
    t.view->clear_inline_value();
  }
  debug_row_ = -1;
  debug_path_.clear();
  // 用户正盯着「输出」看程序结果时，单步/继续停住不要强制切回「调试」；
  // 只有在「输出」没显示时才展示调试记录。
  if (!panel_.visible()) show_debug_output();
  if (!reason.empty()) debug_out_.append("[停住: " + reason + "]\n");
  lsp_dirty_ = true;
}


void Workspace::debug_on_stack(const std::vector<core::DapFrame>& frames) {
  frames_ = frames;
  // gdb 在影子目录里返回的是 ASCII 影子路径，界面/编辑器一律用真实路径。
  if (!alias_shadow_root_.empty())
    for (core::DapFrame& frame : frames_) frame.path = from_shadow_path(frame.path);
  debug_panel_.set_frames(frames_);
  if (frames_.empty()) return;
  const core::DapFrame& top = frames_.front();
  debug_out_.append("栈顶 " + top.name + " @ " + top.path + ":" + std::to_string(top.line) + "\n");
  if (!top.path.empty()) {
    open_or_focus(top.path);
    if (Tab* t = active()) {
      t->view->goto_position(top.line - 1, 0);
      t->view->set_debug_row(top.line - 1);
      debug_row_ = top.line - 1;
      debug_path_ = ws_abs(top.path);
    }
  }
  // 若变量响应比栈帧先到（或旧帧变量已就绪），拿到停住行后立即补算行内值。
  if (!vars_.empty() && debug_row_ >= 0 && !debug_path_.empty()) {
    std::string source;
    for (Tab& tab : tabs_) {
      if (tab.is_virtual() || tab.doc->path().empty()) continue;
      if (same_path(ws_abs(tab.doc->path()), debug_path_)) {
        source = tab.doc->text();
        break;
      }
    }
    rebuild_debug_scope_bindings(source);
    refresh_debug_inline_values();
  }
  // 停住后按监视列表逐个求值，结果经 debug_show_value 回填监视区
  if (dap_) {
    for (const std::string& expr : watch_exprs_) {
      eval_queue_.push_back(expr);
      dap_->evaluate(expr);
    }
  }
  lsp_dirty_ = true;
}


void Workspace::debug_goto_frame(int index) {
  if (!debug_paused_ || index < 0 || index >= static_cast<int>(frames_.size())) return;
  const core::DapFrame& f = frames_[static_cast<size_t>(index)];
  clear_debug_hover();
  // 切帧先换掉整份变量/监视上下文，旧帧的结果一个都不能留在界面上。
  vars_.clear();
  ++var_tree_gen_;
  var_children_.clear();
  var_nodes_.clear();
  pending_vars_.clear();
  debug_decls_.clear();
  debug_bindings_.clear();
  debug_panel_.set_variable_rows({});
  watch_vals_.clear();
  eval_queue_.clear();
  manual_evals_ = 0;
  refresh_watches();
  for (Tab& tab : tabs_) {
    tab.view->set_debug_row(-1);
    tab.view->clear_inline_value();
  }
  debug_row_ = -1;
  debug_path_.clear();
  if (dap_) {
    dap_->select_frame(f.id);
    for (const std::string& expr : watch_exprs_) {
      eval_queue_.push_back(expr);
      dap_->evaluate(expr);
    }
  }
  if (!f.path.empty()) {
    open_or_focus(f.path);
    if (Tab* t = active()) {
      t->view->goto_position(f.line - 1, 0);
      t->view->set_debug_row(f.line - 1);
      debug_row_ = f.line - 1;
      debug_path_ = ws_abs(f.path);
    }
  }
  lsp_dirty_ = true;
}


void Workspace::debug_show_value(const std::string& value) {
  if (manual_evals_ > 0) {
    --manual_evals_;
    debug_out_.append(value + "\n");
    show_debug_output();
    lsp_dirty_ = true;
    return;
  }
  if (!eval_queue_.empty()) {
    watch_vals_[eval_queue_.front()] = value;
    eval_queue_.pop_front();
    refresh_watches();
    return;
  }
  debug_out_.append(value + "\n");
  show_debug_output();
  lsp_dirty_ = true;
}


void Workspace::add_watch() {
  prompt_.open("监视表达式", "", [this](const std::string& expr) {
    if (expr.empty()) return;
    if (std::find(watch_exprs_.begin(), watch_exprs_.end(), expr) != watch_exprs_.end()) return;
    watch_exprs_.push_back(expr);
    watch_vals_.erase(expr);
    refresh_watches();
    if (debug_active_ && dap_) {
      eval_queue_.push_back(expr);
      dap_->evaluate(expr);
    }
  });
}


void Workspace::clear_watches() {
  watch_exprs_.clear();
  watch_vals_.clear();
  eval_queue_.clear();
  refresh_watches();
}


void Workspace::refresh_watches() {
  std::vector<WatchRow> rows;
  rows.reserve(watch_exprs_.size());
  for (const std::string& expr : watch_exprs_) {
    auto it = watch_vals_.find(expr);
    rows.push_back(WatchRow{expr, it == watch_vals_.end() ? std::string() : it->second});
  }
  debug_panel_.set_watches(std::move(rows));
  lsp_dirty_ = true;
}


void Workspace::debug_on_variables(const std::vector<core::DapVar>& vars) {
  vars_ = vars;
  rebuild_variable_rows();
  std::string source;
  for (Tab& tab : tabs_) {
    if (tab.is_virtual() || tab.doc->path().empty() || debug_path_.empty()) continue;
    if (same_path(ws_abs(tab.doc->path()), debug_path_)) {
      source = tab.doc->text();
      break;
    }
  }
  rebuild_debug_scope_bindings(source);
  refresh_debug_inline_values();
  full_repaint_ = true;
  lsp_dirty_ = true;
  if (vars.empty()) return;
  for (const core::DapVar& v : vars) {
    std::string line = "  " + v.name;
    if (!v.type.empty()) line += " : " + v.type;
    line += " = " + v.value;
    debug_out_.append(line + "\n");
  }
  lsp_dirty_ = true;
}

void Workspace::rebuild_variable_rows() {
  var_nodes_.clear();
  std::vector<DebugPanel::VariableRow> rows;
  std::function<void(const std::vector<core::DapVar>&, const std::string&, int)> add;
  add = [&](const std::vector<core::DapVar>& list, const std::string& prefix, int depth) {
    for (size_t i = 0; i < list.size(); ++i) {
      const core::DapVar& v = list[i];
      std::string key = prefix.empty() ? v.name : prefix + "." + v.name;
      if (key.empty()) key = "var" + std::to_string(i);
      while (var_nodes_.count(key)) key += "'";
      var_nodes_[key] = v;
      const bool expandable = v.variables_reference > 0;
      const bool expanded = expandable && expanded_vars_.count(key) != 0;
      rows.push_back(DebugPanel::VariableRow{v, depth, expanded, expandable, key});
      if (!expanded) continue;
      if (auto it = var_children_.find(key); it != var_children_.end()) {
        add(it->second, key, depth + 1);
        continue;
      }
      if (dap_ && debug_paused_ && dap_->running() && !pending_vars_.count(key)) {
        pending_vars_.insert(key);
        const uint64_t gen = var_tree_gen_;
        dap_->fetch_variables(v.variables_reference,
                              [this, key, gen](const std::vector<core::DapVar>& children) {
                                if (gen != var_tree_gen_) return;
                                pending_vars_.erase(key);
                                var_children_[key] = children;
                                rebuild_variable_rows();
                                lsp_dirty_ = true;
                                full_repaint_ = true;
                              });
      }
    }
  };
  add(vars_, "", 0);
  debug_panel_.set_variable_rows(std::move(rows));
  lsp_dirty_ = true;
}

void Workspace::toggle_debug_variable(const std::string& key) {
  auto it = var_nodes_.find(key);
  if (it == var_nodes_.end()) return;
  if (expanded_vars_.count(key)) {
    expanded_vars_.erase(key);
  } else {
    if (it->second.variables_reference <= 0) return;
    expanded_vars_.insert(key);
  }
  rebuild_variable_rows();
  full_repaint_ = true;
}


static bool debug_in_comment_or_string(std::string_view text, size_t offset) {
  bool block = false;
  for (size_t i = 0; i < offset && i < text.size();) {
    const char c = text[i];
    if (block) {
      if (c == '*' && i + 1 < text.size() && text[i + 1] == '/') {
        block = false;
        i += 2;
      } else {
        ++i;
      }
      continue;
    }
    if (c == '/' && i + 1 < text.size() && text[i + 1] == '/') {
      const size_t nl = text.find('\n', i + 2);
      if (nl == std::string_view::npos || nl >= offset) return true;
      i = nl + 1;
      continue;
    }
    if (c == '/' && i + 1 < text.size() && text[i + 1] == '*') {
      block = true;
      i += 2;
      continue;
    }
    if (c == '"' || c == '\'') {
      const char quote = c;
      ++i;
      while (i < text.size()) {
        if (text[i] == '\\') {
          i += 2;
          continue;
        }
        if (text[i] == quote) {
          ++i;
          break;
        }
        ++i;
      }
      if (i > offset) return true;
      continue;
    }
    ++i;
  }
  return block;
}

void Workspace::rebuild_debug_scope_bindings(const std::string& source) {
  debug_decls_.clear();
  debug_bindings_.clear();
  if (vars_.empty()) return;
  struct Tok {
    std::string text;
    size_t start = 0;
    size_t end = 0;
    int line = 0;
    bool ident = false;
  };
  std::vector<Tok> toks;
  int line = 0;
  const size_t n = source.size();
  for (size_t i = 0; i < n;) {
    const unsigned char c = static_cast<unsigned char>(source[i]);
    if (c == '\n') {
      ++line;
      ++i;
      continue;
    }
    if (c == ' ' || c == '\t' || c == '\r') {
      ++i;
      continue;
    }
    if (c == '/' && i + 1 < n && source[i + 1] == '/') {
      while (i < n && source[i] != '\n') ++i;
      continue;
    }
    if (c == '/' && i + 1 < n && source[i + 1] == '*') {
      i += 2;
      while (i + 1 < n && !(source[i] == '*' && source[i + 1] == '/')) {
        if (source[i] == '\n') ++line;
        ++i;
      }
      i = std::min(n, i + 2);
      continue;
    }
    if (c == '"' || c == '\'') {
      const char quote = source[i++];
      while (i < n) {
        if (source[i] == '\\') {
          i = std::min(n, i + 2);
          continue;
        }
        if (source[i] == quote) {
          ++i;
          break;
        }
        if (source[i] == '\n') ++line;
        ++i;
      }
      continue;
    }
    const bool ident = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80;
    if (ident || (c >= '0' && c <= '9')) {
      const size_t s0 = i;
      while (i < n) {
        const unsigned char d = static_cast<unsigned char>(source[i]);
        if (ident) {
          if (!((d >= 'a' && d <= 'z') || (d >= 'A' && d <= 'Z') || (d >= '0' && d <= '9') ||
                d == '_' || d >= 0x80))
            break;
        } else {
          if (!((d >= '0' && d <= '9') || (d >= 'a' && d <= 'z') || (d >= 'A' && d <= 'Z') ||
                d == '.' || d == '_'))
            break;
        }
        ++i;
      }
      toks.push_back(Tok{source.substr(s0, i - s0), s0, i, line, ident});
      continue;
    }
    toks.push_back(Tok{std::string(1, source[i]), i, i + 1, line, false});
    ++i;
  }
  const size_t nt = toks.size();
  std::vector<int> brace_match(nt, -1);
  std::vector<int> brace_stack;
  for (size_t i = 0; i < nt; ++i) {
    if (toks[i].text == "{") {
      brace_stack.push_back(static_cast<int>(i));
    } else if (toks[i].text == "}" && !brace_stack.empty()) {
      const int open = brace_stack.back();
      brace_stack.pop_back();
      brace_match[static_cast<size_t>(open)] = static_cast<int>(i);
    }
  }
  const std::string ext = debug_path_.empty() ? std::string() : lower_ext(debug_path_);
  const bool cpp = ext == ".c" || ext == ".cc" || ext == ".cpp" || ext == ".cxx" ||
                   ext == ".h" || ext == ".hh" || ext == ".hpp" || ext == ".hxx";
  std::map<std::string, std::vector<core::DapVar>> groups;
  for (const core::DapVar& v : vars_) {
    std::string base = v.name;
    const size_t hash = base.rfind(" #");
    if (hash != std::string::npos && hash + 2 < base.size()) {
      bool digits = true;
      for (size_t k = hash + 2; k < base.size(); ++k)
        if (base[k] < '0' || base[k] > '9') digits = false;
      if (digits) base.resize(hash);
    }
    if (base.empty()) continue;
    groups[base].push_back(v);
  }
  if (cpp) {
    static const std::set<std::string> kNotType = {
        "return", "if", "else", "for", "while", "do", "switch", "case", "default",
        "break", "continue", "goto", "sizeof", "alignof", "typeid", "new", "delete",
        "throw", "try", "catch", "using", "namespace", "typedef", "operator", "template",
        "class", "struct", "enum", "union", "public", "private", "protected", "friend",
        "static_cast", "dynamic_cast", "reinterpret_cast", "const_cast", "decltype",
    };
    size_t pause_line_start = source.size();
    if (debug_row_ >= 0) {
      size_t off = 0;
      for (int r = 0; r < debug_row_ && off < source.size(); ++r) {
        const size_t nl = source.find('\n', off);
        if (nl == std::string::npos) {
          off = source.size();
          break;
        }
        off = nl + 1;
      }
      pause_line_start = off;
    }
    std::vector<int> enclosing(nt, -1);
    brace_stack.clear();
    for (size_t i = 0; i < nt; ++i) {
      if (toks[i].text == "}") {
        if (!brace_stack.empty()) brace_stack.pop_back();
      }
      enclosing[i] = brace_stack.empty() ? -1 : brace_stack.back();
      if (toks[i].text == "{") brace_stack.push_back(static_cast<int>(i));
    }
    std::vector<int> paren_match(nt, -1);
    std::vector<int> paren_stack;
    for (size_t i = 0; i < nt; ++i) {
      if (toks[i].text == "(") {
        paren_stack.push_back(static_cast<int>(i));
      } else if (toks[i].text == ")" && !paren_stack.empty()) {
        const int open = paren_stack.back();
        paren_stack.pop_back();
        paren_match[static_cast<size_t>(open)] = static_cast<int>(i);
      }
    }
    std::vector<int> enclosing_paren(nt, -1);
    paren_stack.clear();
    std::vector<int> paren_depth_at(nt, 0);
    int pd = 0;
    for (size_t i = 0; i < nt; ++i) {
      if (toks[i].text == ")") {
        if (!paren_stack.empty()) paren_stack.pop_back();
        pd = std::max(0, pd - 1);
      }
      enclosing_paren[i] = paren_stack.empty() ? -1 : paren_stack.back();
      paren_depth_at[i] = pd;
      if (toks[i].text == "(") {
        paren_stack.push_back(static_cast<int>(i));
        ++pd;
      }
    }
    for (size_t i = 0; i < nt; ++i) {
      if (!toks[i].ident) continue;
      if (!groups.count(toks[i].text)) continue;
      if (i + 1 >= nt) continue;
      const std::string& next = toks[i + 1].text;
      if (next != "=" && next != ";" && next != "[" && next != "{") continue;
      if (i == 0) continue;
      int for_paren = -1;
      if (paren_depth_at[i] != 0) {
        for_paren = enclosing_paren[i];
        if (for_paren <= 0 || toks[static_cast<size_t>(for_paren - 1)].text != "for") continue;
      }
      const Tok& prev = toks[i - 1];
      bool type_like = false;
      if (prev.text == "*" || prev.text == "&" || prev.text == "&&" || prev.text == ">") {
        if (i >= 2 && (toks[i - 2].ident || toks[i - 2].text == ">" || toks[i - 2].text == "*" ||
                       toks[i - 2].text == "&"))
          type_like = true;
      } else if (prev.ident && !kNotType.count(prev.text)) {
        type_like = true;
      }
      if (!type_like) continue;
      DebugScopeDecl d;
      d.name = toks[i].text;
      d.start_off = toks[i].start;
      d.line = toks[i].line;
      if (for_paren > 0) {
        const int close = paren_match[static_cast<size_t>(for_paren)];
        const int after = close >= 0 ? close + 1 : -1;
        d.scope_start = toks[static_cast<size_t>(for_paren - 1)].start;
        d.scope_end = source.size();
        if (after >= 0 && after < static_cast<int>(nt) &&
            toks[static_cast<size_t>(after)].text == "{" &&
            brace_match[static_cast<size_t>(after)] >= 0) {
          d.scope_start = toks[static_cast<size_t>(after)].start;
          d.scope_end = toks[static_cast<size_t>(brace_match[static_cast<size_t>(after)])].start;
        } else if (after >= 0 && after < static_cast<int>(nt)) {
          for (int j = after; j < static_cast<int>(nt); ++j) {
            if (toks[static_cast<size_t>(j)].text == ";") {
              d.scope_end = toks[static_cast<size_t>(j)].end;
              break;
            }
          }
        }
      } else {
        const int open = enclosing[i];
        if (open >= 0 && brace_match[static_cast<size_t>(open)] >= 0) {
          d.scope_start = toks[static_cast<size_t>(open)].start;
          d.scope_end = toks[static_cast<size_t>(brace_match[static_cast<size_t>(open)])].start;
        } else {
          d.scope_start = 0;
          d.scope_end = source.size();
        }
      }
      debug_decls_.push_back(std::move(d));
    }
    for (auto& [base, entries] : groups) {
      if (cpp && entries.size() > 1) {
        // gdb 的 Locals 列表通常内层在前、外层在后（i、i #2）；按 # 序号更稳妥。
        bool has_suffix = false;
        for (const auto& v : entries)
          if (v.name.find(" #") != std::string::npos) has_suffix = true;
        if (has_suffix) {
          auto suffix_no = [](const core::DapVar& v) {
            const size_t p = v.name.rfind(" #");
            if (p == std::string::npos) return 1;
            return std::atoi(v.name.c_str() + p + 2);
          };
          std::stable_sort(entries.begin(), entries.end(), [&](const core::DapVar& a,
                                                              const core::DapVar& b) {
            return suffix_no(a) < suffix_no(b);
          });
        }
      }
      std::vector<int> visible;
      for (int di = 0; di < static_cast<int>(debug_decls_.size()); ++di) {
        const DebugScopeDecl& d = debug_decls_[static_cast<size_t>(di)];
        if (d.name != base) continue;
        if (debug_row_ < 0 || d.line > debug_row_) continue;
        if (d.scope_start > pause_line_start || pause_line_start >= d.scope_end) continue;
        visible.push_back(di);
      }
      std::sort(visible.begin(), visible.end(), [&](int a, int b) {
        const DebugScopeDecl& da = debug_decls_[static_cast<size_t>(a)];
        const DebugScopeDecl& db = debug_decls_[static_cast<size_t>(b)];
        const size_t sa = da.scope_end - da.scope_start;
        const size_t sb = db.scope_end - db.scope_start;
        if (sa != sb) return sa < sb;
        return da.start_off > db.start_off;
      });
      if (visible.empty()) {
        DebugVarBinding b;
        b.base = base;
        b.display = entries.front().name;
        b.var = entries.front();
        b.decl_id = -1;
        debug_bindings_.push_back(std::move(b));
      } else {
        for (size_t k = 0; k < entries.size() && k < visible.size(); ++k) {
          DebugVarBinding b;
          b.base = base;
          b.display = entries[k].name;
          b.var = entries[k];
          b.decl_id = visible[k];
          debug_bindings_.push_back(std::move(b));
        }
      }
    }
  } else {
    for (const auto& [base, entries] : groups) {
      if (entries.empty()) continue;
      DebugVarBinding b;
      b.base = base;
      b.display = entries.front().name;
      b.var = entries.front();
      b.decl_id = -1;
      debug_bindings_.push_back(std::move(b));
    }
  }
}

int Workspace::debug_binding_index_for(const std::string& base, size_t offset) const {
  int best = -1;
  size_t best_span = static_cast<size_t>(-1);
  for (int i = 0; i < static_cast<int>(debug_decls_.size()); ++i) {
    const DebugScopeDecl& d = debug_decls_[static_cast<size_t>(i)];
    if (d.name != base) continue;
    if (d.start_off > offset) continue;
    if (offset < d.scope_start || offset >= d.scope_end) continue;
    const size_t span = d.scope_end - d.scope_start;
    if (best < 0 || span < best_span || (span == best_span && d.start_off > debug_decls_[best].start_off)) {
      best = i;
      best_span = span;
    }
  }
  if (best >= 0) {
    for (int i = 0; i < static_cast<int>(debug_bindings_.size()); ++i)
      if (debug_bindings_[static_cast<size_t>(i)].decl_id == best) return i;
    return -1;
  }
  for (int i = 0; i < static_cast<int>(debug_bindings_.size()); ++i) {
    const DebugVarBinding& b = debug_bindings_[static_cast<size_t>(i)];
    if (b.decl_id == -1 && b.base == base) return i;
  }
  return -1;
}

void Workspace::refresh_debug_inline_values() {
  const auto is_ident_name = [](const std::string& name) {
    if (name.empty()) return false;
    auto ident_start = [](unsigned char c) {
      return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80;
    };
    auto ident_char = [&](unsigned char c) { return ident_start(c) || (c >= '0' && c <= '9'); };
    if (!ident_start(static_cast<unsigned char>(name[0]))) return false;
    for (unsigned char c : name)
      if (!ident_char(c)) return false;
    if (name.size() >= 4 && name.rfind("__", 0) == 0 &&
        name.compare(name.size() - 2, 2, "__") == 0)
      return false;
    return true;
  };
  const auto simple_type = [](const core::DapVar& v) {
    const std::string& val = v.value;
    if (val.empty() || val == "<无结果>" || val == "<不可用>") return false;
    if (val.size() > 96) return false;
    if (val.front() == '{' || val.front() == '[' || val.front() == '<' || val.front() == '(')
      return false;
    if (val.find('{') != std::string::npos || val.find('[') != std::string::npos ||
        val.find('\n') != std::string::npos)
      return false;
    if (v.type.empty()) return true;
    std::string t = v.type;
    for (char& c : t) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const char* scalar_tokens[] = {
        "int", "long", "short", "char", "signed", "unsigned", "float", "double",
        "bool", "size_t", "int8", "int16", "int32", "int64", "uint", "byte", "string",
        "str", "none", "number", "boolean", "enum",
    };
    const char* complex_tokens[] = {
        "struct", "class", "vector", "map", "set", "list", "deque", "array", "tuple",
        "dict", "object", "matrix", "tensor",
    };
    for (const char* bad : complex_tokens)
      if (t.find(bad) != std::string::npos) return false;
    for (const char* good : scalar_tokens)
      if (t.find(good) != std::string::npos) return true;
    return t.find('*') != std::string::npos;
  };
  const auto truncate_utf8 = [](std::string s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    size_t cut = max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
    s.resize(cut);
    return s + "…";
  };
  for (Tab& t : tabs_) {
    if (t.is_virtual() || t.doc->path().empty()) continue;
    if (debug_path_.empty() || !same_path(ws_abs(t.doc->path()), debug_path_) || debug_row_ < 0 ||
        debug_bindings_.empty()) {
      t.view->clear_inline_value();
      continue;
    }
    std::map<int, std::string> per_line;
    const std::string& text = t.doc->text();
    const auto ident_start = [](unsigned char c) {
      return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80;
    };
    const auto ident_char = [&](unsigned char c) {
      return ident_start(c) || (c >= '0' && c <= '9');
    };
    const int rows = t.doc->line_count();
    bool in_block_comment = false;
    for (int row = 0; row < rows; ++row) {
      const size_t lb = t.doc->line_begin(row);
      const size_t le = t.doc->line_end(row);
      std::vector<size_t> chosen;
      std::set<size_t> chosen_set;
      // 跳过注释/字符串中的伪变量，注释掉的代码不能冒出实时值
      size_t first_nonspace = lb;
      while (first_nonspace < le &&
             (text[first_nonspace] == ' ' || text[first_nonspace] == '\t'))
        ++first_nonspace;
      const bool directive = first_nonspace < le && text[first_nonspace] == '#';
      for (size_t i = lb; i < le && !directive;) {
        if (in_block_comment) {
          const size_t close = text.find("*/", i);
          if (close == std::string::npos || close >= le) {
            i = le;
            break;
          }
          in_block_comment = false;
          i = close + 2;
          continue;
        }
        if (text[i] == '/' && i + 1 < le && text[i + 1] == '/') break;
        if (text[i] == '/' && i + 1 < le && text[i + 1] == '*') {
          in_block_comment = true;
          i += 2;
          continue;
        }
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == '"' || c == '\'') {
          const char quote = static_cast<char>(c);
          ++i;
          while (i < le) {
            if (text[i] == '\\') {
              i = std::min(le, i + 2);
              continue;
            }
            if (text[i] == quote) {
              ++i;
              break;
            }
            ++i;
          }
          continue;
        }
        if (!ident_start(c)) {
          ++i;
          continue;
        }
        const size_t s0 = i;
        while (i < le && ident_char(static_cast<unsigned char>(text[i]))) ++i;
        const std::string name = text.substr(s0, i - s0);
        const int bidx = debug_binding_index_for(name, s0);
        if (bidx < 0) continue;
        const DebugVarBinding& binding = debug_bindings_[static_cast<size_t>(bidx)];
        if (!is_ident_name(binding.base) || !simple_type(binding.var)) continue;
        const size_t idx = static_cast<size_t>(bidx);
        if (chosen_set.insert(idx).second) chosen.push_back(idx);
      }
      if (row == debug_row_) {
        std::set<std::string> used_bases;
        for (const size_t idx : chosen) used_bases.insert(debug_bindings_[idx].base);
        for (size_t idx = 0; idx < debug_bindings_.size(); ++idx) {
          if (chosen_set.count(idx)) continue;
          const DebugVarBinding& b = debug_bindings_[idx];
          if (!is_ident_name(b.base) || !simple_type(b.var)) continue;
          if (used_bases.count(b.base)) continue;
          used_bases.insert(b.base);
          chosen.push_back(idx);
        }
      }
      if (chosen.empty()) continue;
      std::string label;
      std::set<std::string> label_bases;
      for (const size_t idx : chosen) {
        const DebugVarBinding& b = debug_bindings_[idx];
        if (!label.empty()) label += ", ";
        const std::string shown_name =
            label_bases.insert(b.base).second ? b.base : b.display;
        label += shown_name + " = " + truncate_utf8(b.var.value, 48);
      }
      per_line[row] = truncate_utf8(label, 160);
    }
    t.view->set_inline_values(std::move(per_line));
  }
}


void Workspace::clear_debug_hover() {
  ++debug_hover_gen_;
  debug_hover_expr_.clear();
  if (debug_hover_shown_) {
    hover_text_.clear();
    hover_box_ = Rect{};
    debug_hover_shown_ = false;
  }
}


void Workspace::debug_hover_tick(bool& repaint) {
  if (!debug_paused_) return;
  if (!hover_text_.empty() && !debug_hover_shown_) return;  // LSP 已有提示时不覆盖
  Tab* t = active();
  if (!t || t->is_virtual() || t->doc->path().empty()) return;
  if (hit_layer_at(last_x_, last_y_) != UiLayer::EditorPane ||
      last_x_ < editor_x_ || last_x_ >= content_right_ || last_y_ < editor_top_ ||
      last_y_ >= work_bottom() - bottom_h_)
    return;
  if (hover_move_ms_ <= 0.0 || now_ms() - hover_move_ms_ < 280.0) return;
  size_t off = 0;
  if (!t->view->text_offset_at_point(local_x(last_x_), last_y_ - editor_top_, off)) return;
  size_t begin = 0, end = 0;
  if (!t->view->word_span_at(off, begin, end)) return;
  const std::string& text = t->doc->text();
  if (debug_in_comment_or_string(text, begin)) return;
  const auto ident_start = [](unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80;
  };
  const auto ident_char = [&](unsigned char c) {
    return ident_start(c) || (c >= '0' && c <= '9');
  };
  size_t chain_end = end;
  while (chain_end < text.size()) {
    if (text[chain_end] == '.' && chain_end + 1 < text.size() &&
        ident_start(static_cast<unsigned char>(text[chain_end + 1]))) {
      chain_end += 2;
      while (chain_end < text.size() &&
             ident_char(static_cast<unsigned char>(text[chain_end])))
        ++chain_end;
      continue;
    }
    if (text[chain_end] == '-' && chain_end + 2 < text.size() && text[chain_end + 1] == '>' &&
        ident_start(static_cast<unsigned char>(text[chain_end + 2]))) {
      chain_end += 3;
      while (chain_end < text.size() &&
             ident_char(static_cast<unsigned char>(text[chain_end])))
        ++chain_end;
      continue;
    }
    if (text[chain_end] == '[') {
      int depth = 0;
      size_t j = chain_end;
      for (; j < text.size() && j - chain_end < 80; ++j) {
        if (text[j] == '[') ++depth;
        else if (text[j] == ']' && --depth == 0) break;
      }
      if (j < text.size() && text[j] == ']') {
        chain_end = j + 1;
        continue;
      }
    }
    break;
  }
  const std::string expr = text.substr(begin, chain_end - begin);
  if (expr.empty() || expr == debug_hover_expr_) return;
  debug_hover_expr_ = expr;
  hover_move_ms_ = 0.0;
  const auto truncate_utf8 = [](std::string s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    size_t cut = max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
    s.resize(cut);
    return s + "…";
  };
  const std::string base = text.substr(begin, end - begin);
  const int bidx = debug_binding_index_for(base, begin);
  const DebugVarBinding* binding =
      bidx >= 0 ? &debug_bindings_[static_cast<size_t>(bidx)] : nullptr;
  if (binding && (expr == base || binding->var.name != binding->base)) {
    std::string tip = expr == base ? base : expr;
    tip += " = " + truncate_utf8(binding->var.value, 96);
    if (!binding->var.type.empty()) tip += "  (" + binding->var.type + ")";
    if (binding->var.name != binding->base) tip += "  [外层同名变量]";
    hover_text_ = std::move(tip);
    hover_box_ = Rect{};
    debug_hover_shown_ = true;
    repaint = true;
    return;
  }
  if (!binding) {
    const core::DapVar* local = nullptr;
    for (const core::DapVar& v : vars_)
      if (v.name == base) {
        local = &v;
        break;
      }
    if (local && expr == base) {
      std::string tip = base + " = " + truncate_utf8(local->value, 96);
      if (!local->type.empty()) tip += "  (" + local->type + ")";
      hover_text_ = std::move(tip);
      hover_box_ = Rect{};
      debug_hover_shown_ = true;
      repaint = true;
      return;
    }
  }
  if (!dap_ || !dap_->running()) return;
  const uint64_t gen = ++debug_hover_gen_;
  dap_->evaluate_async(expr, "hover",
                       [this, gen, expr](const std::string& value, bool ok) {
                         if (!ok || gen != debug_hover_gen_ || !debug_paused_)
                           return;
                         hover_text_ = expr + " = " +
                                       (value.size() > 96 ? value.substr(0, 96) + "…" : value);
                         hover_box_ = Rect{};
                         debug_hover_shown_ = true;
                         lsp_dirty_ = true;
                         full_repaint_ = true;
                       });
}


void Workspace::debug_on_continued() {
  debug_paused_ = false;
  clear_debug_hover();
  frames_.clear();
  debug_panel_.set_frames({});
  vars_.clear();
  ++var_tree_gen_;
  var_children_.clear();
  var_nodes_.clear();
  pending_vars_.clear();
  debug_decls_.clear();
  debug_bindings_.clear();
  debug_panel_.set_variable_rows({});
  watch_vals_.clear();
  refresh_watches();
  eval_queue_.clear();
  manual_evals_ = 0;
  for (Tab& t : tabs_) {
    t.view->set_debug_row(-1);
    t.view->clear_inline_value();
  }
  debug_row_ = -1;
  debug_path_.clear();
  lsp_dirty_ = true;
}


void Workspace::end_debug_session(const std::string& note) {
  debug_active_ = false;
  clear_debug_hover();
  debug_paused_ = false;
  debug_row_ = -1;
  frames_.clear();
  vars_.clear();
  ++var_tree_gen_;
  var_children_.clear();
  var_nodes_.clear();
  expanded_vars_.clear();
  pending_vars_.clear();
  eval_queue_.clear();
  manual_evals_ = 0;
  debug_panel_.clear();
  for (Tab& t : tabs_) {
    t.view->set_debug_row(-1);
    t.view->clear_inline_value();
  }
  if (!note.empty()) {
    debug_out_.append("\n[" + note + "]\n");
    // 本次调试程序有 stdout/stderr 时保留「输出」页可见，避免结束后自动跳回「调试」
    // 让用户误以为程序什么都没打印；没有程序输出时才展示调试日志。
    if (!debug_program_output_) show_debug_output();
  }
  debug_program_output_ = false;
  lsp_dirty_ = true;
}


void Workspace::debug_on_terminated() {
  // 程序正常退出后 gdb DAP adaptor 不会自己结束，必须主动回收，否则会留僵尸 gdb 进程。
  if (dap_) dap_->stop();
  end_debug_session("调试会话结束");
}


void Workspace::debug_on_adapter_exit() {
  // 不是正常结束，必须让用户知道刚才那次调试已经不在了，否则 F5/单步全都没有反应。
  const bool was_active = debug_active_;
  const std::string command = debug_adapter_command_;
  end_debug_session("调试适配器已退出，调试会话已结束");
  if (!was_active) return;
  std::string detail = "调试适配器意外退出";
  if (!command.empty()) detail += "：" + command;
  std::string hint;
  if (lower_ext(debug_source_path_) == ".py")
    hint = "请检查项目解释器是否可用（缺少 debugpy 时运行 <解释器> -m pip install debugpy）";
  else
    hint = "请检查 gdb 或自定义调试适配器是否已安装且可执行";
  show_debug_output();
  debug_out_.append(detail + "（不是正常结束）\n");
  debug_out_.append("提示：" + hint + "\n");
  notify(detail + "；调试状态已复位，按 F5 可重新启动");
}


void Workspace::debug_output(const std::string& text, const std::string& category) {
  const bool program_output =
      category.empty() || category == "stdout" || category == "stderr";
  if (program_output) {
    panel_.append(text);
    if (!text.empty()) {
      debug_program_output_ = true;
      // 程序屏幕输出进「输出」；调试记录留在「调试」页。
      panel_.set_visible(true);
      debug_out_.set_visible(false);
      problems_view_.set_visible(false);
      ports_view_.set_visible(false);
      bool hid_term = false;
      for (auto& tm : terms_) {
        if (tm->visible()) hid_term = true;
        tm->set_visible(false);
      }
      if (hid_term && term_focused()) set_focus(FocusArea::Editor);
    }
  } else {
    debug_out_.append(text);
  }
  lsp_dirty_ = true;
}


void Workspace::debug_log(const std::string& text) {
  if (text.rfind("evaluate 失败", 0) == 0 && manual_evals_ > 0) --manual_evals_;
  debug_out_.append("[dap] " + text + "\n");
  lsp_dirty_ = true;
}



bool Workspace::start_parallel_unit(ParallelUnit& unit) {
  if (!unit.host) return false;
  if (unit.next >= unit.chain.size()) {
    unit.done = true;
    return true;
  }
  const auto& [name, cmd] = unit.chain[unit.next];
  panel_.append("[并行 " + unit.name + "] " + name + "\n$ " + cmd + "\n\n");
  try {
    unit.host->start(cmd);
  } catch (const std::exception& e) {
    panel_.append("并行任务启动失败: " + std::string(e.what()) + "\n");
    return false;
  }
  return true;
}

void Workspace::cancel_parallel() {
  if (!parallel_) return;
  for (auto& unit : parallel_->units) {
    if (unit.host && unit.host->running()) unit.host->kill();
  }
  parallel_.reset();
  debug_after_build_ = false;
  debug_skip_prelaunch_ = false;
  task_chain_.clear();
  task_chain_index_ = 0;
}

bool Workspace::process_running() const {
  if (proc_ && proc_->running()) return true;
  if (parallel_) {
    for (const auto& unit : parallel_->units) {
      if (!unit.done && unit.host && unit.host->running()) return true;
    }
  }
  return false;
}


int Workspace::process_fd() const { return proc_ ? proc_->fd() : -1; }


bool Workspace::poll_process() {
  if (!proc_ && !parallel_) return false;
  bool changed = false;
  if (parallel_) {
    bool all_done = true;
    for (auto& unit : parallel_->units) {
      if (unit.done || !unit.host) continue;
      const std::string out = unit.host->take_output();
      if (!out.empty()) {
        panel_.append(out);
        collect_problems(out);
        changed = true;
      }
      const int code = unit.host->poll();
      if (code < 0) {
        all_done = false;
        continue;
      }
      if (code != 0) {
        parallel_->failed = true;
        unit.done = true;
        panel_.append("\n并行任务 " + unit.name + " 失败（退出码 " + std::to_string(code) + "）\n");
        changed = true;
        continue;
      }
      if (unit.next + 1 < unit.chain.size()) {
        ++unit.next;
        if (!start_parallel_unit(unit)) {
          parallel_->failed = true;
          unit.done = true;
        } else {
          all_done = false;
        }
      } else {
        unit.done = true;
        changed = true;
      }
    }
    if (!all_done) return changed;
    if (parallel_->failed) {
      panel_.append("并行任务失败，后续任务与调试均未启动\n");
      last_exit_ = 1;
      cancel_parallel();
      layout_views();
      return true;
    }
    last_exit_ = 0;
    if (!parallel_->followup_cmd.empty()) {
      const std::string followup_name = parallel_->followup_name;
      const std::string followup_cmd = parallel_->followup_cmd;
      parallel_.reset();
      task_chain_ = {{followup_name, followup_cmd}};
      task_chain_index_ = 0;
      start_next_task();
      return true;
    }
    parallel_.reset();
    panel_.append("并行任务全部完成\n");
    if (debug_after_build_) {
      debug_after_build_ = false;
      debug_start_or_continue();
    }
    layout_views();
    return true;
  }
  const std::string out = proc_->take_output();
  if (!out.empty()) {
    panel_.append(out);
    collect_problems(out);
    changed = true;
  }
  const int code = proc_->poll();
  if (code >= 0 && code != last_exit_) {
    last_exit_ = code;
    if (!out.empty() && out.back() != '\n') panel_.append("\n");
    // 最后一行没有换行时也要参与诊断解析（gcc 的最后一条错误经常没有换行）。
    if (!problem_carry_.empty()) collect_problems("\n");
    changed = true;
    if (build_after_exit_) {
      build_after_exit_ = false;
      if (code == 0) {
        panel_.append("\n构建成功\n");
        notify("构建成功");
      } else {
        panel_.append("\n构建失败：上面是 CMake/编译器的输出，修完再按 F7\n");
        notify("构建失败，问题面板会列出编译错误");
        refresh_problems();
      }
    }
    if (!task_chain_.empty()) {
      const std::string name = task_chain_[task_chain_index_].first;
      if (code != 0) {
        task_chain_.clear();
        task_chain_index_ = 0;
        debug_after_build_ = false;
        debug_skip_prelaunch_ = false;
        panel_.append("\n任务 " + name + " 失败，后续任务与调试均未启动\n");
        return true;
      }
      ++task_chain_index_;
      if (task_chain_index_ < task_chain_.size()) {
        start_next_task();
        return true;
      }
      task_chain_.clear();
      task_chain_index_ = 0;
    }
    // F5 触发的前置任务或编译结束：成功才继续启动调试。
    if (debug_after_build_) {
      debug_after_build_ = false;
      if (code == 0) {
        debug_start_or_continue();
        return true;
      }
      debug_skip_prelaunch_ = false;
      panel_.append("\n前置任务或编译失败，没有启动调试\n");
    }
  }
  return changed;
}


void Workspace::stop_process() {
  if (parallel_) {
    cancel_parallel();
    panel_.append("[已停止]\n");
    last_exit_ = -1;
    layout_views();
    return;
  }
  task_chain_.clear();
  task_chain_index_ = 0;
  debug_after_build_ = false;
  debug_skip_prelaunch_ = false;
  if (!proc_ || !proc_->running()) return;
  proc_->kill();
  panel_.append("[已停止]\n");
  last_exit_ = -1;
  layout_views();
}


void Workspace::hide_bottom() {
  for (auto& tm : terms_) tm->set_visible(false);
  panel_.set_visible(false);
  debug_out_.set_visible(false);
  problems_view_.set_visible(false);
  ports_view_.set_visible(false);
  // 仅隐藏底部面板时保留终端分屏配对关系，再次唤起时原样恢复左右分屏。
  if (term_focused() || repl_focused() || focus_area_ == FocusArea::ProblemsFilter ||
      focus_area_ == FocusArea::ProblemsList || debug_console_focused()) {
    set_focus(FocusArea::Editor);
  } else {
    sync_term_focus();
  }
  panel_max_ = false;
  layout_views();
}


void Workspace::toggle_panel() {
  for (auto& tm : terms_) tm->set_visible(false);
  if (term_focused()) set_focus(FocusArea::Editor);
  else sync_term_focus();
  debug_out_.set_visible(false);
  problems_view_.set_visible(false);
  ports_view_.set_visible(false);
  panel_max_ = false;
  panel_.toggle();
  layout_views();
}


void Workspace::toggle_terminal() {
  if (term().visible()) {
    for (auto& tm : terms_) tm->set_visible(false);
    if (term_focused()) set_focus(FocusArea::Editor);
    else sync_term_focus();
    layout_views();
    return;
  }
  panel_.set_visible(false);
  debug_out_.set_visible(false);
  problems_view_.set_visible(false);
  ports_view_.set_visible(false);
  sync_term_views();
  set_focus(FocusArea::Terminal);
  restart_terminal_if_dead(term_active_);
  if (term_split_on()) restart_terminal_if_dead(term_split_);
  layout_views();
}


void Workspace::sync_term_views() {
  const bool split = term_split_on();
  for (size_t i = 0; i < terms_.size(); ++i) {
    const int idx = static_cast<int>(i);
    terms_[i]->set_visible(idx == term_active_ || (split && idx == term_split_));
  }
}


void Workspace::toggle_term_split() {
  if (term_split_ >= 0) {  // 再按一次：恢复单终端视图
    term_split_ = -1;
    term_focus_right_ = false;
    sync_term_views();
    sync_term_focus();
    layout_views();
    return;
  }
  if (!term().visible()) {
    term().set_visible(true);
    restart_terminal_if_dead(term_active_);
  }
  if (terms_.size() < 2) {
    const int left = term_active_;
    term_new_tab();  // 会把焦点挪到新标签上
    term_split_ = term_active_;
    term_active_ = left;
  } else {
    term_split_ = (term_active_ + 1) % static_cast<int>(terms_.size());
  }
  term_focus_right_ = true;
  set_focus(FocusArea::Terminal);
  restart_terminal_if_dead(term_split_);
  sync_term_views();
  layout_views();
}


void Workspace::term_new_tab() {
  std::string inherit_dir;
  if (!terms_.empty()) {
    const std::string& active_cwd = term().cwd();
    if (!active_cwd.empty() && ws_stat(active_cwd).is_dir) {
      if (root_dir_.empty() || ws_inside(active_cwd, root_dir_)) inherit_dir = active_cwd;
    }
  }
  terms_.push_back(std::make_unique<Terminal>());
  terms_.back()->set_clipboard(clipboard_);
  term_pending_.push_back(1);
  term_kill_.push_back(0);
  term_ids_.push_back(term_next_id_++);
  term_start_dirs_.push_back(std::move(inherit_dir));
  term_active_ = static_cast<int>(terms_.size()) - 1;
  term_split_ = -1;
  sync_term_views();
  panel_.set_visible(false);
  problems_view_.set_visible(false);
  set_focus(FocusArea::Terminal);
  layout_views();
}


void Workspace::term_close_tab(int idx) {
  if (idx < 0 || idx >= term_tab_count()) return;
  if (term_tab_count() == 1) {
    // 最后一个标签也要换稳定 ID，平台层才能把旧 shell 识别为已删除并回收。
    terms_[0] = std::make_unique<Terminal>();
    terms_[0]->set_clipboard(clipboard_);
    term_pending_[0] = 0;
    term_kill_[0] = 0;
    term_ids_[0] = term_next_id_++;
    if (!term_start_dirs_.empty()) term_start_dirs_[0].clear();
    term_active_ = 0;
    term_split_ = -1;
    term_focus_right_ = false;
    if (term_focused()) set_focus(FocusArea::Editor);
    else sync_term_focus();
    layout_views();
    return;
  }
  term_kill_[static_cast<size_t>(idx)] = 1;  // 平台层按 id 看到就杀掉对应 shell
  terms_.erase(terms_.begin() + idx);
  term_pending_.erase(term_pending_.begin() + idx);
  term_kill_.erase(term_kill_.begin() + idx);
  term_ids_.erase(term_ids_.begin() + idx);
  if (idx < static_cast<int>(term_start_dirs_.size())) {
    term_start_dirs_.erase(term_start_dirs_.begin() + idx);
  }
  if (term_active_ > idx)
    --term_active_;
  else if (term_active_ >= term_tab_count())
    term_active_ = term_tab_count() - 1;
  if (term_split_ == idx)
    term_split_ = -1;
  else if (term_split_ > idx)
    --term_split_;
  if (term_split_ == term_active_) {
    term_split_ = -1;
    term_focus_right_ = false;
  }
  sync_term_views();
  sync_term_focus();
  layout_views();
}


void Workspace::sync_term_focus() {
  const bool active_term = term_focused();
  const int focus_idx = term_focus_index();
  for (int i = 0; i < static_cast<int>(terms_.size()); ++i) {
    terms_[static_cast<size_t>(i)]->set_focused(
        active_term && terms_[static_cast<size_t>(i)]->visible() && i == focus_idx);
  }
  if (ipython_term_) {
    ipython_term_->set_focused(ipython_focused() && ipython_panel_open_ &&
                               ipython_term_->visible());
  }
}


void Workspace::term_feed(int idx, std::string_view bytes) {
  if (idx < 0 || idx >= static_cast<int>(terms_.size())) return;
  auto& tm = *terms_[static_cast<size_t>(idx)];
  const std::string prev_title = tm.title();
  tm.feed(bytes);
  if (idx != term_active_ || !tm.visible() || tm.title() != prev_title) full_repaint_ = true;
  std::string clip;
  if (clipboard_ && tm.take_clipboard_write(clip)) clipboard_->set(clip);
}


bool Workspace::has_render_hold() const {
  if (full_repaint_ || zen_) return false;
  for (const auto& tm : terms_) {
    if (tm->visible() && tm->render_held()) return true;
  }
  if (ipython_term_ && ipython_term_->visible() && ipython_term_->render_held()) return true;
  return false;
}


bool Workspace::term_wants_start(int idx, std::string& dir) {
  if (idx < 0 || idx >= static_cast<int>(term_pending_.size()) || !term_pending_[static_cast<size_t>(idx)])
    return false;
  term_pending_[static_cast<size_t>(idx)] = 0;
  if (idx < static_cast<int>(term_start_dirs_.size()) &&
      !term_start_dirs_[static_cast<size_t>(idx)].empty()) {
    dir = term_start_dirs_[static_cast<size_t>(idx)];
    term_start_dirs_[static_cast<size_t>(idx)].clear();
    return true;
  }
  dir = root_dir_.empty() ? "." : root_dir_;
  return true;
}


bool Workspace::term_wants_kill(int idx) {
  if (idx < 0 || idx >= static_cast<int>(term_kill_.size())) return false;
  const bool want = term_kill_[static_cast<size_t>(idx)] != 0;
  term_kill_[static_cast<size_t>(idx)] = 0;
  return want;
}


void Workspace::run_current(bool compile_only) {
  Tab* t = active();
  if (process_running()) {
    panel_.set_visible(true);
    panel_.append("已有命令仍在运行，请先停止后再启动新命令\n");
    layout_views();
    return;
  }
  panel_.set_visible(true);
  panel_.clear();
  problems_.clear();
  problem_carry_.clear();
  last_exit_ = -1;
  layout_views();
  if (!t) {
    panel_.append("没有打开的文件\n");
    return;
  }
  panel_.set_title("输出 · " + t->doc->name());
  if (!proc_) {
    panel_.append("当前平台没有接进程宿主，无法编译运行\n");
    return;
  }
  const std::string& path = t->doc->path();
  if (path.empty()) {
    panel_.append("请先保存文件（Ctrl+S），再编译或运行\n");
    return;
  }
  if (t->doc->dirty()) {
    // 运行的就是屏幕上看到的内容；保存失败绝不能继续跑旧代码。
    if (!save_document(*t)) return;
    panel_.append("已保存 " + t->doc->name() + "\n");
  }

  const std::string p = ws_abs(path);
  const std::string ext = ws_ext(p);
  const std::string q = core::shell::target_quote(is_remote(), p);
  const std::string real_dir = ws_parent(p);
  std::string cmd;
  if (ext == ".cpp" || ext == ".cc" || ext == ".cxx" || ext == ".c") {
    const std::string bin_dir = single_file_bin_dir(real_dir);
    const std::string bin = ws_join(bin_dir, core::shell::target_exe_name(is_remote(), ws_stem(p)));
    vfs_ref().mkdir_p(bin_dir);
    if (!is_remote())
      setup_ascii_alias(real_dir);
    else
      setup_ascii_alias("");
    last_compile_real_dir_ = real_dir;
    if (!alias_shadow_root_.empty() && slash_path(alias_real_root_) == slash_path(real_dir) &&
        !has_non_ascii(bin)) {
      // 影子目录里用相对源文件编译，输出放到纯 ASCII 缓存目录，不污染用户工程。
      const std::string rel_src = ws_filename(p);
      cmd = compiler_temp_env(bin_dir, false) + std::string(core::shell::kCxx) +
            " -std=c++20 -O0 -g -Wall -Wextra -fdiagnostics-color=always -o " +
            shell_quote(bin) + " " + shell_quote(rel_src);
      if (!compile_only) cmd += " && " + shell_quote(bin);
      cmd = core::shell::in_dir(alias_shadow_root_, cmd);
    } else {
      const std::string qbin = core::shell::target_quote(is_remote(), bin);
      cmd = compiler_temp_env(bin_dir, is_remote()) + std::string(core::shell::kCxx) +
            " -std=c++20 -O0 -g -Wall -Wextra -fdiagnostics-color=always -o " + qbin + " " + q;
      if (!compile_only) cmd += " && " + qbin;
      cmd = core::shell::target_in_dir(is_remote(), real_dir, cmd);
    }
  } else if (ext == ".py") {
    setup_ascii_alias("");
    last_compile_real_dir_ = real_dir;
    const std::string python = python_launcher(root_dir_.empty() ? real_dir : root_dir_, vfs_);
    cmd = python_utf8_env(is_remote()) +
          (compile_only ? python + " -m py_compile " + q : python + " -u " + q);
    cmd = core::shell::target_in_dir(is_remote(), real_dir, cmd);
  } else {
    panel_.append("暂不支持 " + ext + "：目前只认 C/C++ 和 Python\n");
    return;
  }

  panel_.append("$ " + cmd + "\n\n");
  try {
    proc_->start(cmd);
  } catch (const std::exception& e) {
    panel_.append(std::string("启动失败: ") + e.what() + "\n");
  }
  layout_views();
}

void Workspace::run_cpp_program() {
  if (debug_active_) {
    panel_.set_visible(true);
    panel_.set_title("运行");
    panel_.append("正在调试中，请先停止调试再直接运行\n");
    layout_views();
    return;
  }
  if (process_running()) {
    panel_.set_visible(true);
    panel_.append("已有命令仍在运行，请先停止后再启动新命令\n");
    layout_views();
    return;
  }
  Tab* t = active();
  if (t && !t->is_virtual() && !t->doc->path().empty() && t->doc->dirty() &&
      !save_document(*t))
    return;
  const std::string path = active_file_for_tools();
  const std::string fdir = path.empty() ? std::string() : ws_parent(path);
  const std::string lroot =
      !root_dir_.empty() ? ws_abs(root_dir_) : (fdir.empty() ? ws_abs(".") : fdir);
  const core::LaunchLoadResult doc = load_launch_config_ws(lroot);
  if (doc.exists && !doc.ok) {
    panel_.set_visible(true);
    panel_.set_title("运行");
    panel_.clear();
    panel_.append((doc.error.empty() ? "launch.json 解析失败" : doc.error) + "\n");
    notify("launch.json 解析失败，请修正后再运行");
    layout_views();
    return;
  }
  const core::LaunchConfig* chosen = nullptr;
  if (doc.ok) {
    const auto usable_cpp = [](const core::LaunchConfig& cfg) {
      return cfg.is_cpp() && !cfg.program.empty();
    };
    if (!debug_config_name_.empty()) {
      for (const auto& cfg : doc.configs)
        if (cfg.name == debug_config_name_ && usable_cpp(cfg)) {
          chosen = &cfg;
          break;
        }
    }
    if (!chosen && !active_cpp_config_.empty()) {
      for (const auto& cfg : doc.configs)
        if (cfg.name == active_cpp_config_ && usable_cpp(cfg)) {
          chosen = &cfg;
          break;
        }
    }
    if (!chosen) {
      for (const auto& cfg : doc.configs)
        if (usable_cpp(cfg)) {
          chosen = &cfg;
          break;
        }
    }
  }
  if (chosen) {
    core::ResolvedLaunch resolved;
    core::LaunchResolveOptions opts;
    opts.workspace_root = lroot;
    opts.active_file = path;
    opts.selected_name = chosen->name;
    opts.vfs = is_remote() ? &vfs_ref() : nullptr;
    std::string error;
    bool ok = core::resolve_launch_config(doc, opts, resolved, &error);
    if (!ok && chosen->name.empty())
      ok = core::resolve_launch_config(doc, opts, resolved, &error);
    if (!ok) {
      panel_.set_visible(true);
      panel_.set_title("运行");
      panel_.clear();
      panel_.append((error.empty() ? "无法解析 C++ 运行配置" : error) + "\n");
      notify(error.empty() ? "无法解析 C++ 运行配置" : error);
      layout_views();
      return;
    }
    if (!proc_) {
      panel_.set_visible(true);
      panel_.set_title("运行");
      panel_.append("当前平台没有接进程宿主，无法直接运行\n");
      layout_views();
      return;
    }
    const core::LaunchConfig& cfg = resolved.config;
    std::string program = resolved.program;
    if (program.empty()) program = path.empty() ? std::string() : path;
    if (program.empty() || !ws_stat(program).exists) {
      panel_.set_visible(true);
      panel_.set_title("运行");
      panel_.clear();
      panel_.append("找不到可执行文件 " + program +
                    "\n请先构建项目（F7）或为配置添加 preLaunchTask\n");
      layout_views();
      return;
    }
    if (!resolved.cmake_lists.empty()) active_cmake_lists_ = resolved.cmake_lists;
    if (!resolved.build_directory.empty()) active_build_dir_ = resolved.build_directory;
    if (!cfg.name.empty()) active_cpp_config_ = cfg.name;
    invalidate_cmake_bar();
    std::vector<std::pair<std::string, std::string>> env = parse_env_file(cfg.env_file);
    for (const auto& [name, value] : cfg.env) set_env_entry(env, name, value);
    const bool remote = is_remote();
    std::string cmd = core::shell::target_quote(remote, program);
    for (const std::string& arg : cfg.args)
      cmd += " " + core::shell::target_quote(remote, arg);
    std::string env_prefix;
    for (const auto& [name, value] : env)
      env_prefix += core::shell::target_env_prefix(remote, name, value);
    const std::string cwd = resolved.cwd.empty() ? lroot : resolved.cwd;
    panel_.set_visible(true);
    panel_.set_title("运行");
    panel_.clear();
    panel_.append("$ " + cmd + "\n\n");
    layout_views();
    try {
      proc_->start(core::shell::target_in_dir(remote, cwd, env_prefix + cmd));
    } catch (const std::exception& e) {
      panel_.append(std::string("启动失败: ") + e.what() + "\n");
    }
    layout_views();
    return;
  }
  panel_.set_visible(true);
  panel_.set_title("运行");
  panel_.clear();
  panel_.append("没有可运行的 C++ 程序：请先在 生成 → 新增 C++ 配置 中添加配置，"
                "再用 运行 → 选择运行项目 选中它\n");
  layout_views();
}

void Workspace::run_python_program() {
  if (debug_active_) {
    panel_.set_visible(true);
    panel_.set_title("运行");
    panel_.append("正在调试中，请先停止调试再直接运行\n");
    layout_views();
    return;
  }
  if (process_running()) {
    panel_.set_visible(true);
    panel_.append("已有命令仍在运行，请先停止后再启动新命令\n");
    layout_views();
    return;
  }
  Tab* t = active();
  if (t && !t->is_virtual() && !t->doc->path().empty() && t->doc->dirty() &&
      !save_document(*t))
    return;
  const std::string path = active_file_for_tools();
  const std::string fdir = path.empty() ? std::string() : ws_parent(path);
  const std::string lroot =
      !root_dir_.empty() ? ws_abs(root_dir_) : (fdir.empty() ? ws_abs(".") : fdir);
  const core::LaunchLoadResult doc = load_launch_config_ws(lroot);
  if (doc.exists && !doc.ok) {
    panel_.set_visible(true);
    panel_.set_title("运行");
    panel_.clear();
    panel_.append((doc.error.empty() ? "launch.json 解析失败" : doc.error) + "\n");
    notify("launch.json 解析失败，请修正后再运行");
    layout_views();
    return;
  }
  const core::LaunchConfig* chosen = nullptr;
  if (doc.ok) {
    const auto usable_python = [](const core::LaunchConfig& cfg) {
      return cfg.is_python() && !cfg.program.empty();
    };
    if (!debug_config_name_.empty()) {
      for (const auto& cfg : doc.configs)
        if (cfg.name == debug_config_name_ && usable_python(cfg)) {
          chosen = &cfg;
          break;
        }
    }
    if (!chosen) {
      for (const auto& cfg : doc.configs)
        if (usable_python(cfg)) {
          chosen = &cfg;
          break;
        }
    }
  }
  if (chosen) {
    core::ResolvedLaunch resolved;
    core::LaunchResolveOptions opts;
    opts.workspace_root = lroot;
    opts.active_file = path;
    opts.selected_name = chosen->name;
    opts.vfs = is_remote() ? &vfs_ref() : nullptr;
    std::string error;
    if (!core::resolve_launch_config(doc, opts, resolved, &error)) {
      panel_.set_visible(true);
      panel_.set_title("运行");
      panel_.clear();
      panel_.append((error.empty() ? "无法解析 Python 运行配置" : error) + "\n");
      notify(error.empty() ? "无法解析 Python 运行配置" : error);
      layout_views();
      return;
    }
    if (!proc_) {
      panel_.set_visible(true);
      panel_.set_title("运行");
      panel_.append("当前平台没有接进程宿主，无法直接运行\n");
      layout_views();
      return;
    }
    const core::LaunchConfig& cfg = resolved.config;
    const std::string program = resolved.program;
    if (program.empty() || !ws_stat(program).exists) {
      panel_.set_visible(true);
      panel_.set_title("运行");
      panel_.clear();
      panel_.append("找不到 Python 程序 " + program + "\n");
      layout_views();
      return;
    }
    if (!cfg.name.empty()) debug_config_name_ = cfg.name;
    std::vector<std::pair<std::string, std::string>> env = parse_env_file(cfg.env_file);
    for (const auto& [name, value] : cfg.env) set_env_entry(env, name, value);
    const bool remote = is_remote();
    std::string cmd = core::shell::target_quote(remote, program);
    for (const std::string& arg : cfg.args)
      cmd += " " + core::shell::target_quote(remote, arg);
    std::string env_prefix;
    for (const auto& [name, value] : env)
      env_prefix += core::shell::target_env_prefix(remote, name, value);
    const std::string cwd = resolved.cwd.empty() ? lroot : resolved.cwd;
    panel_.set_visible(true);
    panel_.set_title("运行");
    panel_.clear();
    panel_.append("$ " + cmd + "\n\n");
    layout_views();
    try {
      proc_->start(core::shell::target_in_dir(remote, cwd, env_prefix + cmd));
    } catch (const std::exception& e) {
      panel_.append(std::string("启动失败: ") + e.what() + "\n");
    }
    layout_views();
    return;
  }
  const std::string ext = path.empty() ? std::string() : lower_ext(path);
  if (ext == ".py" || ext == ".ipy") {
    run_current(false);
    return;
  }
  panel_.set_visible(true);
  panel_.set_title("运行");
  panel_.clear();
  panel_.append("没有可运行的 Python 程序：请先在 生成 → 新增 Python 配置 中添加配置，"
                "再用 运行 → 选择运行项目 选中它\n");
  layout_views();
}


void Workspace::build_project() { run_project_build(false); }


void Workspace::rebuild_project() { run_project_build(true); }


std::string Workspace::workspace_launch_root() const {
  if (!root_dir_.empty()) return ws_abs(root_dir_);
  const Tab* t = active();
  if (t && !t->is_virtual() && !t->doc->path().empty())
    return ws_parent(ws_abs(t->doc->path()));
  return {};
}


std::string Workspace::active_file_for_tools() const {
  const Tab* t = active();
  if (!t || t->is_virtual() || t->doc->path().empty()) return {};
  return ws_abs(t->doc->path());
}

void Workspace::refresh_python_bar() {
  const std::string root = workspace_launch_root();
  if (root.empty()) {
    python_bar_dirty_ = false;
    python_bar_stamp_.clear();
    python_bar_root_.clear();
    python_bar_text_.clear();
    cached_python_interpreter_.clear();
    return;
  }
  if (is_remote()) {
    // 远端路径不能每帧用 std::filesystem 轮询，否则 macOS 会触发 /home autofs_lookup 并卡死界面。
    if (!python_bar_dirty_ && root == python_bar_root_) return;
    python_bar_dirty_ = false;
    python_bar_root_ = root;
    python_bar_stamp_.clear();
    if (async_remote_ui_) {
      core::Vfs* vfs_ptr = &vfs_ref();
      const uint64_t ui_gen = remote_ui_gen_;
      queue_remote_io_task([this, ui_gen, root, vfs_ptr]() {
        {
          std::lock_guard<std::mutex> lk(remote_io_mu_);
          if (remote_io_stop_ || ui_gen != remote_ui_gen_) return;
        }
        const std::string disp = python_interpreter_display(root, vfs_ptr);
        std::string text = "Python: " + disp;
        {
          std::lock_guard<std::mutex> lk(remote_io_mu_);
          if (remote_io_stop_ || ui_gen != remote_ui_gen_) return;
          remote_io_results_.python_bars.push_back(
              RemoteUiResults::PythonBarRes{ui_gen, root, std::move(text), disp});
        }
        if (on_async_wake) on_async_wake();
      });
      return;
    }
    const std::string disp = python_interpreter_display(root, vfs_);
    cached_python_interpreter_ = disp;
    python_bar_text_ = "Python: " + disp;
    return;
  }
  const std::string primary = core::launch_config_path(root);
  const std::string legacy = from_path(to_path(root) / ".vscode" / "launch.json");
  const std::string settings = from_path(to_path(root) / ".vscode" / "settings.json");
  std::string stamp = root + "|" + path_change_stamp(primary) + "|" +
                      path_change_stamp(legacy) + "|" + path_change_stamp(settings);
  if (!is_remote()) {
    for (const char* env_name : core::kVenvDirNames) {
      stamp += "|" + dir_change_stamp(from_path(to_path(root) / env_name));
    }
    if (const char* ve = std::getenv("VIRTUAL_ENV"); ve && *ve) stamp += std::string("|VE:") + ve;
    if (const char* cp = std::getenv("CONDA_PREFIX"); cp && *cp) stamp += std::string("|CP:") + cp;
  }
  if (!python_bar_dirty_ && stamp == python_bar_stamp_ && root == python_bar_root_) return;
  python_bar_dirty_ = false;
  python_bar_stamp_ = stamp;
  python_bar_root_ = root;
  const std::string disp = python_interpreter_display(root, vfs_);
  cached_python_interpreter_ = disp;
  python_bar_text_ = "Python: " + disp;
}

std::string Workspace::cached_python_launcher(const std::string& pyroot) const {
  auto format_cmd = [&](const std::string& value) -> std::string {
    if (value.empty()) return std::string(is_remote() ? "python3" : core::shell::kPython);
    if (value.find('/') == std::string::npos && value.find('\\') == std::string::npos) return value;
    if (is_remote()) return core::shell::posix_quote(value);
    return quote(value);
  };
  if (is_remote()) {
    // 远端按键/补全热路径绝不发同步 SSH read_file/stat RPC：复用后台异步探得的解释器缓存。
    return format_cmd(cached_python_interpreter_);
  }
  if (!cached_python_interpreter_.empty() && !python_bar_dirty_ && pyroot == python_bar_root_) {
    return format_cmd(cached_python_interpreter_);
  }
  return python_launcher(pyroot, nullptr);
}

std::string Workspace::active_python_venv_dir() const {
  if (root_dir_.empty() && active_file_for_tools().empty()) return {};
  const std::string root = workspace_launch_root();
  const std::string interp = python_interpreter_value(root, vfs_);
  const std::string venv = core::venv_dir_from_python_path(interp);
  if (venv.empty()) return {};
  core::Vfs& v = vfs_ ? *vfs_ : core::local_vfs();
  for (const char* marker : core::kVenvMarkers) {
    const auto st = v.stat(v.join_path(venv, marker));
    if (st.is_regular || st.is_dir) return venv;
  }
  return {};
}

void Workspace::sync_python_lsp_status(std::string active_label, std::string active_command,
                                       std::string status_text) {
  py_lsp_status_.active_label = std::move(active_label);
  py_lsp_status_.active_command = std::move(active_command);
  py_lsp_status_.status_text = std::move(status_text);
  settings_.set_python_lsp_status(py_lsp_status_.status_text);
}

void Workspace::restart_python_lsp() {
  if (lsp_py_) {
    lsp_py_->stop();
    lsp_start_state_.erase(lsp_py_);
  }
  py_lsp_status_.configured_id = core::normalize_python_lsp_id(settings_.python_lsp());
  py_lsp_status_.configured_custom_cmd = settings_.python_lsp_command();
  if (active() && active()->view && active()->view->lang() == core::Lang::Python) {
    lsp_synced_path_.clear();
  }
  sync_python_lsp_status(
      core::python_lsp_display_name(py_lsp_status_.configured_id,
                                    py_lsp_status_.configured_custom_cmd),
      {},
      std::string("将在编辑/打开 Python 文件时启动：") +
          core::python_lsp_choice(py_lsp_status_.configured_id).label);
  lsp_dirty_ = true;
}

void Workspace::edit_python_lsp_command() {
  prompt_.open("自定义 Python LSP 启动命令", settings_.python_lsp_command(),
               [this](const std::string& text) {
                 settings_.set_python_lsp("custom");
                 settings_.set_python_lsp_command(text);
                 apply_settings_now();
                 save_settings();
                 restart_python_lsp();
                 notify(text.empty() ? "已清空自定义 Python LSP 命令"
                                     : ("Python LSP 已设为自定义命令：" + text));
               });
}

void Workspace::pick_python_lsp() {
  std::vector<Picker::Item> items;
  const std::string cur = core::normalize_python_lsp_id(settings_.python_lsp());
  for (int k = 0; k < core::kPythonLspChoiceCount; ++k) {
    const core::PythonLspChoice& ch = core::kPythonLspChoices[k];
    const std::string id = ch.id;
    const std::string hint = (cur == id ? std::string("当前 · ") : std::string()) + ch.install_hint;
    items.push_back(Picker::Item{ch.label, hint, [this, id] {
                                   if (id == "custom") {
                                     edit_python_lsp_command();
                                     return;
                                   }
                                   settings_.set_python_lsp(id);
                                   apply_settings_now();
                                   save_settings();
                                   notify("Python LSP 已切换为：" +
                                          std::string(core::python_lsp_choice(id).label));
                                 }});
  }
  picker_.open("选择 Python 语言服务器 (LSP)", std::move(items));
}

void Workspace::pick_python_interpreter() {
  const std::string root = workspace_launch_root();
  const std::string current = python_interpreter_display(root, &vfs_ref());
  std::vector<Picker::Item> items;
  for (const std::string& candidate : python_interpreter_suggestions(root, &vfs_ref())) {
    const std::string venv = core::venv_dir_from_python_path(candidate);
    std::string detail;
    if (candidate == current) detail = "当前";
    if (!venv.empty()) {
      const size_t sep = venv.find_last_of("/\\");
      const std::string tag = sep == std::string::npos ? venv : venv.substr(sep + 1);
      detail = detail.empty() ? ("venv · " + tag) : (detail + " · " + tag);
    }
    items.push_back(Picker::Item{candidate, detail, [this, candidate] {
                                   apply_python_interpreter(candidate);
                                 }});
  }
  items.push_back(Picker::Item{"输入解释器路径…", "自定义", [this, current] {
                                 prompt_.open("Python 解释器路径", current,
                                              [this](const std::string& text) {
                                                if (!text.empty()) apply_python_interpreter(text);
                                              });
                               }});
  items.push_back(Picker::Item{"恢复自动发现", ".venv / venv / PATH",
                               [this] { apply_python_interpreter(""); }});
  picker_.open("选择 Python 解释器 / 虚拟环境", std::move(items));
}

void Workspace::apply_python_interpreter(const std::string& value) {
  if (root_dir_.empty() && active_file_for_tools().empty()) {
    notify("请先打开工作区或文件后再设置 Python 解释器");
    return;
  }
  const std::string root = workspace_launch_root();
  std::string stored = value;
  const size_t first = stored.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) {
    stored.clear();
  } else {
    stored = stored.substr(first, stored.find_last_not_of(" \t\r\n") - first + 1);
    // 相对路径按工作区根解析；裸命令名（python3）保留给 PATH。
    if (!stored.empty() &&
        (stored.find('/') != std::string::npos || stored.find('\\') != std::string::npos) &&
        !(stored.front() == '/') && !(!is_remote() && to_path(stored).is_absolute()))
      stored = resolve_config_path(root, stored, &vfs_ref());
  }
  std::string error;
  const bool set_ok = is_remote()
                          ? core::set_python_interpreter(vfs_ref(), root, stored, &error)
                          : core::set_python_interpreter(root, stored, &error);
  if (!set_ok) {
    notify("设置 Python 解释器失败：" + (error.empty() ? std::string("未知错误") : error));
    return;
  }
  invalidate_python_bar();
  refresh_python_bar();
  if (python_completer_) python_completer_->stop();
  restart_python_lsp();
  const std::string display = python_interpreter_display(root, &vfs_ref());
  const std::string venv = core::venv_dir_from_python_path(display);
  const std::string term_hint =
      venv.empty() ? std::string() : "（新建终端将自动激活该虚拟环境）";
  if (stored.empty())
    notify("已恢复自动发现 Python 解释器：" + display + term_hint);
  else
    notify("Python 解释器已切换为 " + display + term_hint);
}

void Workspace::open_python_interpreter_menu(const Rect& anchor) {
  const std::string root = workspace_launch_root();
  std::vector<ContextMenu::Item> items;
  for (const std::string& candidate : python_interpreter_suggestions(root, &vfs_ref())) {
    items.push_back({candidate, [this, candidate] { apply_python_interpreter(candidate); }});
  }
  if (!items.empty()) items.push_back({"", nullptr, true});
  const std::string current = python_interpreter_display(root, &vfs_ref());
  items.push_back({"选择虚拟环境 / 命令面板视图…",
                   [this] { pick_python_interpreter(); }});
  items.push_back({"输入解释器路径…", [this, current] {
                     prompt_.open("Python 解释器路径", current, [this](const std::string& text) {
                       if (!text.empty()) apply_python_interpreter(text);
                     });
                   }});
  items.push_back({"恢复自动发现", [this] { apply_python_interpreter(""); }});
  open_cmake_menu_above(anchor, std::move(items));
}

double Workspace::ipython_dock_max_width() const {
  if (w_ <= 0) return 600.0;
  // 拉宽右侧 IPython 面板时给编辑器至少留 200px；上限 1100px，避免拖动到 600 就卡住。
  const double max_for_window = std::max(360.0, static_cast<double>(w_) - editor_x_ - 200.0);
  return std::min(1100.0, max_for_window);
}


void Workspace::refresh_cmake_bar(bool force) {
  const std::string root = workspace_launch_root();
  if (root.empty()) {
    cmake_bar_dirty_ = false;
    cmake_bar_stamp_.clear();
    cmake_bar_root_.clear();
    cmake_bar_ = CmakeBarState{};
    return;
  }
  if (is_remote()) {
    // 远端工作区避免在绘制热路径反复 RPC，只在工作区切换或显式失效时重读配置。
    if (!force && !cmake_bar_dirty_ && root == cmake_bar_root_) return;
    cmake_bar_dirty_ = false;
    cmake_bar_root_ = root;
    cmake_bar_stamp_.clear();
    auto compute_remote = [](core::Vfs& rvfs, const std::string& rroot,
                             const std::string& active_cpp, const std::string& active_lists,
                             const std::string& active_bdir) {
      CmakeBarState state;
      state.root = rroot;
      auto r_abs = [&](const std::string& p) { return rvfs.normalize_path(p, rroot); };
      auto r_same = [&](const std::string& a, const std::string& b) {
        return rvfs.same_path(a, b);
      };
      auto r_canon = [&](const std::string& p) {
        if (p.empty()) return std::string();
        std::string out = r_abs(p);
        if (rvfs.filename(out) != "CMakeLists.txt" && rvfs.stat(out).is_dir)
          out = rvfs.join_path(out, "CMakeLists.txt");
        return r_abs(out);
      };
      auto cache_build_type = [&](const std::string& bdir) {
        std::string text;
        if (!rvfs.read_file(rvfs.join_path(bdir, "CMakeCache.txt"), text)) return std::string();
        std::istringstream iss(text);
        std::string line;
        while (std::getline(iss, line)) {
          if (line.rfind("CMAKE_BUILD_TYPE:", 0) != 0) continue;
          const size_t eq = line.find('=');
          if (eq == std::string::npos) continue;
          const std::string value = trim_simple(line.substr(eq + 1));
          if (!value.empty()) return value;
        }
        return std::string();
      };
      auto remote_label = [&](const std::string& lists) {
        const std::string rel = rvfs.relative_path(rvfs.parent_path(lists), rroot);
        if (!rel.empty() && rel != ".") return rel;
        const std::string base = rvfs.filename(rroot);
        return base.empty() ? std::string(".") : base;
      };
      const core::LaunchLoadResult doc = core::load_launch_config(rvfs, rroot);
      const core::LaunchConfig* chosen = nullptr;
      if (doc.ok) {
        if (!active_cpp.empty()) {
          for (const core::LaunchConfig& cfg : doc.configs) {
            if (cfg.name == active_cpp && cfg.is_cpp() && !cfg.cmake_lists.empty() &&
                !config_cmake_lists_path(rroot, cfg.cmake_lists, &rvfs).empty()) {
              chosen = &cfg;
              break;
            }
          }
        }
        if (!chosen && !active_lists.empty()) {
          const std::string wanted = r_canon(active_lists);
          for (const core::LaunchConfig& cfg : doc.configs) {
            if (!cfg.is_cpp() || cfg.cmake_lists.empty()) continue;
            const std::string lists = config_cmake_lists_path(rroot, cfg.cmake_lists, &rvfs);
            if (!lists.empty() && r_same(lists, wanted)) {
              chosen = &cfg;
              break;
            }
          }
        }
        if (!chosen) {
          for (const core::LaunchConfig& cfg : doc.configs) {
            if (cfg.is_cpp() && !cfg.cmake_lists.empty() &&
                !config_cmake_lists_path(rroot, cfg.cmake_lists, &rvfs).empty()) {
              chosen = &cfg;
              break;
            }
          }
        }
      }
      std::string lists;
      std::string build;
      if (chosen) {
        lists = config_cmake_lists_path(rroot, chosen->cmake_lists, &rvfs);
        build = resolve_config_path(rroot, chosen->build_directory, &rvfs);
        if (build.empty() && !lists.empty())
          build = rvfs.join_path(rvfs.parent_path(lists), "build");
        state.config_name = chosen->name;
        state.target = chosen->target;
        state.build_target = chosen->build_target.empty() ? "ALL" : chosen->build_target;
        if (!chosen->build_type.empty()) state.build_type = chosen->build_type;
      } else {
        if (!active_lists.empty()) lists = r_canon(active_lists);
        if (lists.empty()) {
          const std::string root_lists = rvfs.join_path(rroot, "CMakeLists.txt");
          if (rvfs.stat(root_lists).is_regular)
            lists = r_canon(root_lists);
          else {
            for (const core::DirEntry& e : rvfs.list_dir(rroot)) {
              if (!e.dir || e.name.empty() || e.name[0] == '.' || e.name == "build" ||
                  e.name.rfind("build-", 0) == 0 || e.name.rfind("build_", 0) == 0 ||
                  e.name.rfind("cmake-build", 0) == 0)
                continue;
              const std::string sub =
                  rvfs.join_path(rvfs.join_path(rroot, e.name), "CMakeLists.txt");
              if (rvfs.stat(sub).is_regular) {
                lists = r_canon(sub);
                break;
              }
            }
          }
        }
        if (build.empty() && !lists.empty())
          build = active_bdir.empty() ? rvfs.join_path(rvfs.parent_path(lists), "build")
                                      : active_bdir;
        state.build_target = "ALL";
      }
      if (!lists.empty()) {
        state.visible = true;
        state.cmake_lists = lists;
        state.build_dir = r_abs(build);
        if (state.build_type.empty()) state.build_type = cache_build_type(state.build_dir);
        if (state.build_type.empty()) state.build_type = "Debug";
        state.project_label = remote_label(lists);
      }
      return state;
    };
    if (async_remote_ui_) {
      core::Vfs* vfs_ptr = &vfs_ref();
      const uint64_t ui_gen = remote_ui_gen_;
      queue_remote_io_task([this, ui_gen, root, active_cpp = active_cpp_config_,
                            active_lists = active_cmake_lists_, active_bdir = active_build_dir_,
                            vfs_ptr, compute_remote]() {
        {
          std::lock_guard<std::mutex> lk(remote_io_mu_);
          if (remote_io_stop_ || ui_gen != remote_ui_gen_) return;
        }
        CmakeBarState state =
            compute_remote(*vfs_ptr, root, active_cpp, active_lists, active_bdir);
        {
          std::lock_guard<std::mutex> lk(remote_io_mu_);
          if (remote_io_stop_ || ui_gen != remote_ui_gen_) return;
          remote_io_results_.cmake_bars.push_back(
              RemoteUiResults::CmakeBarRes{ui_gen, root, std::move(state)});
        }
        if (on_async_wake) on_async_wake();
      });
      return;
    }
    cmake_bar_ =
        compute_remote(vfs_ref(), root, active_cpp_config_, active_cmake_lists_, active_build_dir_);
    return;
  }
  const std::string primary = core::launch_config_path(root);
  const std::string legacy = from_path(to_path(root) / ".vscode" / "launch.json");
  const std::string stamp = root + "|" + path_change_stamp(primary) + "|" +
                            path_change_stamp(legacy) + "|" + dir_change_stamp(root);
  if (!force && !cmake_bar_dirty_ && stamp == cmake_bar_stamp_ && root == cmake_bar_root_)
    return;
  cmake_bar_dirty_ = false;
  cmake_bar_stamp_ = stamp;
  cmake_bar_root_ = root;
  CmakeBarState state;
  state.root = root;
  const core::LaunchLoadResult doc =
      load_launch_config_ws(root);
  const core::LaunchConfig* chosen = nullptr;
  if (doc.ok) {
    if (!active_cpp_config_.empty()) {
      for (const core::LaunchConfig& cfg : doc.configs) {
        if (cfg.name == active_cpp_config_ && cfg.is_cpp() && !cfg.cmake_lists.empty() &&
            !config_cmake_lists_path(root, cfg.cmake_lists, &vfs_ref()).empty()) {
          chosen = &cfg;
          break;
        }
      }
    }
    if (!chosen && !active_cmake_lists_.empty()) {
      const std::string wanted = canonical_cmake_lists(active_cmake_lists_);
      for (const core::LaunchConfig& cfg : doc.configs) {
        if (!cfg.is_cpp() || cfg.cmake_lists.empty()) continue;
        const std::string lists = config_cmake_lists_path(root, cfg.cmake_lists, &vfs_ref());
        if (!lists.empty() && same_path(lists, wanted)) {
          chosen = &cfg;
          break;
        }
      }
    }
    if (!chosen) {
      for (const core::LaunchConfig& cfg : doc.configs) {
        if (cfg.is_cpp() && !cfg.cmake_lists.empty() &&
            !config_cmake_lists_path(root, cfg.cmake_lists, &vfs_ref()).empty()) {
          chosen = &cfg;
          break;
        }
      }
    }
  }
  if (chosen) {
    const std::string lists = config_cmake_lists_path(root, chosen->cmake_lists, &vfs_ref());
    std::string build = resolve_config_path(root, chosen->build_directory, &vfs_ref());
    if (build.empty()) build = ws_join(ws_parent(lists), "build");
    state.visible = true;
    state.cmake_lists = lists;
    state.build_dir = ws_abs(build);
    state.config_name = chosen->name;
    state.target = chosen->target;
    state.build_target = chosen->build_target.empty() ? "ALL" : chosen->build_target;
    if (!chosen->build_type.empty()) {
      state.build_type = chosen->build_type;
    } else {
      const std::string cached = core::read_cmake_cache_build_type(state.build_dir);
      state.build_type = cached.empty() ? "Debug" : cached;
    }
    state.project_label = cmake_project_label(root, lists);
  } else {
    std::string lists;
    if (!active_cmake_lists_.empty()) lists = canonical_cmake_lists(active_cmake_lists_);
    if (lists.empty()) {
      if (auto_single_file_root_) {
        const std::string root_lists = ws_join(root, "CMakeLists.txt");
        if (vfs_ref().stat(root_lists).is_regular) lists = canonical_cmake_lists(root_lists);
      } else if (!is_remote()) {
        const std::vector<std::string> projects = core::find_cmake_projects(root);
        if (!projects.empty()) lists = canonical_cmake_lists(projects.front());
      } else {
        const std::string root_lists = ws_join(root, "CMakeLists.txt");
        if (vfs_ref().stat(root_lists).is_regular) lists = canonical_cmake_lists(root_lists);
        else {
          for (const auto& e : vfs_ref().list_dir(root)) {
            if (!e.dir || e.name.empty() || e.name[0] == '.' || e.name == "build" ||
                e.name.rfind("cmake-build", 0) == 0)
              continue;
            const std::string sub = ws_join(ws_join(root, e.name), "CMakeLists.txt");
            if (vfs_ref().stat(sub).is_regular) {
              lists = canonical_cmake_lists(sub);
              break;
            }
          }
        }
      }
    }
    if (!lists.empty()) {
      std::string build;
      if (!active_cmake_lists_.empty() && !active_build_dir_.empty())
        build = active_build_dir_;
      if (build.empty()) build = ws_join(ws_parent(lists), "build");
      state.visible = true;
      state.cmake_lists = lists;
      state.build_dir = ws_abs(build);
      state.build_target = "ALL";
      const std::string cached = core::read_cmake_cache_build_type(state.build_dir);
      state.build_type = cached.empty() ? "Debug" : cached;
      state.project_label = cmake_project_label(root, lists);
    }
  }
  cmake_bar_ = std::move(state);
}


bool Workspace::ensure_cmake_bar_config() {
  refresh_cmake_bar();
  if (!cmake_bar_.visible) {
    notify("当前工作区没有 CMake 工程");
    return false;
  }
  if (!cmake_bar_.config_name.empty()) return true;
  if (cmake_bar_.cmake_lists.empty()) {
    notify("当前没有可用的 CMakeLists.txt");
    return false;
  }
  const std::string lists = cmake_bar_.cmake_lists;
  add_cpp_launch_config(lists);
  invalidate_cmake_bar();
  refresh_cmake_bar(true);
  if (picker_.active()) {
    notify("请选择要调试的 C++ 目标，然后再次点击状态栏");
  } else if (cmake_bar_.config_name.empty()) {
    notify("未创建 C++ 配置，请确认 CMakeLists.txt 后重试");
  } else {
    notify("已创建 C++ 配置，请再次点击状态栏进行选择");
  }
  return false;
}


void Workspace::open_cmake_menu_above(const Rect& anchor, std::vector<ContextMenu::Item> items) {
  if (items.empty()) return;
  const double row_h = lh_ + 9.0;
  const double popup_h = static_cast<double>(items.size()) * row_h + 8.0;
  const double open_y = std::max(menu_h(), work_bottom() - popup_h - 4.0);
  ctx_.open(anchor.x, open_y, std::move(items));
}


void Workspace::open_cmake_project_menu(const Rect& anchor) {
  const std::string root = workspace_launch_root();
  const core::LaunchLoadResult doc = load_launch_config_ws(root);
  if (doc.exists && !doc.ok) notify(doc.error);
  std::vector<ContextMenu::Item> items;
  std::vector<std::string> configured;
  if (doc.ok) {
    for (const core::LaunchConfig& cfg : doc.configs) {
      if (!cfg.is_cpp() || cfg.cmake_lists.empty()) continue;
      const std::string lists = config_cmake_lists_path(root, cfg.cmake_lists, &vfs_ref());
      if (lists.empty()) continue;
      configured.push_back(lists);
      const std::string build = resolve_config_path(root, cfg.build_directory, &vfs_ref());
      const std::string name = cfg.name;
      const std::string label = name.empty() ? cmake_project_label(root, lists) : name;
      items.push_back({label, [this, lists, build, name] {
                         std::string chosen_build = build;
                         if (chosen_build.empty())
                           chosen_build = ws_join(ws_parent(lists), "build");
                         active_cmake_lists_ = lists;
                         active_build_dir_ = ws_abs(chosen_build);
                         active_cpp_config_ = name;
                         invalidate_cmake_bar();
                         refresh_cmake_bar(true);
                         notify("当前 CMake 工程：" + cmake_project_label(workspace_launch_root(), lists));
                       }});
    }
  }
  std::vector<std::string> projects;
  if (is_remote()) {
    const std::string root_lists = ws_join(root, "CMakeLists.txt");
    if (vfs_ref().stat(root_lists).is_regular) projects.push_back(root_lists);
    for (const core::DirEntry& e : vfs_ref().list_dir(root)) {
      if (!e.dir || e.name.empty() || e.name[0] == '.' || e.name == "build" ||
          e.name.rfind("build-", 0) == 0 || e.name.rfind("build_", 0) == 0 ||
          e.name.rfind("cmake-build", 0) == 0)
        continue;
      const std::string sub = ws_join(ws_join(root, e.name), "CMakeLists.txt");
      if (vfs_ref().stat(sub).is_regular) projects.push_back(sub);
    }
  } else {
    projects = core::find_cmake_projects(root);
  }
  for (const std::string& project : projects) {
    const std::string canonical = canonical_cmake_lists(project);
    bool listed = false;
    for (const std::string& existing : configured) {
      if (same_path(existing, canonical)) {
        listed = true;
        break;
      }
    }
    if (listed) continue;
    std::error_code ec;
    const std::filesystem::path rel =
        std::filesystem::relative(to_path(canonical), to_path(root), ec);
    const std::string label = is_remote()
                                  ? ws_rel(canonical, root)
                                  : (ec || rel.empty() ? canonical : generic_path_label(rel));
    items.push_back({label, [this, canonical] {
                       add_cpp_launch_config(canonical);
                       invalidate_cmake_bar();
                       refresh_cmake_bar(true);
                     }});
  }
  if (items.empty()) {
    notify("没有可选择的 CMake 工程：未找到 CMakeLists.txt 或带 cmakeLists 的配置");
    return;
  }
  open_cmake_menu_above(anchor, std::move(items));
}


void Workspace::open_cmake_build_menu(const Rect& anchor) {
  if (!ensure_cmake_bar_config()) return;
  const std::string current = cmake_bar_.build_target.empty() ? "ALL" : cmake_bar_.build_target;
  std::vector<std::string> options{"ALL"};
  for (const std::string& target :
       discover_cmake_targets_ws(cmake_bar_.cmake_lists, cmake_bar_.build_dir)) {
    if (target.empty() || target == "ALL") continue;
    if (std::find(options.begin(), options.end(), target) == options.end())
      options.push_back(target);
  }
  if (current != "ALL" && std::find(options.begin(), options.end(), current) == options.end())
    options.push_back(current);
  std::vector<ContextMenu::Item> items;
  for (const std::string& option : options)
    items.push_back({option, [this, option] { apply_cmake_build_target(option); }});
  open_cmake_menu_above(anchor, std::move(items));
}


void Workspace::open_cmake_debug_menu(const Rect& anchor) {
  if (!ensure_cmake_bar_config()) return;
  std::vector<std::string> options;
  for (const std::string& target :
       discover_cmake_targets_ws(cmake_bar_.cmake_lists, cmake_bar_.build_dir)) {
    if (target.empty()) continue;
    if (std::find(options.begin(), options.end(), target) == options.end())
      options.push_back(target);
  }
  if (!cmake_bar_.target.empty() &&
      std::find(options.begin(), options.end(), cmake_bar_.target) == options.end())
    options.push_back(cmake_bar_.target);
  if (options.empty()) {
    notify("当前工程没有可执行的 CMake 目标");
    return;
  }
  std::vector<ContextMenu::Item> items;
  for (const std::string& option : options)
    items.push_back({option, [this, option] { apply_cmake_debug_target(option); }});
  open_cmake_menu_above(anchor, std::move(items));
}


void Workspace::open_cmake_type_menu(const Rect& anchor) {
  if (!ensure_cmake_bar_config()) return;
  std::vector<ContextMenu::Item> items;
  for (const char* type : {"Debug", "Release", "RelWithDebInfo", "MinSizeRel"}) {
    const std::string value = type;
    items.push_back({value, [this, value] { apply_cmake_build_type(value); }});
  }
  open_cmake_menu_above(anchor, std::move(items));
}


void Workspace::apply_cmake_build_target(const std::string& build_target) {
  refresh_cmake_bar();
  if (!ensure_cmake_bar_config()) return;
  const std::string root = workspace_launch_root();
  const std::string name = cmake_bar_.config_name;
  core::LaunchConfigPatch patch;
  patch.update_build_target = true;
  patch.build_target = build_target;
  std::string error;
  std::string resulting;
  const bool upd_ok = is_remote()
                          ? update_remote_launch_config(name, patch, &error, &resulting)
                          : core::update_launch_config(root, name, patch, &error, &resulting);
  if (!upd_ok) {
    notify("更新 buildTarget 失败：" + (error.empty() ? std::string("未知错误") : error));
    return;
  }
  active_cmake_lists_ = cmake_bar_.cmake_lists;
  active_build_dir_ = cmake_bar_.build_dir;
  active_cpp_config_ = resulting.empty() ? name : resulting;
  invalidate_cmake_bar();
  refresh_cmake_bar(true);
  notify("构建目标已设为 " + build_target);
}


void Workspace::apply_cmake_debug_target(const std::string& target) {
  refresh_cmake_bar();
  if (!ensure_cmake_bar_config()) return;
  const std::string root = workspace_launch_root();
  const std::string name = cmake_bar_.config_name;
  const std::string old_debug = debug_config_name_;
  core::LaunchConfigPatch patch;
  patch.update_target = true;
  patch.target = target;
  std::string error;
  std::string resulting;
  const bool upd_ok = is_remote()
                          ? update_remote_launch_config(name, patch, &error, &resulting)
                          : core::update_launch_config(root, name, patch, &error, &resulting);
  if (!upd_ok) {
    notify("更新调试目标失败：" + (error.empty() ? std::string("未知错误") : error));
    return;
  }
  const std::string new_name = resulting.empty() ? name : resulting;
  if (!old_debug.empty() && old_debug == name) debug_config_name_ = new_name;
  active_cmake_lists_ = cmake_bar_.cmake_lists;
  active_build_dir_ = cmake_bar_.build_dir;
  active_cpp_config_ = new_name;
  invalidate_cmake_bar();
  refresh_cmake_bar(true);
  notify("调试目标已设为 " + target);
}


void Workspace::apply_cmake_build_type(const std::string& build_type) {
  refresh_cmake_bar();
  if (!ensure_cmake_bar_config()) return;
  const std::string root = workspace_launch_root();
  const std::string name = cmake_bar_.config_name;
  core::LaunchConfigPatch patch;
  patch.update_build_type = true;
  patch.build_type = build_type;
  std::string error;
  std::string resulting;
  const bool upd_ok = is_remote()
                          ? update_remote_launch_config(name, patch, &error, &resulting)
                          : core::update_launch_config(root, name, patch, &error, &resulting);
  if (!upd_ok) {
    notify("更新 buildType 失败：" + (error.empty() ? std::string("未知错误") : error));
    return;
  }
  active_cmake_lists_ = cmake_bar_.cmake_lists;
  active_build_dir_ = cmake_bar_.build_dir;
  active_cpp_config_ = resulting.empty() ? name : resulting;
  invalidate_cmake_bar();
  refresh_cmake_bar(true);
  notify("构建类型已设为 " + build_type);
}


std::string Workspace::canonical_cmake_lists(const std::string& path) const {
  if (path.empty()) return {};
  // 远端路径必须走 VFS 规范化；本地 absolute_path 在 Windows 会把 /home/... 变成 C:\home\...。
  std::string full = ws_abs(path);
  if (vfs_ref().stat(full).is_dir) full = ws_join(full, "CMakeLists.txt");
  return ws_abs(full);
}


void Workspace::report_launch_write(bool ok, const std::string& written_path,
                                    const std::vector<std::string>& names,
                                    const std::string& error, const std::string& warning) {
  panel_.set_visible(true);
  if (!ok) {
    const std::string message = "新增调试配置失败：" + (error.empty() ? "未知错误" : error);
    panel_.append(message + "\n");
    notify(message);
    layout_views();
    return;
  }
  std::string line = "已写入 " + written_path;
  if (!names.empty()) {
    line += "（配置：";
    for (size_t i = 0; i < names.size(); ++i) {
      if (i) line += "、";
      line += names[i];
    }
    line += "）";
  }
  panel_.append(line + "\n");
  notify(line);
  if (!warning.empty()) {
    panel_.append("提示：" + warning + "\n");
    notify(warning);
  }
  layout_views();
}


void Workspace::sync_active_after_launch_write(const std::string& root,
                                               const std::vector<std::string>& added_names) {
  if (added_names.empty()) return;
  const core::LaunchLoadResult doc = load_launch_config_ws(root);
  if (!doc.ok) return;
  for (const core::LaunchConfig& cfg : doc.configs) {
    if (!cfg.is_cpp()) continue;
    if (std::find(added_names.begin(), added_names.end(), cfg.name) == added_names.end())
      continue;
    const std::string lists = config_cmake_lists_path(root, cfg.cmake_lists, &vfs_ref());
    if (lists.empty()) continue;
    std::string build = resolve_config_path(root, cfg.build_directory, &vfs_ref());
    if (build.empty()) build = ws_join(ws_parent(lists), "build");
    active_cmake_lists_ = lists;
    active_build_dir_ = ws_abs(build);
    active_cpp_config_ = cfg.name;
    invalidate_cmake_bar();
    return;
  }
}


core::LaunchLoadResult Workspace::load_launch_config_ws(const std::string& root) {
  if (is_remote()) return core::load_launch_config(vfs_ref(), root);
  return core::load_launch_config(root);
}

std::vector<std::string> Workspace::discover_cmake_targets_ws(const std::string& cmake_lists,
                                                              const std::string& build_dir) {
  if (is_remote()) {
    const std::string bdir = build_dir.empty() ? ws_join(ws_parent(cmake_lists), "build") : build_dir;
    return core::discover_cmake_executables(vfs_ref(), cmake_lists, bdir);
  }
  return core::discover_cmake_executables(cmake_lists, build_dir);
}

bool Workspace::upsert_remote_launch_config(const core::LaunchAddRequest& req,
                                            std::string* written_path,
                                            std::vector<std::string>* added_names,
                                            std::string* error, std::string* warning) {
  if (error) error->clear();
  if (warning) warning->clear();
  if (written_path) written_path->clear();
  if (added_names) added_names->clear();
  const auto fail = [&](const std::string& msg) {
    if (error) *error = msg;
    return false;
  };
  if (!req.add_cpp && !req.add_python) return fail("没有指定要新增的配置类型");
  const std::string root = workspace_launch_root();
  const std::string quanta_dir = ws_join(root, ".quanta");
  const std::string path = ws_join(quanta_dir, "launch.json");
  std::string text;
  if (vfs_ref().stat(path).is_regular) vfs_ref().read_file(path, text);
  core::Json doc = core::Json::object();
  if (!trim_simple(text).empty()) {
    std::string parse_error;
    doc = core::Json::parse(text, &parse_error);
    if (!parse_error.empty()) return fail("launch.json 解析失败，未写入：" + parse_error);
    if (!doc.is_object()) return fail("launch.json 根必须是 JSON 对象，未写入");
    const core::Json* list = doc.find("configurations");
    if (!list || !list->is_array()) return fail("launch.json 缺少 configurations 数组，未写入");
  } else {
    doc.set("version", core::Json("0.2.0"));
    doc.set("configurations", core::Json::array());
  }
  core::Json configs = doc.at("configurations");
  auto field = [](const core::Json& item, const char* key) {
    const core::Json* v = item.find(key);
    return v && v->is_string() ? v->str() : std::string();
  };
  auto type_is_cpp = [](const std::string& t) {
    return t == "cppdbg" || t == "gdb" || t == "cppvsdbg";
  };
  auto type_is_py = [](const std::string& t) { return t == "python" || t == "debugpy"; };
  std::set<std::string> names;
  bool has_py = false, has_cpp = false;
  for (const core::Json& item : *configs.array_items()) {
    if (!item.is_object()) continue;
    const std::string n = field(item, "name");
    if (!n.empty()) names.insert(n);
    const std::string t = field(item, "type");
    if (type_is_py(t)) has_py = true;
    if (type_is_cpp(t)) has_cpp = true;
  }
  auto unique_name = [&](const std::string& base) {
    if (!names.count(base)) return base;
    for (int i = 2;; ++i) {
      const std::string cand = base + " (" + std::to_string(i) + ")";
      if (!names.count(cand)) return cand;
    }
  };
  auto ws_expr = [&](const std::string& abs) {
    if (ws_inside(abs, root)) {
      const std::string rel = ws_rel(abs, root);
      if (!rel.empty() && rel != ".") return "${workspaceFolder}/" + rel;
    }
    return abs;
  };
  auto make_python_item = [&](const std::string& program_abs, const std::string& name) {
    core::Json item = core::Json::object();
    item.set("name", core::Json(name));
    item.set("type", core::Json("debugpy"));
    item.set("request", core::Json("launch"));
    item.set("program", core::Json(ws_expr(program_abs)));
    item.set("cwd", core::Json("${workspaceFolder}"));
    item.set("args", core::Json::array());
    item.set("env", core::Json::object());
    item.set("stopOnEntry", core::Json(false));
    item.set("justMyCode", core::Json(true));
    item.set("console", core::Json("internalConsole"));
    return item;
  };
  auto add_default_python = [&]() {
    if (has_py) return;
    std::string program;
    if (!req.active_file.empty() && is_python_path(req.active_file)) {
      program = ws_abs(req.active_file);
    } else {
      std::vector<std::string> files;
      for (const core::DirEntry& e : vfs_ref().list_dir(root)) {
        if (e.dir || e.name.empty() || e.name[0] == '_') continue;
        if (is_python_path(e.name)) files.push_back(e.name);
      }
      std::sort(files.begin(), files.end());
      if (!files.empty()) program = ws_join(root, files.front());
    }
    if (program.empty()) return;
    const std::string name = unique_name("Python: " + ws_filename(program));
    configs.push(make_python_item(program, name));
    names.insert(name);
    has_py = true;
    if (added_names) added_names->push_back(name);
  };
  if (req.add_cpp) {
    std::string lists = req.cmake_lists.empty() ? std::string() : ws_abs(req.cmake_lists);
    if (!lists.empty() && vfs_ref().stat(lists).is_dir) lists = ws_join(lists, "CMakeLists.txt");
    if (lists.empty() || !vfs_ref().stat(lists).is_regular)
      return fail("CMakeLists.txt 不存在：" + lists);
    std::string target = trim_simple(req.target);
    const std::string bdir = req.build_directory.empty()
                                 ? ws_join(ws_parent(lists), "build")
                                 : ws_abs(req.build_directory);
    if (target.empty()) {
      const std::vector<std::string> targets = discover_cmake_targets_ws(lists, bdir);
      if (targets.empty()) return fail("在 " + lists + " 中没有找到 add_executable 目标，请指定 target");
      if (targets.size() > 1) {
        std::string list;
        for (const std::string& t : targets) {
          if (!list.empty()) list += "、";
          list += t;
        }
        return fail("CMakeLists 包含多个可执行目标（" + list + "），请指定 target");
      }
      target = targets.front();
    }
    const std::string lists_expr = ws_expr(lists);
    const std::string build_expr = ws_expr(bdir);
    int match = -1;
    for (size_t i = 0; i < configs.size(); ++i) {
      const core::Json& item = configs[i];
      if (!item.is_object() || !type_is_cpp(field(item, "type"))) continue;
      const std::string cl = config_cmake_lists_path(root, field(item, "cmakeLists"), &vfs_ref());
      const std::string bd = resolve_config_path(root, field(item, "buildDirectory"), &vfs_ref());
      if (cl == lists && field(item, "target") == target && bd == bdir) {
        match = static_cast<int>(i);
        break;
      }
    }
    std::string name;
    if (match >= 0) {
      name = field(configs[static_cast<size_t>(match)], "name");
      if (name.empty()) name = unique_name("C++: " + target + " (Debug)");
    } else {
      name = unique_name("C++: " + target + " (Debug)");
    }
    core::Json item = core::Json::object();
    item.set("name", core::Json(name));
    item.set("type", core::Json("cppdbg"));
    item.set("request", core::Json("launch"));
    item.set("program", core::Json("${command:cmake.launchTargetPath}"));
    item.set("cwd", core::Json("${workspaceFolder}"));
    item.set("args", core::Json::array());
    item.set("stopAtEntry", core::Json(false));
    item.set("environment", core::Json::array());
    item.set("externalConsole", core::Json(false));
    item.set("MIMode", core::Json("gdb"));
    core::Json setup = core::Json::array();
    {
      core::Json s1 = core::Json::object();
      s1.set("description", core::Json("Enable pretty-printing for gdb"));
      s1.set("text", core::Json("-enable-pretty-printing"));
      s1.set("ignoreFailures", core::Json(true));
      setup.push(s1);
      core::Json s2 = core::Json::object();
      s2.set("description", core::Json("Set Disassembly Flavor to Intel"));
      s2.set("text", core::Json("-gdb-set disassembly-flavor intel"));
      s2.set("ignoreFailures", core::Json(true));
      setup.push(s2);
    }
    item.set("setupCommands", std::move(setup));
    item.set("cmakeLists", core::Json(lists_expr));
    item.set("buildDirectory", core::Json(build_expr));
    item.set("target", core::Json(target));
    item.set("buildTarget", core::Json("ALL"));
    item.set("buildType", core::Json("Debug"));
    core::Json rebuilt = core::Json::array();
    for (size_t i = 0; i < configs.size(); ++i)
      rebuilt.push(static_cast<int>(i) == match ? item : configs[i]);
    if (match < 0) rebuilt.push(item);
    configs = std::move(rebuilt);
    names.insert(name);
    has_cpp = true;
    if (added_names) added_names->push_back(name);
    if (req.ensure_other) add_default_python();
  }
  if (req.add_python) {
    std::string program;
    if (!trim_simple(req.python_program).empty()) program = ws_abs(req.python_program);
    else if (is_python_path(req.active_file)) program = ws_abs(req.active_file);
    if (program.empty() || !is_python_path(program))
      return fail("Python 配置的 program 必须是 .py / .ipy 文件：" + program);
    if (!vfs_ref().stat(program).is_regular)
      return fail("Python 文件不存在：" + program);
    const std::string name = unique_name("Python: " + ws_filename(program));
    configs.push(make_python_item(program, name));
    names.insert(name);
    has_py = true;
    if (added_names) added_names->push_back(name);
    if (req.ensure_other && !has_cpp && !req.cmake_lists.empty()) {
      std::string lists = ws_abs(req.cmake_lists);
      if (vfs_ref().stat(lists).is_regular) {
        const std::string bdir = ws_join(ws_parent(lists), "build");
        std::vector<std::string> targets = discover_cmake_targets_ws(lists, bdir);
        if (targets.size() == 1) {
          core::Json item = core::Json::object();
          const std::string cname = unique_name("C++: " + targets.front() + " (Debug)");
          item.set("name", core::Json(cname));
          item.set("type", core::Json("cppdbg"));
          item.set("request", core::Json("launch"));
          item.set("program", core::Json("${command:cmake.launchTargetPath}"));
          item.set("cwd", core::Json("${workspaceFolder}"));
          item.set("args", core::Json::array());
          item.set("stopAtEntry", core::Json(false));
          item.set("environment", core::Json::array());
          item.set("externalConsole", core::Json(false));
          item.set("MIMode", core::Json("gdb"));
          item.set("cmakeLists", core::Json(ws_expr(lists)));
          item.set("buildDirectory", core::Json(ws_expr(bdir)));
          item.set("target", core::Json(targets.front()));
          item.set("buildTarget", core::Json("ALL"));
          item.set("buildType", core::Json("Debug"));
          configs.push(item);
          names.insert(cname);
          if (added_names) added_names->push_back(cname);
        }
      }
    }
  }
  doc.set("configurations", std::move(configs));
  if (!vfs_ref().mkdir_p(quanta_dir)) return fail("无法创建 .quanta 目录");
  std::string werr;
  if (!vfs_ref().write_file_atomic(path, doc.dump_pretty(2) + "\n", &werr))
    return fail("写入 launch.json 失败：" + path);
  if (written_path) *written_path = path;
  return true;
}

bool Workspace::update_remote_launch_config(const std::string& name,
                                            const core::LaunchConfigPatch& patch,
                                            std::string* error, std::string* resulting_name) {
  if (error) error->clear();
  if (resulting_name) resulting_name->clear();
  const auto fail = [&](const std::string& msg) {
    if (error) *error = msg;
    return false;
  };
  if (name.empty()) return fail("未选择要更新的 C++ 配置");
  const std::string root = workspace_launch_root();
  const std::string quanta_dir = ws_join(root, ".quanta");
  const std::string path = ws_join(quanta_dir, "launch.json");
  std::string text;
  if (!vfs_ref().stat(path).is_regular || !vfs_ref().read_file(path, text))
    return fail("没有找到 .quanta/launch.json");
  std::string parse_error;
  core::Json doc = core::Json::parse(text, &parse_error);
  if (!parse_error.empty()) return fail("launch.json 解析失败，未写入：" + parse_error);
  if (!doc.is_object()) return fail("launch.json 根必须是 JSON 对象，未写入");
  const core::Json* list = doc.find("configurations");
  if (!list || !list->is_array()) return fail("launch.json 缺少 configurations 数组，未写入");
  core::Json configs = *list;
  int idx = -1;
  for (size_t i = 0; i < configs.size(); ++i) {
    const core::Json& item = configs[i];
    if (!item.is_object()) continue;
    const core::Json* nm = item.find("name");
    if (nm && nm->is_string() && nm->str() == name) {
      idx = static_cast<int>(i);
      break;
    }
  }
  if (idx < 0) return fail("找不到配置：" + name);
  core::Json updated = configs[static_cast<size_t>(idx)];
  std::string new_name = name;
  const auto workspace_expr = [&](const std::string& abs) {
    if (abs.empty()) return std::string();
    const std::string rel = ws_rel(abs, root);
    if (!rel.empty() && rel.rfind("..", 0) != 0 && rel != ".") return "${workspaceFolder}/" + rel;
    return abs;
  };
  if (patch.update_cmake_lists) {
    const std::string lists = canonical_cmake_lists(patch.cmake_lists);
    if (lists.empty()) return fail("cmakeLists 不能为空");
    updated.set("cmakeLists", core::Json(workspace_expr(lists)));
  }
  if (patch.update_build_directory) {
    if (patch.build_directory.empty()) return fail("buildDirectory 不能为空");
    const std::string bd = ws_abs(patch.build_directory);
    if (bd.empty()) return fail("buildDirectory 不能为空");
    updated.set("buildDirectory", core::Json(workspace_expr(bd)));
  }
  if (patch.update_build_target) {
    const std::string bt = trim_simple(patch.build_target);
    if (bt.empty()) return fail("buildTarget 不能为空");
    updated.set("buildTarget", core::Json(bt));
  }
  if (patch.update_build_type) {
    const std::string bt = trim_simple(patch.build_type);
    if (bt.empty()) return fail("buildType 不能为空");
    updated.set("buildType", core::Json(bt));
  }
  if (patch.update_target) {
    const std::string target = trim_simple(patch.target);
    if (target.empty()) return fail("target 不能为空");
    updated.set("target", core::Json(target));
    updated.set("program", core::Json("${command:cmake.launchTargetPath}"));
    if (name.rfind("C++: ", 0) == 0 && name.size() > 8 &&
        name.compare(name.size() - 8, 8, " (Debug)") == 0) {
      const std::string candidate = "C++: " + target + " (Debug)";
      bool collision = false;
      for (size_t i = 0; i < configs.size(); ++i) {
        if (static_cast<int>(i) == idx) continue;
        const core::Json* nm = configs[i].find("name");
        if (nm && nm->is_string() && nm->str() == candidate) collision = true;
      }
      if (!collision) new_name = candidate;
    }
    updated.set("name", core::Json(new_name));
  }
  if (patch.update_program) {
    const std::string program = trim_simple(patch.program);
    if (program.empty()) return fail("program 不能为空");
    updated.set("program", core::Json(workspace_expr(program)));
  }
  core::Json rebuilt = core::Json::array();
  for (size_t i = 0; i < configs.size(); ++i)
    rebuilt.push(static_cast<int>(i) == idx ? updated : configs[i]);
  doc.set("configurations", std::move(rebuilt));
  if (!vfs_ref().mkdir_p(quanta_dir)) return fail("无法创建 .quanta 目录");
  std::string werr;
  if (!vfs_ref().write_file_atomic(path, doc.dump_pretty(2) + "\n", &werr))
    return fail("写入 launch.json 失败：" + path);
  if (resulting_name) *resulting_name = new_name;
  return true;
}

void Workspace::write_cpp_launch_config(const std::string& root, const std::string& cmake_lists,
                                        const std::string& target,
                                        const std::string& active_file, bool ensure_other) {
  core::LaunchAddRequest req;
  req.add_cpp = true;
  req.add_python = false;
  req.ensure_other = ensure_other;
  req.cmake_lists = cmake_lists;
  req.target = target;
  req.active_file = active_file;
  std::string written_path, error, warning;
  std::vector<std::string> names;
  const bool ok = is_remote()
                      ? upsert_remote_launch_config(req, &written_path, &names, &error, &warning)
                      : core::upsert_launch_config(root, req, &written_path, &names, &error,
                                                   &warning);
  if (ok) sync_active_after_launch_write(root, names);
  report_launch_write(ok, written_path, names, error, warning);
}


void Workspace::write_python_launch_config(const std::string& root,
                                           const std::string& python_program,
                                           const std::string& active_file,
                                           const std::string& cmake_lists,
                                           bool ensure_other) {
  core::LaunchAddRequest req;
  req.add_python = true;
  req.ensure_other = ensure_other;
  req.python_program = python_program;
  req.active_file = active_file;
  req.cmake_lists = cmake_lists;
  std::string written_path, error, warning;
  std::vector<std::string> names;
  const bool ok = is_remote()
                      ? upsert_remote_launch_config(req, &written_path, &names, &error, &warning)
                      : core::upsert_launch_config(root, req, &written_path, &names, &error,
                                                   &warning);
  if (ok) sync_active_after_launch_write(root, names);
  report_launch_write(ok, written_path, names, error, warning);
}


void Workspace::choose_cmake_lists_then(const std::string& action,
                                        std::function<void(const std::string&)> on_chosen) {
  const std::string root = workspace_launch_root();
  const std::string active = active_file_for_tools();
  if (!active_cmake_lists_.empty()) {
    on_chosen(canonical_cmake_lists(active_cmake_lists_));
    return;
  }
  if (!active.empty()) {
    if (ws_filename(active) == "CMakeLists.txt") {
      on_chosen(canonical_cmake_lists(active));
      return;
    }
    const std::string sibling = ws_join(ws_parent(active), "CMakeLists.txt");
    if (vfs_ref().stat(sibling).is_regular) {
      on_chosen(canonical_cmake_lists(sibling));
      return;
    }
  }
  if (is_remote()) {
    std::vector<std::string> remote_projects;
    const std::string root_lists = ws_join(root, "CMakeLists.txt");
    if (vfs_ref().stat(root_lists).is_regular) remote_projects.push_back(root_lists);
    for (const core::DirEntry& e : vfs_ref().list_dir(root)) {
      if (!e.dir || e.name.empty() || e.name[0] == '.' || e.name == "build" ||
          e.name.rfind("build-", 0) == 0 || e.name.rfind("build_", 0) == 0 ||
          e.name.rfind("cmake-build", 0) == 0)
        continue;
      const std::string sub = ws_join(ws_join(root, e.name), "CMakeLists.txt");
      if (vfs_ref().stat(sub).is_regular) remote_projects.push_back(sub);
    }
    if (remote_projects.empty()) {
      on_chosen({});
      return;
    }
    if (remote_projects.size() == 1) {
      on_chosen(canonical_cmake_lists(remote_projects.front()));
      return;
    }
    std::vector<Picker::Item> items;
    for (const std::string& project : remote_projects) {
      const std::string canonical = canonical_cmake_lists(project);
      const std::string rel = ws_rel(canonical, root);
      const std::string label = rel.empty() ? canonical : rel;
      items.push_back({label, canonical, [canonical, on_chosen] { on_chosen(canonical); }});
    }
    picker_.open("选择 CMakeLists.txt（" + action + "）", std::move(items));
    return;
  }
  const std::vector<std::string> projects = core::find_cmake_projects(root);
  if (projects.empty()) {
    on_chosen({});
    return;
  }
  if (projects.size() == 1) {
    on_chosen(canonical_cmake_lists(projects.front()));
    return;
  }
  std::vector<Picker::Item> items;
  for (const std::string& project : projects) {
    const std::string canonical = canonical_cmake_lists(project);
    std::error_code ec;
    const std::filesystem::path rel =
        std::filesystem::relative(to_path(canonical), to_path(root), ec);
    const std::string label = ec || rel.empty() ? canonical : generic_path_label(rel);
    items.push_back({label, canonical, [canonical, on_chosen] { on_chosen(canonical); }});
  }
  picker_.open("选择 CMakeLists.txt（" + action + "）", std::move(items));
}


void Workspace::add_build_launch_config() {
  const std::string root = workspace_launch_root();
  const std::string active = active_file_for_tools();
  auto continue_with = [this, root, active](const std::string& lists) {
    if (!lists.empty()) {
      const std::vector<std::string> targets = discover_cmake_targets_ws(lists);
      if (targets.size() > 1) {
        std::vector<Picker::Item> items;
        for (const std::string& target : targets) {
          items.push_back({target, lists, [this, root, lists, active, target] {
                             write_cpp_launch_config(root, lists, target, active, true);
                           }});
        }
        picker_.open("选择要调试的 C++ 目标", std::move(items));
        return;
      }
      write_cpp_launch_config(root, lists, targets.empty() ? std::string() : targets.front(),
                              active, true);
      return;
    }
    // 没有 CMakeLists.txt：只生成 Python 配置（活动 .py 优先，其次扫描工作区）。
    std::string python = is_python_path(active) ? active : std::string();
    if (python.empty()) {
      std::vector<std::string> files;
      collect_python_files(root, 0, files);
      std::sort(files.begin(), files.end());
      if (!files.empty()) python = files.front();
    }
    if (python.empty()) {
      report_launch_write(false, {}, {},
                          "工作区里没有找到 CMakeLists.txt 或可调试的 Python 文件", {});
      return;
    }
    write_python_launch_config(root, python, active, {}, true);
  };
  choose_cmake_lists_then("生成调试配置", continue_with);
}


void Workspace::add_cpp_launch_config(const std::string& cmake_lists) {
  const std::string root = workspace_launch_root();
  const std::string active = active_file_for_tools();
  auto finish = [this, root, active](const std::string& lists) {
    if (lists.empty()) {
      report_launch_write(false, {}, {}, "未找到可用的 CMakeLists.txt，无法新增 C++ 配置", {});
      return;
    }
    const std::vector<std::string> targets = discover_cmake_targets_ws(lists);
    if (targets.size() > 1) {
      std::vector<Picker::Item> items;
      for (const std::string& target : targets) {
        items.push_back({target, lists, [this, root, lists, active, target] {
                           write_cpp_launch_config(root, lists, target, active);
                         }});
      }
      picker_.open("选择要调试的 C++ 目标", std::move(items));
      return;
    }
    write_cpp_launch_config(root, lists, targets.empty() ? std::string() : targets.front(),
                            active);
  };
  if (!cmake_lists.empty()) {
    finish(canonical_cmake_lists(cmake_lists));
    return;
  }
  choose_cmake_lists_then("新增 C++ 配置", finish);
}


void Workspace::add_python_launch_config() {
  const std::string root = workspace_launch_root();
  const std::string active = active_file_for_tools();
  std::string cmake =
      active_cmake_lists_.empty() ? std::string() : canonical_cmake_lists(active_cmake_lists_);
  if (cmake.empty() && !active.empty()) {
    std::error_code ec;
    const std::string sibling = from_path(to_path(active).parent_path() / "CMakeLists.txt");
    if (std::filesystem::is_regular_file(io_path(sibling), ec) && !ec)
      cmake = canonical_cmake_lists(sibling);
  }
  auto finish = [this, root, active, cmake](const std::string& program) {
    if (program.empty()) {
      report_launch_write(false, {}, {}, "没有指定要调试的 Python 文件", {});
      return;
    }
    write_python_launch_config(root, program, active, cmake);
  };
  if (is_python_path(active)) {
    finish(active);
    return;
  }
  std::vector<std::string> files;
  collect_python_files(root, 0, files);
  std::sort(files.begin(), files.end());
  files.erase(std::unique(files.begin(), files.end()), files.end());
  if (!files.empty()) {
    std::vector<Picker::Item> items;
    for (const std::string& file : files) {
      std::error_code ec;
      const std::filesystem::path rel =
          std::filesystem::relative(to_path(file), to_path(root), ec);
      const std::string label = ec || rel.empty() ? file : generic_path_label(rel);
      items.push_back({label, file, [finish, file] { finish(file); }});
    }
    picker_.open("选择要调试的 Python 文件", std::move(items));
    return;
  }
  prompt_.open("Python 文件路径", "main.py", [this, root, finish](const std::string& text) {
    if (text.empty()) return;
    finish(resolve_config_path(root, text, &vfs_ref()));
  });
}


void Workspace::select_cpp_build_target() {
  const std::string root = workspace_launch_root();
  const core::LaunchLoadResult doc = load_launch_config_ws(root);
  if (doc.exists && !doc.ok) notify(doc.error);
  std::vector<Picker::Item> items;
  std::vector<std::string> configured;
  if (doc.ok) {
    for (const core::LaunchConfig& cfg : doc.configs) {
      if (!cfg.is_cpp() || cfg.cmake_lists.empty()) continue;
      const std::string lists = config_cmake_lists_path(root, cfg.cmake_lists, &vfs_ref());
      if (!lists.empty()) configured.push_back(lists);
      const std::string build = resolve_config_path(root, cfg.build_directory, &vfs_ref());
      const std::string label = cfg.name.empty() ? lists : cfg.name;
      items.push_back({label, lists, [this, lists, build, cfg] {
                         std::string chosen_build = build;
                         if (chosen_build.empty())
                           chosen_build = ws_join(ws_parent(lists), "build");
                         active_cmake_lists_ = lists;
                         active_build_dir_ = ws_abs(chosen_build);
                         active_cpp_config_ = cfg.name;
                         invalidate_cmake_bar();
                         notify("当前 C++ 构建目标：" + lists);
                       }});
    }
  }
  std::vector<std::string> projects;
  if (is_remote()) {
    const std::string root_lists = ws_join(root, "CMakeLists.txt");
    if (vfs_ref().stat(root_lists).is_regular) projects.push_back(root_lists);
    for (const core::DirEntry& e : vfs_ref().list_dir(root)) {
      if (!e.dir || e.name.empty() || e.name[0] == '.' || e.name == "build" ||
          e.name.rfind("build-", 0) == 0 || e.name.rfind("build_", 0) == 0 ||
          e.name.rfind("cmake-build", 0) == 0)
        continue;
      const std::string sub = ws_join(ws_join(root, e.name), "CMakeLists.txt");
      if (vfs_ref().stat(sub).is_regular) projects.push_back(sub);
    }
  } else {
    projects = core::find_cmake_projects(root);
  }
  for (const std::string& project : projects) {
    const std::string canonical = canonical_cmake_lists(project);
    bool listed = false;
    for (const std::string& existing : configured)
      if (same_path(existing, canonical)) {
        listed = true;
        break;
      }
    if (listed) continue;
    std::error_code ec;
    const std::filesystem::path rel =
        std::filesystem::relative(to_path(canonical), to_path(root), ec);
    const std::string label = is_remote()
                                  ? ws_rel(canonical, root)
                                  : (ec || rel.empty() ? canonical : generic_path_label(rel));
    const std::string build = ws_join(ws_parent(canonical), "build");
    items.push_back({label, canonical, [this, canonical, build] {
                       active_cmake_lists_ = canonical;
                       active_build_dir_ = ws_abs(build);
                       active_cpp_config_.clear();
                       invalidate_cmake_bar();
                       notify("当前 C++ 构建目标：" + canonical);
                     }});
  }
  if (items.empty()) {
    const std::string message = "没有可选择的 C++ 构建目标：未找到 CMakeLists.txt 或带 cmakeLists 的配置";
    panel_.set_visible(true);
    panel_.append(message + "\n");
    notify(message);
    layout_views();
    return;
  }
  picker_.open("选择 C++ 构建目标", std::move(items));
}


void Workspace::apply_cmake_target_context(const std::string& cmake_lists,
                                           const std::string& build_dir) {
  const std::string lists = canonical_cmake_lists(cmake_lists);
  const std::string root = workspace_launch_root();
  active_cmake_lists_ = lists;
  active_build_dir_.clear();
  active_cpp_config_.clear();
  invalidate_cmake_bar();
  if (lists.empty()) {
    if (!build_dir.empty()) active_build_dir_ = ws_abs(build_dir);
    return;
  }
  std::string configured_build;
  std::string configured_name;
  // 远端工作区的 launch.json 归远端所有，本地 std::filesystem 读不到；构建目录交给 CMake 默认/显式参数。
  const core::LaunchLoadResult doc =
      load_launch_config_ws(root);
  if (doc.ok) {
    for (const core::LaunchConfig& cfg : doc.configs) {
      if (!cfg.is_cpp() || cfg.cmake_lists.empty()) continue;
      if (!same_path(config_cmake_lists_path(root, cfg.cmake_lists, &vfs_ref()), lists)) continue;
      configured_name = cfg.name;
      configured_build = resolve_config_path(root, cfg.build_directory, &vfs_ref());
      break;
    }
  }
  active_cpp_config_ = configured_name;
  if (!build_dir.empty())
    active_build_dir_ = ws_abs(build_dir);
  else if (!configured_build.empty())
    active_build_dir_ = ws_abs(configured_build);
  else
    active_build_dir_ = ws_abs(ws_join(ws_parent(lists), "build"));
}


void Workspace::select_cmake_target(const std::string& cmake_lists,
                                    const std::string& build_dir) {
  apply_cmake_target_context(cmake_lists, build_dir);
  if (active_cmake_lists_.empty()) {
    notify("CMakeLists.txt 路径无效");
    return;
  }
  // launch.json 里还没有这个工程的 C++ 配置时顺手生成一条，右键设的目标才会落盘
  // （多目标会弹 target 选择器，选完写入并同步 active_cpp_config_）。
  if (active_cpp_config_.empty()) {
    add_cpp_launch_config(active_cmake_lists_);
    return;
  }
  notify("当前 C++ 构建目标：" + active_cmake_lists_);
}


void Workspace::build_cmake_project(const std::string& cmake_lists, bool clean) {
  apply_cmake_target_context(cmake_lists, {});
  run_project_build(clean);
}


void Workspace::run_project_build(bool clean) {
  if (!proc_) {
    panel_.set_visible(true);
    panel_.set_title("构建");
    panel_.append("当前平台没有接进程宿主，无法构建项目\n");
    layout_views();
    return;
  }
  if (process_running()) {
    panel_.set_visible(true);
    panel_.append("已有命令仍在运行，请先停止后再构建\n");
    layout_views();
    return;
  }
  // 有工作区根就用根；只开了单文件时退回到文件所在目录。
  std::string root = root_dir_;
  if (root.empty()) {
    const Tab* t = active();
    if (t && !t->is_virtual() && !t->doc->path().empty())
      root = ws_parent(ws_abs(t->doc->path()));
  }
  if (root.empty()) root = absolute_path(".");
  if (is_remote()) {
    // 远端构建计划交给远端 cmake：本地 CMakeCache/源码时间戳都不可用，且不能把 /home 映射成盘符路径。
    auto find_remote_lists = [&]() -> std::string {
      if (root.empty()) return {};
      const std::string at_root = ws_join(root, "CMakeLists.txt");
      if (vfs_ref().stat(at_root).is_regular) return at_root;
      // 单层子目录足够覆盖常见的 <repo>/<project>/CMakeLists.txt 布局，避免遍历整棵远端树。
      for (const auto& e : vfs_ref().list_dir(root)) {
        if (!e.dir || e.name.empty() || e.name[0] == '.' || e.name == "build" ||
            e.name == "build_tests" || e.name.rfind("cmake-build", 0) == 0)
          continue;
        const std::string sub = ws_join(ws_join(root, e.name), "CMakeLists.txt");
        if (vfs_ref().stat(sub).is_regular) return sub;
      }
      return {};
    };
    std::string lists = active_cmake_lists_;
    if (lists.empty()) {
      if (const Tab* t = active(); t && !t->is_virtual() && !t->doc->path().empty() &&
          ws_filename(t->doc->path()) == "CMakeLists.txt")
        lists = ws_abs(t->doc->path());
    }
    if (lists.empty()) lists = find_remote_lists();
    if (lists.empty()) {
      panel_.set_visible(true);
      panel_.set_title("构建");
      panel_.clear();
      panel_.append("远端工作区没有找到 CMakeLists.txt\n");
      notify("远端工作区没有找到 CMakeLists.txt");
      layout_views();
      return;
    }
    lists = canonical_cmake_lists(lists);
    const std::string src = ws_parent(lists);
    std::string bdir = active_build_dir_;
    if (bdir.empty() || bdir[0] != '/') bdir = ws_join(src, "build");
    bdir = ws_abs(bdir);
    const bool ninja = tool_checker && tool_checker("ninja");
    auto q = [](const std::string& s) { return core::shell::target_quote(true, s); };
    auto trim_s = [](std::string v) {
      const size_t a = v.find_first_not_of(" \t\r\n");
      if (a == std::string::npos) return std::string();
      const size_t b = v.find_last_not_of(" \t\r\n");
      return v.substr(a, b - a + 1);
    };
    auto norm_dir = [&](std::string v) {
      v = trim_s(v);
      std::replace(v.begin(), v.end(), '\\', '/');
      while (v.size() > 1 && v.back() == '/') v.pop_back();
      return v;
    };
    const std::string cache_path = ws_join(bdir, "CMakeCache.txt");
    bool configured = vfs_ref().stat(cache_path).is_regular;
    std::string cache_text;
    if (configured && !vfs_ref().read_file(cache_path, cache_text)) configured = false;
    auto cache_val = [&](const std::string& key) -> std::string {
      std::istringstream iss(cache_text);
      std::string line;
      while (std::getline(iss, line)) {
        if (line.rfind(key, 0) != 0) continue;
        const size_t eq = line.find('=');
        if (eq != std::string::npos) return trim_s(line.substr(eq + 1));
      }
      return {};
    };
    const std::string cached_home = cache_val("CMAKE_HOME_DIRECTORY:");
    const std::string cached_dir = cache_val("CMAKE_CACHEFILE_DIR:");
    const bool stale_cache =
        (!cached_home.empty() && norm_dir(cached_home) != norm_dir(src)) ||
        (!cached_dir.empty() && norm_dir(cached_dir) != norm_dir(bdir));
    bool cmake_changed = false;
    if (configured && !stale_cache) {
      const int64_t cache_mtime = vfs_ref().stat(cache_path).mtime_ns;
      std::vector<std::string> level{src};
      for (int depth = 0; depth < 8 && !level.empty() && !cmake_changed; ++depth) {
        std::vector<std::string> next;
        for (const std::string& dir : level) {
          for (const core::DirEntry& e : vfs_ref().list_dir(dir)) {
            if (e.name.empty() || e.name[0] == '.') continue;
            if (e.dir) {
              if (e.name == "CMakeFiles" || e.name == "build" || e.name == "build_tests" ||
                  e.name == "build-release" || e.name.rfind("build-", 0) == 0 ||
                  e.name.rfind("build_", 0) == 0 || e.name.rfind("cmake-build", 0) == 0)
                continue;
              const std::string sub = ws_join(dir, e.name);
              if (norm_dir(sub) != norm_dir(bdir)) next.push_back(sub);
            } else if (e.name == "CMakeLists.txt" ||
                       (e.name.size() > 6 && e.name.compare(e.name.size() - 6, 6, ".cmake") == 0)) {
              const core::FileStat st = vfs_ref().stat(ws_join(dir, e.name));
              if (st.is_regular && st.mtime_ns > cache_mtime) {
                cmake_changed = true;
                break;
              }
            }
          }
          if (cmake_changed) break;
        }
        level = std::move(next);
      }
    }
    const bool reconfigure = stale_cache || !configured || cmake_changed;
    auto build_cmd = [&]() {
      std::string out = "cmake --build " + q(bdir);
      if (clean) out += " --clean-first";
      out += " --parallel";
      return out;
    };
    std::string cmd;
    if (!reconfigure) {
      cmd = build_cmd();
    } else {
      if (stale_cache) {
        cmd += "cmake -E rm -f " + q(cache_path) + " && cmake -E rm -rf " + q(ws_join(bdir, "CMakeFiles")) +
               " && ";
      }
      cmd += "cmake -S " + q(src) + " -B " + q(bdir);
      if ((!configured || stale_cache) && ninja) cmd += " -G Ninja";
      if (!configured || stale_cache) cmd += " -DCMAKE_BUILD_TYPE=Debug";
      cmd += " -DCMAKE_EXPORT_COMPILE_COMMANDS=ON";
      if (configured && !stale_cache && cmake_changed) {
        for (const std::string& name : core::discover_cmake_option_names(vfs_ref(), lists))
          cmd += " -U " + q(name);
      }
      cmd += " && " + build_cmd();
    }
    active_cmake_lists_ = lists;
    active_build_dir_ = bdir;
    panel_.set_visible(true);
    panel_.clear();
    problems_.clear();
    problem_carry_.clear();
    last_exit_ = -1;
    panel_.set_title((clean ? "重新构建 · " : "构建 · ") + std::string("CMake"));
    panel_.append("$ " + cmd + "\n\n");
    layout_views();
    build_after_exit_ = true;
    try {
      proc_->start(cmd);
    } catch (const std::exception& e) {
      build_after_exit_ = false;
      panel_.append(std::string("启动构建失败: ") + e.what() + "\n");
    }
    return;
  }
  const bool ninja = tool_checker && tool_checker("ninja");
  std::string cmake_lists;
  std::string build_dir;
  std::string build_type;
  std::string build_target;
  const core::LaunchLoadResult doc = load_launch_config_ws(root);
  if (!active_cmake_lists_.empty()) {
    cmake_lists = active_cmake_lists_;
    build_dir = active_build_dir_;
    if (doc.ok) {
      const core::LaunchConfig* active_cfg = nullptr;
      if (!active_cpp_config_.empty()) {
        for (const core::LaunchConfig& cfg : doc.configs) {
          if (cfg.name == active_cpp_config_ && cfg.is_cpp() && !cfg.cmake_lists.empty()) {
            active_cfg = &cfg;
            break;
          }
        }
      }
      if (!active_cfg) {
        const std::string wanted = canonical_cmake_lists(active_cmake_lists_);
        for (const core::LaunchConfig& cfg : doc.configs) {
          if (!cfg.is_cpp() || cfg.cmake_lists.empty()) continue;
          const std::string lists = config_cmake_lists_path(root, cfg.cmake_lists, &vfs_ref());
          if (!lists.empty() && same_path(lists, wanted)) {
            active_cfg = &cfg;
            break;
          }
        }
      }
      if (active_cfg) {
        build_type = active_cfg->build_type;
        build_target = active_cfg->build_target;
        if (active_cpp_config_.empty()) active_cpp_config_ = active_cfg->name;
      }
    }
  } else if (doc.ok) {
      const core::LaunchConfig* chosen = nullptr;
      const std::string preferred[] = {debug_config_name_, active_cpp_config_};
      for (const std::string& name : preferred) {
        if (name.empty()) continue;
        for (const core::LaunchConfig& cfg : doc.configs) {
          if (cfg.name == name && cfg.is_cpp() && !cfg.cmake_lists.empty()) {
            chosen = &cfg;
            break;
          }
        }
        if (chosen) break;
      }
      if (!chosen) {
        for (const core::LaunchConfig& cfg : doc.configs) {
          if (cfg.is_cpp() && !cfg.cmake_lists.empty()) {
            chosen = &cfg;
            break;
          }
        }
      }
      if (chosen) {
        core::ResolvedLaunch resolved;
        core::LaunchResolveOptions opts;
        opts.workspace_root = root;
        opts.active_file = active_file_for_tools();
        opts.selected_name = chosen->name;
        opts.vfs = is_remote() ? &vfs_ref() : nullptr;
        std::string err;
        const bool resolved_ok = core::resolve_launch_config(doc, opts, resolved, &err);
        if (resolved_ok && !resolved.cmake_lists.empty()) {
          cmake_lists = resolved.cmake_lists;
          build_dir = resolved.build_directory;
          active_cmake_lists_ = cmake_lists;
          active_build_dir_ = build_dir;
          active_cpp_config_ = chosen->name;
          build_type = chosen->build_type;
          build_target = chosen->build_target;
          invalidate_cmake_bar();
        } else if (chosen->name.empty() && !chosen->cmake_lists.empty()) {
          // 未命名配置无法按 selected_name 精确匹配，直接解析它的构建字段。
          const std::string lists = config_cmake_lists_path(root, chosen->cmake_lists, &vfs_ref());
          if (!lists.empty()) {
            std::string build = resolve_config_path(root, chosen->build_directory, &vfs_ref());
            if (build.empty())
              build = ws_join(ws_parent(lists), "build");
            cmake_lists = lists;
            build_dir = ws_abs(build);
            active_cmake_lists_ = cmake_lists;
            active_build_dir_ = build_dir;
            active_cpp_config_ = chosen->name;
            build_type = chosen->build_type;
            build_target = chosen->build_target;
            invalidate_cmake_bar();
          }
        } else if (!err.empty()) {
          panel_.set_visible(true);
          panel_.clear();
          panel_.set_title("构建");
          problems_.clear();
          problem_carry_.clear();
          last_exit_ = -1;
          panel_.append("解析 C++ 调试配置失败：" + err + "\n");
          notify(err);
          layout_views();
          return;
        }
      }
  }
  core::ProjectBuild plan;
  if (!cmake_lists.empty()) {
    plan = core::plan_cmake_build(
        core::resolve_cmake_context(cmake_lists, build_dir, build_type, build_target), ninja,
        clean);
  } else {
    plan = clean ? core::plan_project_rebuild(root, ninja) : core::plan_project_build(root, ninja);
  }
  panel_.set_visible(true);
  panel_.clear();
  problems_.clear();
  problem_carry_.clear();
  last_exit_ = -1;
  layout_views();
  if (!plan.error.empty()) {
    panel_.set_title("构建");
    panel_.append(plan.error + "\n");
    notify(plan.error);
    return;
  }
  panel_.set_title((clean ? "重新构建 · " : "构建 · ") + plan.name);
  panel_.append("$ " + plan.command + "\n\n");
  build_after_exit_ = true;
  try {
    proc_->start(plan.command);
  } catch (const std::exception& e) {
    build_after_exit_ = false;
    panel_.append(std::string("启动构建失败: ") + e.what() + "\n");
  }
}


void Workspace::run_task() {
  const std::string root = root_dir_.empty() ? ws_abs(".") : root_dir_;
  const std::string file = ws_join(root, ".vscode/tasks.json");
  std::string text;
  if (!ws_read_file(file, text)) {
    panel_.set_visible(true);
    panel_.clear();
    panel_.set_title("任务");
    panel_.append("没有 .vscode/tasks.json，写一个就能在这里跑\n");
    layout_views();
    return;
  }
  std::string err;
  const core::Json json = core::Json::parse(text, &err);
  const core::Json* list = json.find("tasks");
  if (!list || !list->array_items()) {
    panel_.set_visible(true);
    panel_.clear();
    panel_.set_title("任务");
    panel_.append("tasks.json 里没有 tasks 数组" + (err.empty() ? "" : "：" + err) + "\n");
    layout_views();
    return;
  }
  const std::string file_path = active() ? ws_abs(active()->doc->path()) : std::string();
  std::vector<Picker::Item> items;
  for (const core::Json& task : *list->array_items()) {
    const core::Json* label = task.find("label");
    const std::string cmd = make_task_command(task, root, file_path, vfs_ref());
    const bool composite = label && label->is_string() && task.find("dependsOn");
    if (cmd.empty() && !composite) continue;
    const std::string name = label && label->is_string() ? label->str() : cmd;
    items.push_back({name, composite && cmd.empty() ? "组合任务" : cmd,
                     [this, name] { start_task_chain(name); }});
  }
  if (items.empty()) {
    panel_.set_visible(true);
    panel_.append("tasks.json 里没有带 command 的任务\n");
    layout_views();
    return;
  }
  picker_.open("运行任务", items);
}


bool Workspace::start_prelaunch_task(const std::string& name) {
  return start_task_chain(name);
}


bool Workspace::start_next_task() {
  if (!proc_ || task_chain_index_ >= task_chain_.size()) return false;
  const auto& [name, cmd] = task_chain_[task_chain_index_];
  panel_.append("[" + std::to_string(task_chain_index_ + 1) + "/" +
                std::to_string(task_chain_.size()) + "] " + name + "\n$ " + cmd + "\n\n");
  last_exit_ = -1;
  try {
    proc_->start(cmd);
  } catch (const std::exception& e) {
    panel_.append(std::string("启动任务失败: ") + e.what() + "\n");
    task_chain_.clear();
    task_chain_index_ = 0;
    debug_after_build_ = false;
    debug_skip_prelaunch_ = false;
    layout_views();
    return false;
  }
  layout_views();
  return true;
}


bool Workspace::start_task_chain(const std::string& name) {
  return start_task_chain_impl(name, {});
}

bool Workspace::start_task_chain_impl(const std::string& name,
                                     std::map<std::string, std::string> values) {
  panel_.set_visible(true);
  panel_.clear();
  panel_.set_title("任务 · " + name);
  if (process_running()) {
    panel_.append("已有命令仍在运行，请先停止后再启动任务 " + name + "\n");
    layout_views();
    return false;
  }
  if (!proc_) {
    panel_.append("当前平台没有接进程宿主\n");
    layout_views();
    return false;
  }
  const std::string root = root_dir_.empty() ? ws_abs(".") : root_dir_;
  std::string text;
  if (!ws_read_file(ws_join(root, ".vscode/tasks.json"), text)) {
    panel_.append("找不到 .vscode/tasks.json，无法执行任务：" + name + "\n");
    layout_views();
    return false;
  }
  std::string err;
  const core::Json json = core::Json::parse(text, &err);
  const core::Json* tasks = json.find("tasks");
  if (!err.empty() || !tasks || !tasks->array_items()) {
    panel_.append("tasks.json 解析失败" + (err.empty() ? "：缺少 tasks 数组" : "：" + err) + "\n");
    layout_views();
    return false;
  }
  std::map<std::string, const core::Json*> by_name;
  for (const core::Json& task : *tasks->array_items()) {
    const core::Json* label = task.find("label");
    if (label && label->is_string()) by_name.emplace(label->str(), &task);
  }
  // tasks.json inputs：收集本次任务图用到的 ${input:...}，缺值就弹输入框/picker。
  std::map<std::string, const core::Json*> input_defs;
  if (const core::Json* inputs = json.find("inputs"); inputs && inputs->array_items()) {
    for (const core::Json& item : *inputs->array_items()) {
      if (const core::Json* id = item.find("id"); id && id->is_string())
        input_defs[id->str()] = &item;
    }
  }
  std::vector<std::string> needed_inputs;
  {
    std::map<std::string, bool> seen;
    std::function<void(const std::string&)> collect = [&](const std::string& label) {
      if (seen[label]) return;
      seen[label] = true;
      const auto found = by_name.find(label);
      if (found == by_name.end()) return;
      const core::Json& task = *found->second;
      std::function<void(const core::Json&)> scan = [&](const core::Json& node) {
        if (node.is_string()) {
          const std::string& text = node.str();
          size_t at = text.find("${input:");
          while (at != std::string::npos) {
            const size_t end = text.find('}', at);
            if (end == std::string::npos) break;
            needed_inputs.push_back(text.substr(at + 8, end - at - 8));
            at = text.find("${input:", end);
          }
        } else if (node.object_items()) {
          for (const auto& item : *node.object_items()) scan(item.second);
        } else if (node.array_items()) {
          for (const core::Json& item : *node.array_items()) scan(item);
        }
      };
      for (const char* field : {"command", "args", "options"}) {
        if (const core::Json* node = task.find(field)) scan(*node);
      }
      if (const core::Json* deps = task.find("dependsOn")) {
        if (deps->is_string()) {
          collect(deps->str());
        } else if (deps->array_items()) {
          for (const core::Json& dep : *deps->array_items())
            if (dep.is_string()) collect(dep.str());
        }
      }
    };
    collect(name);
    std::sort(needed_inputs.begin(), needed_inputs.end());
    needed_inputs.erase(std::unique(needed_inputs.begin(), needed_inputs.end()),
                        needed_inputs.end());
  }
  for (const std::string& id : needed_inputs) {
    if (values.count(id)) continue;
    const auto def = input_defs.find(id);
    if (def == input_defs.end()) {
      panel_.append("tasks.json 缺少 input 定义：" + id + "\n");
      layout_views();
      return false;
    }
    const core::Json& item = *def->second;
    std::string title = id;
    if (const core::Json* desc = item.find("description"); desc && desc->is_string())
      title = desc->str();
    const core::Json* type = item.find("type");
    const std::string kind = type && type->is_string() ? type->str() : "promptString";
    if (kind == "pickString") {
      std::vector<Picker::Item> options;
      if (const core::Json* raw = item.find("options"); raw && raw->array_items()) {
        for (const core::Json& option : *raw->array_items()) {
          if (!option.is_string()) continue;
          const std::string value = option.str();
          options.push_back({value, "", [this, name, values, id, value] {
                               auto next = values;
                               next[id] = value;
                               start_task_chain_impl(name, std::move(next));
                             }});
        }
      }
      if (options.empty()) {
        panel_.append("input 没有可选项：" + id + "\n");
        layout_views();
        return false;
      }
      picker_.open(title, options);
      return true;
    }
    std::string fallback;
    if (const core::Json* dv = item.find("default"); dv && dv->is_string()) fallback = dv->str();
    prompt_.open(title, fallback, [this, name, values, id](const std::string& text) {
      auto next = values;
      next[id] = text;
      start_task_chain_impl(name, std::move(next));
    });
    return true;
  }
  const std::string file_path = active() ? ws_abs(active()->doc->path()) : std::string();
  std::vector<std::pair<std::string, std::string>> plan;
  std::string plan_error;
  // 把任务及其依赖按顺序展开到 out；共享依赖只出现一次（state 按调用方共享）。
  std::function<bool(const std::string&, std::vector<std::pair<std::string, std::string>>&,
                     std::map<std::string, int>&, bool)>
      build_plan = [&](const std::string& label,
                       std::vector<std::pair<std::string, std::string>>& out,
                       std::map<std::string, int>& state, bool is_root) {
        if (state[label] == 2) return true;
        if (state[label] == 1) {
          plan_error = "任务存在循环依赖：" + label;
          return false;
        }
        const auto found = by_name.find(label);
        if (found == by_name.end()) {
          plan_error = "tasks.json 中找不到依赖任务：" + label;
          return false;
        }
        state[label] = 1;
        const core::Json& task = *found->second;
        const core::Json* deps = task.find("dependsOn");
        const core::Json* order = task.find("dependsOrder");
        if (!is_root && order && order->is_string() && order->str() == "parallel" && deps &&
            deps->array_items() && deps->array_items()->size() > 1) {
          plan_error = "并行依赖里不能再嵌套 parallel：" + label;
          return false;
        }
        auto visit_dep = [&](const std::string& dep) {
          if (dep.empty()) {
            plan_error = "任务 " + label + " 包含空依赖名称";
            return false;
          }
          return build_plan(dep, out, state, false);
        };
        if (deps && deps->is_string()) {
          if (!visit_dep(deps->str())) return false;
        } else if (deps && deps->array_items()) {
          for (const core::Json& dep : *deps->array_items()) {
            if (!dep.is_string() || !visit_dep(dep.str())) {
              if (plan_error.empty()) plan_error = "任务 " + label + " 的 dependsOn 必须是字符串数组";
              return false;
            }
          }
        } else if (deps) {
          plan_error = "任务 " + label + " 的 dependsOn 必须是字符串或字符串数组";
          return false;
        }
        state[label] = 2;
        const std::string cmd = make_task_command(task, root, file_path, vfs_ref(), &values);
        if (!cmd.empty()) out.emplace_back(label, cmd);
        return true;
      };

  const auto root_it = by_name.find(name);
  const bool root_parallel = [&] {
    if (root_it == by_name.end()) return false;
    const core::Json* deps = root_it->second->find("dependsOn");
    const core::Json* order = root_it->second->find("dependsOrder");
    return order && order->is_string() && order->str() == "parallel" && deps &&
           deps->array_items() && deps->array_items()->size() > 1;
  }();

  if (root_parallel && process_host_factory) {
    auto group = std::make_unique<ParallelGroup>();
    std::map<std::string, bool> used;
    const core::Json* deps = root_it->second->find("dependsOn");
    for (const core::Json& dep : *deps->array_items()) {
      if (!dep.is_string()) {
        plan_error = "任务 " + name + " 的 dependsOn 必须是字符串数组";
        break;
      }
      std::vector<std::pair<std::string, std::string>> chain;
      std::map<std::string, int> dep_state;
      if (!build_plan(dep.str(), chain, dep_state, false)) break;
      bool duplicate = false;
      for (const auto& step : chain) {
        if (used[step.first]) duplicate = true;
        used[step.first] = true;
      }
      if (duplicate) {
        plan_error = "parallel 依赖共享子任务，请改用 dependsOrder: sequence";
        break;
      }
      ParallelUnit unit;
      unit.name = dep.str();
      unit.chain = std::move(chain);
      group->units.push_back(std::move(unit));
    }
    if (plan_error.empty()) {
      group->followup_name = name;
      group->followup_cmd = make_task_command(*root_it->second, root, file_path, vfs_ref(), &values);
      bool any = !group->followup_cmd.empty();
      for (const auto& unit : group->units) any = any || !unit.chain.empty();
      if (!any) {
        plan_error = "任务及其依赖都没有有效的 command：" + name;
      } else {
        parallel_ = std::move(group);
        panel_.append("并行执行 " + std::to_string(parallel_->units.size()) + " 个依赖\n");
        bool started = true;
        for (auto& unit : parallel_->units) {
          if (unit.chain.empty()) {
            unit.done = true;
            continue;
          }
          unit.host = process_host_factory();
          if (!unit.host) {
            plan_error = "无法创建并行任务进程宿主";
            started = false;
            break;
          }
          if (!start_parallel_unit(unit)) {
            started = false;
            break;
          }
        }
        if (started) {
          layout_views();
          return true;
        }
        cancel_parallel();
      }
    }
    if (!plan_error.empty()) {
      panel_.append(plan_error + "\n");
      layout_views();
      return false;
    }
  }

  bool seq_fallback = false;
  if (root_parallel) {
    // 没有并行宿主：保持旧行为（依赖按顺序跑），但要明确提示，不能静默改语义。
    seq_fallback = true;
    const core::Json* deps = root_it->second->find("dependsOn");
    std::map<std::string, int> seq_state;
    for (const core::Json& dep : *deps->array_items()) {
      if (!dep.is_string()) {
        plan_error = "任务 " + name + " 的 dependsOn 必须是字符串数组";
        break;
      }
      if (!build_plan(dep.str(), plan, seq_state, false)) break;
    }
    if (plan_error.empty()) {
      const std::string followup =
          make_task_command(*root_it->second, root, file_path, vfs_ref(), &values);
      if (!followup.empty()) plan.emplace_back(name, followup);
    }
  } else {
    std::map<std::string, int> root_state;
    if (!build_plan(name, plan, root_state, true)) plan.clear();
  }

  if (!plan_error.empty()) {
    panel_.append(plan_error + "\n");
    layout_views();
    return false;
  }
  if (plan.empty()) {
    panel_.append("任务及其依赖都没有有效的 command：" + name + "\n");
    layout_views();
    return false;
  }
  task_chain_ = std::move(plan);
  task_chain_index_ = 0;
  const bool started = start_next_task();
  if (seq_fallback && started)
    panel_.append("没有并行进程宿主，parallel 依赖改为顺序执行\n");
  return started;
}


void Workspace::evaluate_expression() {
  if (!dap_ || !debug_active_) {
    debug_out_.append("当前没有调试会话\n");
    show_debug_output();
    return;
  }
  debug_out_.set_title("调试控制台");
  prompt_.open("调试控制台：在当前选中帧求值", "", [this](const std::string& expr) {
    if (expr.empty() || !dap_) return;
    ++manual_evals_;
    // 求值表达式语义（不是 gdb 命令）：用 watch 上下文，x + y / add(3,4) 都能直接求值。
    dap_->evaluate(expr, "watch");
  });
}


void Workspace::open_debug_console() {
  show_debug_output();
  set_focus(FocusArea::DebugConsole);
  lsp_dirty_ = true;
  layout_views();
}

void Workspace::submit_debug_command() {
  std::string cmd = debug_input_;
  const size_t first = cmd.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) {
    debug_input_.clear();
    return;
  }
  cmd = cmd.substr(first, cmd.find_last_not_of(" \t\r\n") - first + 1);
  if (debug_input_history_.empty() || debug_input_history_.back() != cmd)
    debug_input_history_.push_back(cmd);
  debug_input_hist_ = -1;
  debug_input_.clear();
  show_debug_output();
  debug_out_.append("> " + cmd + "\n");
  if (!dap_ || !debug_active_ || !dap_->running()) {
    debug_out_.append("当前没有调试会话\n");
    lsp_dirty_ = true;
    return;
  }
  ++manual_evals_;
  dap_->evaluate(cmd, "repl");
  lsp_dirty_ = true;
}


void Workspace::toggle_ports() {
  const bool on = !ports_view_.visible();
  ports_view_.set_visible(on);
  if (on) {
    for (auto& tm : terms_) tm->set_visible(false);
    if (term_focused()) set_focus(FocusArea::Editor);
    panel_.set_visible(false);
    debug_out_.set_visible(false);
    problems_view_.set_visible(false);
    refresh_ports();
  }
  layout_views();
}


void Workspace::refresh_ports() {
  if (!port_lister_) {
    ports_view_.set_rows({});
    return;
  }
  if (!is_remote()) {
    ports_view_.set_rows(port_lister_());
    return;
  }
  if (ports_running_) return;
  if (ports_thread_.joinable()) ports_thread_.join();
  ports_running_ = true;
  auto lister = port_lister_;
  ports_thread_ = std::thread([this, lister] {
    std::vector<core::PortInfo> rows = lister ? lister() : std::vector<core::PortInfo>{};
    {
      std::lock_guard<std::mutex> lk(ports_mu_);
      ports_pending_rows_ = std::move(rows);
    }
    ports_ready_ = true;
    ports_running_ = false;
  });
}


bool Workspace::ports_tick() {
  bool updated = false;
  if (ports_ready_.exchange(false)) {
    std::vector<core::PortInfo> rows;
    {
      std::lock_guard<std::mutex> lk(ports_mu_);
      rows = std::move(ports_pending_rows_);
    }
    ports_view_.set_rows(std::move(rows));
    updated = true;
  }
  if (!ports_view_.visible()) return updated;
  const auto now = std::chrono::steady_clock::now();
  if (ports_stamp_.time_since_epoch().count() != 0 &&
      now - ports_stamp_ < std::chrono::milliseconds(1500)) {
    return updated;
  }
  ports_stamp_ = now;
  refresh_ports();
  return updated || !is_remote();
}


void Workspace::toggle_debug_panel() {
  if (sidebar_open_ && side_tab_ == SideTab::Debug) {
    sidebar_open_ = false;
  } else {
    sidebar_open_ = true;
    side_tab_ = SideTab::Debug;
  }
  layout_views();
}

}  // namespace ui
