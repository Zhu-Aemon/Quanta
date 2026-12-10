#include "ui/workspace.h"

#include "ui/file_icons.h"
#include "ui/themes/themes.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <set>
#include <unordered_set>
#include <utility>

#include "core/build.h"
#include "core/file.h"
#include "core/header_switch.h"
#include "core/languages/builtin.h"
#include "core/languages/language.h"
#include "core/paths.h"
#include "core/ports.h"
#include "core/search.h"
#include "core/shell.h"
#include "core/time.h"
#include "core/version.h"
#include "ui/offset_painter.h"

#include <cairo.h>
#include <jpeglib.h>
#include <webp/decode.h>

namespace ui {

namespace {

using core::shell::env_prefix;
using core::shell::quote;
using core::from_path;
using core::io_path;
using core::to_path;

constexpr double kActivityW = 48;
constexpr double kTabPad = 12;
constexpr double kTabMin = 110;
constexpr double kTabMax = 240;
constexpr int kFoldLineLimit = 20000;  // 再大就为了滚动帧率先不画折叠

double baseline_in(double top, double h, double lh, double asc) { return top + (h - lh) / 2 + asc; }

std::string compiler_temp_env(const std::filesystem::path& directory) {
  const std::string value = directory.string();
  return env_prefix("TMPDIR", value) + env_prefix("TEMP", value) + env_prefix("TMP", value);
}

bool path_inside(const std::string& path, const std::string& root) {
  std::error_code ec;
  const std::filesystem::path full = std::filesystem::absolute(to_path(path), ec).lexically_normal();
  if (ec) return false;
  const std::filesystem::path base = std::filesystem::absolute(to_path(root), ec).lexically_normal();
  if (ec) return false;
  const std::filesystem::path relative = full.lexically_relative(base);
  return !relative.empty() && !relative.is_absolute() && *relative.begin() != "..";
}

std::string make_task_command(const core::Json& task, const std::string& root,
                              const std::string& file_path,
                              const std::map<std::string, std::string>* inputs = nullptr) {
  const core::Json* command = task.find("command");
  if (!command || !command->is_string()) return {};
  const std::string folder = std::filesystem::absolute(root).string();
  const std::string folder_name = std::filesystem::path(folder).filename().string();
  const std::string file_dir = std::filesystem::path(file_path).parent_path().string();
  const std::string file_base = std::filesystem::path(file_path).filename().string();
  const std::string file_stem = std::filesystem::path(file_path).stem().string();
  const std::string file_ext = std::filesystem::path(file_path).extension().string();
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
      if (arg.is_string()) cmd += " " + quote(expand(arg.str()));
  }
  std::string task_cwd = folder;  // VS Code 未指定 cwd 时默认在工作区根执行。
  std::string task_env;
  if (const core::Json* options = task.find("options")) {
    if (const core::Json* cwd = options->find("cwd"); cwd && cwd->is_string()) {
      task_cwd = expand(cwd->str());
      if (!task_cwd.empty() && !to_path(task_cwd).is_absolute())
        task_cwd = from_path(to_path(folder) / to_path(task_cwd));
    }
    // envFile 里的变量先垫底，options.env 再覆盖（和 VS Code 一致）。
    if (const core::Json* env_file = options->find("envFile");
        env_file && env_file->is_string()) {
      std::string path = expand(env_file->str());
      if (!to_path(path).is_absolute())
        path = from_path(to_path(folder) / to_path(path));
      std::ifstream file(io_path(path));
      std::string line;
      while (std::getline(file, line)) {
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
        task_env += env_prefix(name, value);
      }
    }
    if (const core::Json* env = options->find("env"); env && env->object_items()) {
      for (const auto& [name, value] : *env->object_items())
        if (value.is_string()) task_env += env_prefix(name, expand(value.str()));
    }
  }
  return core::shell::in_dir(task_cwd, task_env + cmd);
}

std::string python_launcher(const std::string& root) {
  const std::string folder = from_path(
      std::filesystem::absolute(to_path(root.empty() ? "." : root)).lexically_normal());
  std::ifstream in(io_path(folder + "/.vscode/settings.json"));
  if (in) {
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::string err;
    const core::Json settings = core::Json::parse(text, &err);
    const core::Json* configured = settings.find("python.defaultInterpreterPath");
    if (err.empty() && configured && configured->is_string() && !configured->str().empty()) {
      std::string value = configured->str();
      for (size_t at = value.find("${workspaceFolder}"); at != std::string::npos;
           at = value.find("${workspaceFolder}"))
        value.replace(at, std::string("${workspaceFolder}").size(), folder);
      if (!to_path(value).has_parent_path()) return value;  // 允许直接写 PATH 中的解释器名。
      if (!to_path(value).is_absolute()) value = from_path(to_path(folder) / to_path(value));
      return quote(value);
    }
  }
#ifdef _WIN32
  const std::vector<std::filesystem::path> candidates = {
      to_path(folder) / ".venv" / "Scripts" / "python.exe",
      to_path(folder) / ".venv" / "bin" / "python.exe",  // MSYS/MinGW 也使用 POSIX 布局。
      to_path(folder) / ".venv" / "bin" / "python"};
#else
  const std::vector<std::filesystem::path> candidates = {
      to_path(folder) / ".venv" / "bin" / "python",
      to_path(folder) / ".venv" / "bin" / "python3"};
#endif
  for (const auto& candidate : candidates) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(candidate, ec) && !ec) return quote(from_path(candidate));
  }
  return std::string(core::shell::kPython);
}

/// Python 连管道时按系统代码页输出（中文 Windows 上是 GBK），而输出面板和 REPL
/// 全程按 UTF-8 处理；显式要求解释器输出 UTF-8，否则 print 中文全是乱码。
std::string python_utf8_env() { return core::shell::env_prefix("PYTHONIOENCODING", "utf-8"); }

/// 外部格式化器失败通常是没有安装；指出具体工具比只报路径更可操作。
std::string format_failure(const std::string& path) {
  const char* tool = "当前类型对应的格式化器";
  if (core::lang_of(path) == core::Lang::Cpp) tool = "clang-format";
  if (core::lang_of(path) == core::Lang::Python) tool = "black";
  return "格式化失败：" + path + "；请检查 " + tool + " 是否安装并可用";
}

/// Ctrl+/ 用哪种行注释；HTML/Markdown 没有行注释语法，返回空表示不支持。
const char* line_comment_prefix(const std::string& path) {
  switch (core::lang_of(path)) {
    case core::Lang::Python:
    case core::Lang::Shell:
    case core::Lang::CMake:
      return "#";
    case core::Lang::Cpp:
    case core::Lang::Js:
    case core::Lang::Json:
    case core::Lang::Css:
      return "//";
    default:
      return nullptr;
  }
}

/// 块注释的定界符；不支持块注释的语言返回 false。
bool block_comment_pair(const std::string& path, std::string& open, std::string& close) {
  switch (core::lang_of(path)) {
    case core::Lang::Cpp:
    case core::Lang::Js:
    case core::Lang::Css:
      open = "/*";
      close = "*/";
      return true;
    case core::Lang::Html:
    case core::Lang::Markdown:
      open = "<!--";
      close = "-->";
      return true;
    default:
      return false;
  }
}

bool inside(const Rect& r, double x, double y) {
  return x >= r.x && x <= r.right() && y >= r.y && y <= r.bottom();
}

}  // namespace

namespace {

std::string shell_quote(const std::string& s) { return std::string(core::shell::quote(s)); }

/// 建目录用 C++ 做，别让命令串里的 mkdir 去碰平台差异（cmd.exe 的 mkdir 不能递归）。
void ensure_dir(const std::filesystem::path& dir) {
  std::error_code ec;
  // 长路径必须走 io_path，否则 .quanta 输出目录建不出来。
  std::filesystem::create_directories(core::io_path(core::from_path(dir)), ec);
}

double now_ms() {
  using namespace std::chrono;
  return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

/// 服务器回的路径是绝对路径，标签里存的是用户输入的相对路径，比较前统一。
std::string absolute_path(const std::string& p) {
  std::error_code ec;
  const std::string full = core::from_path(
      std::filesystem::absolute(to_path(p), ec).lexically_normal());
  return ec ? p : full;
}

/// 路径里是否有非 ASCII 字节：gdb 的 DAP 只认系统代码页路径，需要单独提示。
bool has_non_ascii(const std::string& text) {
  return std::any_of(text.begin(), text.end(),
                     [](unsigned char c) { return static_cast<unsigned char>(c) >= 0x80; });
}

std::string slash_path(std::string path) {
  std::replace(path.begin(), path.end(), '\\', '/');
  return path;
}

/// 大小写不敏感的路径前缀判断（Windows 盘符/目录大小写不固定），边界必须是分隔符。
bool path_prefix_ci(const std::string& path, const std::string& root) {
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

bool same_path(const std::string& a, const std::string& b) {
  std::string full_a = absolute_path(a);
  std::string full_b = absolute_path(b);
#ifdef _WIN32
  // Windows 路径通常不区分 ASCII 大小写；不存在的文件也不能依赖 equivalent()。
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

bool path_within(const std::filesystem::path& target, const std::filesystem::path& source) {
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

  // MinGW 对某些 junction 的 canonical 仍保留别名；用文件身份检查真实子目录兜底。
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

void erase_same_path(std::vector<std::string>& paths, const std::string& path) {
  paths.erase(std::remove_if(paths.begin(), paths.end(),
                             [&](const std::string& item) { return same_path(item, path); }),
              paths.end());
}

/// 反向：行内字节偏移 → UTF-16 码元列。
int byte_to_utf16(const std::string& line, size_t bytes) {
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

/// LSP 的 character 是 UTF-16 码元列，这里换成行内字节偏移。
size_t utf16_to_byte(const std::string& line, int character) {
  return core::lsp_utf16_to_byte(line, character);
}

}  // namespace

Workspace::Workspace(const Theme& theme) : theme_(&theme) {
  load_global_state();  // 跨工作区记忆：上次的目录、最近工作区、最近文件
  terms_.push_back(std::make_unique<Terminal>());
  term_pending_.assign(1, 0);
  term_kill_.assign(1, 0);
  term_ids_.push_back(term_next_id_++);
  build_menus();
  init_commands();
  // 资源管理器顶部按钮与时间线点击回调必须随工作区一起生效，不能只在单文件 ensure_root 里装。
  sidebar_.set_actions(
      [this] { prompt_new(root_dir_.empty() ? "." : root_dir_, false); },
      [this] { prompt_new(root_dir_.empty() ? "." : root_dir_, true); },
      [this] {
        sidebar_.reload();
        scm_refresh();
      },
      [this] { sidebar_.collapse_all(); });
  sidebar_.set_timeline_handler([this](const std::string& key) {
    if (key.rfind("git:", 0) == 0) {
      const std::string rest = key.substr(4);
      const size_t p1 = rest.find('|');
      if (p1 == std::string::npos) return;
      const size_t p2 = rest.find('|', p1 + 1);
      if (p2 == std::string::npos) return;
      show_commit_diff(rest.substr(0, p1), rest.substr(p1 + 1, p2 - p1 - 1), rest.substr(p2 + 1));
      return;
    }
    open_path(key);
  });
  // 自定义键位读不到就当没配置，内置快捷键照常
  {
    std::ifstream in(io_path(keybindings_path()));
    if (in) {
      const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      std::string err;
      if (!keymap_.load_text(text, &err))
        std::fprintf(stderr, "keybindings.json: %s\n", err.c_str());
    }
  }
}

void Workspace::init_commands() {
  commands_ = {
      {"run.buildProject", [this] { build_project(); }},
      {"run.rebuildProject", [this] { rebuild_project(); }},
      {"debug.selectConfiguration", [this] { choose_debug_configuration(); }},
      {"debug.attachPython", [this] {
         prompt_.open("附加到 Python（host:port）", "127.0.0.1:5678", [this](const std::string& text) {
           if (!text.empty()) debug_attach_python(text);
         });
       }},
      {"file.new", [this] { new_blank(); }},
      {"file.save", [this] { save_active(); }},
      {"file.saveAll", [this] { save_all(); }},
      {"file.close", [this] { close_active(); }},
      {"edit.find", [this] { show_find(false); }},
      {"edit.replace", [this] { show_find(true); }},
      {"edit.preserveCase", [this] { toggle_preserve_case(); }},
      {"edit.format", [this] { format_document(); }},
      {"edit.toggleComment", [this] { toggle_comment(); }},
      {"go.definition", [this] { goto_definition(); }},
      {"go.declaration", [this] { goto_declaration(); }},
      {"go.typeDefinition", [this] { goto_type_definition(); }},
      {"go.implementation", [this] { goto_implementation(); }},
      {"go.headerSource", [this] { switch_header_source(); }},
      {"go.references", [this] { find_references(); }},
      {"go.callHierarchy", [this] { show_call_hierarchy(); }},
      {"go.typeHierarchy", [this] { show_type_hierarchy(); }},
      {"go.fileSymbols", [this] { show_symbols(); }},
      {"go.workspaceSymbols", [this] { workspace_symbols(); }},
      {"view.commandPalette", [this] { show_commands(); }},
      {"view.theme", [this] { pick_theme(); }},
      {"view.sidebar", [this] { toggle_sidebar(); }},
      {"view.panel", [this] { toggle_panel(); }},
      {"view.zoomIn", [this] { zoom(1); }},
      {"view.zoomOut", [this] { zoom(-1); }},
      {"view.zoomReset", [this] { zoom(0); }},
      {"view.minimap", [this] { toggle_minimap(); }},
      {"view.wordWrap", [this] {
         if (diff_.visible()) {
           diff_.set_word_wrap(!diff_.word_wrap());
         } else if (Tab* t = active()) {
           const bool next = !t->view->word_wrap();
           t->view->set_word_wrap(next);
           if (split_on() && split_tab_ >= 0 && split_tab_ < static_cast<int>(tabs_.size())) {
             tabs_[static_cast<size_t>(split_tab_)].view->set_word_wrap(next);
           }
         }
       }},
      {"help.shortcuts", [this] { show_shortcuts(); }},
  };
}

bool Workspace::dispatch_keymap(const KeyEvent& ev) {
  const std::string* command = keymap_.lookup(ev);
  if (!command) return false;
  for (const auto& [id, run] : commands_)
    if (id == *command) {
      run();
      return true;
    }
  return false;
}

Workspace::~Workspace() {
  ++search_generation_;
  {
    std::lock_guard<std::mutex> lock(search_mu_);
    search_stop_ = true;
  }
  search_cv_.notify_one();
  if (search_thread_.joinable()) search_thread_.join();
  if (scm_thread_.joinable()) scm_thread_.join();
  if (git_diff_thread_.joinable()) git_diff_thread_.join();
}

void Workspace::build_menus() {
  Menu file{"文件", {}};
  file.entries.push_back({"新建", "Ctrl+N", [this] { new_blank(); }});
  file.entries.push_back({"打开…", "Ctrl+O", [this] { show_open_dialog(); }});
  file.entries.push_back({"打开最近的文件…", "Ctrl+R", [this] { show_recent(); }});
  file.entries.push_back({"打开最近的工作区…", "", [this] { show_recent_workspaces(); }});
  file.entries.push_back({"打开文件夹…", "Ctrl+K Ctrl+O", [this] { show_open_folder(); }});
  file.entries.push_back({"保存", "Ctrl+S", [this] { save_active(); }});
  file.entries.push_back({"全部保存", "Ctrl+K S", [this] { save_all(); }});
  file.entries.push_back({"另存为…", "Ctrl+Shift+S", [this] { show_save_dialog(); }});
  file.entries.push_back({"文件历史…", "Ctrl+Alt+H", [this] { show_file_history(); }});
  file.entries.push_back({"与磁盘比较", "Ctrl+K D", [this] { compare_with_saved(); }});
  file.entries.push_back({"添加文件夹到工作区…", "", [this] {
                            add_root_dialog_ = true;
                            if (pick_folder) {
                              const std::string chosen = pick_folder(root_dir_);
                              add_root_dialog_ = false;
                              if (!chosen.empty()) add_workspace_folder(chosen);
                              return;
                            }
                            std::filesystem::path start = std::filesystem::current_path();
                            if (!root_dir_.empty()) start = root_dir_;
                            dialog_mode_ = FileMode::Folder;
                            dialog_.open(FileMode::Folder, start, "");
                          }});
  file.entries.push_back({"", "", {}, true});
  file.entries.push_back({"关闭标签", "Ctrl+W", [this] { close_active(); }});
  file.entries.push_back({"关闭全部标签", "Ctrl+K W", [this] {
                            std::vector<int> all;
                            for (int i = 0; i < static_cast<int>(tabs_.size()); ++i) all.push_back(i);
                            close_tabs(std::move(all));
                          }});
  file.entries.push_back({"关闭已保存的标签", "Ctrl+K U", [this] {
                            std::vector<int> clean;
                            for (int i = 0; i < static_cast<int>(tabs_.size()); ++i)
                              if (!tabs_[static_cast<size_t>(i)].doc->dirty()) clean.push_back(i);
                            close_tabs(std::move(clean));
                          }});
  file.entries.push_back({"重新打开关闭的标签", "Ctrl+Shift+T", [this] { reopen_closed_tab(); }});
  file.entries.push_back({"退出", "Ctrl+Q", [this] { request_quit(); }});

  Menu edit{"编辑", {}};
  edit.entries.push_back({"查找…", "Ctrl+F", [this] { show_find(false); }});
  edit.entries.push_back({"替换…", "Ctrl+H", [this] { show_find(true); }});
  edit.entries.push_back({"在文件中替换…", "Ctrl+Shift+H", [this] { show_replace_in_files(); }});
  edit.entries.push_back({"全局替换保留大小写（开关）", "", [this] { toggle_preserve_case(); }});
  edit.entries.push_back({"撤销全局替换", "", [this] { undo_global_replace(); }});
  edit.entries.push_back({"转到行…", "Ctrl+G", [this] { show_goto_line(); }});
  edit.entries.push_back({"", "", {}, true});
  edit.entries.push_back({"撤销", "Ctrl+Z", [this] {
                            if (Tab* t = active()) t->view->undo();
                          }});
  edit.entries.push_back({"重做", "Ctrl+Shift+Z", [this] {
                            if (Tab* t = active()) t->view->redo();
                          }});
  edit.entries.push_back({"", "", {}, true});
  edit.entries.push_back({"重命名符号", "F2", [this] { rename_symbol(); }});
  edit.entries.push_back({"代码操作…", "Ctrl+.", [this] { show_code_actions(); }});
  edit.entries.push_back({"格式化选区", "Ctrl+K Ctrl+F", [this] { format_selection(); }});
  edit.entries.push_back({"转换为大写", "", [this] {
                            if (Tab* t = active()) {
                              t->view->transform_selection(true);
                              lsp_dirty_ = true;
                            }
                          }});
  edit.entries.push_back({"转换为小写", "", [this] {
                            if (Tab* t = active()) {
                              t->view->transform_selection(false);
                              lsp_dirty_ = true;
                            }
                          }});
  edit.entries.push_back({"补全提示", "Ctrl+Space", [this] { request_completion(true); }});
  edit.entries.push_back({"撤销光标位置", "Ctrl+U", [this] { cursor_undo(); }});
  edit.entries.push_back({"前进到下一个位置", "Ctrl+Alt+Shift+-", [this] { cursor_redo(); }});
  edit.entries.push_back({"", "", {}, true});
  edit.entries.push_back({"剪切", "Ctrl+X", [this] { copy_selection(true); }});
  edit.entries.push_back({"复制", "Ctrl+C", [this] { copy_selection(false); }});
  edit.entries.push_back({"粘贴", "Ctrl+V", [this] { paste_clipboard(); }});
  edit.entries.push_back({"", "", {}, true});
  edit.entries.push_back({"全选", "Ctrl+A", [this] {
                            if (Tab* t = active()) t->view->select_all();
                          }});
  edit.entries.push_back({"", "", {}, true});
  // 行操作：这些键早就在了，补进菜单和命令面板才找得到
  edit.entries.push_back({"删除行", "Ctrl+Shift+K", [this] {
                            if (Tab* t = active()) t->view->delete_lines();
                          }});
  edit.entries.push_back({"删除前一个词", "Ctrl+Backspace", [this] {
                            if (Tab* t = active()) t->view->delete_word_backward();
                          }});
  edit.entries.push_back({"删除后一个词", "Ctrl+Delete", [this] {
                            if (Tab* t = active()) t->view->delete_word_forward();
                          }});
  edit.entries.push_back({"上移行", "Alt+↑", [this] {
                            if (Tab* t = active()) t->view->move_lines(-1);
                          }});
  edit.entries.push_back({"下移行", "Alt+↓", [this] {
                            if (Tab* t = active()) t->view->move_lines(1);
                          }});
  edit.entries.push_back({"向上复制行", "Shift+Alt+↑", [this] {
                            if (Tab* t = active()) t->view->duplicate_lines(-1);
                          }});
  edit.entries.push_back({"向下复制行", "Shift+Alt+↓", [this] {
                            if (Tab* t = active()) t->view->duplicate_lines(1);
                          }});
  edit.entries.push_back({"增加缩进", "Ctrl+]", [this] {
                            if (Tab* t = active()) t->view->indent_lines(1);
                          }});
  edit.entries.push_back({"减少缩进", "Ctrl+[", [this] {
                            if (Tab* t = active()) t->view->indent_lines(-1);
                          }});
  edit.entries.push_back({"切换行注释", "Ctrl+/", [this] { toggle_comment(); }});
  edit.entries.push_back({"切换块注释", "Shift+Alt+A", [this] { toggle_block_comment(); }});
  edit.entries.push_back({"删除尾随空白", "Ctrl+K Ctrl+X", [this] {
                            if (Tab* t = active()) t->view->trim_trailing_whitespace();
                          }});
  edit.entries.push_back({"", "", {}, true});
  edit.entries.push_back({"排序行（升序）", "", [this] {
                            if (Tab* t = active()) t->view->sort_lines(true);
                          }});
  edit.entries.push_back({"排序行（降序）", "", [this] {
                            if (Tab* t = active()) t->view->sort_lines(false);
                          }});
  edit.entries.push_back({"转置字符", "", [this] {
                            if (Tab* t = active()) t->view->transpose_chars();
                          }});

  Menu select{"选择", {}};
  select.entries.push_back({"全选", "Ctrl+A", [this] {
                              if (Tab* t = active()) t->view->select_all();
                            }});
  select.entries.push_back({"扩展选区", "Shift+Alt+→", [this] {
                              if (Tab* t = active()) t->view->expand_selection(1);
                            }});
  select.entries.push_back({"缩小选区", "Shift+Alt+←", [this] {
                              if (Tab* t = active()) t->view->expand_selection(-1);
                            }});
  select.entries.push_back({"", "", {}, true});
  select.entries.push_back({"选择当前行", "Ctrl+L", [this] {
                              if (Tab* t = active()) t->view->select_current_line();
                            }});
  select.entries.push_back({"选择光标所在单词", "", [this] {
                              if (Tab* t = active()) t->view->select_word_at_cursor();
                            }});
  select.entries.push_back({"选择所有出现", "Ctrl+Shift+L", [this] {
                              if (Tab* t = active()) t->view->select_all_occurrences();
                            }});
  select.entries.push_back({"加入下一个出现", "Ctrl+D", [this] {
                              if (Tab* t = active()) t->view->select_next_occurrence();
                            }});
  select.entries.push_back({"", "", {}, true});
  select.entries.push_back({"添加上方光标", "Ctrl+Alt+↑", [this] {
                              if (Tab* t = active()) t->view->add_cursor(-1);
                            }});
  select.entries.push_back({"添加下方光标", "Ctrl+Alt+↓", [this] {
                              if (Tab* t = active()) t->view->add_cursor(1);
                            }});

  Menu go{"转到", {}};
  go.entries.push_back({"转到定义", "F12", [this] { goto_definition(); }});
  go.entries.push_back({"转到声明", "", [this] { goto_declaration(); }});
  go.entries.push_back({"转到类型定义", "", [this] { goto_type_definition(); }});
  go.entries.push_back({"转到实现", "Ctrl+F12", [this] { goto_implementation(); }});
  go.entries.push_back({"速览定义", "Alt+F12", [this] { peek_definition(); }});
  go.entries.push_back({"转到符号…", "Ctrl+Shift+O", [this] { show_symbols(); }});
  go.entries.push_back({"转到工作区符号…", "Ctrl+T", [this] { workspace_symbols(); }});
  go.entries.push_back({"转到行…", "Ctrl+G", [this] { show_goto_line(); }});
  go.entries.push_back({"切换头/源文件", "Alt+O", [this] { switch_header_source(); }});
  go.entries.push_back({"查找引用", "Shift+F12", [this] { find_references(); }});
  go.entries.push_back({"调用层级", "Shift+Alt+H", [this] { show_call_hierarchy(); }});
  go.entries.push_back({"类型层级", "Shift+Alt+T", [this] { show_type_hierarchy(); }});
  go.entries.push_back({"跳到配对括号", "Ctrl+Shift+\\", [this] {
                          if (Tab* t = active()) t->view->goto_matching_bracket();
                        }});
  go.entries.push_back({"", "", {}, true});
  go.entries.push_back({"后退", "Ctrl+Alt+-", [this] { cursor_undo(); }});
  go.entries.push_back({"前进", "Ctrl+Alt+Shift+-", [this] { cursor_redo(); }});
  go.entries.push_back({"", "", {}, true});
  go.entries.push_back({"下一个问题", "F8", [this] { goto_problem(1); }});
  go.entries.push_back({"上一个问题", "Shift+F8", [this] { goto_problem(-1); }});

  Menu view{"视图", {}};
  view.entries.push_back({"命令面板", "Ctrl+Shift+P", [this] { show_commands(); }});
  view.entries.push_back({"", "", {}, true});

  view.entries.push_back({"侧边栏", "Ctrl+B", [this] { toggle_sidebar(); }});
  view.entries.push_back({"端口", "Ctrl+Alt+O", [this] { toggle_ports(); }});
  view.entries.push_back({"拆分编辑器（右）", "Ctrl+\\", [this] { toggle_split(); }});
  view.entries.push_back({"拆分编辑器（下）", "", [this] { toggle_split_down(); }});
  view.entries.push_back({"交换两侧标签", "Ctrl+Alt+←/→", [this] { swap_groups(); }});
  view.entries.push_back({"在侧边打开当前标签", "Ctrl+Alt+O", [this] { open_to_side(active_); }});
  view.entries.push_back({"面板停靠右侧", "Ctrl+Alt+P", [this] { toggle_panel_right(); }});
  view.entries.push_back({"侧边栏停靠右侧", "Ctrl+Alt+S", [this] { toggle_sidebar_right(); }});
  view.entries.push_back({"折叠全部", "Ctrl+K Ctrl+0", [this] {
                           if (Tab* t = active()) t->view->fold_all();
                         }});
  view.entries.push_back({"展开全部", "Ctrl+K Ctrl+J", [this] {
                           if (Tab* t = active()) t->view->unfold_all();
                         }});
  view.entries.push_back({"聚焦资源管理器", "Ctrl+Shift+E", [this] {
                           sidebar_open_ = true;
                           side_tab_ = SideTab::Explorer;
                           sidebar_focus_ = true;
                           sidebar_.set_focused(true);
                           sidebar_.focus_row();
                           layout_views();
                         }});
  view.entries.push_back({"Markdown 预览", "Ctrl+Shift+V", [this] { toggle_markdown_preview(); }});
  view.entries.push_back({"在文件树中定位", "Ctrl+Shift+E", [this] {
                           sidebar_open_ = true;
                           side_tab_ = SideTab::Explorer;
                           layout_views();
                           if (Tab* t = active()) sidebar_.reveal(absolute_path(t->doc->path()));
                         }});
  view.entries.push_back({"禅模式", "Ctrl+K Z", [this] { toggle_zen(); }});
  view.entries.push_back({"大纲", "", [this] { toggle_outline(); }});
  view.entries.push_back({"切换活动栏", "", [this] {
                            activity_hidden_ = !activity_hidden_;
                            layout_views();
                          }});
  view.entries.push_back({"切换状态栏", "", [this] {
                            status_hidden_ = !status_hidden_;
                            for (auto& tab : tabs_) tab.view->set_status_visible(!status_hidden_);
                          }});
  view.entries.push_back({"切换空白字符显示", "", [this] {
                            if (Tab* t = active()) t->view->toggle_render_whitespace();
                          }});
  view.entries.push_back({"自动换行 (Word Wrap)", "Alt+Z", [this] {
                            if (diff_.visible()) {
                              diff_.set_word_wrap(!diff_.word_wrap());
                            } else if (Tab* t = active()) {
                              const bool next = !t->view->word_wrap();
                              t->view->set_word_wrap(next);
                              if (split_on() && split_tab_ >= 0 &&
                                  split_tab_ < static_cast<int>(tabs_.size())) {
                                tabs_[static_cast<size_t>(split_tab_)].view->set_word_wrap(next);
                              }
                            }
                          }});
  view.entries.push_back({"缩略图", "", [this] { toggle_minimap(); }});
  view.entries.push_back({"代码折叠", "", [this] { toggle_folds(); }});
  view.entries.push_back({"", "", {}, true});
  view.entries.push_back({"放大字号", "Ctrl+=", [this] { zoom(1); }});
  view.entries.push_back({"缩小字号", "Ctrl+-", [this] { zoom(-1); }});
  view.entries.push_back({"重置缩放", "Ctrl+0", [this] { zoom(0); }});
  view.entries.push_back({"", "", {}, true});
  for (const ThemeEntry& e : all_themes()) {
    view.entries.push_back({e.name, "", [this, name = std::string(e.name)] {
                                            settings_.set_theme(name);
                                            set_theme(resolve_theme(name));
                                            save_settings();
                                          }});
  }

  Menu run{"运行", {}};
  run.entries.push_back({"开始调试 / 继续", "F5", [this] { debug_start_or_continue(); }});
  run.entries.push_back({"选择调试配置…", "", [this] { choose_debug_configuration(); }});
  run.entries.push_back({"附加到 Python 调试端口…", "", [this] {
                           prompt_.open("附加到 Python（host:port）", "127.0.0.1:5678",
                                        [this](const std::string& text) {
                                          if (!text.empty()) debug_attach_python(text);
                                        });
                         }});
  run.entries.push_back({"", "", {}, true});
  run.entries.push_back({"编译当前文件", "Ctrl+Alt+B", [this] { run_current(true); }});
  run.entries.push_back({"构建项目", "F7", [this] { build_project(); }});
  run.entries.push_back({"清理并重新构建", "Ctrl+F7", [this] { rebuild_project(); }});
  run.entries.push_back({"运行任务…", "Ctrl+Shift+B", [this] { run_task(); }});
  run.entries.push_back({"发送到 IPython", "Ctrl+Alt+Enter", [this] { send_to_repl(); }});
  run.entries.push_back({"运行当前文件", "Ctrl+F5", [this] { run_current(false); }});
  run.entries.push_back({"", "", {}, true});
  run.entries.push_back({"求值表达式…", "", [this] { evaluate_expression(); }});
  run.entries.push_back({"添加监视…", "", [this] { add_watch(); }});
  run.entries.push_back({"清除所有监视", "", [this] { clear_watches(); }});
  run.entries.push_back({"切换未捕获异常断点", "", [this] { toggle_exception_breakpoints(0); }});
  run.entries.push_back({"切换已捕获异常断点", "", [this] { toggle_exception_breakpoints(1); }});
  run.entries.push_back({"重新启动调试", "Ctrl+Shift+F5", [this] { debug_restart(); }});
  run.entries.push_back({"停止", "", [this] {
                            if (debug_active_)
                              debug_stop();
                            else
                              stop_process();
                          }});
  run.entries.push_back({"重新启动语言服务器", "", [this] { restart_language_server(); }});
  run.entries.push_back({"Python 交互（REPL）", "", [this] { toggle_repl(); }});
  run.entries.push_back({"清空输出", "", [this] { panel_.clear(); }});
  run.entries.push_back({"", "", {}, true});
  run.entries.push_back({"输出面板", "Ctrl+Shift+U", [this] { toggle_panel(); }});

  Menu menu_term{"终端", {}};
  menu_term.entries.push_back({"新建终端", "Ctrl+Shift+`", [this] { term_new_tab(); }});
  menu_term.entries.push_back({"拆分终端", "Ctrl+Shift+5", [this] { toggle_term_split(); }});
  menu_term.entries.push_back({"切换终端", "Ctrl+`", [this] { toggle_terminal(); }});
  menu_term.entries.push_back({"关闭终端标签", "", [this] { term_close_tab(term_active_); }});
  menu_term.entries.push_back({"清空终端", "", [this] { term().clear(); }});
  menu_term.entries.push_back({"终止终端", "", [this] {
                            if (term().running()) {
                              term_kill_[static_cast<size_t>(term_active_)] = 1;
                              term().clear();
                            }
                          }});

  Menu menu_scm{"源代码管理", {}};
  menu_scm.entries.push_back({"拉取", "", [this] { git_pull(); }});
  menu_scm.entries.push_back({"推送", "", [this] { git_push(); }});
  menu_scm.entries.push_back({"同步", "", [this] { git_sync(); }});
  menu_scm.entries.push_back({"", "", {}, true});
  menu_scm.entries.push_back({"切换分支…", "", [this] { show_branch_picker(); }});
  menu_scm.entries.push_back({"刷新", "", [this] { scm_refresh(); }});

  Menu help{"帮助", {}};
  help.entries.push_back({"快捷键表", "Ctrl+K Ctrl+S", [this] { show_shortcuts(); }});
  help.entries.push_back({"关于", "", [this] {
                            std::vector<Picker::Item> items;
                            items.push_back({"Quanta 原生 IDE", "C++ / Cairo 自绘", {}});
                            items.push_back({"版本", core::kVersion, {}});
                            items.push_back({"构建", std::string(__DATE__) + " " + std::string(__TIME__), {}});
                            items.push_back({"渲染", "Cairo 矢量绘制 + X11 原生窗口", {}});
                            items.push_back({"语言服务", "clangd / pylsp", {}});
                            items.push_back({"调试", "DAP（debugpy / gdb）", {}});
                            picker_.open("关于", std::move(items));
                          }});

  menu_.add(std::move(file));
  menu_.add(std::move(edit));
  menu_.add(std::move(select));
  menu_.add(std::move(go));
  menu_.add(std::move(view));
  menu_.add(std::move(run));
  menu_.add(std::move(menu_term));
  menu_.add(std::move(menu_scm));
  menu_.add(std::move(help));
}

void Workspace::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
  metrics_ready_ = true;
  layout_views();
}

void Workspace::resize(int width, int height) {
  w_ = width;
  h_ = height;
  layout_views();
  find_.place(Rect{editor_x_, editor_top_, content_w(),
                   static_cast<double>(h_) - menu_h() - tab_h()});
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
    const bool already = which == term_active_ && term().visible();
    if (!already) {
      if (which == term_split_) {  // 点的是右半边那个：左右换个位置
        const int old = term_active_;
        term_active_ = which;
        term_split_ = old;
      } else {
        term_active_ = which;
      }
      sync_term_views();
      if (which < static_cast<int>(term_pending_.size()) &&
          !terms_[static_cast<size_t>(which)]->running())
        term_pending_[static_cast<size_t>(which)] = 1;
    }
    panel_.set_visible(false);
    problems_view_.set_visible(false);
    ports_view_.set_visible(false);
    term_focus_ = true;
  } else if (which == 1000) {
    const bool already = panel_.visible();
    term().set_visible(false);
    term_focus_ = false;
    problems_view_.set_visible(false);
    ports_view_.set_visible(false);
    panel_.set_visible(!already);
  } else if (which == 1001) {
    const bool already = problems_view_.visible();
    term().set_visible(false);
    term_focus_ = false;
    panel_.set_visible(false);
    ports_view_.set_visible(false);
    problems_view_.set_visible(!already);
    if (!already) refresh_problems();
  } else {
    const bool already = ports_view_.visible();
    term().set_visible(false);
    term_focus_ = false;
    panel_.set_visible(false);
    problems_view_.set_visible(false);
    ports_view_.set_visible(!already);
    if (!already) refresh_ports();
  }
  layout_views();
}

void Workspace::draw_term_sidebar(Painter& p, const Theme& t) {
  UiFontScope ui_font(p);
  term_list_hits_.clear();
  const int term_tabs = term_tab_count();
  const Rect pbody = panel_body();
  if (!term().visible() || term_tabs <= 1 || pbody.empty() || pbody.w < 360) return;

  // 类 VS Code 终端右侧列表：竖向列出所有终端，带悬停高亮与逐行关闭按钮。
  const Rect list{pbody.right() - kTermListW, pbody.y, kTermListW, pbody.h};
  p.save();
  p.clip(list);
  p.fill(list, t.sidebar);
  p.fill(Rect{list.x, list.y, 1, list.h}, t.hairline);
  const double row_h = std::max(24.0, lh_ + 6.0);
  for (int i = 0; i < term_tabs; ++i) {
    const double ry = list.y + 4 + i * row_h;
    if (ry >= list.bottom()) break;
    const Rect row{list.x + 5, ry + 1, list.w - 10, row_h - 2};
    const bool is_cur = (i == term_active_);
    const bool is_split = term_split_on() && (i == term_split_);
    const bool is_hot = (i == hot_term_row_);
    if (is_cur)
      p.fill_rounded(row, 5, ui_active_row(t));
    else if (is_split)
      p.fill_rounded(row, 5, ui_active_row(t).with_alpha(0.65));
    else if (is_hot)
      p.fill_rounded(row, 5, ui_hover(t));

    const double base = ry + (row_h - lh_) / 2 + asc_;
    const std::string name = i == 0 ? "终端" : "终端 " + std::to_string(i + 1);
    p.text(row.x + 8, base, "\uf5c3", is_cur ? t.accent : t.text_tertiary);
    p.text(row.x + 26, base, name,
           is_cur || is_split ? t.text_primary : t.text_secondary);
    if (is_hot || is_cur) {
      p.text(row.right() - 17, base, "\uf659",
             is_hot ? t.text_primary : t.text_tertiary);
    }
    term_list_hits_.push_back({Rect{list.x + 1, ry, list.w - 2, row_h}, i});
  }
  p.restore();
}

void Workspace::draw_bottom_tabs(Painter& p, const Theme& t) {
  UiFontScope ui_font(p);
  bottom_hits_.clear();
  const Rect box = panel_box();
  if (box.empty()) return;
  const double top = box.y;
  const double left = box.x;
  const double width = box.w;
  p.fill(Rect{left, top, width, bottom_tab_h()}, t.panel);
  p.fill(Rect{left, top + bottom_tab_h() - 1, width, 1}, t.hairline);

  // 类 VS Code 底部标签栏：左侧固定 终端 / 输出 / 问题 / 端口 四个面板标签，
  // 多个终端不再横向挤在主标签栏里，而是由右侧列表与工具栏管理。
  const int term_tabs = term_tab_count();
  const std::string labels[4] = {"终端", "输出", "问题", "端口"};
  const bool on[4] = {term().visible(), panel_.visible(), problems_view_.visible(),
                      ports_view_.visible()};
  const int keys[4] = {term_active_, 1000, 1001, 1002};
  double x = left + 8;
  for (int i = 0; i < 4; ++i) {
    const double tw = p.text_width(labels[i]) + 24;
    const Rect pill{x + 2, top + 4, tw - 4, bottom_tab_h() - 8};
    if (on[i]) {
      p.fill_rounded(pill, 5, t.elevated);
      p.fill_rounded(Rect{x + 8, top + bottom_tab_h() - 2, tw - 16, 2}, 1, t.accent);
    } else if (hot_bottom_hit_ == keys[i]) {
      p.fill_rounded(pill, 5, ui_hover(t));
    }
    p.text(x + 12, top + (bottom_tab_h() - lh_) / 2 + asc_, labels[i],
           on[i] ? t.text_primary : t.text_secondary);
    bottom_hits_.push_back({x, tw, keys[i]});
    x += tw + 2;
  }

  // 右侧操作按钮：新建终端 / 拆分终端 / 窄屏终端列表 / 最大化 / 收起
  const double by = top + (bottom_tab_h() - lh_) / 2 + asc_;
  const double bh = bottom_tab_h() - 8;
  const double bw = std::max(24.0, bh);
  const double btop = top + 4;
  double bx = box.right() - 8 - bw;
  const auto draw_btn = [&](int id, std::string_view glyph, bool active_btn) {
    const Rect btn{bx, btop, bw, bh};
    if (active_btn)
      p.fill_rounded(btn, 5, ui_active_row(t));
    else if (hot_bottom_hit_ == id)
      p.fill_rounded(btn, 5, ui_hover(t));
    p.text(bx + (bw - p.text_width(glyph)) / 2, by, glyph,
           active_btn || hot_bottom_hit_ == id ? t.text_primary : t.text_secondary);
    bottom_hits_.push_back({bx, bw, id});
    bx -= bw + 3;
  };
  draw_btn(1004, "\uf659", false);
  draw_btn(1003, panel_max_ ? "\uf3de" : "\uf3df", panel_max_);
  if (term().visible()) {
    // 拆分终端图标（左右两格）
    const Rect split_btn{bx, btop, bw, bh};
    if (term_split_on())
      p.fill_rounded(split_btn, 5, ui_active_row(t));
    else if (hot_bottom_hit_ == 1007)
      p.fill_rounded(split_btn, 5, ui_hover(t));
    const Color sc =
        term_split_on() || hot_bottom_hit_ == 1007 ? t.text_primary : t.text_secondary;
    p.frame_rounded({bx + 5, btop + 4, 14, bh - 8}, 2, sc, 1);
    p.fill({bx + 12, btop + 5, 1, bh - 10}, sc);
    bottom_hits_.push_back({bx, bw, 1007});
    bx -= bw + 3;
    draw_btn(1006, "+", false);
  }
  // 面板太窄放不下右侧终端栏时，退回下拉按钮。
  if (term_tabs > 1 && box.w < 360) {
    draw_btn(1005, "\uf282", term_list_open_);
  }

  // 窄面板下展开的终端下拉列表
  if (term_list_open_ && term_tabs > 0 && box.w < 360) {
    term_list_hits_.clear();
    const double row_h = 26;
    const double list_w = 200;
    const double list_h = row_h * term_tabs + 8;
    const Rect list{left + 8, top - list_h - 4, list_w, list_h};
    draw_soft_shadow(p, list, 8);
    p.fill_rounded(list, 8, t.elevated);
    p.frame_rounded(list, 8, t.border, 1);
    for (int i = 0; i < term_tabs; ++i) {
      const double ry = list.y + 4 + i * row_h;
      const Rect row{list.x + 5, ry + 1, list.w - 10, row_h - 2};
      if (i == term_active_ && term().visible()) p.fill_rounded(row, 5, t.selection);
      const std::string name = i == 0 ? "终端" : "终端 " + std::to_string(i + 1);
      p.text(row.x + 10, ry + (row_h - lh_) / 2 + asc_, name, t.text_primary);
      p.text(row.right() - 18, ry + (row_h - lh_) / 2 + asc_, "\uf659", t.text_tertiary);
      term_list_hits_.push_back({row, i});
    }
  }
}

void Workspace::sync_side_visibility() {
  const bool show = !zen_ && sidebar_open_;
  sidebar_.set_visible(show && side_tab_ == SideTab::Explorer);
  search_view_.set_visible(show && side_tab_ == SideTab::Search);
  scm_.set_visible(show && side_tab_ == SideTab::Scm);
  debug_panel_.set_visible(show && side_tab_ == SideTab::Debug);
  outline_.set_visible(show && side_tab_ == SideTab::Outline);
}

void Workspace::layout_views() {
  const double top_menu_h = zen_ ? 0.0 : menu_h();
  editor_top_ = zen_ ? 0.0 : menu_h() + tab_h() + breadcrumb_h();
  sync_side_visibility();
  // 活动栏默认贴左，侧边栏停靠右侧时一起移到最右
  const double act_w = (zen_ || activity_hidden_) ? 0.0 : kActivityW;
  const double act_x = sidebar_right_ ? static_cast<double>(w_) - act_w : 0.0;
  const double side_w_now =
      (!zen_ && sidebar_open_) ? std::clamp(side_w_, Sidebar::kMinWidth, Sidebar::kMaxWidth) : 0.0;
  const double side_left = sidebar_right_ ? act_x - side_w_now : act_x + act_w;
  content_right_ = (sidebar_right_ && !zen_) ? side_left : static_cast<double>(w_);
  editor_x_ = sidebar_right_ ? 0.0 : act_w + side_w_now;
  double panel_h =
      (zen_ || panel_right_)
          ? 0.0
           : (panel_max_ ? std::max(0.0, h_ - editor_top_)
                         : std::max({panel_.height(), term().height(), problems_view_.height(),
                                     ports_view_.height()}));
  // 面板是否真的露出来了：右置时只有可见才占编辑区宽度
  panel_visible_ = false;
  for (auto& tm : terms_) panel_visible_ = panel_visible_ || tm->visible();
  panel_visible_ = panel_visible_ || panel_.visible() || problems_view_.visible() ||
                   ports_view_.visible();
  const int editor_w =
      std::max(80, static_cast<int>(content_right_) - static_cast<int>(editor_x_) -
                       (panel_right_ && panel_visible_ ? static_cast<int>(panel_w_) : 0));
  split_x_ = editor_x_ + editor_w * split_ratio_ - 1;
  // 拖过上边界就按拖出来的高度摆，最多给编辑区留 120
  if (panel_h_want_ > 0 && panel_h > 0 && !panel_max_)
    panel_h = std::min(panel_h_want_, std::max(120.0, h_ - editor_top_ - 120));
  bottom_h_ = panel_h;
  const double btab_h = panel_h > 0 ? bottom_tab_h() : 0.0;
  const double body_y = h_ - panel_h + btab_h;
  const double body_h = std::max(0.0, panel_h - btab_h);
  const int editor_h = std::max(40, static_cast<int>(h_ - editor_top_ - panel_h));
  split_y_ = editor_top_ + editor_h * split_ratio_ - 1;
  // 有了标签栏，面板自己的标题条就是重复信息
  const bool own_header = panel_h <= 0 && !panel_right_;
  panel_.set_show_header(own_header);
  for (auto& tm : terms_) tm->set_show_header(own_header);
  problems_view_.set_show_header(own_header);
  ports_view_.set_show_header(own_header);
  // 底部停靠时 body_y/body_h 已经算好；右侧停靠时重新按面板矩形摆
  const Rect pbody =
      panel_right_ ? Rect{content_right_ - panel_w_, editor_top_ + bottom_tab_h(), panel_w_,
                          std::max(0.0, h_ - editor_top_ - bottom_tab_h())}
                   : Rect{editor_x_, body_y, content_right_ - editor_x_, body_h};
  panel_.set_metrics(adv_, adv_wide_, lh_, asc_);
  panel_.resize(pbody);
  const bool show_term_list = term().visible() && term_tab_count() > 1 && pbody.w >= 360;
  const Rect term_body =
      show_term_list ? Rect{pbody.x, pbody.y, std::max(120.0, pbody.w - kTermListW), pbody.h}
                     : pbody;
  for (auto& tm : terms_) {
    tm->set_metrics(adv_, adv_wide_, lh_, asc_);
    tm->resize(term_body);
  }
  if (term_split_on()) {  // 左右各占一半
    const double full = term_body.w;
    const double half = std::floor((full - 1) / 2);
    term().resize(Rect{term_body.x, term_body.y, half, term_body.h});
    terms_[static_cast<size_t>(term_split_)]->resize(
        Rect{term_body.x + half + 1, term_body.y, full - half - 1, term_body.h});
  }
  problems_view_.set_metrics(adv_, adv_wide_, lh_, asc_);
  problems_view_.resize(pbody);
  ports_view_.set_metrics(adv_, adv_wide_, lh_, asc_);
  ports_view_.resize(pbody);
  const Rect side_rect{side_left, top_menu_h, side_w_now, std::max(0.0, h_ - menu_h())};
  sidebar_.set_metrics(adv_, adv_wide_, lh_, asc_);
  sidebar_.set_width(side_w_now > 0 ? side_w_now : side_w_);
  sidebar_.resize(side_rect);
  diff_.set_metrics(adv_, adv_wide_, lh_, asc_);
  diff_.place(Rect{editor_x_, editor_top_, content_right_ - editor_x_,
                   static_cast<double>(editor_h)});
  settings_.place(Rect{editor_x_, editor_top_, content_right_ - editor_x_,
                       static_cast<double>(editor_h)});
  search_view_.set_metrics(adv_, adv_wide_, lh_, asc_);
  search_view_.resize(side_rect);
  scm_.set_metrics(adv_, adv_wide_, lh_, asc_);
  scm_.resize(side_rect);
  debug_panel_.set_metrics(adv_, adv_wide_, lh_, asc_);
  outline_.set_metrics(adv_, adv_wide_, lh_, asc_);
  debug_panel_.resize(side_rect);
  outline_.resize(side_rect);
  md_.set_metrics(adv_, adv_wide_, lh_, asc_);
  md_.resize(Rect{editor_x_, editor_top_, content_right_ - editor_x_,
                  static_cast<double>(editor_h)});
  ctx_.set_metrics(adv_, adv_wide_, lh_, asc_);
  ctx_.place(Rect{0, top_menu_h, static_cast<double>(w_), static_cast<double>(h_) - top_menu_h});
  prompt_.set_metrics(adv_, adv_wide_, lh_, asc_);
  prompt_.place(Rect{editor_x_, top_menu_h, content_right_ - editor_x_,
                     static_cast<double>(h_) - top_menu_h});
  picker_.set_metrics(adv_, adv_wide_, lh_, asc_);
  find_.set_metrics(adv_, adv_wide_);
  picker_.place(Rect{editor_x_, top_menu_h, content_right_ - editor_x_,
                     static_cast<double>(h_) - top_menu_h});
  const int split_top_h = std::max(40, static_cast<int>(split_y_ - editor_top_ - 1));
  const int split_bot_h = std::max(40, editor_h - split_top_h - 2);
  for (size_t i = 0; i < tabs_.size(); ++i) {
    tabs_[i].view->set_metrics(adv_, adv_wide_, lh_, asc_);
    if (!split_on())
      tabs_[i].view->resize(editor_w, editor_h);
    else if (split_h_ && static_cast<int>(i) == active_)
      tabs_[i].view->resize(editor_w, split_top_h);
    else if (split_h_ && static_cast<int>(i) == split_tab_)
      tabs_[i].view->resize(editor_w, split_bot_h);
    else if (split_h_)
      tabs_[i].view->resize(editor_w, editor_h);
    else if (static_cast<int>(i) == active_)
      tabs_[i].view->resize(std::max(80, static_cast<int>(split_x_ - editor_x_ - 1)), editor_h);
    else if (static_cast<int>(i) == split_tab_)
      tabs_[i].view->resize(std::max(80, w_ - static_cast<int>(split_x_) - 1), editor_h);
    else
      tabs_[i].view->resize(editor_w, editor_h);
  }
}

void Workspace::pick_theme() {
  std::vector<Picker::Item> items;
  for (const ThemeEntry& e : all_themes()) {
    items.push_back(Picker::Item{e.name, settings_.theme() == e.name ? "当前" : "",
                                 [this, name = std::string(e.name)] {
                                   settings_.set_theme(name);
                                   set_theme(resolve_theme(name));
                                   save_settings();
                                 }});
  }
  picker_.open("选择颜色主题", std::move(items));
}

void Workspace::toggle_zen() {
  zen_ = !zen_;
  if (zen_) {
    zen_sidebar_ = sidebar_open_;
    zen_panel_ = panel_.visible() || term().visible() || problems_view_.visible();
    problems_view_.set_visible(false);
  } else {
    sidebar_open_ = zen_sidebar_;
  }
  layout_views();
}

void Workspace::toggle_sidebar() {
  sidebar_open_ = !sidebar_open_;
  layout_views();
  find_.place(Rect{editor_x_, editor_top_, content_w(),
                   static_cast<double>(h_) - menu_h() - tab_h()});
}

void Workspace::toggle_minimap() {
  minimap_on_ = !minimap_on_;
  for (auto& tab : tabs_) tab.view->set_minimap(minimap_on_);
}

void Workspace::toggle_folds() {
  folds_on_ = !folds_on_;
  for (auto& tab : tabs_) tab.view->set_folds(folds_on_);
}

void Workspace::ensure_root(const std::string& hint) {
  if (root_set_) return;
  root_dir_ = absolute_path(core::from_path(to_path(hint).parent_path()));
  if (root_dir_.empty()) root_dir_ = ".";
  sidebar_.set_root(hint);
  root_set_ = true;
  load_settings();
  layout_views();
  scm_refresh();
  touch_workspace(root_dir_);  // 命令行打开单个文件时，工作区就是它的目录
}

void Workspace::set_theme(const Theme& theme) {
  theme_ = &theme;
  for (Tab& t : tabs_) t.view->set_theme(theme);
}

void Workspace::format_selection() {
  Tab* t = active();
  if (!t) return;
  if (!t->view->has_selection()) {
    format_document();
    return;
  }
  const size_t a = std::min(t->view->selection_anchor(), t->view->cursor_offset());
  const size_t b = std::max(t->view->selection_anchor(), t->view->cursor_offset());
  const int first = t->doc->row_of(a) + 1;
  const int last = t->doc->row_of(b) + 1;
  if (!formatter_) {
    panel_.set_visible(true);
    panel_.append("没有可用的格式化器\n");
    layout_views();
    return;
  }
  const std::string path = absolute_path(t->doc->path());
  const std::string before = t->doc->text();
  const std::string after = formatter_(path, before, first, last);
  panel_.set_visible(true);
  if (after.empty()) {
    panel_.append(format_failure(path) + "\n");
  } else if (after == before) {
    panel_.append("已是格式化的结果\n");
  } else {
    t->view->prepare_edit();
    t->doc->splice(0, before.size(), after);
    t->view->sync_to_document();
    panel_.append("已格式化 " + std::filesystem::path(path).filename().string() + " 第 " +
                  std::to_string(first) + "-" + std::to_string(last) + " 行\n");
    lsp_dirty_ = true;
  }
  layout_views();
}

void Workspace::format_document() {
  Tab* t = active();
  if (!t) return;
  if (!formatter_) {
    panel_.set_visible(true);
    panel_.append("没有可用的格式化器\n");
    layout_views();
    return;
  }
  const std::string path = absolute_path(t->doc->path());
  const std::string before = t->doc->text();
  const std::string after = formatter_(path, before, 0, 0);
  panel_.set_visible(true);
  if (after.empty()) {
    panel_.append(format_failure(path) + "\n");
  } else if (after == before) {
    panel_.append("已是格式化的结果\n");
  } else {
    t->view->prepare_edit();
    t->doc->splice(0, before.size(), after);
    t->view->sync_to_document();
    panel_.append("已格式化 " + std::filesystem::path(path).filename().string() + "\n");
    lsp_dirty_ = true;
  }
  layout_views();
}

void Workspace::zoom(int delta) {
  constexpr int kMin = 9;
  constexpr int kMax = 32;
  const int px = delta == 0 ? 15 : std::clamp(font_px_ + delta, kMin, kMax);
  if (px == font_px_) return;
  font_px_ = px;
  settings_.set_font_px(px);
  save_settings();
  if (on_zoom) on_zoom();
}

void Workspace::apply_settings() {
  if (!settings_.take_changed()) return;
  apply_settings_now();
  save_settings();
}

void Workspace::apply_settings_now() {
  set_theme(resolve_theme(settings_.theme()));
  if (settings_.font_px() != font_px_) {
    font_px_ = settings_.font_px();
    // 启动初期还没建好绘图设备，此时只记下字号，等 make_device 用 font_px() 建字体
    if (metrics_ready_ && on_zoom) on_zoom();
  }
  for (Tab& t : tabs_) {
    t.view->set_show_numbers(settings_.line_numbers());
    t.view->set_status_visible(!status_hidden_);
    t.view->set_indent_width(settings_.indent());
    t.view->set_use_tabs(settings_.use_tabs());
    t.view->set_word_wrap(settings_.wrap());
    t.view->set_minimap(minimap_on_);
    t.view->set_indent_guides(settings_.indent_guides());
    t.view->set_render_whitespace(settings_.render_whitespace());
    t.view->set_folds(folds_on_ && t.doc->line_count() <= kFoldLineLimit);
  }
  diff_.set_word_wrap(settings_.wrap());
  lsp_dirty_ = true;
}

namespace {

/// 全局状态文件：优先 $XDG_CONFIG_HOME，其次 $HOME/.config
std::string global_state_path() {
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg)
    return std::string(xdg) + "/quanta/state.json";
  if (const char* home = std::getenv("HOME")) return std::string(home) + "/.config/quanta/state.json";
  return ".quanta-state.json";
}

}  // namespace

void Workspace::load_global_state() {
  std::ifstream in(io_path(global_state_path()));
  if (!in) return;
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  std::string err;
  const core::Json j = core::Json::parse(text, &err);
  if (!err.empty() || !j.is_object()) return;
  if (const core::Json* last = j.find("last_workspace"); last && last->is_string())
    last_workspace_ = last->str();
  const auto read_list = [&j](const char* key, std::vector<std::string>& out) {
    const core::Json* node = j.find(key);
    if (!node || !node->is_array()) return;
    if (const core::Json::Array* items = node->array_items())
      for (const core::Json& item : *items)
        if (item.is_string()) out.push_back(item.str());
  };
  read_list("workspaces", recent_workspaces_);
  read_list("recent_files", recent_files_);
}

void Workspace::save_global_state() {
  const std::filesystem::path p = io_path(global_state_path());
  std::error_code ec;
  std::filesystem::create_directories(p.parent_path(), ec);
  std::ofstream out(p, std::ios::trunc);
  if (!out) return;
  core::Json j = core::Json::object();
  j.set("last_workspace", core::Json(last_workspace_));
  core::Json workspaces = core::Json::array();
  for (const std::string& w : recent_workspaces_) workspaces.push(core::Json(w));
  j.set("workspaces", std::move(workspaces));
  core::Json files = core::Json::array();
  for (const std::string& f : recent_files_) files.push(core::Json(f));
  j.set("recent_files", std::move(files));
  out << j.dump() << '\n';
}

void Workspace::touch_workspace(const std::string& dir) {
  const std::string abs = absolute_path(dir);
  last_workspace_ = abs;
  erase_same_path(recent_workspaces_, abs);
  recent_workspaces_.insert(recent_workspaces_.begin(), abs);
  if (recent_workspaces_.size() > 10) recent_workspaces_.resize(10);
  save_global_state();
}

void Workspace::touch_recent_file(const std::string& path) {
  const std::string abs = absolute_path(path);
  erase_same_path(recent_files_, abs);
  recent_files_.insert(recent_files_.begin(), abs);
  if (recent_files_.size() > 20) recent_files_.resize(20);
  save_global_state();
}

std::vector<std::string> Workspace::recent_file_list() const {
  std::vector<std::string> out = recent_files_;
  for (const std::string& p : recent_paths_)
    if (std::none_of(out.begin(), out.end(),
                     [&](const std::string& item) { return same_path(item, p); }))
      out.push_back(p);
  if (out.size() > 15) out.resize(15);
  return out;
}

void Workspace::show_recent_workspaces() {
  if (recent_workspaces_.empty()) return;
  std::vector<Picker::Item> items;
  for (const std::string& dir : recent_workspaces_) {
    const std::filesystem::path fp(dir);
    items.push_back(Picker::Item{fp.filename().string(), dir, [this, dir] { open_folder(dir); }});
  }
  picker_.open("最近打开的工作区", std::move(items));
}

void Workspace::load_settings() {
  const std::string path = root_dir_ + "/.quanta/settings.json";
  std::ifstream in(io_path(path));
  if (!in) return;
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  std::string err;
  const core::Json j = core::Json::parse(text, &err);
  if (!err.empty() || !j.is_object()) return;
  if (const core::Json* recent = j.find("recent"); recent && recent->is_array()) {
    if (const core::Json::Array* items = recent->array_items()) {
      for (const core::Json& item : *items)
        if (item.is_string()) recent_paths_.push_back(item.str());
    }
  }
  if (const core::Json* session = j.find("session"); session && session->is_array()) {
    if (const core::Json::Array* items = session->array_items()) {
      for (const core::Json& item : *items)
        if (item.is_string()) session_files_.push_back(item.str());
    }
  }
  if (const core::Json* recovery = j.find("recovery"); recovery && recovery->is_array()) {
    if (const core::Json::Array* items = recovery->array_items()) {
      for (const core::Json& item : *items) {
        const core::Json* path = item.find("path");
        const core::Json* text = item.find("text");
        const core::Json* file = item.find("file");
        std::string content;
        if (text && text->is_string()) {
          content = text->str();  // 旧格式/未命名标签仍内嵌
        } else if (file && file->is_string()) {
          const std::string name = file->str();
          // 只接受快照目录里的普通文件名，settings 被手改也不能读目录外内容。
          if (!name.empty() && name.find('/') == std::string::npos &&
              name.find('\\') == std::string::npos) {
            content = core::read_all(core::from_path(
                std::filesystem::path(root_dir_) / ".quanta" / "recovery" / name));
          }
        }
        if (path && path->is_string() && !content.empty())
          session_recovery_.push_back(RecoveryEntry{path->str(), std::move(content)});
      }
    }
  }
  if (const core::Json* cursors = j.find("cursors"); cursors && cursors->is_array()) {
    if (const core::Json::Array* items = cursors->array_items()) {
      for (const core::Json& item : *items) {
        const core::Json* path = item.find("path");
        const core::Json* row = item.find("row");
        const core::Json* col = item.find("col");
        if (path && path->is_string() && row && col) {
          const core::Json* anchor = item.find("anchor");
          const core::Json* selected = item.find("selected");
          const core::Json* scroll = item.find("scroll");
          session_cursors_.push_back(SessionCursor{
              path->str(), static_cast<int>(row->number()), static_cast<size_t>(col->number()),
              anchor ? static_cast<size_t>(anchor->number()) : static_cast<size_t>(col->number()),
              selected && selected->boolean(), scroll ? static_cast<int>(scroll->number()) : 0});
        }
      }
    }
  }
  if (const core::Json* active = j.find("active")) session_active_ = static_cast<int>(active->number());
  if (const core::Json* split = j.find("split")) session_split_ = static_cast<int>(split->number());
  if (const core::Json* horizontal = j.find("split_h")) session_split_h_ = horizontal->boolean();
  if (const core::Json* focus = j.find("focus_right")) session_focus_right_ = focus->boolean();
  if (const core::Json* roots = j.find("roots"); roots && roots->is_array()) {
    if (const core::Json::Array* items = roots->array_items()) {
      for (const core::Json& item : *items)
        if (item.is_string()) extra_roots_.push_back(item.str());
    }
    if (!extra_roots_.empty()) sync_sidebar_roots();
  }
  settings_.load(j);
  settings_.take_changed();
  apply_settings_now();
  sidebar_.set_expanded(settings_.expanded());
  side_w_ = std::clamp(settings_.sidebar_width(), Sidebar::kMinWidth, Sidebar::kMaxWidth);
}

void Workspace::save_settings() {
  if (root_dir_.empty()) return;
  const std::filesystem::path dir = io_path(root_dir_) / ".quanta";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  std::ofstream out(dir / "settings.json", std::ios::trunc);
  if (!out) return;
  core::Json saved = settings_.save();
  core::Json recent = core::Json::array();
  for (const std::string& path : recent_paths_) recent.push(core::Json(path));
  saved.set("recent", std::move(recent));
  core::Json roots = core::Json::array();
  for (const std::string& r : extra_roots_) roots.push(core::Json(r));
  saved.set("roots", std::move(roots));
  core::Json recovery = core::Json::array();
  std::set<std::string> keep_recovery;
  const std::filesystem::path recovery_dir = dir / "recovery";
  if (!suppress_recovery_) {
    std::filesystem::create_directories(recovery_dir, ec);
    for (const Tab& t : tabs_) {
      if (!t.doc->dirty()) continue;
      const std::string full = absolute_path(t.doc->path());
      core::Json entry = core::Json::object();
      entry.set("path", core::Json(t.doc->path().empty() ? std::string() : full));
      if (!t.doc->path().empty()) {
        // 未保存内容放独立快照文件：settings.json 不再被整篇大文件撑大，也少一次 JSON 转义。
        char name[40] = {};
        const size_t hash = std::hash<std::string>{}(full);
        std::snprintf(name, sizeof(name), "%016llx.txt", static_cast<unsigned long long>(hash));
        const std::filesystem::path file = recovery_dir / name;
        if (core::write_all(core::from_path(file), t.doc->text())) {
          entry.set("file", core::Json(std::string(name)));
          keep_recovery.insert(name);
        } else {
          // 快照文件写不了时退回内嵌，恢复能力不能静默消失
          entry.set("text", core::Json(t.doc->text()));
        }
      } else {
        entry.set("text", core::Json(t.doc->text()));
      }
      recovery.push(std::move(entry));
    }
  }
  saved.set("recovery", std::move(recovery));
  // 不再引用的旧快照立即清掉（丢弃修改时这里会把整个目录清空）。
  // 目录可能很长：用平台目录枚举，不能对 \\?\ 路径用 std::filesystem 迭代器。
  std::error_code rec_ec;
  for (const core::DirEntry& entry : core::list_dir(from_path(recovery_dir))) {
    if (!entry.dir && keep_recovery.count(entry.name) == 0)
      std::filesystem::remove(io_path(core::join_path(from_path(recovery_dir), entry.name)),
                              rec_ec);
  }
  core::Json cursors = core::Json::array();
  core::Json session = core::Json::array();
  int kept = 0;
  for (const Tab& t : tabs_) {
    if (t.doc->path().empty() || kept >= 12) continue;  // 无标题文档没路径，不记
    const std::string full = absolute_path(t.doc->path());
    session.push(core::Json(full));
    core::Json cursor = core::Json::object();
    cursor.set("path", core::Json(full));
    cursor.set("row", core::Json(t.view->cursor_row()));
    const size_t byte_col = t.view->cursor_offset() - t.doc->line_begin(t.view->cursor_row());
    cursor.set("col", core::Json(static_cast<int>(byte_col)));
    cursor.set("anchor", core::Json(static_cast<int>(t.view->selection_anchor())));
    cursor.set("selected", core::Json(t.view->has_selection()));
    cursor.set("scroll", core::Json(t.view->scroll_row()));
    cursors.push(std::move(cursor));
    ++kept;
  }
  saved.set("session", std::move(session));
  saved.set("cursors", std::move(cursors));
  saved.set("active", core::Json(active_));
  saved.set("split", core::Json(split_tab_));
  saved.set("split_h", core::Json(split_h_));
  saved.set("focus_right", core::Json(focus_right_));
  out << saved.dump() << '\n';
}

void Workspace::restore_session() {
  if (!tabs_.empty()) return;
  std::map<std::string, std::string> recovered;
  for (const RecoveryEntry& entry : session_recovery_) recovered[entry.path] = entry.text;
  std::error_code ec;
  int restored = 0;
  const auto restore_text = [&restored](Tab* tab, const std::string& text) {
    if (!tab || tab->doc->read_only() || tab->doc->text() == text) return;
    tab->view->prepare_edit();
    tab->doc->begin_edit_group();
    tab->doc->splice(0, tab->doc->text().size(), text);
    tab->doc->end_edit_group();
    ++restored;
  };
  for (const std::string& path : session_files_) {
    if (tabs_.size() >= 12) break;
    const auto recovery = recovered.find(path);
    const bool exists = std::filesystem::is_regular_file(path, ec);
    if (!exists && recovery == recovered.end()) continue;
    if (exists) {
      open_path(path);
    } else {
      core::Document doc = core::Document::blank();
      doc.set_path(path);
      add_tab(std::move(doc));
    }
    if (recovery != recovered.end()) restore_text(active(), recovery->second);
  }
  for (const RecoveryEntry& entry : session_recovery_) {
    if (!entry.path.empty() || tabs_.size() >= 12) continue;
    core::Document doc = core::Document::blank();
    doc.insert(0, entry.text);
    add_tab(std::move(doc));
    ++restored;
  }
  for (const SessionCursor& cursor : session_cursors_) {
    for (Tab& tab : tabs_) {
      if (absolute_path(tab.doc->path()) != cursor.path) continue;
      tab.view->goto_position(cursor.row, cursor.col);
      if (cursor.selected) tab.view->select_range(cursor.anchor, tab.view->cursor_offset());
      tab.view->set_scroll_row(cursor.scroll);
    }
  }
  if (session_active_ >= 0 && !tabs_.empty())
    active_ = std::clamp(session_active_, 0, static_cast<int>(tabs_.size()) - 1);
  if (session_split_ >= 0 && session_split_ < static_cast<int>(tabs_.size()) &&
      session_split_ != active_) {
    split_tab_ = session_split_;
    split_h_ = session_split_h_;
    focus_right_ = session_focus_right_;
  } else {
    split_tab_ = -1;
    split_h_ = false;
    focus_right_ = false;
  }
  layout_views();
  if (restored > 0) notify("已恢复 " + std::to_string(restored) + " 个未保存文档");
}

void Workspace::move_tab(int from, int to) {
  if (from == to || from < 0 || to < 0) return;
  if (from >= static_cast<int>(tabs_.size()) || to >= static_cast<int>(tabs_.size())) return;
  if (tabs_[static_cast<size_t>(from)].pinned) return;
  int first_unpinned = 0;
  while (first_unpinned < static_cast<int>(tabs_.size()) &&
         tabs_[static_cast<size_t>(first_unpinned)].pinned)
    ++first_unpinned;
  to = std::max(to, std::min(first_unpinned, static_cast<int>(tabs_.size()) - 1));
  Tab moved = std::move(tabs_[static_cast<size_t>(from)]);
  tabs_.erase(tabs_.begin() + from);
  tabs_.insert(tabs_.begin() + to, std::move(moved));
  active_ = to;
  // 右组记住的是文件而不是下标：拖拽会让下标整体位移，必须同步修正。
  if (split_tab_ == from)
    split_tab_ = to;
  else if (from < split_tab_ && split_tab_ <= to)
    --split_tab_;
  else if (to <= split_tab_ && split_tab_ < from)
    ++split_tab_;
  lsp_dirty_ = true;
}

Workspace::Tab* Workspace::active() {
  const int i = split_on() && focus_right_ ? split_tab_ : active_;
  return (i >= 0 && i < static_cast<int>(tabs_.size())) ? &tabs_[static_cast<size_t>(i)] : nullptr;
}

const Workspace::Tab* Workspace::active() const {
  const int i = split_on() && focus_right_ ? split_tab_ : active_;
  return (i >= 0 && i < static_cast<int>(tabs_.size())) ? &tabs_[static_cast<size_t>(i)] : nullptr;
}

void Workspace::toggle_split() {
  if (split_tab_ >= 0) {
    split_tab_ = -1;
    split_h_ = false;
    focus_right_ = false;
    layout_views();
    return;
  }
  if (tabs_.size() < 2) {
    notify("至少打开两个文件才能分屏");
    return;
  }
  split_tab_ = (active_ + 1) % static_cast<int>(tabs_.size());
  focus_right_ = false;
  layout_views();
}

Rect Workspace::panel_box() const {
  if (panel_right_) {
    if (!panel_visible_) return Rect{};
    return Rect{content_right_ - panel_w_, editor_top_, panel_w_, h_ - editor_top_};
  }
  if (bottom_h_ <= 0) return Rect{};
  return Rect{editor_x_, h_ - bottom_h_, content_right_ - editor_x_, bottom_h_};
}

Rect Workspace::panel_body() const {
  const Rect box = panel_box();
  return Rect{box.x, box.y + bottom_tab_h(), box.w, std::max(0.0, box.h - bottom_tab_h())};
}

void Workspace::toggle_sidebar_right() {
  sidebar_right_ = !sidebar_right_;
  layout_views();
}

void Workspace::toggle_panel_right() {
  panel_right_ = !panel_right_;
  if (panel_right_) panel_max_ = false;
  layout_views();
}

void Workspace::swap_groups() {
  if (!split_on() || tabs_.size() < 2) return;
  std::swap(tabs_[static_cast<size_t>(active_)], tabs_[static_cast<size_t>(split_tab_)]);
  layout_views();
}

void Workspace::toggle_split_down() {
  if (split_tab_ >= 0 && split_h_) {
    split_tab_ = -1;
    split_h_ = false;
    focus_right_ = false;
    layout_views();
    return;
  }
  if (tabs_.size() < 2) {
    notify("至少打开两个文件才能分屏");
    return;
  }
  if (split_tab_ < 0) split_tab_ = (active_ + 1) % static_cast<int>(tabs_.size());
  split_h_ = true;
  focus_right_ = false;
  layout_views();
}

void Workspace::add_tab(core::Document doc, bool preview) {
  if (!doc.path().empty() && !root_dir_.empty()) {
    std::error_code ec;
    std::string key = std::filesystem::relative(doc.path(), root_dir_, ec).string();
    if (ec || key.empty()) key = std::filesystem::path(doc.path()).filename().string();
    std::replace(key.begin(), key.end(), '/', '_');
    doc.set_history_dir(root_dir_ + "/.quanta/history/" + key);
  }
  Tab t;
  t.doc = std::make_unique<core::Document>(std::move(doc));
  t.view = std::make_unique<EditorView>(*t.doc, *theme_);
  t.view->set_metrics(adv_, adv_wide_, lh_, asc_);
  t.view->set_show_numbers(settings_.line_numbers());
  t.view->set_status_visible(!status_hidden_);
  t.view->set_indent_width(settings_.indent());
  t.view->set_use_tabs(settings_.use_tabs());
  t.view->set_word_wrap(settings_.wrap());
  t.view->set_indent_guides(settings_.indent_guides());
  t.view->set_render_whitespace(settings_.render_whitespace());
  t.view->set_folds(folds_on_ && t.doc->line_count() <= kFoldLineLimit);
  t.view->resize(std::max(80, w_ - static_cast<int>(editor_x_)),
                 std::max(40, h_ - static_cast<int>(editor_top_)));
  t.preview = preview;
  // 预览标签只占一个位置：已经有预览标签时直接把它换成新文件
  if (preview) {
    for (size_t i = 0; i < tabs_.size(); ++i) {
      if (tabs_[i].preview) {
        tabs_[i] = std::move(t);
        active_ = static_cast<int>(i);
        return;
      }
    }
  }
  tabs_.push_back(std::move(t));
  active_ = static_cast<int>(tabs_.size()) - 1;
}

namespace {

std::string lower_ext(const std::string& path) {
  const size_t dot = path.rfind('.');
  if (dot == std::string::npos) return {};
  std::string ext = path.substr(dot);
  for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  return ext;
}

std::string read_binary(const std::string& path) {
  std::ifstream in(io_path(path), std::ios::binary);
  if (!in) return {};
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// JPEG 解码成 cairo 的 ARGB32 内存布局（小端是 BGRA）。
bool decode_jpeg(const std::string& path, std::vector<unsigned char>& out, int& w, int& h) {
  const std::string bytes = read_binary(path);
  if (bytes.empty()) return false;
  jpeg_decompress_struct info;
  jpeg_error_mgr err;
  info.err = jpeg_std_error(&err);
  jpeg_create_decompress(&info);
  jpeg_mem_src(&info, reinterpret_cast<const unsigned char*>(bytes.data()),
               static_cast<unsigned long>(bytes.size()));
  if (jpeg_read_header(&info, TRUE) != JPEG_HEADER_OK) {
    jpeg_destroy_decompress(&info);
    return false;
  }
  info.out_color_space = JCS_RGB;
  jpeg_start_decompress(&info);
  w = static_cast<int>(info.output_width);
  h = static_cast<int>(info.output_height);
  const int comps = info.output_components;
  if (w <= 0 || h <= 0 || comps < 3) {
    jpeg_destroy_decompress(&info);
    return false;
  }
  std::vector<unsigned char> rgb(static_cast<size_t>(w) * static_cast<size_t>(h) *
                                 static_cast<size_t>(comps));
  while (info.output_scanline < info.output_height) {
    unsigned char* row = rgb.data() + static_cast<size_t>(info.output_scanline) *
                                         static_cast<size_t>(w) * static_cast<size_t>(comps);
    jpeg_read_scanlines(&info, &row, 1);
  }
  jpeg_finish_decompress(&info);
  jpeg_destroy_decompress(&info);
  const size_t pixels = static_cast<size_t>(w) * static_cast<size_t>(h);
  out.resize(pixels * 4);
  for (size_t i = 0; i < pixels; ++i) {
    out[i * 4 + 0] = rgb[i * comps + 2];
    out[i * 4 + 1] = rgb[i * comps + 1];
    out[i * 4 + 2] = rgb[i * comps + 0];
    out[i * 4 + 3] = 255;
  }
  return true;
}

bool decode_webp(const std::string& path, std::vector<unsigned char>& out, int& w, int& h) {
  const std::string bytes = read_binary(path);
  if (bytes.empty()) return false;
  int dw = 0, dh = 0;
  unsigned char* data = WebPDecodeBGRA(reinterpret_cast<const uint8_t*>(bytes.data()),
                                      bytes.size(), &dw, &dh);
  if (!data) return false;
  if (dw <= 0 || dh <= 0) {
    WebPFree(data);
    return false;
  }
  w = dw;
  h = dh;
  out.assign(data, data + static_cast<size_t>(dw) * static_cast<size_t>(dh) * 4);
  WebPFree(data);
  return true;
}

}  // namespace

void Workspace::load_image_preview(Tab& t, const std::string& path) {
  const std::string ext = lower_ext(path);
  if (ext == ".jpg" || ext == ".jpeg" || ext == ".webp") {
    std::vector<unsigned char> pixels;
    int iw = 0, ih = 0;
    const bool ok = ext == ".webp" ? decode_webp(path, pixels, iw, ih)
                                   : decode_jpeg(path, pixels, iw, ih);
    if (ok && iw > 0 && ih > 0) {
      t.image = std::move(pixels);
      t.image_w = iw;
      t.image_h = ih;
    }
    return;
  }
  cairo_surface_t* surface = cairo_image_surface_create_from_png(path.c_str());
  if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy(surface);
    return;
  }
  const int iw = cairo_image_surface_get_width(surface);
  const int ih = cairo_image_surface_get_height(surface);
  const int stride = cairo_image_surface_get_stride(surface);
  const unsigned char* data = cairo_image_surface_get_data(surface);
  if (iw > 0 && ih > 0 && data) {
    t.image.resize(static_cast<size_t>(stride) * static_cast<size_t>(ih));
    std::memcpy(t.image.data(), data, t.image.size());
    t.image_w = iw;
    t.image_h = ih;
  }
  cairo_surface_destroy(surface);
}

void Workspace::draw_tab_image(Painter& p, const Tab& t, double x, double y, double w, double h) {
  if (t.image.empty() || t.image_w <= 0 || t.image_h <= 0 || w <= 0 || h <= 0) return;
  const double pad = 18;
  const double avail_w = std::max(1.0, w - pad * 2);
  const double avail_h = std::max(1.0, h - pad * 2 - 18);
  const double scale = std::min(1.0, std::min(avail_w / t.image_w, avail_h / t.image_h));
  const double dw = t.image_w * scale;
  const double dh = t.image_h * scale;
  const Rect dst{x + (w - dw) / 2, y + 18 + (avail_h - dh) / 2, dw, dh};
  p.frame({dst.x - 1, dst.y - 1, dst.w + 2, dst.h + 2}, theme_->hairline, 1.0);
  p.image(dst, t.image.data(), t.image_w, t.image_h);
  const std::string cap = t.doc->name() + "    " + std::to_string(t.image_w) + " × " +
                          std::to_string(t.image_h) + "    " +
                          std::to_string(static_cast<int>(scale * 100 + 0.5)) + "%";
  p.text(dst.x, dst.y - 7, cap, theme_->text_secondary);
}

// 含 NUL 的前 4KB 就当二进制——VS Code 也不把这种文件塞进文本缓冲区
static bool looks_binary(const std::string& path) {
  std::ifstream in(io_path(path), std::ios::binary);
  if (!in) return false;
  char buf[4096];
  in.read(buf, sizeof buf);
  const std::streamsize n = in.gcount();
  return std::find(buf, buf + n, '\0') != buf + n;
}

void Workspace::open_path(const std::string& path, bool preview) {
  ensure_root(path);
  for (size_t i = 0; i < tabs_.size(); ++i) {
    if (same_path(tabs_[i].doc->path(), path)) {
      active_ = static_cast<int>(i);
      if (!preview) tabs_[i].preview = false;
      return;
    }
  }
  const std::string ext = lower_ext(path);
  const bool image = ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".webp";
  if (image) {
    core::Document image_doc = core::Document::blank();
    image_doc.set_path(path);
    image_doc.set_read_only(true);
    add_tab(std::move(image_doc), preview);
    if (Tab* t = active()) load_image_preview(*t, path);
  } else if (std::filesystem::exists(path) && looks_binary(path)) {
    core::Document bin_doc = core::Document::blank();
    bin_doc.set_path(path);
    bin_doc.set_read_only(true);
    add_tab(std::move(bin_doc), preview);
    notify("二进制文件，编辑器里打不开：" + std::filesystem::path(path).filename().string());
  } else if (std::filesystem::exists(path)) {
    add_tab(core::Document::open(path), preview);
  } else {
    // 和 VS Code 一样：打开一个还不存在的路径就当新建，保存时才落盘
    core::Document blank_doc = core::Document::blank();
    blank_doc.set_path(path);
    add_tab(std::move(blank_doc), preview);
  }
  refresh_git_marks();
  // 重开有历史诊断的文件时立即恢复下划线，不必等服务器下一轮推送。
  apply_problem_marks();
  const std::string full = absolute_path(path);
  erase_same_path(recent_paths_, full);
  recent_paths_.insert(recent_paths_.begin(), full);
  if (recent_paths_.size() > 15) recent_paths_.resize(15);
  touch_recent_file(full);
  save_settings();
}

void Workspace::toggle_repl() {
  if (!repl_) {
    panel_.set_visible(true);
    panel_.set_title("Python 交互");
    panel_.append("当前平台没有接进程宿主，无法启动交互式解释器\n");
    return;
  }
  if (!repl_->running()) {
    const std::string ipydir = core::cache_dir() + "/ipython";
    // --simple-prompt 才用纯文本提示符；不确认退出，关窗口时直接杀
    const std::string cmd = python_utf8_env() + core::shell::env_prefix("IPYTHONDIR", ipydir) +
                            std::string(core::shell::kIpython) +
                            " --simple-prompt --no-banner --no-confirm-exit";
    panel_.set_title("Python 交互");
    panel_.clear();
    panel_.set_visible(true);
    panel_.append("$ " + cmd + "\n\n");
    repl_->start(cmd);
  }
  repl_on_ = true;
  repl_focus_ = true;  // 显式打开 REPL 才接管键盘；发送选中代码不会抢焦点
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
    repl_focus_ = false;
    lsp_dirty_ = true;
  }
}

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

void Workspace::send_to_repl() {
  Tab* t = active();
  if (!t) return;
  if (!repl_ || !repl_->running()) {
    toggle_repl();
    if (!repl_ || !repl_->running()) return;
  }
  // 发送代码是为了继续在编辑器里写，不把键盘焦点切到 REPL。
  repl_focus_ = false;
  std::string text = t->view->selection_text();
  if (text.empty()) {
    const int row = t->view->cursor_row();
    const size_t begin = t->doc->line_begin(row);
    const size_t end = t->doc->line_end(row);
    text = t->doc->text().substr(begin, end - begin);
  }
  if (text.empty()) return;
  // 多行交给 exec()，省得往交互式解释器里一行行喂缩进
  repl_input_ = text.find('\n') != std::string::npos ? "exec(" + quote_for_python(text) + ")"
                                                      : text;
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
      repl_focus_ = false;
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

void Workspace::draw_repl_input(Painter& p) {
  if (!repl_on_ || !panel_.visible()) return;
  const double ph = panel_.height();
  const double top = h_ - ph;
  const double tx = editor_x_ + 150;
  if (tx > w_ - 20) return;
  p.fill({tx - 8, top + 2, w_ - tx - 4, OutputPanel::kHeaderH - 4}, theme_->sidebar);
  const std::string shown = "> " + repl_input_;
  p.text(tx, top + 18, shown, theme_->text_primary);
  const double cx = tx + p.text_width(shown);
  p.fill({cx + 1, top + 6, 1.5, lh_ - 4}, theme_->accent);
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
      row.name = std::filesystem::path(path).filename().string();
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
  if (!t) return;
  toggle_breakpoint_at(t->view->cursor_row() + 1);
}

void Workspace::toggle_breakpoint_at(int line) {
  Tab* t = active();
  if (!t) return;
  const std::string path = absolute_path(t->doc->path());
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
}

void Workspace::set_condition_breakpoint() {
  Tab* t = active();
  if (!t) return;
  const std::string path = absolute_path(t->doc->path());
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
  });
}

void Workspace::toggle_exception_breakpoints(int which) {
  bool& flag = which == 1 ? exc_caught_ : exc_uncaught_;
  flag = !flag;
  debug_panel_.set_exception_flags(exc_uncaught_, exc_caught_);
  if (dap_ && debug_active_) {
    std::vector<std::string> filters;
    if (exc_uncaught_) filters.push_back("uncaught");
    if (exc_caught_) filters.push_back("caught");
    dap_->set_exception_breakpoints(filters);
  }
  panel_.set_visible(true);
  panel_.append(std::string(which == 1 ? "已捕获" : "未捕获") + "异常断点：" +
                (flag ? "开\n" : "关\n"));
  layout_views();
}

void Workspace::set_logpoint() {
  Tab* t = active();
  if (!t) return;
  const std::string path = absolute_path(t->doc->path());
  const int line = t->view->cursor_row() + 1;
  prompt_.open("日志点消息（用 {表达式} 插值）", "", [this, path, line](const std::string& msg) {
    if (msg.empty()) return;
    breakpoints_[path].insert(line);
    bp_logs_[path][line] = msg;
    if (debug_active_) dap_->set_breakpoints(to_shadow_path(path), dap_points(path));
    refresh_breakpoints();
    lsp_dirty_ = true;
  });
}

void Workspace::setup_ascii_alias(const std::string& real_root) {
  alias_real_root_.clear();
  alias_shadow_root_.clear();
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
  if (alias_shadow_root_.empty() || path.empty()) return path;
  const std::string full = slash_path(absolute_path(path));
  if (!path_prefix_ci(full, alias_real_root_)) return path;
  return alias_shadow_root_ + full.substr(alias_real_root_.size());
}

std::string Workspace::from_shadow_path(const std::string& path) const {
  if (alias_shadow_root_.empty() || path.empty()) return path;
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
  panel_.set_visible(true);
  panel_.set_title("调试");
  panel_.clear();
  panel_.append("附加到 " + host + ":" + std::to_string(port) + "\n");
  if (!dap_attach_(*dap_, host, port)) {
    panel_.append("连接失败：目标是否已 debugpy.listen？\n");
    if (dap_reset_transport_) dap_reset_transport_(*dap_);
    layout_views();
    return;
  }
  Tab* t = active();
  const std::string path = t ? absolute_path(t->doc->path()) : std::string();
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
  if (root.empty() && t && !t->doc->path().empty())
    root = from_path(to_path(absolute_path(t->doc->path())).parent_path());
  if (root.empty()) {
    notify("没有工作区，无法读取 .vscode/launch.json");
    return;
  }
  std::ifstream in(io_path(root + "/.vscode/launch.json"));
  if (!in) {
    notify("没有找到 .vscode/launch.json");
    return;
  }
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  std::string err;
  const core::Json json = core::Json::parse(text, &err);
  const core::Json* list = json.find("configurations");
  if (!err.empty() || !list || !list->array_items() || list->array_items()->empty()) {
    notify("launch.json 没有可用配置");
    return;
  }
  std::vector<Picker::Item> items;
  int unnamed = 0;
  for (const core::Json& cfg : *list->array_items()) {
    if (!cfg.is_object()) continue;
    const core::Json* name = cfg.find("name");
    const core::Json* type = cfg.find("type");
    Picker::Item item;
    item.label = name && name->is_string() && !name->str().empty()
                     ? name->str()
                     : "未命名配置 " + std::to_string(++unnamed);
    item.detail = type && type->is_string() ? type->str() : "未指定 type";
    const std::string chosen = item.label;
    item.run = [this, chosen] {
      debug_config_name_ = chosen;
      debug_start_or_continue();
    };
    items.push_back(std::move(item));
  }
  if (items.empty()) {
    notify("launch.json 没有可用配置");
    return;
  }
  picker_.open("选择调试配置", std::move(items));
}

void Workspace::debug_start_or_continue() {
  if (debug_active_ && dap_) {
    if (debug_paused_) {
      debug_paused_ = false;
      dap_->continue_();
    }
    return;
  }
  if (debug_after_build_) {
    panel_.set_visible(true);
    panel_.append("调试前置任务或编译仍在运行，请先等待完成或停止\n");
    layout_views();
    return;
  }
  if (!dap_) {
    panel_.set_visible(true);
    panel_.set_title("调试");
    panel_.append("当前平台没有接调试客户端\n");
    return;
  }
  Tab* t = active();
  if (!t) return;
  const bool skip_prelaunch = debug_skip_prelaunch_;
  debug_skip_prelaunch_ = false;
  // 调试跑的是磁盘上的文件，先落盘，免得调的是旧代码（和 Ctrl+F5 一个规矩）
  if (!t->doc->path().empty() && t->doc->dirty() && !save_document(*t)) return;
  const std::string path = absolute_path(t->doc->path());
  const std::string ext = from_path(to_path(path).extension());
  // .vscode/launch.json：优先匹配当前语言，再读取 program / args / env / cwd / stopOnEntry
  const std::string fdir = from_path(to_path(path).parent_path());
  const std::string lroot = root_dir_.empty() ? fdir : root_dir_;
  std::string cfg_program, cfg_cwd, cfg_prelaunch, cfg_stop = "false";
  std::string cfg_request = "launch", cfg_host = "127.0.0.1";
  int cfg_port = 0;
  std::vector<std::string> cfg_args;
  std::vector<std::pair<std::string, std::string>> cfg_env;
  {
    std::ifstream in(io_path(lroot + "/.vscode/launch.json"));
    if (in) {
      std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      std::string err;
      const core::Json json = core::Json::parse(text, &err);
      if (!err.empty()) {
        panel_.set_visible(true);
        panel_.set_title("调试");
        panel_.clear();
        panel_.append("launch.json 解析失败：" + err + "\n");
        notify("launch.json 解析失败，请修正后再启动调试");
        layout_views();
        return;
      }
      const core::Json* list = json.find("configurations");
      if (list && list->array_items() && !list->array_items()->empty()) {
        const core::Json* selected = &list->array_items()->front();
        bool named_selected = false;
        if (!debug_config_name_.empty()) {
          for (const core::Json& candidate : *list->array_items()) {
            const core::Json* name = candidate.find("name");
            if (name && name->is_string() && name->str() == debug_config_name_) {
              selected = &candidate;
              named_selected = true;
              break;
            }
          }
        }
        // 兼容常见的多语言 launch.json；旧配置没写 type 时仍沿用第一项。
        if (!named_selected)
        for (const core::Json& candidate : *list->array_items()) {
          const core::Json* type = candidate.find("type");
          if (!type || !type->is_string()) continue;
          const bool python = type->str() == "python" || type->str() == "debugpy";
          const bool cpp = type->str() == "cppdbg" || type->str() == "gdb" ||
                           type->str() == "cppvsdbg";
          if ((ext == ".py" && python) || (ext != ".py" && cpp)) {
            selected = &candidate;
            break;
          }
        }
        const core::Json& cfg = *selected;
        const std::string folder = from_path(
            std::filesystem::absolute(to_path(lroot)).lexically_normal());
        const std::string folder_name = from_path(to_path(folder).filename());
        const std::string base = from_path(to_path(path).filename());
        const std::string stem = from_path(to_path(path).stem());
        auto expand = [&](std::string v) {
          const std::pair<const char*, const std::string*> vars[] = {
              {"${workspaceFolder}", &folder},
              {"${workspaceFolderBasename}", &folder_name},
              {"${fileDirname}", &fdir},
              {"${fileBasenameNoExtension}", &stem},
              {"${fileBasename}", &base},
              {"${fileExtname}", &ext},
              {"${file}", &path}};
          for (const auto& [key, value] : vars) {
            for (size_t at = v.find(key); at != std::string::npos; at = v.find(key))
              v.replace(at, std::string(key).size(), *value);
          }
          return v;
        };
        if (const core::Json* v = cfg.find("program"); v && v->is_string())
          cfg_program = expand(v->str());
        if (const core::Json* v = cfg.find("request"); v && v->is_string())
          cfg_request = v->str();
        if (const core::Json* v = cfg.find("connect"); v && v->is_object()) {
          if (const core::Json* h = v->find("host"); h && h->is_string()) cfg_host = h->str();
          if (const core::Json* p = v->find("port")) {
            if (p->is_number()) cfg_port = static_cast<int>(p->number());
            if (p->is_string()) {
              try { cfg_port = std::stoi(p->str()); } catch (...) { cfg_port = 0; }
            }
          }
        }
        if (cfg_port <= 0) {
          if (const core::Json* p = cfg.find("port"); p && p->is_number())
            cfg_port = static_cast<int>(p->number());
        }
        if (const core::Json* v = cfg.find("cwd"); v && v->is_string()) cfg_cwd = expand(v->str());
        if (const core::Json* v = cfg.find("preLaunchTask"); v && v->is_string())
          cfg_prelaunch = v->str();
        if (const core::Json* v = cfg.find("stopOnEntry"); v && v->is_bool())
          cfg_stop = v->boolean() ? "true" : "false";
        if (const core::Json* v = cfg.find("args"); v && v->array_items())
          for (const core::Json& a : *v->array_items())
            if (a.is_string()) cfg_args.push_back(expand(a.str()));
        if (const core::Json* v = cfg.find("envFile"); v && v->is_string()) {
          std::string env_path = expand(v->str());
          if (!to_path(env_path).is_absolute())
            env_path = from_path(to_path(lroot) / to_path(env_path));
          std::ifstream env_in(io_path(env_path));
          std::string line;
          while (std::getline(env_in, line)) {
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
            cfg_env.emplace_back(key, value);
          }
        }
        if (const core::Json* v = cfg.find("env"); v && v->object_items())
          for (const auto& [k, val] : *v->object_items())
            if (val.is_string()) cfg_env.emplace_back(k, expand(val.str()));
      }
    }
  }
  const bool supported = ext == ".py" || ext == ".cpp" || ext == ".cc" || ext == ".cxx" || ext == ".c";
  if (!supported) {
    panel_.set_visible(true);
    panel_.set_title("调试");
    panel_.append("暂不支持调试 " + ext + " 文件\n");
    return;
  }
  if (ext == ".py" && cfg_request == "attach") {
    if (cfg_port <= 0) {
      panel_.set_visible(true);
      panel_.set_title("调试");
      panel_.append("launch.json 的 attach 配置缺少 connect.port（或 port）\n");
      return;
    }
    debug_attach_python(cfg_host + ":" + std::to_string(cfg_port));
    return;
  }
  // gdb 的 DAP 和 MinGW 的 ld 只认系统代码页路径：非 ASCII 工程用 ASCII 影子目录来跑。
  // debugpy 按 UTF-8 处理路径，Python 调试不需要（也不能）走影子。
  if (ext != ".py")
    setup_ascii_alias(path_inside(path, root_dir_) ? root_dir_ : fdir);
  else
    setup_ascii_alias("");
  if (!cfg_prelaunch.empty() && !skip_prelaunch) {
    if (!start_prelaunch_task(cfg_prelaunch)) return;
    debug_after_build_ = true;
    debug_skip_prelaunch_ = true;
    return;
  }
  std::string command;
  std::string program = path;
  if (ext == ".py") {
    command = python_launcher(lroot) + " -m debugpy.adapter";
    if (!cfg_program.empty()) program = cfg_program;
  } else if (ext == ".cpp" || ext == ".cc" || ext == ".cxx" || ext == ".c") {
    const std::string stem = from_path(to_path(path).stem());
    // 和 Ctrl+B 一致：可执行文件放在源文件旁的 .quanta/ 里；launch.json 可另行指定
    program = cfg_program.empty()
                  ? from_path(to_path(path).parent_path() / ".quanta" /
                              core::shell::exe_name(stem))
                  : cfg_program;
    // 没有可执行文件、或者它比源文件还旧：先编译，成功后再起调试（相当于 preLaunchTask）
    std::error_code bec;
    const bool missing = !std::filesystem::exists(io_path(program));
    const bool stale =
        !missing && std::filesystem::last_write_time(io_path(path), bec) >
                        std::filesystem::last_write_time(io_path(program), bec);
    if (missing || stale) {
      const std::string qp = shell_quote(path);
      if (process_running()) {
        panel_.set_visible(true);
        panel_.append("已有命令仍在运行，请先停止后再启动调试\n");
        layout_views();
        return;
      }
      if (!proc_) {
        panel_.set_visible(true);
        panel_.set_title("调试");
        panel_.append("找不到可执行文件 " + program + "\n请先用 Ctrl+B 编译（带调试符号）\n");
        return;
      }
      const std::filesystem::path bin_dir = std::filesystem::path(path).parent_path() / ".quanta";
      ensure_dir(bin_dir);
      std::string cmd;
      const std::string shadow_dir = to_shadow_path(fdir);
      if (!alias_shadow_root_.empty() && slash_path(shadow_dir) != slash_path(fdir)) {
        // 在 ASCII 影子目录里用相对名编译：g++/ld 不会拿到非 ASCII 参数。
        const std::string rel_src = from_path(to_path(path).filename());
        const std::string rel_exe = ".quanta/" + from_path(core::shell::exe_name(stem));
        cmd = compiler_temp_env(to_path(shadow_dir)) + std::string(core::shell::kCxx) +
              " -std=c++20 -O0 -g -Wall -Wextra -fdiagnostics-color=always -o " +
              shell_quote(rel_exe) + " " + shell_quote(rel_src);
        cmd = core::shell::in_dir(shadow_dir, cmd);
      } else {
        cmd = compiler_temp_env(bin_dir) + std::string(core::shell::kCxx) +
              " -std=c++20 -O0 -g -Wall -Wextra -fdiagnostics-color=always -o " +
              shell_quote(program) + " " + qp;
      }
      last_compile_real_dir_ = fdir;
      panel_.set_visible(true);
      panel_.set_title("编译 · " + std::filesystem::path(path).filename().string());
      panel_.clear();
      last_exit_ = -1;
      problem_carry_.clear();
      panel_.append("$ " + cmd + "\n\n");
      debug_after_build_ = true;
      debug_skip_prelaunch_ = !cfg_prelaunch.empty();
      try {
        proc_->start(cmd);
      } catch (const std::exception& e) {
        debug_after_build_ = false;
        debug_skip_prelaunch_ = false;
        panel_.append(std::string("启动编译失败: ") + e.what() + "\n");
      }
      layout_views();
      lsp_dirty_ = true;
      return;
    }
    command = std::string(core::shell::kGdb) + " -q --interpreter=dap";
  }

  if (!cfg_program.empty())
    program = from_path(to_path(cfg_program).lexically_normal().make_preferred());
  panel_.set_visible(true);
  panel_.set_title("调试");
  panel_.clear();
  panel_.append("$ " + command + "\n");
  panel_.append("启动 " + program + "\n\n");
  const std::string cwd = cfg_cwd.empty() ? fdir : cfg_cwd;
  std::string launch_program = program;
  std::string launch_cwd = cwd;
  if (!alias_shadow_root_.empty()) {
    launch_program = to_shadow_path(program);
    launch_cwd = to_shadow_path(cwd);
    panel_.append("非 ASCII 路径：通过 ASCII 影子目录启动调试\n");
  }
  if (ext != ".py" && (has_non_ascii(launch_program) || has_non_ascii(launch_cwd))) {
    panel_.append("提示：无法为非 ASCII 路径创建 ASCII 影子，gdb 可能启动失败；"
                  "把工程或可执行文件移到纯 ASCII 路径可绕开。\n");
  }
  if (dap_reset_transport_) dap_reset_transport_(*dap_);
  if (!dap_->start(command, launch_cwd)) {
    panel_.append("启动调试适配器失败，请检查 gdb／debugpy 是否可用\n");
    debug_stop();
    return;
  }
  dap_->launch(launch_program, launch_cwd, cfg_stop, cfg_args, cfg_env);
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

void Workspace::debug_stop() {
  if (dap_ && debug_active_) dap_->stop();
  end_debug_session("");
}

void Workspace::debug_restart() {
  // 没在调试就等同 F5；在调试则停掉、切回那次的文件再重起（VS Code 的 Ctrl+Shift+F5）
  if (!debug_active_ || debug_source_path_.empty()) {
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
  std::vector<std::string> filters;
  if (exc_uncaught_) filters.push_back("uncaught");
  if (exc_caught_) filters.push_back("caught");
  dap_->set_exception_breakpoints(filters);
  dap_->configuration_done();
}

void Workspace::debug_on_stopped(const std::string& reason) {
  debug_paused_ = true;
  eval_queue_.clear();
  manual_evals_ = 0;
  panel_.set_visible(true);
  if (!reason.empty()) panel_.append("[停住: " + reason + "]\n");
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
  panel_.append("栈顶 " + top.name + " @ " + top.path + ":" + std::to_string(top.line) + "\n");
  if (!top.path.empty()) {
    open_or_focus(top.path);
    if (Tab* t = active()) {
      t->view->goto_position(top.line - 1, 0);
      t->view->set_debug_row(top.line - 1);
      debug_row_ = top.line - 1;
      debug_path_ = absolute_path(top.path);
    }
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
  if (index < 0 || index >= static_cast<int>(frames_.size())) return;
  const core::DapFrame& f = frames_[static_cast<size_t>(index)];
  if (f.path.empty()) return;
  open_or_focus(f.path);
  if (Tab* t = active()) {
    t->view->goto_position(f.line - 1, 0);
    t->view->set_debug_row(f.line - 1);
    debug_row_ = f.line - 1;
    debug_path_ = absolute_path(f.path);
  }
  lsp_dirty_ = true;
}

void Workspace::debug_show_value(const std::string& value) {
  if (manual_evals_ > 0) {
    --manual_evals_;
    panel_.append(value + "\n");
    panel_.set_visible(true);
    lsp_dirty_ = true;
    return;
  }
  if (!eval_queue_.empty()) {
    watch_vals_[eval_queue_.front()] = value;
    eval_queue_.pop_front();
    refresh_watches();
    return;
  }
  panel_.append(value + "\n");
  panel_.set_visible(true);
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
  debug_panel_.set_variables(vars);
  if (Tab* t = active()) {
    std::string inline_text;
    for (size_t i = 0; i < vars.size() && i < 4; ++i) {
      if (!inline_text.empty()) inline_text += ", ";
      inline_text += vars[i].name + " = " + vars[i].value;
    }
    if (vars.size() > 4) inline_text += ", …";
    if (!inline_text.empty()) t->view->set_inline_value(debug_row_, inline_text);
  }
  if (vars.empty()) return;
  for (const core::DapVar& v : vars) {
    std::string line = "  " + v.name;
    if (!v.type.empty()) line += " : " + v.type;
    line += " = " + v.value;
    panel_.append(line + "\n");
  }
  lsp_dirty_ = true;
}

void Workspace::debug_on_continued() {
  debug_paused_ = false;
  eval_queue_.clear();
  manual_evals_ = 0;
  for (Tab& t : tabs_) {
    t.view->set_debug_row(-1);
    t.view->clear_inline_value();
  }
  debug_row_ = -1;
  lsp_dirty_ = true;
}

void Workspace::end_debug_session(const std::string& note) {
  debug_active_ = false;
  debug_paused_ = false;
  debug_row_ = -1;
  frames_.clear();
  vars_.clear();
  eval_queue_.clear();
  manual_evals_ = 0;
  debug_panel_.clear();
  for (Tab& t : tabs_) {
    t.view->set_debug_row(-1);
    t.view->clear_inline_value();
  }
  if (!note.empty()) {
    panel_.set_visible(true);
    panel_.append("\n[" + note + "]\n");
  }
  lsp_dirty_ = true;
}

void Workspace::debug_on_terminated() { end_debug_session("调试会话结束"); }

void Workspace::debug_on_adapter_exit() {
  // 不是正常结束，必须让用户知道刚才那次调试已经不在了，否则 F5/单步全都没有反应。
  const bool was_active = debug_active_;
  end_debug_session("调试适配器已退出，调试会话已结束");
  if (was_active) notify("调试适配器意外退出；调试状态已复位，按 F5 可重新启动");
}

void Workspace::debug_output(const std::string& text) {
  panel_.append(text);
  lsp_dirty_ = true;
}

void Workspace::debug_log(const std::string& text) {
  panel_.append("[dap] " + text + "\n");
  lsp_dirty_ = true;
}

void Workspace::open_or_focus(const std::string& path, bool preview) {
  settings_.close();
  for (size_t i = 0; i < tabs_.size(); ++i) {
    if (same_path(tabs_[i].doc->path(), path)) {
      active_ = static_cast<int>(i);
      // 从文件树单击是预览，走命令面板/跳转之类打开则把预览标签转正
      if (!preview) tabs_[i].preview = false;
      return;
    }
  }
  open_path(path, preview);
}

void Workspace::new_blank() {
  settings_.close();
  ensure_root("");
  add_tab(core::Document::blank());
}

void Workspace::close_active() {
  int i = split_on() && focus_right_ ? split_tab_ : active_;
  if (i < 0 || i >= static_cast<int>(tabs_.size())) return;
  // 固定标签按 Ctrl+W 不关，改关它右边第一个没固定的（没有就找左边）
  if (tabs_[static_cast<size_t>(i)].pinned) {
    int next = -1;
    for (int k = i + 1; k < static_cast<int>(tabs_.size()) && next < 0; ++k)
      if (!tabs_[static_cast<size_t>(k)].pinned) next = k;
    for (int k = 0; k < i && next < 0; ++k)
      if (!tabs_[static_cast<size_t>(k)].pinned) next = k;
    if (next < 0) return;
    i = next;
  }
  close_tabs({i});
}

void Workspace::close_tabs(std::vector<int> idxs) {
  if (idxs.empty()) return;
  std::vector<int> dirty;
  for (const int i : idxs)
    if (i >= 0 && i < static_cast<int>(tabs_.size()) &&
        tabs_[static_cast<size_t>(i)].doc->dirty())
      dirty.push_back(i);
  if (dirty.empty()) {
    do_close_tabs(std::move(idxs));
    return;
  }
  const std::string name = tabs_[static_cast<size_t>(dirty[0])].doc->name();
  const std::string what =
      dirty.size() == 1 ? "「" + (name.empty() ? std::string("未命名") : name) + "」有改动没保存"
                        : "有 " + std::to_string(dirty.size()) + " 个文件没保存";
  ctx_.open(editor_x_ + 40, menu_h() + 30,
            {{what + "：保存并关闭", [this, idxs] { save_then_close(idxs); }},
             {"不保存，直接关闭", [this, idxs] { do_close_tabs(idxs); }},
             {"取消", [] {}}});
}

void Workspace::do_close_tabs(std::vector<int> idxs) {
  idxs.erase(std::remove_if(idxs.begin(), idxs.end(),
                            [this](int i) {
                              return i >= 0 && i < static_cast<int>(tabs_.size()) &&
                                     tabs_[static_cast<size_t>(i)].pinned;
                            }),
             idxs.end());
  if (idxs.empty()) return;
  std::sort(idxs.begin(), idxs.end());
  idxs.erase(std::unique(idxs.begin(), idxs.end()), idxs.end());
  bool discarded_unsaved = false;
  for (size_t k = idxs.size(); k-- > 0;) {
    const int i = idxs[k];
    if (i < 0 || i >= static_cast<int>(tabs_.size())) continue;
    if (tabs_[static_cast<size_t>(i)].doc->dirty()) discarded_unsaved = true;
    if (const std::string& p = tabs_[static_cast<size_t>(i)].doc->path(); !p.empty()) {
      if (absolute_path(p) == lsp_synced_path_) close_lsp_document();
      closed_paths_.push_back(p);
      if (closed_paths_.size() > 20) closed_paths_.erase(closed_paths_.begin());
    }
    // 右组的下标跟着前移；关掉的正好是右组那格就把分屏收掉
    if (split_tab_ == i)
      split_tab_ = -1;
    else if (split_tab_ > i)
      --split_tab_;
    tabs_.erase(tabs_.begin() + i);
  }
  if (tabs_.empty())
    active_ = -1;
  else
    active_ = std::clamp(active_, 0, static_cast<int>(tabs_.size()) - 1);
  // 只剩一组（或两组指向同一个标签）就没必要分屏了
  if (split_tab_ >= static_cast<int>(tabs_.size()) || split_tab_ == active_) {
    split_tab_ = -1;
    focus_right_ = false;
  }
  // 丢弃了未保存的标签：立刻重写会话/快照，别让恢复数据在下一次启动复活它们。
  if (discarded_unsaved) save_settings();
}

void Workspace::save_then_close(std::vector<int> idxs) {
  for (const int i : idxs) {
    if (i < 0 || i >= static_cast<int>(tabs_.size())) continue;
    Tab& t = tabs_[static_cast<size_t>(i)];
    if (!t.doc->dirty()) continue;
    if (t.doc->path().empty()) {  // 未命名：保存完成后才继续，取消或失败都保留标签
      active_ = i;
      show_save_dialog([this, idxs](bool saved) {
        if (saved) save_then_close(idxs);
      });
      return;
    }
    if (!save_document(t)) return;
  }
  refresh_git_marks();
  do_close_tabs(std::move(idxs));
}

void Workspace::next_tab() {
  if (tabs_.size() < 2) return;
  active_ = (active_ + 1) % static_cast<int>(tabs_.size());
}

void Workspace::prev_tab() {
  if (tabs_.size() < 2) return;
  active_ = (active_ - 1 + static_cast<int>(tabs_.size())) % static_cast<int>(tabs_.size());
}

void Workspace::reopen_closed_tab() {
  if (closed_paths_.empty()) {
    panel_.set_visible(true);
    panel_.append("没有可重新打开的标签\n");
    layout_views();
    return;
  }
  const std::string path = closed_paths_.back();
  closed_paths_.pop_back();
  open_path(path);
}

bool Workspace::save_document(Tab& t, const std::string& path) {
  try {
    if (settings_.trim_trailing_whitespace() || settings_.insert_final_newline()) {
      const std::string before = t.doc->text();
      const std::string after = core::normalize_save_text(
          before, settings_.trim_trailing_whitespace(), settings_.insert_final_newline());
      if (after != before) {
        if (t.view) t.view->prepare_edit();
        t.doc->splice(0, before.size(), after);
      }
    }
    if (settings_.format_on_save() && formatter_ && !t.doc->path().empty()) {
      const std::string before = t.doc->text();
      const std::string after = formatter_(absolute_path(t.doc->path()), before, 0, 0);
      if (!after.empty() && after != before) {
        if (t.view) t.view->prepare_edit();
        t.doc->splice(0, before.size(), after);
      }
    }
    if (path.empty())
      t.doc->save();
    else
      t.doc->save_as(path);
    // 当前磁盘版本已被用户明确覆盖；下一次外部修改必须重新提醒。
    disk_warned_.erase(absolute_path(t.doc->path()));
    return true;
  } catch (const std::exception& e) {
    const std::string message = "保存失败 " + t.doc->name() + ": " + e.what();
    notify(message);
    panel_.set_visible(true);
    panel_.append(message + "\n");
    layout_views();
    return false;
  }
}

void Workspace::save_active() {
  Tab* t = active();
  if (!t) return;
  if (t->doc->path().empty()) {
    show_save_dialog();
    return;
  }
  if (!save_document(*t)) return;
  refresh_git_marks();
  refresh_timeline();
  notify("已保存 " + t->doc->name());
}

void Workspace::save_all() {
  int saved = 0;
  for (Tab& t : tabs_) {
    if (t.doc->path().empty() || !t.doc->dirty()) continue;
    if (save_document(t)) ++saved;
  }
  refresh_git_marks();
  if (saved > 0) notify("已保存 " + std::to_string(saved) + " 个文件");
}

void Workspace::show_open_dialog() {
  std::filesystem::path start = std::filesystem::current_path();
  if (!root_dir_.empty()) start = to_path(root_dir_);
  if (const Tab* t = active())
    if (!t->doc->path().empty()) start = t->doc->path();
  if (pick_file) {
    const std::string chosen = pick_file(core::from_path(start));
    if (!chosen.empty()) open_path(chosen);
    return;
  }
  dialog_mode_ = FileMode::Open;
  dialog_.open(FileMode::Open, start, "");
}

void Workspace::show_save_dialog(std::function<void(bool)> done) {
  save_dialog_done_ = std::move(done);
  Tab* t = active();
  if (!t) {
    auto callback = std::move(save_dialog_done_);
    save_dialog_done_ = nullptr;
    if (callback) callback(false);
    return;
  }
  std::filesystem::path start = std::filesystem::current_path();
  if (!root_dir_.empty()) start = to_path(root_dir_);
  if (!t->doc->path().empty()) {
    const std::filesystem::path parent = to_path(t->doc->path()).parent_path();
    if (!parent.empty()) start = parent;
  }
  const std::string name = t->doc->name().empty() ? "untitled.txt" : t->doc->name();
  if (pick_save_file) {
    const std::string chosen = pick_save_file(core::from_path(start / name));
    const bool saved = !chosen.empty() && save_document(*t, chosen);
    auto callback = std::move(save_dialog_done_);
    save_dialog_done_ = nullptr;
    if (callback) callback(saved);
    return;
  }
  dialog_mode_ = FileMode::Save;
  dialog_.open(FileMode::Save, start, name);
}

void Workspace::show_open_folder() {
  // VS Code 在 Windows 上就是系统文件夹选择器；只在平台层没注入时退回自绘对话框。
  if (pick_folder) {
    const std::string chosen = pick_folder(root_dir_);
    if (!chosen.empty()) open_folder(chosen);
    return;
  }
  std::filesystem::path start = std::filesystem::current_path();
  if (!root_dir_.empty()) start = root_dir_;
  dialog_mode_ = FileMode::Folder;
  dialog_.open(FileMode::Folder, start, "");
}

void Workspace::open_folder(const std::string& path) {
  if (path.empty() || !std::filesystem::is_directory(path)) return;
  if (!dirty()) {
    apply_open_folder(path);
    return;
  }
  pending_open_folder_ = path;
  int unsaved = 0;
  for (const Tab& t : tabs_)
    if (t.doc->dirty()) ++unsaved;
  const std::string what = "有 " + std::to_string(unsaved) + " 个文件未保存";
  ctx_.open(editor_x_ + 40, menu_h() + 30,
            {{what + "：保存全部并打开文件夹",
              [this] {
                save_all();
                if (dirty()) {
                  // 未命名标签没有路径，save_all 不会替它选路径；宁可取消也不静默丢。
                  notify("还有未命名的文件没保存，已取消打开文件夹");
                  pending_open_folder_.clear();
                  return;
                }
                apply_open_folder(pending_open_folder_);
              }},
             {"不保存，直接打开文件夹",
              [this] {
                // 切换工作区同样视为丢弃：清空旧项目的热退出快照再换根。
                suppress_recovery_ = true;
                save_settings();
                suppress_recovery_ = false;
                apply_open_folder(pending_open_folder_);
              }},
             {"取消", [this] { pending_open_folder_.clear(); }}});
}

void Workspace::open_dropped_path(const std::string& path, bool allow_folder) {
  if (path.empty()) return;
  std::error_code ec;
  if (std::filesystem::is_directory(to_path(path), ec)) {
    if (allow_folder)
      open_folder(path);
    else
      notify("混合拖放不会切换工作区；目录请单独拖入");
    return;
  }
  open_path(path);
}

void Workspace::open_arguments(const std::vector<std::string>& files) {
  bool opened_folder = false;
  const auto open = [&](const std::string& path, bool directory) {
    try {
      if (!directory) {
        open_path(path);
      } else if (opened_folder) {
        add_workspace_folder(path);
      } else {
        open_folder(path);
        opened_folder = true;
      }
    } catch (const std::exception& e) {
      notify("打开命令行参数失败：" + path + "；" + e.what());
    }
  };
  // 先确定所有根，再开文件；否则后出现的目录会把先前打开的标签清掉。
  for (const std::string& path : files) {
    std::error_code ec;
    if (std::filesystem::is_directory(to_path(path), ec)) open(path, true);
  }
  if (opened_folder) {
    try {
      restore_session();
    } catch (const std::exception& e) {
      notify(std::string("恢复工作区会话失败：") + e.what());
    }
  }
  for (const std::string& path : files) {
    std::error_code ec;
    if (!std::filesystem::is_directory(to_path(path), ec)) open(path, false);
  }
}

void Workspace::apply_open_folder(const std::string& path) {
  if (path.empty() || !std::filesystem::is_directory(path)) return;
  // 切工作区等价于 VS Code 的 Open Folder：旧标签、对比/预览覆盖层都收掉，
  // 否则文件树换了、编辑器里还留着上一个项目的文件。
  close_lsp_document();
  tabs_.clear();
  active_ = -1;
  split_tab_ = -1;
  focus_right_ = false;
  sidebar_focus_ = false;
  ed_scroll_drag_ = false;
  diff_.close();
  md_.hide();
  panel_.clear();
  problems_.clear();
  lsp_diagnostics_.clear();
  problems_view_.clear();
  ++search_generation_;  // 旧工作区的后台结果不得落进新项目。
  search_view_.clear_results();
  // 新状态还没返回时也不能继续展示旧项目的分支与文件徽标。
  scm_.set_status("");
  sidebar_.set_marks({});
  closed_paths_.clear();
  pending_open_folder_.clear();
  extra_roots_.clear();
  root_dir_ = absolute_path(path);  // 统一绝对路径，避免相对/绝对两种写法产生重复根
  root_set_ = true;
  sidebar_.set_root(root_dir_);
  sidebar_.reload();
  load_settings();
  layout_views();
  scm_refresh();
  lsp_dirty_ = true;
  touch_workspace(root_dir_);
}

void Workspace::add_workspace_folder(const std::string& path) {
  if (path.empty() || !std::filesystem::is_directory(path)) return;
  const std::string abs = absolute_path(path);
  for (const std::string& r : extra_roots_)
    if (same_path(r, abs)) return;
  if (same_path(abs, root_dir_)) return;
  extra_roots_.push_back(abs);
  sync_sidebar_roots();
  scm_refresh();  // 根列表已变，必须取回新增根的状态，不能沿用旧映射。
  save_settings();
  layout_views();
}

void Workspace::sync_sidebar_roots() {
  std::vector<std::string> all;
  if (!root_dir_.empty()) all.push_back(root_dir_);
  for (const std::string& r : extra_roots_) all.push_back(r);
  if (all.empty()) return;
  sidebar_.set_roots(all);
}

void Workspace::consume_dialog_result() {
  if (!dialog_.has_result()) {
    if (!dialog_.active() && save_dialog_done_) {
      auto callback = std::move(save_dialog_done_);
      save_dialog_done_ = nullptr;
      callback(false);
    }
    return;
  }
  const std::filesystem::path p = dialog_.take_result();
  if (dialog_mode_ == FileMode::Open) {
    open_path(core::from_path(p));
    return;
  }
  if (dialog_mode_ == FileMode::Folder) {
    if (add_root_dialog_) {
      add_root_dialog_ = false;
      add_workspace_folder(core::from_path(p));
      return;
    }
    extra_roots_.clear();
    open_folder(core::from_path(p));
    return;
  }
  bool saved = false;
  if (Tab* t = active()) saved = save_document(*t, core::from_path(p));
  auto callback = std::move(save_dialog_done_);
  save_dialog_done_ = nullptr;
  if (callback) callback(saved);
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

void Workspace::collect_problems(const std::string& output) {
  problem_carry_ += output;
  // 走 ASCII 影子目录编译时，诊断里的路径是相对名或影子路径；统一还原成真实绝对路径，
  // 否则双击问题会打开一个影子目录下的重复标签。
  const auto resolve_problem_path = [this](std::string path) {
    if (path.empty() || alias_shadow_root_.empty()) return path;
    path = from_shadow_path(path);
    if (!std::filesystem::path(to_path(path)).is_absolute() && !last_compile_real_dir_.empty())
      path = from_path(to_path(last_compile_real_dir_) / to_path(path));
    return path;
  };
  std::string py_path;
  int py_line = 0;
  size_t start = 0;
  while (true) {
    const size_t nl = problem_carry_.find('\n', start);
    if (nl == std::string::npos) break;
    const std::string line = problem_carry_.substr(start, nl - start);
    start = nl + 1;

    // Python：File "x.py", line 12 后面紧跟 SyntaxError 一类
    const size_t fp = line.find("File \"");
    if (fp != std::string::npos) {
      const size_t q = line.find('"', fp + 6);
      if (q != std::string::npos) {
        py_path = line.substr(fp + 6, q - fp - 6);
        const size_t lp = line.find("line ", q);
        py_line = lp != std::string::npos ? std::atoi(line.c_str() + lp + 5) : 0;
      }
      continue;
    }
    if (!py_path.empty() && py_line > 0) {
      const size_t ep = line.find("Error:");
      if (ep != std::string::npos) {
        problems_.push_back(Problem{resolve_problem_path(py_path), py_line - 1, 0, 1, line.substr(ep)});
        py_path.clear();
        py_line = 0;
        continue;
      }
    }

    // gcc/clang：path:line:col: error: 消息（列可省）
    size_t pos = 0;
    while (true) {
      pos = line.find(':', pos);
      if (pos == std::string::npos || pos == 0) break;
      size_t k = pos + 1;
      while (k < line.size() && std::isdigit(static_cast<unsigned char>(line[k])) != 0) ++k;
      if (k == pos + 1) {
        ++pos;
        continue;
      }
      const int row = std::atoi(line.c_str() + pos + 1);
      size_t after = k;
      int col = 0;
      if (after < line.size() && line[after] == ':') {
        size_t n = after + 1;
        while (n < line.size() && std::isdigit(static_cast<unsigned char>(line[n])) != 0) ++n;
        if (n > after + 1) {
          col = std::atoi(line.c_str() + after + 1);
          after = n;
        }
      }
      if (after >= line.size() || line[after] != ':') {
        ++pos;
        continue;
      }
      size_t r = after + 1;
      while (r < line.size() && line[r] == ' ') ++r;
      size_t word_end = r;
      while (word_end < line.size() && std::isalpha(static_cast<unsigned char>(line[word_end])) != 0)
        ++word_end;
      const std::string kind = line.substr(r, word_end - r);
      int severity = 0;
      if (kind == "error" || kind == "fatal") {
        severity = 1;
      } else if (kind == "warning") {
        severity = 2;
      }
      if (severity == 0) {
        ++pos;
        continue;
      }
      const size_t m = line.find(':', word_end);
      if (m == std::string::npos) {
        ++pos;
        continue;
      }
      std::string msg = line.substr(m + 1);
      while (!msg.empty() && msg.front() == ' ') msg.erase(msg.begin());
      problems_.push_back(
          Problem{resolve_problem_path(line.substr(0, pos)), row - 1, std::max(0, col - 1), severity, msg});
      break;
    }
  }
  problem_carry_.erase(0, start);
  if (problem_carry_.size() > 8192) problem_carry_.clear();  // 长行护栏
  apply_problem_marks();
}

void Workspace::apply_problem_marks() {
  for (Tab& t : tabs_) {
    const std::string full = absolute_path(t.doc->path());
    std::vector<EditorView::Mark> marks;
    const auto it = lsp_diagnostics_.find(full);
    if (it != lsp_diagnostics_.end()) {
      for (const core::ResolvedLspDiagnostic& d :
           core::resolve_lsp_diagnostics(t.doc.get(), it->second)) {
        if (d.resolved)
          marks.push_back(EditorView::Mark{d.row, d.begin, d.end, d.severity, d.message});
      }
    }
    for (const Problem& p : problems_) {
      if (absolute_path(p.path) != full) continue;
      if (p.row < 0 || p.row >= t.doc->line_count()) continue;
      const size_t lb = t.doc->line_begin(p.row);
      const size_t le = t.doc->line_end(p.row);
      marks.push_back(EditorView::Mark{p.row, lb, le, p.severity, p.message});
    }
    t.view->set_marks(std::move(marks));
  }
}

void Workspace::goto_problem(int dir) {
  const std::vector<Problems::Row> rows = problem_rows();
  const Tab* t = active();
  const std::string path = t ? absolute_path(t->doc->path()) : std::string();
  const int row = t ? t->view->cursor_row() : 0;
  const int col = t ? static_cast<int>(t->view->cursor_column()) : 0;
  const int index = Problems::next_problem(rows, path, row, col, dir);
  if (index < 0) {
    notify("工作区没有问题");
    return;
  }
  open_problem_row(rows[static_cast<size_t>(index)]);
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
  problems_view_.set_visible(false);
  ports_view_.set_visible(false);
  term_split_ = -1;
  term_focus_right_ = false;
  term_focus_ = false;
  panel_max_ = false;
  layout_views();
}

void Workspace::toggle_panel() {
  for (auto& tm : terms_) tm->set_visible(false);
  term_split_ = -1;
  term_focus_right_ = false;
  term_focus_ = false;
  panel_max_ = false;
  panel_.toggle();
  layout_views();
}

void Workspace::toggle_terminal() {
  if (term().visible()) {
    term().set_visible(false);
    if (term_split_ >= 0) {  // 分屏时两侧一起收起
      terms_[static_cast<size_t>(term_split_)]->set_visible(false);
      term_split_ = -1;
      term_focus_right_ = false;
    }
    term_focus_ = false;
    layout_views();
    return;
  }
  panel_.set_visible(false);
  term().set_visible(true);
  term_focus_ = true;
  if (!term().running()) term_pending_[static_cast<size_t>(term_active_)] = 1;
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
  if (term_split_ >= 0) {  // 再按一次：并回一个
    term_split_ = -1;
    term_focus_right_ = false;
    sync_term_views();
    layout_views();
    return;
  }
  if (!term().visible()) {
    term().set_visible(true);
    if (!term().running()) term_pending_[static_cast<size_t>(term_active_)] = 1;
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
  term_focus_ = true;
  sync_term_views();
  layout_views();
}

void Workspace::term_new_tab() {
  terms_.push_back(std::make_unique<Terminal>());
  terms_.back()->set_clipboard(clipboard_);
  term_pending_.push_back(1);
  term_kill_.push_back(0);
  term_ids_.push_back(term_next_id_++);
  term_active_ = static_cast<int>(terms_.size()) - 1;
  term_split_ = -1;
  sync_term_views();
  panel_.set_visible(false);
  problems_view_.set_visible(false);
  term_focus_ = true;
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
    term_active_ = 0;
    term_split_ = -1;
    term_focus_right_ = false;
    term_focus_ = false;
    layout_views();
    return;
  }
  term_kill_[static_cast<size_t>(idx)] = 1;  // 平台层按 id 看到就杀掉对应 shell
  terms_.erase(terms_.begin() + idx);
  term_pending_.erase(term_pending_.begin() + idx);
  term_kill_.erase(term_kill_.begin() + idx);
  term_ids_.erase(term_ids_.begin() + idx);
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
  layout_views();
}

bool Workspace::term_wants_start(int idx, std::string& dir) {
  if (idx < 0 || idx >= static_cast<int>(term_pending_.size()) || !term_pending_[static_cast<size_t>(idx)])
    return false;
  term_pending_[static_cast<size_t>(idx)] = 0;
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

  const std::filesystem::path p = std::filesystem::absolute(to_path(path)).lexically_normal();
  const std::string ext = p.extension().string();
  const std::string q = shell_quote(from_path(p));
  const std::string real_dir = from_path(p.parent_path());
  std::string cmd;
  if (ext == ".cpp" || ext == ".cc" || ext == ".cxx" || ext == ".c") {
    const std::filesystem::path bin_dir = p.parent_path() / ".quanta";
    const std::filesystem::path bin = bin_dir / core::shell::exe_name(p.stem().string());
    ensure_dir(bin_dir);
    setup_ascii_alias(real_dir);
    last_compile_real_dir_ = real_dir;
    if (!alias_shadow_root_.empty() && slash_path(alias_real_root_) == slash_path(real_dir)) {
      // 影子目录里用相对名编译：g++/ld 的 argv 全是 ASCII。
      const std::string rel_src = from_path(p.filename());
      const std::string rel_exe = ".quanta/" + from_path(core::shell::exe_name(p.stem().string()));
      cmd = compiler_temp_env(to_path(alias_shadow_root_)) + std::string(core::shell::kCxx) +
            " -std=c++20 -O0 -g -Wall -Wextra -fdiagnostics-color=always -o " +
            shell_quote(rel_exe) + " " + shell_quote(rel_src);
      if (!compile_only) cmd += " && " + shell_quote("./" + rel_exe);
      cmd = core::shell::in_dir(alias_shadow_root_, cmd);
    } else {
      cmd = compiler_temp_env(bin_dir) + std::string(core::shell::kCxx) +
            " -std=c++20 -O0 -g -Wall -Wextra -fdiagnostics-color=always -o " +
            shell_quote(bin.string()) + " " + q;
      if (!compile_only) cmd += " && " + shell_quote(bin.string());
      cmd = core::shell::in_dir(real_dir, cmd);
    }
  } else if (ext == ".py") {
    setup_ascii_alias("");
    last_compile_real_dir_ = real_dir;
    const std::string python = python_launcher(root_dir_.empty() ? real_dir : root_dir_);
    cmd = python_utf8_env() +
          (compile_only ? python + " -m py_compile " + q : python + " -u " + q);
    cmd = core::shell::in_dir(real_dir, cmd);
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

void Workspace::build_project() { run_project_build(false); }

void Workspace::rebuild_project() { run_project_build(true); }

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
    if (t && !t->doc->path().empty())
      root = from_path(to_path(absolute_path(t->doc->path())).parent_path());
  }
  const bool ninja = tool_checker && tool_checker("ninja");
  const core::ProjectBuild plan = clean ? core::plan_project_rebuild(root, ninja)
                                        : core::plan_project_build(root, ninja);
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
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  const std::string file = root + "/.vscode/tasks.json";
  std::ifstream in(io_path(file));
  if (!in) {
    panel_.set_visible(true);
    panel_.clear();
    panel_.set_title("任务");
    panel_.append("没有 .vscode/tasks.json，写一个就能在这里跑\n");
    layout_views();
    return;
  }
  std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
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
  const std::string file_path = active() ? absolute_path(active()->doc->path()) : std::string();
  std::vector<Picker::Item> items;
  for (const core::Json& task : *list->array_items()) {
    const core::Json* label = task.find("label");
    const std::string cmd = make_task_command(task, root, file_path);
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
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  std::ifstream in(io_path(root + "/.vscode/tasks.json"));
  if (!in) {
    panel_.append("找不到 .vscode/tasks.json，无法执行任务：" + name + "\n");
    layout_views();
    return false;
  }
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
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
  const std::string file_path = active() ? absolute_path(active()->doc->path()) : std::string();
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
        const std::string cmd = make_task_command(task, root, file_path, &values);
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
      group->followup_cmd = make_task_command(*root_it->second, root, file_path, &values);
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
      const std::string followup = make_task_command(*root_it->second, root, file_path, &values);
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

void Workspace::draw(Painter& p) {
  poll_scm();
  poll_git_marks();
  if (sidebar_.take_expanded_changed()) {
    settings_.set_expanded(sidebar_.expanded_paths());
    save_settings();
  }
  // 面板的显隐会改变编辑区高度，绘制前重排一次，省得每处 set_visible 都记得补 layout
  layout_views();
  {
    size_t sig = tabs_.size() * 131 + static_cast<size_t>(active_);
    for (const auto& t : tabs_) sig = sig * 131 + std::hash<std::string>{}(t.doc->path());
    if (sig != open_ed_sig_) {
      open_ed_sig_ = sig;
      save_settings();  // 标签变了就把会话记下来，下次启动能接着打开
    }
  }
  p.fill(Rect{0, 0, static_cast<double>(w_), static_cast<double>(h_)}, theme_->window);

  if (outline_.visible()) {
    Tab* t = active();
    const unsigned version = t ? t->doc->version() : 0;
    if (!t || version != outline_version_ || active_ != outline_tab_) {
      outline_version_ = version;
      outline_tab_ = active_;
      outline_local_ms_ = now_ms();
      outline_lsp_pending_ = false;
      outline_lsp_request_ = -1;
      outline_lsp_version_ = ~0u;
      outline_lsp_tab_ = -1;
      std::vector<Outline::Entry> entries;
      if (t) {
        for (const auto& sym : t->view->outline()) {
          entries.push_back(Outline::Entry{sym.name, sym.row, sym.depth});
        }
      }
      outline_.set_entries(std::move(entries));
    }
    // 本地大纲先显示；LSP 运行且文件稳定片刻后，用 documentSymbol 结果替换（更准）。
    if (t && !outline_lsp_pending_ && version != outline_lsp_version_ &&
        now_ms() - outline_local_ms_ > 250) {
      const std::string path = absolute_path(t->doc->path());
      core::LspClient* client = lsp_for(path);
      if (client && client->running()) {
        outline_lsp_pending_ = true;
        outline_lsp_request_ = client->document_symbols(path);
        outline_lsp_version_ = version;
        outline_lsp_tab_ = active_;
        outline_lsp_ms_ = now_ms();
      }
    }
    if (outline_lsp_pending_ && now_ms() - outline_lsp_ms_ > 10000) {
      outline_lsp_pending_ = false;
      outline_lsp_request_ = -1;
    }
    if (t) outline_.set_active_row(t->view->cursor_row());
  }

  // 断点要赶在编辑器自己绘制之前灌进视图，否则总慢一帧；行内组字只在焦点真在编辑器时显示
  const Tab* act = active();
  const bool ed_ime = !ime_preedit_.empty() && act && !picker_.active() && !find_.active() &&
                      !prompt_.active() && !dialog_.active() && !ctx_.active() &&
                      !settings_.active() && !menu_.open() && !diff_.visible() &&
                      !(search_view_.visible() && search_view_.focus()) &&
                      !(problems_view_.visible() && problems_view_.filter_focus()) &&
                      !term_focus_ && !zen_;
  for (Tab& t : tabs_) {
    const auto it = breakpoints_.find(absolute_path(t.doc->path()));
    t.view->set_breakpoints(it == breakpoints_.end() ? std::set<int>() : it->second);
    t.view->set_debug_row(debug_row_);
    t.view->set_ime_preedit(ed_ime && &t == act ? ime_preedit_ : std::string(),
                            ime_preedit_cursor_);
  }

  const std::string active_path = active() ? active()->doc->path() : std::string();
  if (active_path != timeline_path_) {
    timeline_path_ = active_path;
    refresh_timeline();
  }
  if (!zen_ && !activity_hidden_) draw_activity(p);
  sidebar_.draw(p, *theme_, active_path);
  const bool chrome = !zen_;  // 禅模式不画菜单栏/标签栏/面包屑/面板
  search_view_.draw(p, *theme_);
  scm_.draw(p, *theme_);
  debug_panel_.draw(p, *theme_);
  outline_.draw(p, *theme_);
  if (problems_view_.visible()) {
    refresh_problems();
    problems_view_.draw(p, *theme_);
  }
  if (ports_view_.visible()) ports_view_.draw(p, *theme_);
  if (chrome) {
    draw_tabs(p);
    draw_breadcrumbs(p, active());
  }

  if (split_on() && split_h_ && active_ >= 0 && active_ < static_cast<int>(tabs_.size())) {
    const double body_h = std::max(0.0, h_ - editor_top_ - bottom_h_);
    const double top_h = std::max(0.0, split_y_ - editor_top_ - 1);
    const double bot_h = std::max(0.0, body_h - top_h - 2);
    p.save();
    p.clip({editor_x_, editor_top_, content_w(), top_h});
    {
      OffsetPainter op(p, editor_x_, editor_top_);
      const Tab& lt = tabs_[static_cast<size_t>(active_)];
      lt.view->draw(op);
      draw_tab_image(p, lt, editor_x_, editor_top_, content_w(), top_h);
    }
    p.restore();
    const bool hot = split_drag_ || std::abs(last_y_ - split_y_) <= 6;
    p.fill({editor_x_, split_y_ - 1, content_w(), 4},
           hot ? theme_->accent.with_alpha(0.55) : theme_->hairline);
    p.save();
    p.clip({editor_x_, split_y_ + 1, content_w(), bot_h});
    {
      OffsetPainter op(p, editor_x_, split_y_ + 1);
      const Tab& rt = tabs_[static_cast<size_t>(split_tab_)];
      rt.view->draw(op);
      draw_tab_image(p, rt, editor_x_, split_y_ + 1, content_w(), bot_h);
    }
    p.restore();
  } else if (split_on() && active_ >= 0 && active_ < static_cast<int>(tabs_.size())) {
    const double body_h = std::max(0.0, h_ - editor_top_ - bottom_h_);
    const double left_w = split_x_ - editor_x_ - 1;
    p.save();
    p.clip({editor_x_, editor_top_, left_w, body_h});
    {
      OffsetPainter op(p, editor_x_, editor_top_);
      const Tab& lt = tabs_[static_cast<size_t>(active_)];
      lt.view->draw(op);
      draw_tab_image(p, lt, editor_x_, editor_top_, left_w, body_h);
    }
    p.restore();
    const bool hot = split_drag_ || std::abs(last_x_ - split_x_) <= 6;
    p.fill({split_x_ - 1, editor_top_, 4, body_h},
           hot ? theme_->accent.with_alpha(0.55) : theme_->hairline);
    p.save();
    p.clip({split_x_ + 1, editor_top_, w_ - split_x_ - 1, body_h});
    {
      OffsetPainter op(p, split_x_ + 1, editor_top_);
      const Tab& rt = tabs_[static_cast<size_t>(split_tab_)];
      rt.view->draw(op);
      draw_tab_image(p, rt, split_x_ + 1, editor_top_, w_ - split_x_ - 1, body_h);
    }
    p.restore();
  } else if (const Tab* t = active()) {
    OffsetPainter op(p, editor_x_, editor_top_);
    t->view->draw(op);
    draw_tab_image(p, *t, editor_x_, editor_top_, content_w(), h_ - editor_top_ - bottom_h_);
  } else {
    draw_welcome(p);
  }

  if (md_.visible()) md_.draw(p, *theme_);
  draw_lsp_status(p);
  settings_.draw(p, *theme_, w_, h_);

  panel_.set_exit(last_exit_);
  if (!zen_) {
    if (term().visible()) {
      for (auto& tm : terms_)
        if (tm->visible()) tm->draw(p, *theme_);
      if (term_split_on()) {
        const Rect& left = term().area();
        p.fill(Rect{left.right(), left.y, 1, left.h}, theme_->hairline);
      }
      draw_term_sidebar(p, *theme_);
    } else {
      term_list_hits_.clear();
      panel_.draw(p, *theme_, last_exit_);
    }
    draw_repl_input(p);
    draw_bottom_tabs(p, *theme_);
  }
  find_.draw(p, *theme_);
  diff_.draw(p, *theme_);
  draw_completion(p);
  picker_.draw(p, *theme_);
  ctx_.draw(p, *theme_);

  // 菜单栏最后画：展开的下拉要盖住标签栏和编辑区（和真实窗口的层级一致）。
  if (chrome) menu_.draw(p, *theme_, static_cast<double>(w_), static_cast<double>(h_));
  if (chrome) draw_activity_tip(p);
  draw_toasts(p);
  prompt_.draw(p, *theme_);
  if (dialog_.active()) dialog_.draw(p, *theme_, w_, h_);
  if (!ime_preedit_.empty() && !ed_ime) {
    int cx = 0, cy = 0, ch = 0;
    if (ime_caret_rect(cx, cy, ch)) {
      const double pw = p.text_width(ime_preedit_) + 8;
      const double ph = lh_;
      const double px = std::clamp(static_cast<double>(cx), 2.0, std::max(2.0, w_ - pw - 2.0));
      const double py =
          std::clamp(static_cast<double>(cy - ch), 2.0, std::max(2.0, h_ - ph - 2.0));
      p.fill({px, py, pw, ph}, theme_->elevated);
      p.frame({px, py, pw, ph}, theme_->border, 1);
      p.text(px + 4, py + asc_, ime_preedit_, theme_->text_primary);
      p.fill({px + 4, py + ph - 2, pw - 8, 1.5}, theme_->accent);
      const size_t pc =
          std::min(ime_preedit_.size(), static_cast<size_t>(std::max(0, ime_preedit_cursor_)));
      const double pc_x = px + 4 + p.text_width(std::string_view(ime_preedit_).substr(0, pc));
      p.fill({pc_x, py + 2, 2.0, ph - 4}, theme_->accent);
    }
  }

  // 悬停提示压在最上面（但别盖住模态框）
  if (!hover_text_.empty() && !dialog_.active()) {
    UiFontScope ui_font(p);
    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos <= hover_text_.size() && lines.size() < 14) {
      const size_t eol = hover_text_.find('\n', pos);
      std::string line = hover_text_.substr(
          pos, eol == std::string::npos ? std::string::npos : eol - pos);
      while (line.size() > 78) {
        lines.push_back(line.substr(0, 78));
        line = line.substr(78);
        if (lines.size() >= 14) break;
      }
      if (lines.size() < 14) lines.push_back(line);
      if (eol == std::string::npos) break;
      pos = eol + 1;
    }
    double bw = 0;
    for (const std::string& l : lines) bw = std::max(bw, p.text_width(l));
    bw += 20;
    const double bh = static_cast<double>(lines.size()) * lh_ + 14;
    double bx = last_x_ + 14;
    double by = last_y_ + 20;
    if (sig_box_ || peek_show_) {
      if (Tab* st = active()) {
        double cx = 0;
        double cy = 0;
        st->view->cursor_screen(cx, cy);
        bx = editor_x_ + cx + 8;
        by = editor_top_ + cy + 22;
      }
    }
    bx = std::clamp(bx, editor_x_ + 4, std::max(editor_x_ + 4, w_ - bw - 8));
    by = std::clamp(by, static_cast<double>(menu_h()) + 4, std::max(menu_h() + 4.0, h_ - bh - 8));
    hover_box_ = Rect{bx, by, bw, bh};
    p.fill(hover_box_, theme_->elevated);
    p.frame(hover_box_, theme_->hairline, 1);
    double ty = by + 7 + asc_;
    for (const std::string& l : lines) {
      p.text(bx + 10, ty, l, theme_->text_secondary);
      ty += lh_;
    }
  }
}

std::vector<std::pair<std::string, int>> Workspace::breadcrumb_items(Tab* t) const {
  std::vector<std::pair<std::string, int>> items;
  if (!t) return items;
  items.emplace_back(t->doc->name(), -1);
  for (const auto& crumb : t->view->breadcrumb()) {
    if (!crumb.name.empty()) items.emplace_back(crumb.name, crumb.row);
  }
  return items;
}

/// 空工作区时的欢迎屏：品牌行 + 开始动作 + 最近文件 + 底部快捷键提示。
/// 只有一种字号，靠间距、颜色和强调条分层；行内右侧对齐快捷键。
void Workspace::draw_welcome(Painter& p) {
  UiFontScope ui_font(p);
  welcome_hits_.clear();
  const Theme& t = *theme_;
  const double lh = p.line_height();
  const double asc = p.ascent();
  const double cw = content_w();
  const double body_h = std::max(0.0, h_ - editor_top_ - bottom_h_);
  const double col = std::clamp(cw - 120.0, 300.0, 680.0);
  const double x0 = editor_x_ + std::max(28.0, (cw - col) / 2);
  double y = editor_top_ + std::max(36.0, (body_h - 440.0) / 2);

  p.fill(Rect{x0, y - lh * 0.5 + 3, 22, 3}, t.accent);
  p.text(x0 + 30, y + asc, "Quanta", t.text_primary);
  p.text(x0 + 30 + p.text_width("Quanta") + 12, y + asc, "原生代码编辑器 · C++ / Python / IPython",
         t.text_tertiary);
  y += lh * 2.2;

  auto section = [&](const char* name) {
    p.text(x0, y + asc, name, t.text_tertiary);
    y += lh + 6;
  };
  auto item = [&](const std::string& label, const std::string& accel, int id) {
    const Rect row{x0, y - 4, col, lh + 8};
    const bool hot = welcome_hover_ == id;
    if (hot) p.fill_rounded(row, 6, ui_hover(t));
    p.text(x0 + 14, y + asc, label, hot ? t.text_primary : t.text_secondary);
    if (!accel.empty()) p.text(x0 + col - 14 - p.text_width(accel), y + asc, accel, t.text_tertiary);
    welcome_hits_.push_back({row, id});
    y += lh + 8;
  };

  section("开始");
  item("新建文件", "Ctrl+N", 1);
  item("打开文件…", "Ctrl+O", 2);
  item("打开文件夹…", "Ctrl+K Ctrl+O", 3);
  item("显示所有命令…", "Ctrl+Shift+P", 4);
  y += 10;

  const std::vector<std::string> recents = recent_file_list();
  if (!recents.empty()) {
    section("最近");
    const size_t n = std::min<size_t>(recents.size(), 5);
    for (size_t i = 0; i < n; ++i) {
      const std::filesystem::path fp(recents[i]);
      const std::string name = fp.filename().string();
      const int id = 100 + static_cast<int>(i);
      const Rect row{x0, y - 4, col, lh + 8};
      const bool hot = welcome_hover_ == id;
      if (hot) p.fill_rounded(row, 6, ui_hover(t));
      p.text(x0 + 14, y + asc, name, hot ? t.text_primary : t.text_secondary);
      // 目录太长就从左边截，保证文件名始终看得见
      const double avail = col - 28 - p.text_width(name) - 16;
      std::string dir = fp.parent_path().string();
      while (!dir.empty() && p.text_width(dir) > avail) dir.erase(0, 1);
      if (!dir.empty()) p.text(x0 + col - 14 - p.text_width(dir), y + asc, dir, t.text_tertiary);
      welcome_hits_.push_back({row, id});
      y += lh + 8;
    }
    y += 10;
  }

  const std::string tip = "F5 调试 · Ctrl+F5 运行 · Ctrl+Alt+Enter 发送到 IPython · Ctrl+` 终端";
  p.text(x0, y + lh * 1.2 + asc, tip, t.text_tertiary);
}

void Workspace::welcome_activate(int id) {
  switch (id) {
    case 1: new_blank(); break;
    case 2: show_open_dialog(); break;
    case 3: show_open_folder(); break;
    case 4: show_commands(); break;
    default: {
      const size_t idx = static_cast<size_t>(id - 100);
      const std::vector<std::string> recents = recent_file_list();
      if (idx < recents.size()) open_or_focus(recents[idx]);
      break;
    }
  }
}

void Workspace::draw_breadcrumbs(Painter& p, Tab* t) {
  UiFontScope ui_font(p);
  breadcrumb_hits_.clear();
  const double top = menu_h() + tab_h();
  const double width = content_w();
  p.fill(Rect{editor_x_, top, width, breadcrumb_h()}, theme_->window);
  p.fill(Rect{editor_x_, top, width, 1}, theme_->hairline);
  if (!t) return;
  const auto items = breadcrumb_items(t);
  const double baseline = top + (breadcrumb_h() - lh_) / 2 + asc_;
  double x = editor_x_ + 12;
  for (size_t i = 0; i < items.size(); ++i) {
    const bool last = i + 1 == items.size();
    p.text(x, baseline, items[i].first,
           last ? theme_->text_primary : theme_->text_secondary);
    const double tw = p.text_width(items[i].first);
    breadcrumb_hits_.emplace_back(Rect{x - 4, top, tw + 8, breadcrumb_h()}, items[i].second);
    x += tw;
    if (!last) {
      const double sw = p.text_width("›");
      p.text(x + 6, baseline, "›", theme_->text_tertiary);
      x += 6 + sw + 6;
    }
  }
}

double Workspace::activity_left() const {
  if (zen_ || activity_hidden_) return 0.0;
  return sidebar_right_ ? static_cast<double>(w_) - kActivityW : 0.0;
}

void Workspace::draw_activity(Painter& p) {
  UiFontScope ui_font(p);
  const Theme& t = *theme_;
  const double ax = activity_left();
  p.fill(Rect{ax, menu_h(), kActivityW, h_ - menu_h()}, t.sidebar);
  p.fill(Rect{sidebar_right_ ? ax : kActivityW - 1, menu_h(), 1, h_ - menu_h()}, t.border);
  // 图标字体是 1 em 见方的设计框，比 Nerd Font 的 0.6 em 大一截；活动栏按 22 px 画。
  static const char* kGlyphs[4] = {"\uf3d8", "\uf52a", "\uf69d", "\uf1dc"};
  constexpr double kIconSize = 22;
  const bool on[4] = {sidebar_.visible(), search_view_.visible(), scm_.visible(),
                      debug_panel_.visible()};
  for (int i = 0; i < 4; ++i) {
    const double y = menu_h() + 8 + i * 46;
    activity_boxes_[i] = Rect{ax, y, kActivityW, 46};
    const Rect& b = activity_boxes_[i];
    if (i == hot_activity_) p.fill(b, ui_hover(t));
    if (on[i]) {
      p.fill(Rect{sidebar_right_ ? b.x + b.w - 2 : b.x, b.y + 8, 2, b.h - 16}, t.accent);
      p.fill(Rect{b.x, b.y, b.w, b.h}, ui_active_row(t));
    }
    const Color fg = on[i] ? t.text_primary : (i == hot_activity_ ? t.text_secondary : t.text_tertiary);
    p.icon(b.x + (b.w - p.icon_width(kGlyphs[i], kIconSize)) / 2,
           b.y + b.h / 2 + kIconSize * 0.53, kGlyphs[i], kIconSize, fg);
  }
  // 底部齿轮：设置
  activity_boxes_[4] = Rect{ax, static_cast<double>(h_ - 48), kActivityW, 46};
  const Rect& g = activity_boxes_[4];
  if (hot_activity_ == 4) p.fill(g, ui_hover(t));
  if (settings_.active()) {
    p.fill(Rect{sidebar_right_ ? g.x + g.w - 2 : g.x, g.y + 8, 2, g.h - 16}, t.accent);
    p.fill(g, ui_active_row(t));
  }
  const Color gf =
      settings_.active() ? t.text_primary : (hot_activity_ == 4 ? t.text_secondary : t.text_tertiary);
  p.icon(g.x + (g.w - p.icon_width("\uf3e5", kIconSize)) / 2, g.y + g.h / 2 + kIconSize * 0.53,
         "\uf3e5", kIconSize, gf);
}

void Workspace::draw_activity_tip(Painter& p) {
  if (tip_activity_ < 0 || tip_activity_ > 4 || tip_activity_ >= 5) return;
  UiFontScope ui_font(p);
  static const char* kTips[5] = {"资源管理器   Ctrl+Shift+E", "搜索   Ctrl+Shift+F",
                                 "源代码管理   Ctrl+Shift+G", "运行和调试   Ctrl+Shift+D",
                                 "设置   Ctrl+,"};
  const Rect& b = activity_boxes_[tip_activity_];
  const double tw = p.text_width(kTips[tip_activity_]);
  const double th = p.line_height() + 12;
  Rect box{sidebar_right_ ? b.x - tw - 26 : kActivityW + 6, b.y + 6, tw + 20, th};
  if (box.y + box.h > h_ - 4) box.y = h_ - 4 - box.h;
  p.fill(Rect{box.x + 1, box.y + 2, box.w, box.h}, Color{0, 0, 0}.with_alpha(0.35));
  p.fill(box, theme_->elevated);
  p.frame(box, theme_->border, 1);
  p.text(box.x + 10, box.y + (box.h - p.line_height()) / 2 + p.ascent(),
         kTips[tip_activity_], theme_->text_primary);
}

bool Workspace::hover_tick() {
  if (zen_ || hot_activity_ < 0) {
    if (tip_activity_ >= 0) {
      tip_activity_ = -1;
      return true;
    }
    return false;
  }
  if (tip_activity_ == hot_activity_) return false;
  if (std::chrono::steady_clock::now() - activity_hover_at_ < std::chrono::milliseconds(600))
    return false;
  tip_activity_ = hot_activity_;
  return true;
}

void Workspace::notify(std::string text) {
  toasts_.push_back(Toast{std::move(text), std::chrono::steady_clock::now()});
  if (toasts_.size() > 3) toasts_.erase(toasts_.begin());
}

void Workspace::force_disk_refresh() { disk_check_ms_ = 0; }

bool Workspace::disk_tick() {
  const double now = now_ms();
  if (now - disk_check_ms_ < 2000) return false;
  disk_check_ms_ = now;
  bool changed = sidebar_.visible() && sidebar_.sync_disk();
  for (Tab& t : tabs_) {
    const std::string full = absolute_path(t.doc->path());
    if (full.empty()) continue;
    const bool missing = t.doc->disk_missing();
    if (!missing && !t.doc->disk_changed()) continue;
    if (missing) {
      // 删除不是重载失败：无论是否脏都保留内存，保存时可以重新创建。
      if (disk_warned_.insert(full).second) {
        notify(t.doc->name() + " 已从磁盘删除，内容仍保留；保存可重新创建");
        changed = true;
      }
      continue;
    }
    if (t.doc->dirty()) {
      // 编辑器里也有改动：不替用户决定，只提醒一次
      if (disk_warned_.insert(full).second) {
        notify(t.doc->name() + " 在磁盘上已更改，保存会覆盖它");
        changed = true;
      }
      continue;
    }
    try {
      t.doc->reload();
    } catch (const std::exception& e) {
      // 保留内存内容；失败后每轮轮询都弹通知会淹没整个界面。
      if (disk_warned_.insert(full).second) {
        notify(t.doc->name() + " 重新加载失败: " + e.what());
        changed = true;
      }
      continue;
    }
    const int row = std::clamp(t.view->cursor_row(), 0, t.doc->line_count() - 1);
    t.view->goto_position(row, 0);
    disk_warned_.erase(full);
    notify("已重新加载 " + t.doc->name());
    lsp_dirty_ = true;
    changed = true;
  }
  return changed;
}

bool Workspace::toast_tick() {
  if (toasts_.empty()) return false;
  const auto now = std::chrono::steady_clock::now();
  const size_t before = toasts_.size();
  toasts_.erase(std::remove_if(toasts_.begin(), toasts_.end(),
                               [&](const Toast& t) {
                                 return now - t.at > std::chrono::seconds(4);
                               }),
                toasts_.end());
  return toasts_.size() != before;
}

void Workspace::draw_toasts(Painter& p) {
  if (toasts_.empty() || zen_) return;
  UiFontScope ui_font(p);
  const Theme& t = *theme_;
  const double lh = p.line_height();
  const double asc = p.ascent();
  const double tw = 330;
  double y = static_cast<double>(h_) - 34;
  for (auto it = toasts_.rbegin(); it != toasts_.rend(); ++it) {
    const double th = lh + 20;
    const Rect box{static_cast<double>(w_) - tw - 14, y - th, tw, th};
    p.fill(Rect{box.x + 3, box.y + 4, box.w, box.h}, Color::hex(0x000000, 0.30));
    p.fill(box, t.elevated);
    p.frame(box, t.accent, 1);
    p.text(box.x + 14, box.y + (box.h - lh) / 2 + asc, it->text, t.text_primary);
    y -= th + 8;
  }
}

int Workspace::activity_hit(double x, double y) const {
  const double ax = activity_left();
  if (activity_hidden_ || x < ax || x > ax + kActivityW) return -1;
  for (int i = 0; i < 5; ++i)
    if (inside(activity_boxes_[i], x, y)) return i;
  return -1;
}

void Workspace::draw_tabs(Painter& p) {
  UiFontScope ui_font(p);
  p.fill(Rect{editor_x_, menu_h(), content_w(), tab_h()}, theme_->panel);
  p.fill(Rect{editor_x_, editor_top_ - 1, content_w(), 1}, theme_->hairline);

  const double lh = p.line_height();
  const double asc = p.ascent();
  const double icon_w = std::max(15.0, std::ceil(p.icon_width("\uf3d1", asc)));
  const double icon_gap = std::max(23.0, icon_w + 8.0);
  // 先按自然宽度算一遍；放不下就整体压缩，别让标签和右侧的 + 跑到窗口外面
  std::vector<double> widths(tabs_.size());
  double total = 0;
  for (size_t i = 0; i < tabs_.size(); ++i) {
    std::string nm = tabs_[i].doc->name();
    if (nm.empty()) nm = "未命名";
    widths[i] = std::clamp(p.text_width(nm) + kTabPad * 2 + icon_gap + 34, kTabMin, kTabMax);
    total += widths[i];
  }
  const double actions_w = split_on() ? 72.0 : 40.0;
  const double avail = std::max(0.0, content_w() - actions_w - 36);
  tab_viewport_ = Rect{editor_x_, menu_h(), avail, tab_h()};
  if (total > avail && !tabs_.empty()) {
    const double share = std::max(46.0, avail / static_cast<double>(tabs_.size()));
    total = 0;
    for (double& wd : widths) {
      wd = std::min(wd, share);
      total += wd;
    }
  }
  // 标签太多就横向滚动；活动标签变化时才自动跟随，滚轮浏览不会暗中切换文件。
  tab_scroll_ = std::clamp(tab_scroll_, 0.0, std::max(0.0, total - avail));
  const core::Document* active_doc = active() ? active()->doc.get() : nullptr;
  if (active_doc != tab_active_doc_ || tabs_.size() != tab_layout_count_ ||
      avail != tab_layout_avail_) {
    if (active_ >= 0 && active_ < static_cast<int>(tabs_.size())) {
      double left = 0;
      for (int i = 0; i < active_; ++i) left += widths[static_cast<size_t>(i)];
      const double right = left + widths[static_cast<size_t>(active_)];
      if (left < tab_scroll_)
        tab_scroll_ = left;
      else if (right > tab_scroll_ + avail)
        tab_scroll_ = right - avail;
    }
    tab_scroll_ = std::clamp(tab_scroll_, 0.0, std::max(0.0, total - avail));
  }
  tab_active_doc_ = active_doc;
  tab_layout_count_ = tabs_.size();
  tab_layout_avail_ = avail;
  double x = editor_x_ - tab_scroll_;
  p.save();
  p.clip(tab_viewport_);
  for (size_t i = 0; i < tabs_.size(); ++i) {
    Tab& t = tabs_[i];
    std::string name = t.doc->name();
    if (name.empty()) name = "未命名";
    const double w = widths[i];
    t.box = Rect{x, menu_h(), w, tab_h()};
    const double right = x + w;
    if (right <= editor_x_ || x >= editor_x_ + avail) {
      t.box = Rect{};
      x = right;
      continue;
    }
    const bool is_active = static_cast<int>(i) == active_;
    if (is_active) {
      p.fill(t.box, theme_->window);
      p.fill(Rect{x, menu_h(), w, 2}, theme_->accent);
    } else if (static_cast<int>(i) == hot_tab_) {
      p.fill(t.box, ui_hover(*theme_));
    }
    if (t.pinned) p.fill(Rect{x + 3, menu_h() + 6, 2, tab_h() - 12}, theme_->accent);
    const IconStyle icon = icon_for(name);
    p.text(x + kTabPad, baseline_in(menu_h(), tab_h(), lh, asc), icon.glyph, Color::hex(icon.color));
    p.save();
    p.clip(Rect{x + kTabPad + icon_gap, menu_h(),
                std::max(0.0, right - 28 - (x + kTabPad + icon_gap)), tab_h()});
    p.text(x + kTabPad + icon_gap, baseline_in(menu_h(), tab_h(), lh, asc), name,
           is_active ? theme_->text_primary
                     : (t.preview ? theme_->text_tertiary : theme_->text_secondary));
    p.restore();
    // 脏标记圆点与关闭叉共用右侧单一槽位：平时显示圆点，悬停该槽位时切为关闭叉，避免重叠。
    const Rect close_box{right - 25, menu_h() + (tab_h() - 20) / 2.0, 20, 20};
    const bool close_hot = inside(close_box, last_x_, last_y_);
    const double base_y = baseline_in(menu_h(), tab_h(), lh, asc);
    if (close_hot) {
      p.fill_rounded(close_box, 4, ui_hover(*theme_));
      const double off = std::max(0.0, (close_box.w - p.text_width("×")) / 2.0);
      p.text(close_box.x + off, base_y, "×", theme_->text_primary);
    } else if (t.doc->dirty()) {
      const double off = std::max(0.0, (close_box.w - p.text_width("●")) / 2.0);
      p.text(close_box.x + off, base_y, "●", theme_->accent);
    } else {
      const double off = std::max(0.0, (close_box.w - p.text_width("×")) / 2.0);
      p.text(close_box.x + off, base_y, "×", theme_->text_tertiary);
    }
    p.fill(Rect{right - 1, menu_h() + 8, 1, tab_h() - 16}, theme_->hairline);
    x = right;
  }
  p.restore();

  const double tabs_right = editor_x_ + (total > avail ? avail : total);
  const double btn_h = std::max(24.0, tab_h() - 10.0);
  const double btn_y = menu_h() + (tab_h() - btn_h) / 2.0;
  plus_ = Rect{tabs_right + 6, btn_y, btn_h, btn_h};
  if (hot_tab_ == -2) p.fill_rounded(plus_, 5, ui_hover(*theme_));
  p.text(plus_.x + (plus_.w - p.text_width("+")) / 2.0,
         baseline_in(plus_.y, plus_.h, lh, asc), "+", theme_->text_secondary);

  // 右上角编辑器动作：拆分 / 关闭分屏。没有图标的话只能靠 Ctrl+\ 猜。
  split_btn_ = Rect{content_right_ - 8 - btn_h, btn_y, btn_h, btn_h};
  const bool split_hot = inside(split_btn_, last_x_, last_y_);
  if (split_hot) p.fill(split_btn_, theme_->hover);
  const Color split_color = split_on() ? theme_->accent : theme_->text_secondary;
  p.frame(split_btn_, split_color, 1);
  p.fill({split_btn_.x + split_btn_.w / 2, split_btn_.y + 2, 1, split_btn_.h - 4}, split_color);
  if (split_on()) {
    close_split_btn_ = Rect{split_btn_.x - 6 - btn_h, btn_y, btn_h, btn_h};
    if (inside(close_split_btn_, last_x_, last_y_)) p.fill(close_split_btn_, theme_->hover);
    p.frame(close_split_btn_, theme_->text_tertiary, 1);
    p.text(close_split_btn_.x + (close_split_btn_.w - p.text_width("×")) / 2.0,
           baseline_in(close_split_btn_.y, close_split_btn_.h, lh, asc),
           "×", theme_->text_secondary);
  } else {
    close_split_btn_ = Rect{};
  }
}

void Workspace::tab_mouse_down(double x, double y) {
  if (inside(split_btn_, x, y)) {
    if (!split_on()) toggle_split();
    return;
  }
  if (!close_split_btn_.empty() && inside(close_split_btn_, x, y)) {
    split_tab_ = -1;
    split_h_ = false;
    focus_right_ = false;
    layout_views();
    return;
  }
  if (inside(plus_, x, y)) {
    new_blank();
    return;
  }
  for (size_t i = 0; i < tabs_.size(); ++i) {
    const Rect& r = tabs_[i].box;
    if (!inside(tab_viewport_, x, y) || !inside(r, x, y)) continue;
    settings_.close();
    if (x >= r.right() - 26) {
      focus_tab(static_cast<int>(i));
      close_tabs({static_cast<int>(i)});
    } else {
      focus_tab(static_cast<int>(i));
      tab_drag_ = static_cast<int>(i);
    }
    return;
  }
}

void Workspace::editor_key(const KeyEvent& ev) {
  Tab* t = active();
  if (!t) {
    if (!ev.text.empty()) new_blank();
    return;
  }
  EditorView& v = *t->view;
  if (ev.alt && ev.code == 'z') {
    const bool next = !v.word_wrap();
    v.set_word_wrap(next);
    if (split_on() && split_tab_ >= 0 && split_tab_ < static_cast<int>(tabs_.size())) {
      tabs_[static_cast<size_t>(split_tab_)].view->set_word_wrap(next);
    }
    return;
  }
  if (ev.alt && ev.shift && ev.code == 'f') {
    format_document();
    return;
  }
  if (ev.alt && ev.shift && ev.code == 'a') {
    toggle_block_comment();
    return;
  }
  switch (ev.key) {
    case Key::Left:
      if (ev.ctrl && ev.alt) {
        swap_groups();
        return;
      }
      if (ev.ctrl && !ev.alt) {
        v.move_word(-1, ev.shift);
        return;
      }
      if (ev.alt && ev.shift) {
        v.expand_selection(-1);
        return;
      }
      v.move(-1, 0, ev.shift);
      return;
    case Key::Right:
      if (ev.ctrl && ev.alt) {
        swap_groups();
        return;
      }
      if (ev.ctrl && !ev.alt) {
        v.move_word(1, ev.shift);
        return;
      }
      if (ev.alt && ev.shift) {
        v.expand_selection(1);
        return;
      }
      v.move(1, 0, ev.shift);
      return;
    case Key::Up:
      if (ev.ctrl && ev.alt) {
        v.add_cursor(-1);
        return;
      }
      if (ev.ctrl && !ev.alt && !ev.shift) {
        v.scroll_rows(-1);  // Ctrl+↑：只滚视口，光标不动
        return;
      }
      if (ev.alt && ev.shift) {
        v.duplicate_lines(-1);
        return;
      }
      if (ev.alt) {
        v.move_lines(-1);
        return;
      }
      v.move(0, -1, ev.shift);
      return;
    case Key::Down:
      if (ev.ctrl && ev.alt) {
        v.add_cursor(1);
        return;
      }
      if (ev.ctrl && !ev.alt && !ev.shift) {
        v.scroll_rows(1);
        return;
      }
      if (ev.alt && ev.shift) {
        v.duplicate_lines(1);
        return;
      }
      if (ev.alt) {
        v.move_lines(1);
        return;
      }
      v.move(0, 1, ev.shift);
      return;
    case Key::Home:
      if (ev.ctrl) v.to_file_start(ev.shift);
      else v.to_line_start(ev.shift);
      return;
    case Key::End:
      if (ev.ctrl) v.to_file_end(ev.shift);
      else v.to_line_end(ev.shift);
      return;
    case Key::Escape: v.clear_multi(); return;
    case Key::PageUp: v.page(-1, ev.shift); return;
    case Key::PageDown: v.page(1, ev.shift); return;
    case Key::Backspace:
      if (ev.ctrl && !ev.alt)
        v.delete_word_backward();
      else
        v.backspace();
      return;
    case Key::Delete:
      if (ev.ctrl && !ev.alt)
        v.delete_word_forward();
      else
        v.delete_forward();
      return;
    case Key::Enter:
      if (ev.ctrl) {
        if (ev.shift) v.insert_line_above();
        else v.insert_line_below();
        return;
      }
      v.newline();
      return;
    case Key::Tab:
      if (ev.shift) {
        v.indent_lines(-1);  // 选区/多光标也能整块反缩进
      } else if (v.has_selection()) {
        v.indent_lines(1);
      } else if (!v.try_expand_snippet(std::filesystem::path(t->doc->path()).extension().string())) {
        v.tab();
      }
      return;
    default: return;
  }
}

void Workspace::copy_selection(bool cut) {
  Tab* t = active();
  if (!t) return;
  std::string sel = t->view->all_selection_text();
  if (sel.empty()) {
    // 没有选区时按 VS Code 的规矩操作整行：连换行一起复制/剪切
    const int row = t->view->cursor_row();
    const size_t begin = t->doc->line_begin(row);
    const size_t end = t->doc->line_end(row);
    sel = t->doc->text().substr(begin, end - begin);
    sel += "\n";
    if (clipboard_) clipboard_->set(sel);
    if (cut) {
      // 剪切整行：连换行一起删，否则会留下空行
      const size_t hard_end =
          row + 1 < t->doc->line_count() ? t->doc->line_begin(row + 1) : t->doc->text().size();
      t->view->select_range(begin, hard_end);
      t->view->delete_selection();
    }
    return;
  }
  if (clipboard_) clipboard_->set(sel);
  if (cut) t->view->delete_selection();
}

void Workspace::paste_clipboard() {
  Tab* t = active();
  if (!t || !clipboard_) return;
  // 剪贴板里是图片：先落盘成 assets/paste-时间戳.png，再往正文里插链接
  const std::string png = clipboard_->get_image();
  if (!png.empty()) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const std::string base = root_dir_.empty() ? fs::current_path(ec).string() : root_dir_;
    fs::create_directories(io_path(base) / "assets", ec);
    std::time_t now = std::time(nullptr);
    std::tm tm{};
    core::localtime_of(now, tm);
    char stamp[32] = {};
    std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
    const std::string name = std::string("paste-") + stamp + ".png";
    const fs::path full = io_path(base) / "assets" / name;
    std::ofstream out(full, std::ios::binary);
    if (!out) return;
    out.write(png.data(), static_cast<std::streamsize>(png.size()));
    out.close();
    const std::string rel = (fs::path("assets") / name).string();
    const std::string snippet = lower_ext(t->doc->path()) == ".md" ? "![](" + rel + ")" : rel;
    t->view->insert_text(snippet);
    return;
  }
  std::string text = clipboard_->get();
  if (text.empty()) return;
  // 别的程序给的换行可能是 CRLF，统一成 LF，否则会多出 ^M
  std::string clean;
  clean.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\r') {
      if (i + 1 < text.size() && text[i + 1] == '\n') continue;
      clean.push_back('\n');
    } else {
      clean.push_back(text[i]);
    }
  }
  t->view->paste_text(clean);
}

void Workspace::show_find(bool replace) {
  std::string seed;
  find_scope_valid_ = false;
  if (const Tab* t = active()) {
    find_scope_valid_ = t->view->selection_bounds(find_scope_begin_, find_scope_end_);
    std::string sel = t->view->selection_text();
    // 选区跨行时取第一行、且限长，避免搜索框里塞一整段
    const size_t nl = sel.find('\n');
    if (nl != std::string::npos) sel.resize(nl);
    if (sel.size() > 80) sel.resize(80);
    seed = sel;
  }
  find_.open(replace, seed);
  find_.place(Rect{editor_x_, editor_top_, content_w(),
                   static_cast<double>(h_) - menu_h() - tab_h()});
  refresh_find(true);
}

std::vector<std::string> Workspace::list_project_files() const {
  namespace fs = std::filesystem;
  static const std::unordered_set<std::string> kSkip{
      "node_modules", "__pycache__", ".git", ".svn", ".hg", ".cache", "venv", ".venv"};
  std::vector<std::string> out;
  std::error_code ec;
  std::vector<std::string> roots = workspace_roots();
  if (roots.empty()) roots.push_back(fs::current_path(ec).string());
  const int budget = 5000 / static_cast<int>(roots.size());
  for (const std::string& root : roots) {
    int left = budget;
    // 目录枚举走平台实现：长路径/\\?\ 也能列，不会卡在 libstdc++ 的迭代器上。
    std::vector<std::string> pending{root};
    while (!pending.empty() && left > 0) {
      const std::string dir = std::move(pending.back());
      pending.pop_back();
      for (const core::DirEntry& entry : core::list_dir(dir)) {
        if (entry.dir) {
          if (kSkip.count(entry.name) != 0) continue;
          pending.push_back(core::join_path(dir, entry.name));
          continue;
        }
        out.push_back(core::join_path(dir, entry.name));
        if (--left == 0) break;
      }
    }
  }
  std::sort(out.begin(), out.end());
  return out;
}

std::vector<std::string> Workspace::workspace_roots() const {
  std::vector<std::string> all;
  if (!root_dir_.empty()) all.push_back(root_dir_);
  all.insert(all.end(), extra_roots_.begin(), extra_roots_.end());
  return all;
}

std::string Workspace::root_for(const std::string& path) const {
  std::string best;
  for (const std::string& r : workspace_roots())
    if (path_inside(path, r) && r.size() >= best.size()) best = r;
  if (best.empty()) best = root_dir_.empty() ? "." : root_dir_;
  return best;
}

std::vector<std::string> Workspace::search_excludes() const {
  std::vector<std::string> globs;
  for (const std::string& root : workspace_roots()) {
    std::ifstream in(io_path(root + "/.vscode/settings.json"));
    if (!in) continue;
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::string err;
    const core::Json json = core::Json::parse(text, &err);
    if (!err.empty()) continue;  // 用户正在编辑这个文件：下次搜索再读，不打断工作。
    for (const char* key : {"search.exclude", "files.exclude"}) {
      const core::Json* table = json.find(key);
      if (!table || !table->object_items()) continue;
      for (const auto& [glob, value] : *table->object_items())
        if (value.is_bool() && value.boolean()) globs.push_back(glob);
    }
  }
  return globs;
}

std::vector<Picker::Item> Workspace::file_items() {
  static const std::unordered_set<std::string> kBinaryExt{
      ".o", ".a", ".so", ".dylib", ".dll", ".exe", ".png", ".jpg", ".jpeg", ".gif", ".ico",
      ".pdf", ".zip", ".gz", ".tar", ".xz", ".pyc", ".xwd", ".bin", ".woff", ".ttf"};
  std::vector<Picker::Item> items;
  for (std::string path : list_project_files()) {
    if (kBinaryExt.count(std::filesystem::path(path).extension().string()) != 0) continue;
    std::error_code ec;
    const std::string rel = std::filesystem::relative(path, root_for(path), ec).string();
    items.push_back(Picker::Item{ec ? path : rel, std::filesystem::path(path).filename().string(),
                                 [this, path] { open_or_focus(path); }});
  }
  return items;
}

void Workspace::quick_open() {
  quick_mode_ = 0;
  auto items = file_items();
  const bool none = items.empty();
  picker_.open("快速打开", std::move(items));
  if (none) picker_.set_prompt("工作区里没有可打开的文件，先打开文件夹");
  picker_.set_prefix_chars(">@#:");
  picker_.set_on_query([this](const std::string& q) { quick_open_mode(q); });
}

void Workspace::quick_open_mode(const std::string& q) {
  const char first = q.empty() ? 0 : q.front();
  const char mode = (first == '>' || first == '@' || first == '#' || first == ':') ? first : 0;
  if (mode == quick_mode_) return;
  quick_mode_ = mode;
  picker_.set_title(mode == '>'   ? "命令"
                    : mode == '@' ? "符号"
                    : mode == '#' ? "工作区符号"
                    : mode == ':' ? "转到行"
                                  : "快速打开");
  picker_.set_submit(nullptr);
  picker_.set_prompt("");
  switch (mode) {
    case '>': picker_.set_items(command_items()); break;
    case '@': picker_.set_items(symbol_items()); break;
    case '#': picker_.set_items(workspace_symbol_items()); break;
    case ':': {
      picker_.set_items({});
      picker_.set_prompt("输入行号或 行:列 后回车");
      picker_.set_submit([this](const std::string& text) { goto_line_text(text); });
      break;
    }
    default: picker_.set_items(file_items()); break;
  }
}

void Workspace::project_search() {
  // 侧栏内嵌搜索（Ctrl+Shift+F / 活动栏）：切到搜索视图并聚焦输入框。
  sidebar_open_ = true;
  side_tab_ = SideTab::Search;
  layout_views();
  search_view_.set_focus(true);
}

void Workspace::start_search(SearchTarget target, const std::string& query) {
  if (query.empty()) return;
  const uint64_t generation = ++search_generation_;
  const size_t preview_bytes = target == SearchTarget::Sidebar ? 120 : 300;
  std::vector<std::string> roots = workspace_roots();
  for (std::string& root : roots) root = absolute_path(root);
  std::vector<core::SearchDocument> documents;
  for (const Tab& tab : tabs_) {
    // 只快照脏文档；干净文件仍由后台读磁盘，避免无谓复制整个工作区。
    if (tab.doc->dirty() && !tab.doc->path().empty())
      documents.push_back(core::SearchDocument{absolute_path(tab.doc->path()), tab.doc->text()});
  }
  // 侧栏两个过滤框叠加在 settings.json 的排除规则之上：用户当场写的优先。
  std::vector<std::string> excludes = search_excludes();
  for (std::string& glob : search_view_.exclude_globs()) excludes.push_back(std::move(glob));
  std::vector<std::string> includes = search_view_.include_globs();
  if (!search_thread_.joinable()) search_thread_ = std::thread(&Workspace::search_worker, this);
  {
    std::lock_guard<std::mutex> lock(search_mu_);
    // 队列只保留最新请求；连续输入时绝不在 UI 线程 join 旧 IO。
    search_request_ = SearchRequest{generation, target, query,
                                    std::move(roots),   std::move(excludes), std::move(includes),
                                    std::move(documents), search_view_.options(), preview_bytes};
    search_ready_ = false;
  }
  search_cv_.notify_one();
}

void Workspace::search_worker() {
  std::unique_lock<std::mutex> lock(search_mu_);
  while (true) {
    search_cv_.wait(lock, [this] { return search_stop_ || search_request_.has_value(); });
    if (search_stop_) return;
    if (!search_request_.has_value()) continue;
    SearchRequest request = std::move(search_request_.value());
    search_request_.reset();
    lock.unlock();

    const uint64_t generation = request.generation;
    const auto cancelled = [this, generation] { return search_generation_ != generation; };
    std::vector<std::string> paths =
        core::list_search_files(request.roots, 5000, cancelled, request.excludes,
                                request.includes);
    if (!cancelled()) {
      for (const core::SearchDocument& document : request.documents) {
        if (std::find(paths.begin(), paths.end(), document.path) == paths.end())
          paths.push_back(document.path);
      }
      std::sort(paths.begin(), paths.end());
      const auto root_for = [&request](const std::string& path) {
        std::string best;
        for (const std::string& root : request.roots)
          if (path_inside(path, root) && root.size() >= best.size()) best = root;
        return best;
      };
      core::SearchResult result = core::search_files(paths, request.query, root_for, 200,
                                                      request.preview_bytes, cancelled,
                                                      request.documents, request.options);
      if (!result.cancelled && !cancelled()) {
        lock.lock();
        search_completion_ =
            SearchCompletion{generation, request.target, request.query, std::move(result)};
        search_ready_ = true;
        lock.unlock();
      }
    }
    lock.lock();
  }
}

void Workspace::run_sidebar_search() {
  const std::string query = search_view_.query();
  if (query.empty()) {
    ++search_generation_;
    search_view_.clear_results();
    return;
  }
  search_view_.set_searching(query);
  start_search(SearchTarget::Sidebar, query);
}

bool Workspace::poll_search() {
  SearchCompletion completion;
  {
    // 取结果和清「就绪」必须在同一把锁里，否则 worker 刚写入的新结果会被这里清掉标志。
    std::lock_guard<std::mutex> lock(search_mu_);
    if (!search_ready_) return false;
    completion = std::move(search_completion_);
    search_ready_ = false;
  }
  if (completion.generation != search_generation_ || completion.result.cancelled) return false;
  if (completion.target == SearchTarget::Replace) {
    const std::string loading = "在文件中替换：" + completion.query + "（正在搜索）";
    if (!picker_.active() || picker_.title() != loading) return false;
    picker_.close();
    if (!completion.result.error.empty()) {
      notify("正则错误：" + completion.result.error);
      return true;
    }
    if (completion.result.hits.empty()) {
      notify("没有可替换的匹配");
      return true;
    }
    const std::vector<core::SearchHit> hits = completion.result.hits;
    const std::string repl = replace_text_;
    // 确认框可能停留一会儿，替换语义按发起搜索时的选项定格。
    const bool preserve_case = search_view_.options().preserve_case;
    std::string label = "确认替换 " + std::to_string(hits.size()) + " 处";
    if (completion.result.truncated) label += "（已达搜索上限）";
    ctx_.open(editor_x_ + 40, menu_h() + 30,
              {{label, [this, hits, repl, preserve_case] {
                  apply_global_replace(hits, repl, preserve_case);
                }},
               {"取消", [] {}}});
    return true;
  }
  if (completion.target == SearchTarget::Sidebar) {
    // 用户在任务运行期间改了查询，旧结果不能覆盖新输入。
    if (completion.query != search_view_.query()) return false;
    search_view_.set_results(std::move(completion.result.hits), completion.query,
                             completion.result.truncated, completion.result.error);
    return true;
  }

  const std::string loading_title = "搜索：" + completion.query + "（正在搜索）";
  // 浮层已关闭或换成别的命令时，不允许旧搜索把它抢回来。
  if (!picker_.active() || picker_.title() != loading_title) return false;
  if (!completion.result.error.empty()) {
    picker_.open("搜索：" + completion.query + "（无效正则）", {});
    picker_.set_prompt(completion.result.error);
    picker_.set_submit([this](const std::string& query) { run_project_search(query); });
    return true;
  }
  std::vector<Picker::Item> items;
  for (const core::SearchHit& hit : completion.result.hits) {
    items.push_back(Picker::Item{hit.rel + ":" + std::to_string(hit.line) + "  " + hit.text,
                                 std::to_string(hit.line),
                                 [this, path = hit.path, row = hit.line, col = hit.col] {
                                   open_or_focus(path);
                                   if (Tab* t = active()) t->view->goto_position(row - 1, col);
                                 }});
  }
  if (items.empty()) {
    picker_.open("搜索：" + completion.query + "（无结果）", {});
    picker_.set_submit([this](const std::string& query) { run_project_search(query); });
    return true;
  }
  const std::string count = completion.result.truncated
                                ? "前 " + std::to_string(items.size()) + " 条，已达上限"
                                : std::to_string(items.size()) + " 条";
  picker_.open("搜索：" + completion.query + "（" + count + "）", std::move(items));
  return true;
}

void Workspace::open_search_hit(int index) {
  if (index < 0 || index >= static_cast<int>(search_view_.hit_count())) return;
  // 打开文件会改变侧栏状态，先复制结果并把文本焦点交给编辑器。
  const SearchView::Hit selected = search_view_.hit(static_cast<size_t>(index));
  search_view_.set_focus(false);
  open_or_focus(selected.path);
  if (Tab* t = active()) t->view->goto_position(selected.line - 1, selected.col);
}

namespace {
/// 取 git 输出里最后一行非空内容，用来做提示语。
std::string git_last_line(const std::string& out) {
  std::string last;
  size_t pos = 0;
  while (pos <= out.size()) {
    const size_t nl = out.find('\n', pos);
    const std::string line = out.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
    if (!line.empty() && line.find_first_not_of(" \r\t") != std::string::npos) last = line;
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  return last;
}
}  // namespace

void Workspace::git_pull() {
  const std::string root = root_dir_;
  if (!git_run_ || root.empty()) {
    notify("这里没有 git 仓库");
    return;
  }
  const std::string out = git_run_("git -C " + shell_quote(root) + " pull --ff-only 2>&1");
  notify("拉取：" + git_last_line(out));
  refresh_git_marks();
  if (scm_.visible()) scm_refresh();
}

void Workspace::git_push() {
  const std::string root = root_dir_;
  if (!git_run_ || root.empty()) {
    notify("这里没有 git 仓库");
    return;
  }
  const std::string out = git_run_("git -C " + shell_quote(root) + " push 2>&1");
  notify("推送：" + git_last_line(out));
  refresh_git_marks();
  if (scm_.visible()) scm_refresh();
}

void Workspace::git_sync() {
  const std::string root = root_dir_;
  if (!git_run_ || root.empty()) {
    notify("这里没有 git 仓库");
    return;
  }
  const std::string pulled = git_run_("git -C " + shell_quote(root) + " pull --ff-only 2>&1");
  const std::string pushed = git_run_("git -C " + shell_quote(root) + " push 2>&1");
  notify("同步：" + git_last_line(pushed.empty() ? pulled : pushed));
  refresh_git_marks();
  if (scm_.visible()) scm_refresh();
}

void Workspace::show_branch_picker() {
  if (!git_run_ || root_dir_.empty()) {
    notify("这里没有 git 仓库");
    return;
  }
  const std::string out = git_run_(
      "git -C " + shell_quote(root_dir_) + " branch --format='%(refname:short)'");
  std::vector<Picker::Item> items;
  size_t pos = 0;
  while (pos < out.size()) {
    size_t eol = out.find('\n', pos);
    if (eol == std::string::npos) eol = out.size();
    std::string name = out.substr(pos, eol - pos);
    pos = eol + 1;
    if (name.empty() || name == "*") continue;
    if (name.rfind("* ", 0) == 0) name.erase(0, 2);
    if (name.empty()) continue;
    items.push_back({name, "", [this, name] { checkout_branch(name); }});
  }
  items.push_back({"＋ 新建分支…", "checkout -b", [this] {
    prompt_.open("新分支名", "", [this](const std::string& name) {
      if (name.empty() || !git_run_) return;
      (void)git_run_("git -C " + shell_quote(root_dir_) + " checkout -b " + shell_quote(name) +
                     " 2>&1");
      notify("已创建并切换到分支 " + name);
      if (scm_.visible()) scm_refresh();
      sidebar_.reload();
      lsp_dirty_ = true;
    });
  }});
  picker_.open("切换分支", std::move(items));
}

void Workspace::checkout_branch(const std::string& name) {
  if (!git_run_) return;
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  (void)git_run_("git -C " + shell_quote(root) + " checkout " + shell_quote(name) + " 2>&1");
  notify("已切换到分支 " + name);
  if (scm_.visible()) scm_refresh();
  sidebar_.reload();
  lsp_dirty_ = true;
}

void Workspace::show_replace_in_files() {
  picker_.open("在文件中替换：输入要查找的内容", {});
  picker_.set_submit([this](const std::string& q) {
    if (q.empty()) return;
    replace_query_ = q;
    picker_.open("在文件中替换：" + q + " → 输入替换内容（留空等于删除）", {});
    picker_.set_submit([this](const std::string& r) { run_replace_in_files(r); }, true);
  });
}

void Workspace::run_replace_in_files(const std::string& repl) {
  if (replace_query_.empty()) return;
  replace_text_ = repl;
  picker_.open("在文件中替换：" + replace_query_ + "（正在搜索）", {});
  start_search(SearchTarget::Replace, replace_query_);
}

void Workspace::toggle_preserve_case() {
  search_view_.toggle_preserve_case();
  notify(search_view_.options().preserve_case ? "全局替换将保留每个命中的大小写"
                                              : "全局替换不保留大小写");
}

void Workspace::apply_global_replace(const std::vector<core::SearchHit>& hits,
                                     const std::string& repl, bool preserve_case) {
  std::map<std::string, std::vector<core::SearchHit>> by_path;
  for (const core::SearchHit& hit : hits) by_path[hit.path].push_back(hit);
  replace_backups_.clear();
  size_t changed_files = 0;
  size_t replacements = 0;
  size_t failed = 0;
  const auto set_history = [this](core::Document& doc, const std::string& path) {
    if (root_dir_.empty()) return;
    std::error_code ec;
    std::string key = std::filesystem::relative(path, root_dir_, ec).string();
    if (ec || key.empty()) key = std::filesystem::path(path).filename().string();
    std::replace(key.begin(), key.end(), '/', '_');
    doc.set_history_dir(root_dir_ + "/.quanta/history/" + key);
  };
  for (const auto& [path, file_hits] : by_path) {
    Tab* open = nullptr;
    for (Tab& tab : tabs_)
      if (absolute_path(tab.doc->path()) == path) {
        open = &tab;
        break;
      }
    core::Document disk;
    core::Document* doc = open ? open->doc.get() : &disk;
    if (!open) {
      // 搜索到确认之间文件可能被外部删除；单个文件失败不能中断整个替换。
      try {
        disk = core::Document::open(path);
      } catch (const std::exception&) {
        ++failed;
        continue;
      }
    }
    const bool was_dirty = doc->dirty();
    const std::string before = doc->text();
    core::ReplaceResult result =
        core::replace_search_hits(before, file_hits, repl, preserve_case);
    if (result.replacements == 0) continue;
    if (open) open->view->prepare_edit();
    doc->begin_edit_group();
    doc->splice(0, before.size(), result.text);
    doc->end_edit_group();
    if (open) open->view->sync_to_document();
    if (!open) {
      set_history(disk, path);
      try {
        disk.save();
      } catch (const std::exception&) {
        ++failed;
        continue;
      }
    }
    replace_backups_.push_back(ReplaceBackup{path, before, std::move(result.text),
                                             open != nullptr, was_dirty});
    ++changed_files;
    replacements += result.replacements;
  }
  std::string message = "替换完成：" + std::to_string(replacements) + " 处 / " +
                        std::to_string(changed_files) + " 个文件";
  if (failed > 0) message += "，" + std::to_string(failed) + " 个文件读取或保存失败";
  notify(message);
  lsp_dirty_ = true;
}

void Workspace::undo_global_replace() {
  if (replace_backups_.empty()) {
    notify("没有可撤销的全局替换");
    return;
  }
  size_t restored = 0;
  std::vector<ReplaceBackup> remaining;
  const auto set_history = [this](core::Document& doc, const std::string& path) {
    if (root_dir_.empty()) return;
    std::error_code ec;
    std::string key = std::filesystem::relative(path, root_dir_, ec).string();
    if (ec || key.empty()) key = std::filesystem::path(path).filename().string();
    std::replace(key.begin(), key.end(), '/', '_');
    doc.set_history_dir(root_dir_ + "/.quanta/history/" + key);
  };
  const auto splice_all = [](core::Document& doc, const std::string& text,
                             EditorView* view = nullptr) {
    if (view) view->prepare_edit();
    doc.begin_edit_group();
    doc.splice(0, doc.text().size(), text);
    doc.end_edit_group();
  };
  for (auto it = replace_backups_.rbegin(); it != replace_backups_.rend(); ++it) {
    const ReplaceBackup& backup = *it;
    Tab* open = nullptr;
    for (Tab& tab : tabs_)
      if (absolute_path(tab.doc->path()) == backup.path) {
        open = &tab;
        break;
      }
    bool ok = false;
    try {
      if (open && open->doc->text() != backup.after) {
        remaining.push_back(backup);
        continue;
      }
      if (open && backup.was_open && backup.was_dirty) {
        splice_all(*open->doc, backup.before, open->view.get());
        ok = true;
      } else if (open && backup.was_open) {
        const core::Document disk = core::Document::open(backup.path);
        if (disk.text() == backup.before) {
          open->doc->reload();
          ok = true;
        } else if (disk.text() == backup.after) {
          splice_all(*open->doc, backup.before, open->view.get());
          set_history(*open->doc, backup.path);
          open->doc->save();
          ok = true;
        }
      } else {
        core::Document doc = core::Document::open(backup.path);
        if (doc.text() == backup.after) {
          splice_all(doc, backup.before);
          set_history(doc, backup.path);
          doc.save();
          ok = true;
        }
      }
    } catch (const std::exception&) {
      ok = false;
    }
    if (ok && open) open->view->sync_to_document();
    if (ok)
      ++restored;
    else
      remaining.push_back(backup);
  }
  replace_backups_ = std::move(remaining);
  std::string message = "已撤销 " + std::to_string(restored) + " 个文件的全局替换";
  if (!replace_backups_.empty())
    message += "，" + std::to_string(replace_backups_.size()) + " 个文件因后续改动跳过";
  notify(message);
  lsp_dirty_ = true;
}

void Workspace::show_workspace_symbols() {
  picker_.open("转到工作区符号", {});
  picker_.set_submit([this](const std::string& q) { run_workspace_symbols(q); });
}

void Workspace::run_workspace_symbols(const std::string& query) {
  Tab* t = active();
  const std::string path = t ? t->doc->path() : std::string();
  const bool py = path.size() > 3 && path.compare(path.size() - 3, 3, ".py") == 0;
  core::LspClient* client = py ? lsp_py_ : lsp_cpp_;
  if (!client || !client->running()) {
    notify("语言服务器没在运行，搜不了工作区符号");
    return;
  }
  syms_pending_ = true;
  syms_sent_ms_ = now_ms();
  syms_request_ = client->workspace_symbols(query);
}

void Workspace::on_lsp_symbols(int id, std::vector<core::LspSymbol> syms) {
  if (!syms_pending_ || id != syms_request_) return;
  syms_pending_ = false;
  syms_request_ = -1;
  std::vector<Picker::Item> items;
  items.reserve(syms.size());
  for (const core::LspSymbol& s : syms) {
    std::error_code ec;
    std::string rel = std::filesystem::relative(s.loc.path, root_for(s.loc.path), ec).string();
    if (ec) rel = s.loc.path;
    Picker::Item item;
    item.label = s.name + "   " + rel;
    const int line = s.loc.range.start.line + 1;
    item.detail = s.container.empty() ? "第 " + std::to_string(line) + " 行"
                                      : s.container + " · 第 " + std::to_string(line) + " 行";
    const core::LspLocation copy = s.loc;
    item.run = [this, copy] {
      open_or_focus(copy.path);
      Tab* tab = active();
      if (!tab) return;
      tab->view->goto_position(copy.range.start.line,
                               static_cast<size_t>(copy.range.start.character));
      lsp_dirty_ = true;
    };
    items.push_back(std::move(item));
  }
  if (items.empty()) {
    notify("没有匹配的工作区符号");
    return;
  }
  const std::string title = "工作区符号（" + std::to_string(items.size()) + "）";
  picker_.open(title, std::move(items));
}

void Workspace::on_lsp_folding_ranges(int id, std::vector<core::LspFoldingRange> ranges) {
  if (!folds_lsp_pending_ || id != folds_lsp_request_) return;
  folds_lsp_pending_ = false;
  folds_lsp_request_ = -1;
  Tab* t = active();
  if (!t || !t->view->folds_on() || t->doc->version() != folds_lsp_version_) return;
  std::vector<std::pair<int, int>> folds;
  folds.reserve(ranges.size());
  for (const core::LspFoldingRange& range : ranges) {
    if (range.end_line > range.start_line)
      folds.push_back({range.start_line, range.end_line + 1});
  }
  t->view->set_folding_ranges(std::move(folds), t->doc->version());
  lsp_dirty_ = true;
}

void Workspace::on_lsp_document_symbols(int id, std::vector<core::LspDocumentSymbol> syms) {
  const bool for_picker = doc_syms_pending_ && id == doc_syms_request_;
  if (for_picker) {
    doc_syms_pending_ = false;
    doc_syms_request_ = -1;
  } else if (!outline_lsp_pending_ || id != outline_lsp_request_) {
    return;
  }
  Tab* t = active();
  if (!t) return;
  const unsigned version = for_picker ? doc_syms_version_ : outline_lsp_version_;
  const std::string path = for_picker ? doc_syms_path_ : absolute_path(t->doc->path());
  if (t->doc->version() != version) return;
  if (!syms.empty()) {
    doc_syms_cache_ = syms;
    doc_syms_path_ = path;
    doc_syms_version_ = version;
  }
  if (for_picker) {
    if (!syms.empty()) {
      open_symbol_picker(syms);
    } else {
      auto items = symbol_items();
      if (!items.empty()) picker_.open("符号", std::move(items));
    }
    return;
  }
  outline_lsp_pending_ = false;
  outline_lsp_request_ = -1;
  if (!outline_.visible() || active_ != outline_lsp_tab_) return;
  if (syms.empty()) return;  // 服务器没给结果时保留本地大纲
  std::vector<Outline::Entry> entries;
  entries.reserve(syms.size());
  for (const core::LspDocumentSymbol& sym : syms)
    entries.push_back(Outline::Entry{sym.name, sym.row, sym.depth});
  outline_.set_entries(std::move(entries));
  outline_version_ = outline_lsp_version_;
  outline_tab_ = outline_lsp_tab_;
  lsp_dirty_ = true;
}

void Workspace::right_click(double x, double y) {
  // 模态浮层未关闭时，右键不能落到它下面的编辑器、文件树或终端。
  if (dialog_.active() || prompt_.active() || picker_.active() ||
      (settings_.active() && inside(settings_.area(), x, y)) || menu_.open() || diff_.visible() ||
      md_.visible())
    return;
  // 右侧终端列表或底部标签条右键：关闭终端 / 关闭其它 / 新建 / 分割 / 关闭面板
  auto open_term_ctx = [&](int idx, bool on_term) {
    std::vector<ContextMenu::Item> items;
    items.push_back({"关闭终端", [this, idx, on_term] {
                       if (on_term)
                         term_close_tab(idx);
                       else
                         hide_bottom();
                     }});
    if (term_tab_count() > 1) {
      items.push_back({"关闭其它终端", [this, idx] {
                         for (int i = term_tab_count() - 1; i >= 0; --i)
                           if (i != idx) term_close_tab(i);
                       }});
    }
    items.push_back({"", nullptr, true});
    items.push_back({"新建终端", [this] { term_new_tab(); }});
    items.push_back({"拆分终端", [this] { toggle_term_split(); }});
    items.push_back({"", nullptr, true});
    items.push_back({"关闭面板", [this] { hide_bottom(); }});
    ctx_.open(x, y, std::move(items));
  };
  for (const auto& [row_box, idx] : term_list_hits_) {
    if (inside(row_box, x, y)) {
      open_term_ctx(idx, true);
      return;
    }
  }
  const Rect ptab_rc = panel_box();
  if (!ptab_rc.empty() && !bottom_hits_.empty() && y >= ptab_rc.y &&
      y < ptab_rc.y + bottom_tab_h() && x >= ptab_rc.x && x < ptab_rc.right()) {
    int which = -1;
    for (const BottomTabHit& hit : bottom_hits_)
      if (x >= hit.x && x < hit.x + hit.w) which = hit.which;
    const bool on_term = which >= 0 && which < term_tab_count();
    open_term_ctx(on_term ? which : term_active_, on_term);
    return;
  }
  // 终端右键：粘贴 / 清屏 / 新建 / 拆分 / 关闭
  const Rect pbody_rc = panel_body();
  if (term().visible() && !pbody_rc.empty() && x >= pbody_rc.x && y >= pbody_rc.y &&
      y < pbody_rc.bottom()) {
    term_focus_ = true;
    if (term_split_on() && x > term().area().right()) term_focus_right_ = true;
    else if (term_split_on()) term_focus_right_ = false;
    std::vector<ContextMenu::Item> items;
    if (input_term().has_selection()) {
      items.push_back({"复制", [this] {
                         const std::string sel = input_term().selection_text();
                         if (!sel.empty() && clipboard_) clipboard_->set(sel);
                       }});
    }
    items.push_back({"粘贴", [this] {
                       if (clipboard_) input_term().text(clipboard_->get());
                     }});
    items.push_back({"清屏", [this] {
                       for (auto& tm : terms_)
                         if (tm->visible()) tm->clear();
                     }});
    items.push_back({"", nullptr, true});
    items.push_back({"新建终端", [this] { term_new_tab(); }});
    items.push_back({"拆分终端", [this] { toggle_term_split(); }});
    items.push_back({"", nullptr, true});
    items.push_back({"关闭面板", [this] { hide_bottom(); }});
    ctx_.open(x, y, std::move(items));
    return;
  }
  // 标签栏右键：关闭 / 关闭其他 / 关闭右侧
  if (y >= menu_h() && y < editor_top_) {
    for (size_t i = 0; i < tabs_.size(); ++i) {
      if (!inside(tab_viewport_, x, y) || !inside(tabs_[i].box, x, y)) continue;
      const int idx = static_cast<int>(i);
      std::vector<ContextMenu::Item> items;
      const bool pinned = tabs_[i].pinned;
      items.push_back({pinned ? "取消固定" : "固定标签", [this, idx] {
                         if (idx < static_cast<int>(tabs_.size()))
                           tabs_[static_cast<size_t>(idx)].pinned =
                               !tabs_[static_cast<size_t>(idx)].pinned;
                       }});
      items.push_back({"", nullptr, true});
      items.push_back({"关闭", [this, idx] {
                         active_ = idx;
                         close_active();
                       }});
      items.push_back({"关闭其他", [this, idx] {
                         std::vector<int> rest;
                         for (int i = 0; i < static_cast<int>(tabs_.size()); ++i)
                           if (i != idx) rest.push_back(i);
                         active_ = idx;
                         close_tabs(std::move(rest));
                       }});
      items.push_back({"关闭右侧", [this, idx] {
                         std::vector<int> right;
                         for (int i = idx + 1; i < static_cast<int>(tabs_.size()); ++i)
                           right.push_back(i);
                         close_tabs(std::move(right));
                       }});
      items.push_back({"关闭已保存", [this] {
                         std::vector<int> clean;
                         for (int i = 0; i < static_cast<int>(tabs_.size()); ++i)
                           if (!tabs_[static_cast<size_t>(i)].doc->dirty()) clean.push_back(i);
                         do_close_tabs(std::move(clean));
                       }});
      items.push_back({"全部关闭", [this] {
                         std::vector<int> all;
                         for (int i = 0; i < static_cast<int>(tabs_.size()); ++i) all.push_back(i);
                         close_tabs(std::move(all));
                       }});
      items.push_back({"拆分编辑器", [this, idx] {
                         active_ = idx;
                         toggle_split();
                       }});
      items.push_back({"在侧边打开", [this, idx] { open_to_side(idx); }});
      items.push_back({"在文件树中定位", [this, idx] {
                         if (idx < static_cast<int>(tabs_.size())) {
                           sidebar_.set_visible(true);
                           layout_views();
                           sidebar_.reveal(absolute_path(tabs_[static_cast<size_t>(idx)].doc->path()));
                         }
                       }});
      if (!tabs_[i].doc->path().empty())
        items.push_back({"在文件管理器中显示", [this, idx] {
                           if (idx >= static_cast<int>(tabs_.size())) return;
                           const std::string path =
                               absolute_path(tabs_[static_cast<size_t>(idx)].doc->path());
                           if (open_externally)
                             open_externally(core::from_path(to_path(path).parent_path()));
                         }});
      if (!tabs_[i].doc->path().empty())
        items.push_back({"复制路径", [this, idx] {
                           if (clipboard_) clipboard_->set(absolute_path(tabs_[static_cast<size_t>(idx)].doc->path()));
                         }});
      ctx_.open(x, y, std::move(items));
      return;
    }
  }
  // 编辑区里右键：给编辑器自己的上下文菜单，先把光标落到点的位置
  if (!sidebar_open_ || (x >= editor_x_ && x < content_right_)) {
    if (Tab* t = active(); t && y >= editor_top_ && y < h_ - bottom_h_ - status_h()) {
      focus_right_ = split_on() && (split_h_ ? y >= split_y_ : x >= split_x_);
      t->view->click(x - editor_x_, local_y(y), false);
      lsp_dirty_ = true;
      std::vector<ContextMenu::Item> items;
      items.push_back({"剪切", [this] { copy_selection(true); }});
      items.push_back({"复制", [this] { copy_selection(false); }});
      items.push_back({"粘贴", [this] { paste_clipboard(); }});
      items.push_back({"", {}, true});
      items.push_back({"转到定义", [this] { goto_definition(); }});
      items.push_back({"转到声明", [this] { goto_declaration(); }});
      items.push_back({"转到类型定义", [this] { goto_type_definition(); }});
      items.push_back({"转到实现", [this] { goto_implementation(); }});
      items.push_back({"查找引用", [this] { find_references(); }});
      items.push_back({"调用层级", [this] { show_call_hierarchy(); }});
      items.push_back({"类型层级", [this] { show_type_hierarchy(); }});
      items.push_back({"重命名符号", [this] { rename_symbol(); }});
      items.push_back({"显示悬停信息", [this] { show_hover_at_cursor(); }});
      items.push_back({"", {}, true});
      items.push_back({"切换行注释", [this] { toggle_comment(); }});
      items.push_back({"格式化文档", [this] { format_document(); }});
      items.push_back({"格式化选区", [this] { format_selection(); }});
      items.push_back({"", {}, true});
      items.push_back({"切换断点", [this] { toggle_breakpoint(); }});
      items.push_back({"条件断点", [this] { set_condition_breakpoint(); }});
      items.push_back({"添加日志点", [this] { set_logpoint(); }});
      items.push_back({"", {}, true});
      items.push_back({"命令面板", [this] { show_commands(); }});
      ctx_.open(x, y, std::move(items));
      return;
    }
  }
  std::string path;
  bool is_dir = false;
  if (!sidebar_.hit(x, y, path, is_dir)) {
    // 点在资源管理器空白处：只给新建与刷新，不摆重命名/删除这种对根目录无意义的项
    const std::string root = root_dir_.empty() ? "." : root_dir_;
    ctx_.open(x, y, {{"新建文件", [this, root] { prompt_new(root, false); }},
                     {"新建文件夹", [this, root] { prompt_new(root, true); }},
                     {"刷新", [this] {
                        sidebar_.reload();
                        scm_refresh();
                      }}});
    return;
  }
  const std::filesystem::path target = to_path(path);
  const std::string dir = from_path(is_dir ? target : target.parent_path());
  std::vector<ContextMenu::Item> items;
  items.push_back({"新建文件", [this, dir] { prompt_new(dir, false); }});
  items.push_back({"新建文件夹", [this, dir] { prompt_new(dir, true); }});
  items.push_back({"重命名", [this, path] { prompt_rename(path); }});
  items.push_back({"复制路径", [this, path] {
                     if (clipboard_) clipboard_->set(path);
                   }});
  items.push_back({"复制相对路径", [this, path] {
                     std::error_code ec;
                     std::filesystem::path rel =
                         std::filesystem::relative(path, root_dir_.empty() ? "." : root_dir_, ec);
                     if (clipboard_) clipboard_->set(ec ? path : rel.string());
                   }});
  if (!is_dir) {
    items.push_back({"选择以比较", [this, path] { compare_path_ = path; }});
    if (!compare_path_.empty() && compare_path_ != path) {
      const std::string other = compare_path_;
      items.push_back({"与 " + std::filesystem::path(other).filename().string() + " 比较",
                       [this, other, path] { compare_files(other, path); }});
    }
  }
  if (is_dir) {
    for (size_t i = 0; i < extra_roots_.size(); ++i) {
      if (extra_roots_[i] != path) continue;
      items.push_back({"从工作区移除", [this, i] {
                         extra_roots_.erase(extra_roots_.begin() + static_cast<long>(i));
                         sync_sidebar_roots();
                         scm_refresh();
                         save_settings();
                         layout_views();
                       }});
    }
  }
  items.push_back({"在文件管理器中显示", [this, dir] {
                     if (open_externally) open_externally(dir);
                   }});
  items.push_back({"删除", [this, path, x, y] { confirm_delete(path, x, y); }});
  ctx_.open(x, y, std::move(items));
}

void Workspace::prompt_new(const std::string& dir, bool folder) {
  prompt_.open(folder ? "新建文件夹" : "新建文件", "", [this, dir, folder](const std::string& name) {
    if (name.empty()) return;
    const std::filesystem::path p = io_path(dir) / to_path(name);
    std::error_code ec;
    if (folder) {
      std::filesystem::create_directories(p, ec);
    } else {
      std::filesystem::create_directories(p.parent_path(), ec);
      // 同名新建只打开已有文件；截断空写会把用户没打开过的内容直接清掉。
      if (!ec && !std::filesystem::exists(p, ec)) {
        std::ofstream out(p, std::ios::binary);
        if (!out) {
          notify("新建文件失败：" + from_path(p));
          return;
        }
      }
    }
    if (ec) {
      notify(folder ? "新建文件夹失败：" + name : "新建文件失败：" + name);
      return;
    }
    sidebar_.reload();
    if (!folder) open_or_focus(from_path(p));
  });
}

void Workspace::confirm_delete(const std::string& path, double x, double y) {
  if (!root_dir_.empty() && path == root_dir_) return;  // 工作区根目录不给删
  const std::string name = from_path(to_path(path).filename());
  ctx_.open(x, y, {{"删除 " + name, [this, path, name] {
                      bool ok = false;
                      if (remove_tree) {
                        ok = remove_tree(path);
                      } else {
                        std::error_code ec;
                        std::filesystem::remove_all(to_path(path), ec);
                        ok = !ec;
                      }
                      if (!ok) notify("删除失败：" + name);
                      sidebar_.reload();
                    }},
                   {"取消", [] {}}});
}

void Workspace::confirm_delete_many(const std::vector<std::string>& paths, double x, double y) {
  if (paths.empty()) return;
  ctx_.open(x, y,
            {{"删除 " + std::to_string(paths.size()) + " 个项目",
              [this, paths] {
                int failed = 0;
                for (const std::string& p : paths) {
                  if (!root_dir_.empty() && p == root_dir_) continue;
                  bool ok = false;
                  if (remove_tree) {
                    ok = remove_tree(p);
                  } else {
                    std::error_code ec;
                    std::filesystem::remove_all(to_path(p), ec);
                    ok = !ec;
                  }
                  if (!ok) ++failed;
                }
                if (failed) notify(std::to_string(failed) + " 个项目删除失败");
                sidebar_.clear_selection();
                sidebar_.reload();
              }},
             {"取消", [] {}}});
}

void Workspace::tree_copy(bool cut) {
  // 多选时整批进剪贴板，单选沿用原路径
  const std::vector<std::string>& picked = sidebar_.selection();
  if (picked.size() > 1) {
    clip_paths_ = picked;
    clip_path_.clear();
    clip_cut_ = cut;
    return;
  }
  clip_paths_.clear();
  std::string path;
  bool is_dir = false;
  if (!sidebar_.focused_target(path, is_dir)) return;
  clip_path_ = path;
  clip_cut_ = cut;
}

void Workspace::tree_paste() {
  std::vector<std::string> sources;
  if (!clip_paths_.empty()) {
    sources = clip_paths_;
  } else if (!clip_path_.empty()) {
    sources.push_back(clip_path_);
  } else {
    return;
  }
  std::string path;
  bool is_dir = false;
  if (!sidebar_.focused_target(path, is_dir)) return;
  const std::filesystem::path dir = is_dir ? io_path(path) : io_path(path).parent_path();
  int failed = 0;
  for (const std::string& source_path : sources) {
    const std::filesystem::path source = io_path(source_path);
    std::error_code ec;
    // 词法路径看不出符号链接别名；复制到真实自身或子目录会造成递归嵌套。
    if (std::filesystem::is_directory(source, ec) && path_within(dir, source)) {
      ++failed;
      continue;
    }
    std::filesystem::path dst = dir / source.filename();
    if (!clip_cut_) {
      // 同名时按 “名字 copy”、“名字 copy 2” 递增，不覆盖已有文件。
      for (int n = 1; std::filesystem::exists(dst); ++n) {
        const std::string stem = from_path(source.stem());
        const std::string ext = from_path(source.extension());
        dst = dir / to_path(stem + " copy" + (n > 1 ? " " + std::to_string(n) : "") + ext);
      }
    } else if (same_path(core::from_path(dir), core::from_path(source.parent_path()))) {
      continue;
    }
    ec.clear();
    if (clip_cut_) {
      std::filesystem::rename(source, dst, ec);
    } else if (copy_tree) {
      if (!copy_tree(source_path, from_path(dst)))
        ec = std::make_error_code(std::errc::io_error);
    } else {
      std::filesystem::copy(source, dst,
                            std::filesystem::copy_options::recursive |
                                std::filesystem::copy_options::overwrite_existing,
                            ec);
    }
    if (ec) {
      ++failed;
      continue;
    }
    if (clip_cut_) path_renamed(source_path, dst);
  }
  if (clip_cut_) {
    clip_paths_.clear();
    clip_path_.clear();
    clip_cut_ = false;
  }
  if (failed) notify(std::to_string(failed) + " 个项目无法粘贴到目标位置");
  sidebar_.reload();
}

void Workspace::path_renamed(const std::string& old_path, const std::filesystem::path& new_path) {
  const std::string old_full = absolute_path(old_path);
  const std::string new_full = absolute_path(from_path(new_path));
  const auto migrated = [&](const std::string& value) {
    if (value.empty()) return value;
    const std::string full = absolute_path(value);
    if (full == old_full) return new_full;
    const std::filesystem::path relative = to_path(full).lexically_relative(to_path(old_full));
    if (relative.empty() || relative.is_absolute() || *relative.begin() == "..") return value;
    // 目录重命名或移动时，已打开的子文件、断点和最近记录也要一起迁移。
    return from_path(to_path(new_full) / relative);
  };
  if (!lsp_synced_path_.empty() && migrated(lsp_synced_path_) != lsp_synced_path_)
    close_lsp_document();
  for (Tab& tab : tabs_)
    if (!tab.doc->path().empty()) tab.doc->set_path(migrated(tab.doc->path()));
  const auto migrate_list = [&](std::vector<std::string>& values) {
    for (std::string& value : values) value = migrated(value);
  };
  migrate_list(recent_paths_);
  migrate_list(recent_files_);
  migrate_list(closed_paths_);
  migrate_list(extra_roots_);
  migrate_list(recent_workspaces_);
  root_dir_ = migrated(root_dir_);
  last_workspace_ = migrated(last_workspace_);
  compare_path_ = migrated(compare_path_);
  const auto migrate_map = [&](auto& values) {
    using Map = std::decay_t<decltype(values)>;
    Map result;
    for (auto& [key, value] : values) result[migrated(key)] = std::move(value);
    values = std::move(result);
  };
  migrate_map(breakpoints_);
  migrate_map(bp_conditions_);
  migrate_map(bp_logs_);
  std::set<std::string> warnings;
  for (const std::string& value : disk_warned_) warnings.insert(migrated(value));
  disk_warned_ = std::move(warnings);
  refresh_breakpoints();
  refresh_git_marks();
  save_settings();
  save_global_state();
}

void Workspace::prompt_rename(const std::string& path) {
  const std::string name = from_path(to_path(path).filename());
  prompt_.open("重命名", name, [this, path](const std::string& to) {
    if (to.empty()) return;
    const std::filesystem::path dst = io_path(path).parent_path() / to_path(to);
    std::error_code ec;
    std::filesystem::rename(io_path(path), dst, ec);
    if (ec) {
      notify("重命名失败：" + to);
      return;
    }
    path_renamed(path, dst);
    sidebar_.reload();
  });
}

void Workspace::run_project_search(const std::string& query) {
  if (query.empty()) return;
  picker_.open("搜索：" + query + "（正在搜索）", {});
  picker_.set_submit([this](const std::string& next) { run_project_search(next); });
  start_search(SearchTarget::Picker, query);
}

void Workspace::toggle_markdown_preview() {
  if (md_.visible()) {
    md_.hide();
    layout_views();
    return;
  }
  const Tab* t = active();
  if (!t) return;
  md_.set_title(t->doc->name().empty() ? "Markdown 预览" : t->doc->name());
  md_.set_text(t->doc->text());
  md_.show();
  layout_views();
}

void Workspace::show_recent() {
  const std::vector<std::string> list = recent_file_list();
  if (list.empty()) return;
  std::vector<Picker::Item> items;
  for (const std::string& path : list) {
    const std::filesystem::path fp(path);
    items.push_back(Picker::Item{fp.filename().string(), fp.parent_path().string(), [this, path] {
                                   open_or_focus(path);
                                 }});
  }
  picker_.open("最近打开的文件", std::move(items));
}

void Workspace::toggle_block_comment() {
  Tab* t = active();
  if (!t) return;
  std::string open, close;
  if (block_comment_pair(t->doc->path(), open, close)) {
    t->view->comment_block(open, close);
    return;
  }
  panel_.set_visible(true);
  panel_.append("当前语言不支持块注释\n");
  layout_views();
}

void Workspace::toggle_comment() {
  Tab* t = active();
  if (!t) return;
  if (const char* prefix = line_comment_prefix(t->doc->path())) {
    t->view->toggle_comment(prefix);
  } else {
    panel_.set_visible(true);
    panel_.append("当前语言不支持行注释\n");
    layout_views();
  }
}

void Workspace::open_to_side(int idx) {
  if (idx < 0 || idx >= static_cast<int>(tabs_.size())) return;
  if (!split_on() && tabs_.size() < 2) {
    notify("至少打开两个文件才能分屏");
    return;
  }
  // 目标标签放右边；它本来是当前标签就换个标签留在左边
  if (idx == active_) {
    for (int i = 0; i < static_cast<int>(tabs_.size()); ++i)
      if (i != idx) {
        active_ = i;
        break;
      }
  }
  split_tab_ = idx;
  focus_right_ = true;
  lsp_dirty_ = true;
  layout_views();
}

void Workspace::goto_line_text(const std::string& text) {
  size_t at = !text.empty() && text.front() == ':' ? 1 : 0;
  const auto number = [&](int& value) {
    const size_t begin = at;
    value = 0;
    while (at < text.size() && std::isdigit(static_cast<unsigned char>(text[at])) != 0) {
      value = value * 10 + (text[at++] - '0');
      if (value > 10000000) return false;
    }
    return at > begin;
  };
  int row = 0;
  int column = 0;
  if (!number(row) || row < 1) return;
  if (at < text.size()) {
    if (text[at++] != ':' || !number(column) || column < 1) return;
  }
  if (at != text.size()) return;
  Tab* t = active();
  if (!t) return;
  remember_cursor();
  const int line = std::min(row - 1, t->doc->line_count() - 1);
  t->view->goto_character(line, column > 0 ? static_cast<size_t>(column - 1) : 0);
  picker_.close();
  lsp_dirty_ = true;
}

void Workspace::show_goto_line() {
  picker_.open("跳转到行", {});
  picker_.set_prompt("输入行号或 行:列 后回车");
  picker_.set_submit([this](const std::string& q) { goto_line_text(q); });
}

void Workspace::remember_cmd(const std::string& title) {
  auto it = std::find(recent_cmds_.begin(), recent_cmds_.end(), title);
  if (it != recent_cmds_.end()) recent_cmds_.erase(it);
  recent_cmds_.insert(recent_cmds_.begin(), title);
  if (recent_cmds_.size() > 12) recent_cmds_.resize(12);
}

std::vector<Picker::Item> Workspace::command_items() {
  std::vector<Picker::Item> items;
  for (const Menu& menu : menu_.menus()) {
    for (const MenuEntry& e : menu.entries) {
      if (e.separator || !e.run) continue;
      const std::string title = menu.title + "：" + e.label;
      const std::function<void()> run = e.run;
      items.push_back(Picker::Item{title, e.accel, [this, title, run] {
                                    remember_cmd(title);
                                    run();
                                  }});
    }
  }
  // 最近用过的命令置顶，和 VS Code 的命令面板一致
  const size_t nr = recent_cmds_.size();
  auto rank = [this, nr](const std::string& s) {
    auto it = std::find(recent_cmds_.begin(), recent_cmds_.end(), s);
    return it == recent_cmds_.end() ? nr : static_cast<size_t>(it - recent_cmds_.begin());
  };
  std::stable_sort(items.begin(), items.end(),
                   [&rank](const Picker::Item& a, const Picker::Item& b) {
                     return rank(a.label) < rank(b.label);
                   });
  return items;
}

void Workspace::show_commands() {
  if (command_items().empty()) return;
  picker_.open("命令", command_items());
}

void Workspace::find_action(FindAction a) {
  switch (a) {
    case FindAction::Query: {
      // 大文件里每次按键都全量扫描会卡 UI：先防抖 90ms，由 lsp_tick 重算；
      // 小文件保持即时反馈（也保住既有测试与手感）。
      Tab* t = active();
      if (t && t->doc->text().size() > 256 * 1024) {
        find_refresh_due_ = now_ms() + 90;
        lsp_dirty_ = true;
        break;
      }
      find_refresh_due_ = 0;
      refresh_find(true);
      break;
    }
    case FindAction::Next:
      find_.remember();
      find_step(1);
      break;
    case FindAction::Prev:
      find_.remember();
      find_step(-1);
      break;
    case FindAction::ReplaceOne: replace_current(); break;
    case FindAction::ReplaceAll: replace_all_find(); break;
    case FindAction::ToggleInSelection:
      if (find_.in_selection() && !find_scope_valid_) {
        if (Tab* t = active())
          find_scope_valid_ = t->view->selection_bounds(find_scope_begin_, find_scope_end_);
      }
      refresh_find(false);
      break;
    case FindAction::Close:
      find_refresh_due_ = 0;
      find_hits_.clear();
      find_lens_.clear();
      find_texts_.clear();
      find_groups_.clear();
      find_truncated_ = false;
      find_cur_ = static_cast<size_t>(-1);
      find_scope_valid_ = false;
      if (Tab* t = active()) t->view->clear_matches();
      break;
    case FindAction::Nothing: break;
  }
}

void Workspace::refresh_find(bool move_caret) {
  Tab* t = active();
  if (!t) return;
  find_hits_.clear();
  find_lens_.clear();
  find_texts_.clear();
  find_groups_.clear();
  find_truncated_ = false;
  find_cur_ = static_cast<size_t>(-1);
  find_version_ = t->doc->version();
  if (find_.query().empty()) {
    t->view->clear_matches();
    find_.set_status(0, 0);
    return;
  }
  if (find_.regex()) {
    const std::string error = core::regex_safety_error(find_.query());
    if (!error.empty()) {
      t->view->clear_matches();
      find_.set_status(0, 0);
      notify("已阻止高风险正则：" + error);
      return;
    }
  }
  t->view->collect_matches(find_.query(), find_.case_sensitive(), find_.whole_word(), find_.regex(),
                           find_hits_, find_lens_,
                           find_.replace_mode() ? &find_groups_ : nullptr,
                           EditorView::kMaxMatchResults, &find_truncated_);
  if (find_.in_selection()) {
    if (!find_scope_valid_) {
      find_hits_.clear();
      find_lens_.clear();
      find_groups_.clear();
      t->view->clear_matches();
      find_.set_status(0, 0);
      return;
    }
    std::vector<size_t> in_hits;
    std::vector<size_t> in_lens;
    std::vector<std::vector<std::string>> in_groups;
    for (size_t i = 0; i < find_hits_.size(); ++i) {
      const size_t match_len = i < find_lens_.size() ? find_lens_[i] : find_.query().size();
      if (find_hits_[i] >= find_scope_begin_ &&
          find_hits_[i] + match_len <= find_scope_end_) {
        in_hits.push_back(find_hits_[i]);
        in_lens.push_back(match_len);
        if (i < find_groups_.size()) in_groups.push_back(find_groups_[i]);
      }
    }
    find_hits_ = std::move(in_hits);
    find_lens_ = std::move(in_lens);
    find_groups_ = std::move(in_groups);
  }
  // 记住每个命中当前的文本：文档被编辑后，替换前用它校验旧偏移是否还指向同一个命中。
  const std::string& current_text = t->doc->text();
  find_texts_.reserve(find_hits_.size());
  for (size_t i = 0; i < find_hits_.size(); ++i) {
    const size_t match_len = i < find_lens_.size() ? find_lens_[i] : find_.query().size();
    find_texts_.push_back(find_hits_[i] + match_len <= current_text.size()
                              ? current_text.substr(find_hits_[i], match_len)
                              : std::string());
  }
  const size_t len = find_.query().size();
  if (find_hits_.empty()) {
    t->view->clear_matches();
    find_.set_status(0, 0);
    return;
  }
  // 从光标处往后找第一个，找不到再绕回开头
  size_t idx = 0;
  const size_t caret = t->view->caret();
  for (size_t i = 0; i < find_hits_.size(); ++i) {
    if (find_hits_[i] >= caret) {
      idx = i;
      break;
    }
  }
  find_cur_ = idx;
  const size_t cur_len = idx < find_lens_.size() ? find_lens_[idx] : len;
  t->view->set_matches(find_hits_, find_lens_, idx);
  find_.set_status(static_cast<int>(idx) + 1, static_cast<int>(find_hits_.size()),
                   find_truncated_);
  if (move_caret) t->view->select_range(find_hits_[idx], find_hits_[idx] + cur_len);
}

/// F3 / Shift+F3：沿上次的查询继续找。查找栏关着时命中已清空，这里重算一遍，
/// 再按光标位置挑「后面第一个 / 前面最后一个」，到头就绕回另一端。
void Workspace::find_repeat(int direction) {
  Tab* t = active();
  if (!t) return;
  if (find_.query().empty()) {
    show_find(false);
    return;
  }
  find_.remember();
  if (!find_hits_.empty() && find_cur_ != static_cast<size_t>(-1)) {
    find_step(direction);  // 查找栏开着：在已有命中结果里走一步
    return;
  }
  const size_t caret = t->view->caret();
  refresh_find(false);  // 只算命中，不动光标
  if (find_hits_.empty()) return;
  const size_t n = find_hits_.size();
  size_t idx = direction > 0 ? 0 : n - 1;
  if (direction > 0) {
    for (size_t i = 0; i < n; ++i)
      if (find_hits_[i] > caret) {
        idx = i;
        break;
      }
  } else {
    for (size_t i = n; i-- > 0;)
      if (find_hits_[i] < caret) {
        idx = i;
        break;
      }
  }
  find_cur_ = idx;
  const size_t len = idx < find_lens_.size() ? find_lens_[idx] : find_.query().size();
  t->view->set_matches(find_hits_, find_lens_, idx);
  t->view->select_range(find_hits_[idx], find_hits_[idx] + len);
  find_.set_status(static_cast<int>(idx) + 1, static_cast<int>(n), find_truncated_);
}

void Workspace::find_step(int direction) {
  Tab* t = active();
  if (!t || find_.query().empty()) return;
  // 文档在查找期间被编辑/撤销过：先重算命中，旧偏移已经不能用来选词了。
  if (find_version_ != t->doc->version()) refresh_find(false);
  if (find_hits_.empty()) {
    refresh_find(true);
    return;
  }
  const size_t n = find_hits_.size();
  if (direction > 0)
    find_cur_ = (find_cur_ == static_cast<size_t>(-1)) ? 0 : (find_cur_ + 1) % n;
  else
    find_cur_ = (find_cur_ == static_cast<size_t>(-1)) ? n - 1 : (find_cur_ + n - 1) % n;
  const size_t len = find_cur_ < find_lens_.size() ? find_lens_[find_cur_] : find_.query().size();
  t->view->set_matches(find_hits_, find_lens_, find_cur_);
  t->view->select_range(find_hits_[find_cur_], find_hits_[find_cur_] + len);
  find_.set_status(static_cast<int>(find_cur_) + 1, static_cast<int>(n), find_truncated_);
}

/// 单文件与全局替换共用同一套捕获组、美元符和转义展开规则。
static std::string expand_cached_groups(const std::string& with,
                                        const std::vector<std::string>& groups) {
  core::SearchHit hit;
  hit.groups = groups;
  return core::expand_search_replacement(with, hit);
}

void Workspace::replace_current() {
  Tab* t = active();
  if (!t || find_.query().empty()) {
    find_step(1);
    return;
  }
  // 查找命中只在查询/选项变化时重算；期间用户可能 Ctrl+Z、删行或注释。
  // 先校验当前偏移处仍是同一个命中，失效就重算并回到最近的匹配，绝不按旧偏移写。
  const auto current_valid = [&] {
    if (find_cur_ >= find_hits_.size() || find_cur_ >= find_texts_.size()) return false;
    const std::string& text = t->doc->text();
    const size_t pos = find_hits_[find_cur_];
    const std::string& want = find_texts_[find_cur_];
    return pos <= text.size() && want.size() <= text.size() - pos &&
           text.compare(pos, want.size(), want) == 0;
  };
  if (!current_valid()) {
    const size_t wanted =
        find_cur_ < find_hits_.size() ? find_hits_[find_cur_] : t->view->cursor_offset();
    refresh_find(false);
    if (find_hits_.empty()) {
      find_.set_status(0, 0);
      return;
    }
    size_t index = find_hits_.size() - 1;  // 没找到更靠后的命中就回到最后一个
    for (size_t i = 0; i < find_hits_.size(); ++i)
      if (find_hits_[i] >= wanted) {
        index = i;
        break;
      }
    find_cur_ = index;
  }
  const size_t len =
      find_cur_ < find_lens_.size() ? find_lens_[find_cur_] : find_.query().size();
  std::string with = find_.replacement();
  if (find_.regex() && find_cur_ < find_groups_.size())
    with = expand_cached_groups(with, find_groups_[find_cur_]);
  if (find_.preserve_case()) {
    const std::string& text = t->doc->text();
    if (find_hits_[find_cur_] + len <= text.size())
      with = core::apply_match_case(
          with, std::string_view(text).substr(find_hits_[find_cur_], len));
  }
  t->view->replace_range(find_hits_[find_cur_], find_hits_[find_cur_] + len, with);
  refresh_find(true);
}

void Workspace::replace_all_find() {
  Tab* t = active();
  if (!t || find_.query().empty()) return;
  refresh_find(false);
  if (find_hits_.empty()) return;
  if (find_truncated_) {
    notify("命中超过 " + std::to_string(EditorView::kMaxMatchResults) +
           " 个，请缩小查找范围后再全部替换");
    return;
  }
  const std::string& with = find_.replacement();
  const std::string& original = t->doc->text();
  std::vector<core::Edit> edits;
  edits.reserve(find_hits_.size());
  for (size_t i = 0; i < find_hits_.size(); ++i) {
    const size_t len = i < find_lens_.size() ? find_lens_[i] : find_.query().size();
    std::string repl = with;
    if (find_.regex() && i < find_groups_.size())
      repl = expand_cached_groups(with, find_groups_[i]);
    if (find_.preserve_case() && find_hits_[i] + len <= original.size())
      repl = core::apply_match_case(repl, std::string_view(original).substr(find_hits_[i], len));
    edits.push_back(core::Edit{find_hits_[i], find_hits_[i] + len, std::move(repl)});
  }
  // 一次重建整块文本/行索引，只占一步撤销；逐条 splice 在几万个命中时会卡住 UI。
  if (!t->doc->apply_edits(std::move(edits))) {
    notify("替换失败：命中范围已失效，请重新查找");
    return;
  }
  t->view->sync_to_document();
  refresh_find(true);
}

void Workspace::key(const KeyEvent& ev) {
  // Ctrl+K 是组合前缀：在这里一次性取走，任何早退分支都不会把它留到下一次按键。
  const bool pending_chord = std::exchange(chord_k_, false);
  if (!keymap_chord_.empty()) {
    const std::string combined = keymap_chord_ + " " + key_spec(ev);
    keymap_chord_.clear();
    if (const std::string* command = keymap_.lookup_spec(combined)) {
      for (const auto& [id, run] : commands_) {
        if (id != *command) continue;
        run();
        key_eaten_ = true;
        return;
      }
    }
  }
  // 用户 keybindings.json 里的键位优先于内置快捷键
  if (dispatch_keymap(ev)) return;
  if (keymap_.has_prefix(key_spec(ev))) {
    keymap_chord_ = key_spec(ev);
    key_eaten_ = true;
    return;
  }
  // 面板后面的筛选焦点不能把浮层输入吃掉。
  const bool overlay_input = prompt_.active() || ctx_.active() || picker_.active() ||
                             find_.active() || settings_.active() || dialog_.active() ||
                             menu_.open() || diff_.visible();
  // 侧栏搜索：编辑键先归输入框，不能让 Ctrl+C/V 或方向键落进正文。
  if (!overlay_input && search_view_.visible() && search_view_.focus()) {
    if (ev.key == Key::Escape) {
      // 可见性由 side_tab_ 推导；只改 widget 的 visible_ 会被 layout_views 立刻覆盖回去。
      side_tab_ = SideTab::Explorer;
      search_view_.set_focus(false);
      layout_views();
      return;
    }
    if (ev.key == Key::Enter) {
      const int selected = search_view_.selected_hit();
      if (selected >= 0)
        open_search_hit(selected);
      else
        run_sidebar_search();
      return;
    }
    if (search_view_.key(ev)) {
      if (search_view_.take_options_changed()) run_sidebar_search();
      return;
    }
  }
  last_edit_ = std::chrono::steady_clock::now();
  // 问题面板的筛选框：编辑键不外泄到正文，Esc 收回焦点。
  if (!overlay_input && problems_view_.visible() && problems_view_.filter_focus()) {
    if (ev.key == Key::Escape) {
      problems_view_.set_filter_focus(false);
      return;
    }
    if (problems_view_.filter_key(ev)) return;
  }
  if (!overlay_input && problems_view_.visible() && problems_view_.list_focus()) {
    int row = -1;
    if (problems_view_.list_key(ev, row)) {
      if (row >= 0) open_problem(row);
      return;
    }
  }
  if (prompt_.active()) {
    prompt_.key(ev);
    return;
  }
  if (ctx_.active()) {
    ctx_.key(ev);
    return;
  }
  if (diff_.visible()) {
    diff_.key(ev);
    return;
  }
  // Alt+F/E/S/G/V/R/T/C/H 展开对应菜单，和 Windows 原生菜单/VS Code 的助记键一致。
  if (!zen_ && ev.alt && !ev.ctrl && !ev.shift && ev.code != 0 && !find_.active() &&
      !settings_.active() && !dialog_.active() && !picker_.active()) {
    int menu_index = -1;
    switch (ev.code) {
      case 'f': menu_index = 0; break;
      case 'e': menu_index = 1; break;
      case 's': menu_index = 2; break;
      case 'g': menu_index = 3; break;
      case 'v': menu_index = 4; break;
      case 'r': menu_index = 5; break;
      case 't': menu_index = 6; break;
      case 'c': menu_index = 7; break;
      case 'h': menu_index = 8; break;
      default: break;
    }
    if (menu_index >= 0) {
      menu_.open_index(menu_index);
      return;
    }
  }
  // Alt+O：在 .cpp/.h 之间切换（CLion/CodeBlocks 的常用动作）。
  if (!zen_ && ev.alt && !ev.ctrl && !ev.shift && (ev.code == 'o' || ev.code == 'O') &&
      !find_.active() && !settings_.active() && !dialog_.active() && !picker_.active()) {
    switch_header_source();
    return;
  }
  if (ev.ctrl && ev.alt && (ev.code == 'p' || ev.code == 'P')) {
    toggle_panel_right();
    return;
  }
  if (ev.ctrl && ev.alt && (ev.code == 'o' || ev.code == 'O')) {
    toggle_ports();
    return;
  }
  if (ev.ctrl && ev.alt && (ev.code == 's' || ev.code == 'S')) {
    toggle_sidebar_right();
    return;
  }
  if (ev.key == Key::F6 && !picker_.active() && !settings_.active() && !find_.active()) {
    focus_cycle(ev.shift ? -1 : 1);
    return;
  }
  // 命令面板/设置/查找浮层开着时，按键先归浮层，不能漏给终端
  if (ev.ctrl && ev.shift && ev.code == '5' && !picker_.active() && !settings_.active()) {
    toggle_term_split();  // Ctrl+Shift+5：终端左右分屏
    return;
  }
  if (term_focus_ && term().visible() && !picker_.active() && !settings_.active() &&
      !find_.active()) {
    if (ev.ctrl && ev.code == '`') {
      if (ev.shift)
        term_new_tab();  // Ctrl+Shift+`：新开终端标签
      else
        toggle_terminal();
      return;
    }
    // 终端内搜索
    if (input_term().search_open()) {
      if (ev.ctrl && ev.code == 'f') {
        input_term().close_search();
        return;
      }
      if (input_term().search_key(ev)) return;
    } else if (ev.ctrl && ev.code == 'f') {
      input_term().open_search();
      return;
    }
    if (ev.key == Key::Escape) {
      term_focus_ = false;
      return;
    }
    // 终端里 Ctrl+Shift+V 是粘贴，不能当成控制字符发给 shell
    if (ev.ctrl && ev.shift && ev.code == 'v') {
      if (clipboard_) input_term().text(clipboard_->get());
      return;
    }
    // Ctrl+Shift+C 复制终端选区（否则会被当成 Ctrl+C 发给 shell，直接 SIGINT）
    if (ev.ctrl && ev.shift && ev.code == 'c') {
      const std::string sel = input_term().selection_text();
      if (!sel.empty() && clipboard_) clipboard_->set(sel);
      return;
    }
    // Ctrl+S 留给保存，否则会把 XOFF 发给终端，终端当场冻住；
    // F1~F12 和 Ctrl+P / Ctrl+Shift+P 是全局快捷键，终端聚焦时也照样生效
    const bool is_fkey = ev.key >= Key::F1 && ev.key <= Key::F12;
    const bool is_palette = ev.ctrl && (ev.code == 'p' || ev.code == 'P');
    if (!is_fkey && !is_palette && !(ev.ctrl && ev.code == 's')) {
      input_term().key(ev);
      return;
    }
  }
  if (ev.ctrl && ev.shift && !ev.alt && ev.code == '\\' && !picker_.active() && !settings_.active()) {
    if (Tab* t = active()) t->view->jump_to_matching_bracket();
    return;
  }
  if (ev.ctrl && ev.shift && !ev.alt && (ev.code == 'h' || ev.code == 'H') && !picker_.active() &&
      !settings_.active() && !dialog_.active()) {
    show_replace_in_files();
    return;
  }
  if (ev.ctrl && !ev.shift && !ev.alt && (ev.code == 't' || ev.code == 'T') &&
      !picker_.active() && !find_.active() && !settings_.active() && !dialog_.active()) {
    show_workspace_symbols();
    return;
  }
  // Shift+Alt+I：选区每行末尾各加一个光标（VS Code 默认）
  if (ev.alt && ev.shift && !ev.ctrl && (ev.code == 'i' || ev.code == 'I') && !picker_.active() &&
      !find_.active() && !settings_.active() && !dialog_.active() && !term_focus_) {
    if (Tab* t = active()) t->view->add_cursor_to_line_ends();
    return;
  }
  if (ev.ctrl && ev.alt && ev.key == Key::Enter && !find_.active()) {
    send_to_repl();
    return;
  }
  if (repl_on_ && repl_focus_ && panel_.visible() && !ev.ctrl) {
    repl_key(ev);
    return;
  }
  // Ctrl+K 是组合键前缀：Ctrl+K Ctrl+0 折叠全部、Ctrl+K Ctrl+J 展开全部
  {
    const bool chord = pending_chord;
    // Ctrl+K 才是组合键前缀；Ctrl+Shift+K 是删除行，不能被前缀吞掉。
    if (ev.ctrl && ev.code == 'k' && !ev.shift && !ev.alt && !chord) {
      chord_k_ = true;
      return;
    }
    if (chord && ev.ctrl && (ev.code == 'o' || ev.code == 'O')) {
      show_open_folder();
      return;
    }
    if (chord && ev.ctrl && ev.code == '0') {
      if (Tab* t = active()) t->view->fold_all();
      return;
    }
    if (chord && ev.ctrl && ev.code >= '1' && ev.code <= '9') {
      if (Tab* t = active()) t->view->fold_to_level(ev.code - '0');
      return;
    }
    if (chord && ev.ctrl && ev.code == 'c') {
      if (Tab* t = active()) {
        if (const char* prefix = line_comment_prefix(t->doc->path())) t->view->comment_lines(prefix, 1);
      }
      return;
    }
    if (!chord && ev.ctrl && !ev.alt && !ev.shift && (ev.code == '1' || ev.code == '2') &&
        split_on()) {
      // 和 VS Code 一样：Ctrl+1 / Ctrl+2 把键盘焦点放到左边 / 右边那组
      focus_right_ = ev.code == '2';
      lsp_dirty_ = true;
      return;
    }
    if (!chord && ev.ctrl && !ev.alt && ev.shift && ev.code == 'y') {
      open_debug_console();
      return;
    }
    if (!chord && ev.ctrl && !ev.alt && ev.code == 'u') {
      if (ev.shift) {
        toggle_panel();
        return;
      }
      cursor_undo();
      return;
    }
    if (chord && ev.ctrl && ev.code == 'u') {
      if (Tab* t = active()) {
        if (const char* prefix = line_comment_prefix(t->doc->path())) t->view->comment_lines(prefix, -1);
      }
      return;
    }
    if (chord && ev.ctrl && ev.code == 'j') {
      if (Tab* t = active()) t->view->unfold_all();
      return;
    }
    if (chord && ev.ctrl && (ev.code == 'f' || ev.code == 'F')) {
      format_selection();
      return;
    }
    if (chord && ev.ctrl && (ev.code == 't' || ev.code == 'T')) {
      pick_theme();
      return;
    }
    if (chord && ev.ctrl && (ev.code == 's' || ev.code == 'S')) {
      show_shortcuts();
      return;
    }
    if (chord && ev.ctrl && (ev.code == 'd' || ev.code == 'D')) {
      compare_with_saved();
      return;
    }
    if (chord && ev.ctrl && (ev.code == 'i' || ev.code == 'I')) {
      show_hover_at_cursor();
      return;
    }
    if (chord && ev.ctrl && (ev.code == 'x' || ev.code == 'X')) {
      if (Tab* t = active()) t->view->trim_trailing_whitespace();
      return;
    }
    if (ev.ctrl && ev.alt && (ev.code == 'h' || ev.code == 'H')) {
      show_file_history();
      return;
    }
    if (chord && !ev.ctrl && (ev.code == 'z' || ev.code == 'Z')) {
      toggle_zen();
      key_eaten_ = true;
      return;
    }
    if (chord && !ev.ctrl && (ev.code == 's' || ev.code == 'S')) {
      save_all();
      key_eaten_ = true;
      return;
    }
    if (chord && !ev.ctrl && (ev.code == 'w' || ev.code == 'W')) {
      std::vector<int> all;
      for (int i = 0; i < static_cast<int>(tabs_.size()); ++i) all.push_back(i);
      close_tabs(std::move(all));
      key_eaten_ = true;
      return;
    }
    if (chord && !ev.ctrl && (ev.code == 'u' || ev.code == 'U')) {
      std::vector<int> clean;
      for (int i = 0; i < static_cast<int>(tabs_.size()); ++i)
        if (!tabs_[static_cast<size_t>(i)].doc->dirty()) clean.push_back(i);
      close_tabs(std::move(clean));
      key_eaten_ = true;
      return;
    }
    if (chord && !ev.ctrl && (ev.code == 'r' || ev.code == 'R')) {
      sidebar_.set_visible(true);
      if (Tab* t = active()) sidebar_.reveal(absolute_path(t->doc->path()));
      layout_views();
      key_eaten_ = true;
      return;
    }
    if (chord && !ev.ctrl && (ev.code == 'p' || ev.code == 'P')) {
      // 复制出去多半是要贴到别处，给绝对路径才用得着
      if (Tab* t = active(); t && clipboard_) clipboard_->set(absolute_path(t->doc->path()));
      key_eaten_ = true;
      return;
    }
  }
  if (sidebar_focus_ && ev.ctrl && !ev.alt) {
    if (ev.code == 'c' || ev.code == 'C') {
      tree_copy(false);
      return;
    }
    if (ev.code == 'x' || ev.code == 'X') {
      tree_copy(true);
      return;
    }
    if (ev.code == 'v' || ev.code == 'V') {
      tree_paste();
      return;
    }
    if (ev.code == 'f' || ev.code == 'F') {
      prompt_.open("过滤文件", sidebar_.filter(),
                   [this](const std::string& q) { sidebar_.set_filter(q); });
      return;
    }
  }
  if (sidebar_focus_ && !ev.ctrl && !ev.alt) {
    if (ev.key == Key::Escape) {
      if (!sidebar_.filter().empty()) {
        sidebar_.set_filter({});  // 先清过滤，再退焦点
        return;
      }
      sidebar_focus_ = false;
      sidebar_.set_focused(false);
      return;
    }
    if (ev.key == Key::F2) {
      std::string path;
      bool is_dir = false;
      if (sidebar_.focused_target(path, is_dir)) prompt_rename(path);
      return;
    }
    if (ev.key == Key::Delete) {
      const std::vector<std::string> sel = sidebar_.selection();
      if (sel.size() > 1) {
        confirm_delete_many(sel, 300, 320);
      } else {
        std::string path;
        bool is_dir = false;
        if (sidebar_.focused_target(path, is_dir)) confirm_delete(path, 300, 320);
      }
      return;
    }
    std::string opened;
    if (sidebar_.key(ev, opened)) {
      if (!opened.empty()) {
        open_or_focus(opened);
        sidebar_focus_ = false;
        sidebar_.set_focused(false);
      }
      return;
    }
  }
  switch (ev.key) {
    case Key::F9:
      if (ev.shift)
        set_condition_breakpoint();
      else if (ev.alt)
        set_logpoint();
      else
        toggle_breakpoint();
      return;
    case Key::F1:
      show_commands();
      return;
    case Key::F3:
      find_repeat(ev.shift ? -1 : 1);
      return;
    case Key::F8:
      goto_problem(ev.shift ? -1 : 1);
      return;
    case Key::F5:
      if (ev.shift && ev.ctrl) {
        debug_restart();
      } else if (ev.shift) {
        debug_stop();
      } else if (ev.ctrl) {
        run_current(false);
      } else {
        debug_start_or_continue();
      }
      return;
    case Key::F7:
      if (ev.ctrl) rebuild_project();
      else build_project();
      return;
    case Key::F10:
      if (ev.shift) debug_step_out();
      else debug_step_over();
      return;
    case Key::F11:
      // 调试时 F11 是单步进入、Shift+F11 跳出；没在调试就是全屏切换（和 VS Code 一致）
      if (debug_active_) {
        if (ev.shift)
          debug_step_out();
        else
          debug_step_in();
      } else if (on_fullscreen) {
        on_fullscreen();
      }
      return;
    default:
      break;
  }
  if (picker_.active()) {
    picker_.key(ev);
    return;
  }
  if (settings_.active()) {
    settings_.key(ev);
    apply_settings();
    return;
  }
  const char find_code = ev.code >= 'A' && ev.code <= 'Z' ? ev.code - 'A' + 'a' : ev.code;
  const bool find_edit_chord =
      ev.ctrl && !ev.alt && (find_code == 'a' || find_code == 'c' || find_code == 'x' ||
                             find_code == 'v');
  if (find_.active() &&
      (!ev.ctrl || find_edit_chord || (ev.ctrl && ev.alt && ev.key == Key::Enter))) {
    const FindAction a = find_.key(ev);
    find_action(a);
    return;  // 查找浮层开着时，编辑键和方向键都不能落到正文
  }
  if (dialog_.active()) {
    dialog_.key(ev);
    consume_dialog_result();
    return;
  }
  if (ev.ctrl && ev.code != 0) {
    switch (ev.code) {
      case '1':
        if (split_on()) {
          focus_right_ = false;
          lsp_dirty_ = true;
        }
        return;
      case '2':
        if (split_on()) {
          focus_right_ = true;
          lsp_dirty_ = true;
        }
        return;
      case ',':
        settings_.open();
        return;
      case 'n': new_blank(); return;
      case 'i':
        if (ev.shift) format_document();
        return;
      case 'm':
        if (ev.shift) toggle_problems();
        return;
      case '.':
        show_code_actions();
        return;
      case '=': zoom(1); return;
      case '-':
        if (ev.alt) {
          if (ev.shift)
            cursor_redo();
          else
            cursor_undo();
          return;
        }
        zoom(-1);
        return;
      case '0': zoom(0); return;
      case 'o':
        if (ev.shift)
          show_symbols();
        else if (ev.alt)
          open_to_side(active_);
        else
          show_open_dialog();
        return;
      case 's':
        if (ev.shift)
          show_save_dialog();
        else
          save_active();
        if (scm_.visible()) scm_refresh();
        return;
      case 'b':
        if (ev.shift)
          run_task();
        else if (ev.alt)
          run_current(true);
        else
          toggle_sidebar();
        return;
      case 'd':
        if (ev.shift) {
          toggle_debug_panel();
          return;
        }
        if (Tab* t = active()) t->view->select_next_occurrence();
        return;
      case '[':
        if (Tab* t = active()) {
          if (ev.shift)
            t->view->fold_current(false);
          else
            t->view->indent_lines(-1);
        }
        return;
      case ']':
        if (Tab* t = active()) {
          if (ev.shift)
            t->view->fold_current(true);
          else
            t->view->indent_lines(1);
        }
        return;
      case '\\':
        if (ev.shift) {
          if (Tab* t = active()) t->view->goto_matching_bracket();
        } else {
          toggle_split();
        }
        return;
      case '`':
        if (ev.shift)
          term_new_tab();  // Ctrl+Shift+`：新开终端标签
        else
          toggle_terminal();
        return;
      case ' ':
        if (ev.shift)
          request_signature();  // Ctrl+Shift+Space：手动要一次参数提示
        else
          request_completion(true);
        return;
      case 'c':
        if (term_focus_ && term().visible() && input_term().has_selection()) {
          const std::string sel = input_term().selection_text();
          if (!sel.empty() && clipboard_) clipboard_->set(sel);
          notify("已复制终端选区");
          return;
        }
        copy_selection(false);
        return;
      case 'x': copy_selection(true); return;
      case 'v':
        if (ev.shift) toggle_markdown_preview();
        else paste_clipboard();
        return;
      case '/':
        toggle_comment();
        return;
      case 'g': {
        if (ev.shift) {
          toggle_scm();
          return;
        }
        show_goto_line();
        return;
      }
      case 'r':
        if (!ev.shift && !ev.alt) show_recent();
        return;
      case 'p':
        if (ev.shift) show_commands();
        else quick_open();
        return;
      case 'f':
        if (ev.shift) project_search();
        else show_find(false);
        return;
      case 'k':
        if (ev.shift) {
          if (Tab* t = active()) t->view->delete_lines();
        }
        return;
      case 'l':
        if (Tab* t = active()) {
          if (ev.shift) t->view->select_all_occurrences();
          else t->view->select_current_line();
        }
        return;
      case 'h':
        if (ev.shift)
          show_replace_in_files();
        else
          show_find(true);
        return;
      case 'w':
        if (ev.shift)
          request_quit();
        else
          close_active();
        return;
      case 'q': request_quit(); return;
      case 'j': toggle_panel(); return;
      case 'e':
        if (ev.shift) {
          sidebar_.set_visible(true);
          sidebar_focus_ = true;
          sidebar_.set_focused(true);
          if (Tab* t = active()) sidebar_.reveal(absolute_path(t->doc->path()));
          else sidebar_.focus_row();
          layout_views();
        }
        return;
      case 't':
        if (ev.shift)
          reopen_closed_tab();
        else
          workspace_symbols();
        return;
      case 'z':
        if (Tab* t = active()) {
          if (ev.shift)
            t->view->redo();
          else
            t->view->undo();
        }
        return;
      case 'y':
        if (Tab* t = active()) t->view->redo();
        return;
      case 'a':
        if (Tab* t = active()) t->view->select_all();
        return;
      default: return;
    }
  }
  if (ev.ctrl && ev.key == Key::Tab) {
    if (ev.shift)
      prev_tab();
    else
      next_tab();
    return;
  }
  if (ev.ctrl && (ev.key == Key::PageDown || ev.key == Key::PageUp)) {
    if (ev.key == Key::PageUp)
      prev_tab();
    else
      next_tab();
    return;
  }
  if (ev.shift && ev.alt && !ev.ctrl && (ev.code == 'h' || ev.code == 'H')) {
    show_call_hierarchy();
    return;
  }
  if (ev.shift && ev.alt && !ev.ctrl && (ev.code == 't' || ev.code == 'T')) {
    show_type_hierarchy();
    return;
  }
  if (ev.key == Key::F12) {
    if (ev.ctrl && !ev.shift && !ev.alt)
      goto_implementation();
    else if (ev.alt)
      peek_definition();
    else if (ev.shift)
      find_references();
    else
      goto_definition();
    return;
  }
  if (ev.key == Key::F2) {
    rename_symbol();
    return;
  }
  if (ev.key == Key::Escape) {
    menu_.close();
    if (md_.visible()) {
      md_.hide();
      layout_views();
      return;
    }
    if (zen_) {
      toggle_zen();
      return;
    }
    // 悬停/参数提示优先关：和 VS Code 一样，Esc 先收浮层再退多光标
    if (!hover_text_.empty() || sig_box_) {
      clear_hover();
      return;
    }
    if (Tab* t = active()) t->view->clear_multi();
    return;
  }
  if (menu_.open()) {
    menu_.key(ev);
    return;
  }
  if (completion_key(ev)) return;
  editor_key(ev);
}

void Workspace::text(std::string_view s) {
  chord_k_ = false;  // 开始输入字符就不再等待 Ctrl+K 的第二个键
  // 浮层优先：面板焦点不能把命令面板、查找框或文件对话框的输入吃掉。
  if (picker_.active()) {
    picker_.text(s);
    return;
  }
  if (prompt_.active()) {
    prompt_.text(s);
    return;
  }
  if (find_.active()) {
    find_action(find_.text(s));
    return;
  }
  if (dialog_.active()) {
    KeyEvent ev;
    ev.text = std::string(s);
    dialog_.key(ev);
    consume_dialog_result();
    return;
  }
  if (ctx_.active() || settings_.active() || menu_.open() || diff_.visible()) return;
  // 侧栏搜索框拿到焦点后，输入的字符归它
  if (search_view_.visible() && search_view_.focus()) {
    search_view_.text(std::string(s));
    return;
  }
  // 问题面板的筛选框拿到焦点后，输入的字符归它
  if (problems_view_.visible() && problems_view_.filter_focus()) {
    problems_view_.filter_text(s);
    return;
  }
  if (sidebar_focus_ && !settings_.active()) {
    sidebar_.jump_to_letter(s);
    return;
  }
  if (term_focus_ && term().visible()) {
    if (input_term().search_open()) input_term().search_text(s);
    else input_term().text(s);
    return;
  }
  if (repl_on_ && repl_focus_ && panel_.visible()) {
    repl_input_ += std::string(s);
    lsp_dirty_ = true;
    return;
  }
  if (Tab* t = active()) {
    const unsigned char first = s.empty() ? 0 : static_cast<unsigned char>(s[0]);
    if (s.size() == 1 && first >= 0x20 && first < 0x7f) {
      t->view->type_char(s[0]);
    } else {
      t->view->insert_text(s);
    }
    const char ch = s.empty() ? 0 : s.front();
    if (ch == '(' || ch == ',') {
      if (ch == '(') close_completion();  // 进了实参列表，补全让位给参数提示
      sig_request_ms_ = now_ms() + 150.0;  // 停手 150ms 再问，连打括号不刷屏
    } else if (ch == ')') {
      if (sig_box_) clear_hover();
    }
    if (ch != 0 && completion_prefix_ok(ch)) {
      lsp_sync_now();
      request_completion(false, (ch == '.' || ch == ':') ? ch : 0);
    }
  }
}

// 鼠标落在哪条可拖动分界线上：侧栏竖边（1）或底部面板横边（2）。
int Workspace::drag_edge_at(double x, double y) const {
  if (zen_) return 0;
  if (y >= menu_h() && sidebar_open_) {
    const bool on_side =
        sidebar_right_ ? (x >= content_right_ - 2 && x <= content_right_ + 6)
                       : (x >= editor_x_ - 6 && x <= editor_x_ + 2 && editor_x_ > 0);
    if (on_side) return 1;
  }
  if (!panel_max_ && !panel_box().empty()) {
    // 判宽一点：手抖偏两三像素也抓得住，状态栏最后几像素归它
    const bool on_panel = panel_right_ ? std::abs(x - (w_ - panel_w_)) <= 6 && y >= editor_top_
                                       : std::abs(y - (h_ - bottom_h_)) <= 8;
    if (on_panel) return 2;
  }
  if (split_on()) {
    const double limit_y = h_ - bottom_h_;
    if (split_h_) {
      if (std::abs(y - split_y_) <= 6 && y > editor_top_ && y < limit_y &&
          x >= editor_x_ && x < content_right_)
        return 2;
    } else if (std::abs(x - split_x_) <= 6 && x > editor_x_ && x < content_right_ &&
               y >= editor_top_ && y < limit_y) {
      return 1;
    }
  }
  return 0;
}

void Workspace::mouse_down(double x, double y, bool shift, bool alt, bool ctrl,
                           bool double_click) {
  chord_k_ = false;  // 鼠标操作打断 Ctrl+K 组合
  // 终端下拉展开时先吃点击：行切换、叉关闭、点别处收起
  if (term_list_open_) {
    for (const auto& [row_box, idx] : term_list_hits_) {
      if (x >= row_box.x && x <= row_box.right() && y >= row_box.y && y <= row_box.bottom()) {
        if (x >= row_box.right() - 24) {
          term_close_tab(idx);
        } else {
          term_list_open_ = false;
          activate_bottom(idx);
        }
        return;
      }
    }
    term_list_open_ = false;
  }
  const bool modal = prompt_.active() || ctx_.active() || settings_.active() || picker_.active() ||
                     dialog_.active() || menu_.open() || diff_.visible() || md_.visible();
  // REPL 输入行只在面板可见、点击落在输入条上时才接管键盘；点别处立刻把焦点还给编辑器。
  if (repl_on_ && panel_.visible()) {
    const double top = h_ - panel_.height();
    const double tx = editor_x_ + 150;
    const bool in_repl_input = w_ > tx + 20 && x >= tx - 8 && y >= top + 2 &&
                               y <= top + OutputPanel::kHeaderH - 2;
    if (in_repl_input) {
      repl_focus_ = true;
      lsp_dirty_ = true;
      return;
    }
  }
  if (!modal) repl_focus_ = false;
  if (!modal && !zen_ && tabs_.empty()) {
    for (const auto& hit : welcome_hits_) {
      if (x >= hit.first.x && x <= hit.first.right() && y >= hit.first.y && y <= hit.first.bottom()) {
        welcome_activate(hit.second);
        return;
      }
    }
  }
  // 弹层未遮挡时才允许拖动分屏、侧栏和面板的分割线。
  if (!modal && split_on()) {
    const double limit_y = h_ - bottom_h_;
    const bool on_line =
        split_h_ ? (std::abs(y - split_y_) <= 6 && y > editor_top_ && y < limit_y &&
                    x >= editor_x_ && x < content_right_)
                 : (std::abs(x - split_x_) <= 6 && x > editor_x_ && x < content_right_ &&
                    y >= editor_top_ && y < limit_y);
    if (on_line) {
      split_drag_ = true;
      return;
    }
  }
  // 侧栏边界：按住拖动改宽度；面板边界：拖上边界改高度
  const int edge = modal ? 0 : drag_edge_at(x, y);
  if (edge == 1) {
    side_drag_ = true;
    return;
  }
  if (edge == 2) {
    panel_drag_ = true;
    return;
  }
  if (diff_.visible()) {
    if (diff_.mouse_down(x, y)) return;
    if (x >= editor_x_ && y >= editor_top_) {
      last_x_ = x;
      last_y_ = y;
      return;  // 差异视图只读：点一下不破坏它
    }
    diff_.close();
  }
  if (prompt_.active()) {
    prompt_.mouse_down(x, y, shift);
    return;
  }
  if (ctx_.active()) {
    ctx_.mouse_down(x, y);
    return;
  }
  if (settings_.active() && inside(settings_.area(), x, y)) {
    settings_.mouse_down(x, y, w_, h_);
    apply_settings();
    return;
  }
  if (picker_.active()) {
    picker_.mouse_down(x, y, shift);
    return;
  }
  if (find_.active()) {
    if (find_.hit(x, y)) {
      find_action(find_.mouse_down(x, y, shift));
      return;
    }
    find_action(find_.mouse_down(x, y, shift));  // 点浮层外：关掉，继续往下走
  }
  if (dialog_.active()) {
    dialog_.mouse_down(x, y, shift);
    consume_dialog_result();
    return;
  }
  if (!zen_ && y < menu_h()) {
    menu_.mouse_down(x, y);
    if (menu_.open()) {
      sidebar_.mouse_move(-1, -1);
      if (search_view_.visible()) search_view_.mouse_move(-1, -1);
      scm_.mouse_move(-1, -1);
      debug_panel_.mouse_move(-1, -1);
      outline_.mouse_move(-1, -1);
      problems_view_.mouse_move(-1, -1);
      hot_tab_ = -1;
      hot_bottom_hit_ = -1;
      hot_term_row_ = -1;
    }
    return;
  }
  if (menu_.open()) {
    menu_.mouse_down(x, y);
    return;
  }
  const Rect ptab = panel_box();
  if (!bottom_hits_.empty() && !ptab.empty() && y >= ptab.y && y < ptab.y + bottom_tab_h() &&
      x >= ptab.x && x < ptab.right()) {
    for (const BottomTabHit& hit : bottom_hits_) {
      if (x < hit.x || x >= hit.x + hit.w) continue;
      activate_bottom(hit.which);
      return;
    }
  }
  const Rect pbody_hit = panel_body();
  if (problems_view_.visible() && !inside(pbody_hit, x, y)) problems_view_.clear_focus();
  if (term().visible() && !pbody_hit.empty() && y >= pbody_hit.y && y < pbody_hit.bottom()) {
    // 先检查右侧终端列表（与 VS Code 一致），点行切换、点右侧叉关闭。
    for (const auto& [row_box, idx] : term_list_hits_) {
      if (inside(row_box, x, y)) {
        if (x >= row_box.right() - 24)
          term_close_tab(idx);
        else
          activate_bottom(idx);
        return;
      }
    }
    if (term_split_on()) term_focus_right_ = x >= term().area().right();
    term_focus_ = true;
    if (x >= pbody_hit.x) {
      term_select_ = term_focus_index();
      terms_[static_cast<size_t>(term_select_)]->mouse_down(x, y, shift);
      return;
    }
  }
  // 点到终端以外的地方就把键盘焦点收回来，否则打字全进了 shell
  if (term_focus_) term_focus_ = false;
  term_list_open_ = false;
  if (problems_view_.visible() && inside(pbody_hit, x, y)) {
    const Rect fr = problems_view_.filter_rect();
    if (inside(fr, x, y)) {
      problems_view_.set_filter_focus(true);
      problems_view_.filter_mouse_down(x, shift);
      return;
    }
    open_problem(problems_view_.mouse_down(x, y));
    return;
  }
  // 状态栏里的 “Spaces: N”：点一下弹缩进宽度菜单
  if (Tab* t = active(); t && y >= h_ - bottom_h_ - status_h() &&
                        y < h_ - bottom_h_) {
    // “Ln 12, Col 3”：点一下打开转到行
    const Rect ln = t->view->status_ln_rect();
    const Rect ln_abs{editor_x_ + ln.x, editor_top_ + ln.y, ln.w, ln.h};
    if (x >= ln_abs.x - 6 && x <= ln_abs.right() + 6 && y >= ln_abs.y && y <= ln_abs.bottom()) {
      show_goto_line();
      return;
    }
    const Rect r = t->view->status_indent_rect();
    const Rect abs_r{editor_x_ + r.x, editor_top_ + r.y, r.w, r.h};
    if (x >= abs_r.x - 6 && x <= abs_r.right() + 6 && y >= abs_r.y && y <= abs_r.bottom()) {
      auto pick = [this](int n) {
        settings_.set_indent(n);
        apply_settings_now();
        save_settings();
        for (Tab& tb : tabs_) tb.view->set_indent_width(n);
      };
      ctx_.open(x - 40, abs_r.y - 92, {{"缩进 2 个空格", [pick] { pick(2); }},
                                       {"缩进 4 个空格", [pick] { pick(4); }},
                                       {"缩进 8 个空格", [pick] { pick(8); }}});
      return;
    }
    // 状态栏的编码名：点一下换编码，按新编码重读磁盘（保存也按它写回）
    const Rect enc = t->view->status_encoding_rect();
    const Rect enc_abs{editor_x_ + enc.x, editor_top_ + enc.y, enc.w, enc.h};
    if (x >= enc_abs.x - 6 && x <= enc_abs.right() + 6 && y >= enc_abs.y && y <= enc_abs.bottom()) {
      auto set_enc = [this](const char* name) {
        if (Tab* tb = active()) {
          tb->doc->set_encoding(name);
          tb->view->sync_to_document();
          lsp_dirty_ = true;
        }
      };
      std::vector<ContextMenu::Item> items;
      items.push_back({"UTF-8", [set_enc] { set_enc("UTF-8"); }});
      items.push_back({"GBK（GB18030）", [set_enc] { set_enc("GBK"); }});
      if (t->doc->encoding() == "UTF-8") {
        const bool remove = t->doc->has_utf8_bom();
        items.push_back({remove ? "移除 UTF-8 BOM" : "保留 UTF-8 BOM", [this] {
                           if (Tab* current = active()) {
                             current->doc->set_utf8_bom(!current->doc->has_utf8_bom());
                             lsp_dirty_ = true;
                           }
                         }});
      }
      ctx_.open(x - 60, enc_abs.y - 100, std::move(items));
      return;
    }
    // 状态栏的 LF/CRLF：点一下切行尾风格，下次保存按新风格落盘
    const Rect er = t->view->status_eol_rect();
    const Rect eol_abs{editor_x_ + er.x, editor_top_ + er.y, er.w, er.h};
    if (x >= eol_abs.x - 6 && x <= eol_abs.right() + 6 && y >= eol_abs.y && y <= eol_abs.bottom()) {
      auto set_eol = [this](const char* eol) {
        if (Tab* tb = active()) {
          tb->doc->set_eol(eol);
          lsp_dirty_ = true;
        }
      };
      ctx_.open(x - 40, eol_abs.y - 92, {{"LF（\\n）", [set_eol] { set_eol("\n"); }},
                                         {"CRLF（\\r\\n）", [set_eol] { set_eol("\r\n"); }}});
      return;
    }
    // 状态栏的语言模式：点一下临时换高亮语言，不影响磁盘上的文件
    const Rect lr = t->view->status_lang_rect();
    const Rect lang_abs{editor_x_ + lr.x, editor_top_ + lr.y, lr.w, lr.h};
    if (x >= lang_abs.x - 6 && x <= lang_abs.right() + 6 && y >= lang_abs.y && y <= lang_abs.bottom()) {
      auto set_lang = [this](core::Lang l) {
        if (Tab* tb = active()) {
          tb->view->set_lang(l);
          lsp_dirty_ = true;
        }
      };
      std::vector<ContextMenu::Item> lang_items;
      for (const core::LanguageDef* d : core::all_languages()) {
        const core::Lang id = d->id;
        lang_items.push_back({d->name, [set_lang, id] { set_lang(id); }});
      }
      ctx_.open(x - 120, lang_abs.y - 300, std::move(lang_items));
      return;
    }
  }
  const double side_min = sidebar_right_ ? content_right_ : (activity_hidden_ ? 0.0 : kActivityW);
  const double side_max =
      sidebar_right_ ? (activity_hidden_ ? static_cast<double>(w_) : activity_left()) : editor_x_;
  const bool in_side = !zen_ && sidebar_open_ && y >= menu_h() && x >= side_min && x < side_max;
  if (in_side && search_view_.visible()) {
    const int hit = search_view_.mouse_down(x, y, shift);
    if (hit == -3)
      run_sidebar_search();
    else
      open_search_hit(hit);
    return;
  }
  // 点击搜索视图以外后，后续文本必须回到新目标，不能继续留在搜索框。
  if (search_view_.focus()) search_view_.set_focus(false);
  if (!zen_ && y >= menu_h() && x >= activity_left() && x < activity_left() + kActivityW) {
    const int hit = activity_hit(x, y);
    if (hit == 4) {
      if (settings_.active())
        settings_.close();
      else
        settings_.open();
      apply_settings();
      return;
    }
    if (hit >= 0 && hit <= 3) {
      const SideTab target = hit == 0 ? SideTab::Explorer
                           : hit == 1 ? SideTab::Search
                           : hit == 2 ? SideTab::Scm
                                      : SideTab::Debug;
      if (sidebar_open_ && side_tab_ == target) {
        // 与 VS Code 一致：再次点击当前活动栏图标收起侧边栏。
        sidebar_open_ = false;
      } else {
        sidebar_open_ = true;
        side_tab_ = target;
        if (target == SideTab::Scm) scm_refresh();
      }
      layout_views();
      if (sidebar_open_ && side_tab_ == SideTab::Search) search_view_.set_focus(true);
    }
    return;
  }
  if (in_side) {
    if (outline_.visible()) {
      const int row = outline_.mouse_down(x, y);
      if (row >= 0) {
        if (Tab* t = active()) {
          t->view->goto_position(row, 0);
          lsp_dirty_ = true;
        }
      }
      return;
    }
    if (debug_panel_.visible()) {
      const int exc = debug_panel_.mouse_exception(x, y);
      if (exc == 0 || exc == 1) {
        bool& flag = exc == 0 ? exc_uncaught_ : exc_caught_;
        flag = !flag;
        debug_panel_.set_exception_flags(exc_uncaught_, exc_caught_);
        if (dap_ && debug_active_) {
          std::vector<std::string> filters;
          if (exc_uncaught_) filters.push_back("uncaught");
          if (exc_caught_) filters.push_back("caught");
          dap_->set_exception_breakpoints(filters);
        }
        lsp_dirty_ = true;
        return;
      }
      const int hit = debug_panel_.mouse_down(x, y);
      if (hit >= 0) {
        debug_goto_frame(hit);
      } else if (hit <= -1) {
        const int bp_index = -hit - 1;
        if (bp_index >= 0 && bp_index < static_cast<int>(bp_rows_.size())) {
          const BreakpointRow& row = bp_rows_[static_cast<size_t>(bp_index)];
          open_or_focus(row.path);
          if (Tab* tab = active()) {
            tab->view->goto_position(row.line - 1, 0);
            lsp_dirty_ = true;
          }
        }
      }
      return;
    }
    if (scm_.visible()) {
      if (scm_.branch_hit(x, y)) {
        show_branch_picker();
        return;
      }
      const int hh = scm_.header_hit(x, y);
      if (hh == 1) {
        git_pull();
        return;
      }
      if (hh == 2) {
        git_push();
        return;
      }
      if (hh == 3) {
        git_sync();
        return;
      }
      std::string path;
      bool unstage = false;
      const int hit = scm_.mouse_down(x, y, path, unstage);
      const std::string root = root_dir_.empty() ? "." : root_dir_;
      if (hit == 1 && !path.empty())
        open_or_focus(root + "/" + path);
      else if (hit == 2 && !path.empty())
        scm_act(path, unstage);
      else if (hit == 3)
        prompt_.open("提交信息", "", [this](const std::string& m) { scm_commit(m); });
      return;
    }
    std::string opened;
    sidebar_focus_ = true;
    sidebar_.set_focused(true);
    {
      std::string p;
      bool d = false;
      if (sidebar_.hit(x, y, p, d)) {
        tree_drag_path_ = p;
        tree_drag_x0_ = x;
        tree_drag_y0_ = y;
        tree_drag_ = false;
      }
    }
    const double now = now_ms();
    const bool dbl = double_click || (now - sb_click_ms_ < 500 &&
                                      std::fabs(x - sb_click_x_) < 6 &&
                                      std::fabs(y - sb_click_y_) < 6);
    if (dbl) {
      sb_click_ms_ = 0;  // 三击重新计数，别一路开着
    } else {
      sb_click_ms_ = now;
      sb_click_x_ = x;
      sb_click_y_ = y;
    }
    const bool hitx = sidebar_.mouse_down(x, y, opened, ctrl, shift, dbl);
    if (hitx && !opened.empty()) {
      open_or_focus(opened, false);  // 双击打开，直接落成正式标签
      sidebar_focus_ = false;
      sidebar_.set_focused(false);
    }
    return;
  }
  if (y < menu_h() + tab_h()) {
    tab_mouse_down(x, y);
    return;
  }
  if (y < editor_top_) {
    for (const auto& [box, row] : breadcrumb_hits_) {
      if (x >= box.x && x < box.right() && !(box.w <= 0)) {
        if (row >= 0) {
          if (Tab* t = active()) {
            t->view->goto_position(row, 0);
            lsp_dirty_ = true;
          }
        } else {
          picker_.open("转到符号", symbol_items());
        }
        return;
      }
    }
    return;
  }
  // 分屏分割线：按住拖动改两侧比例
  if (split_on()) {
    const double limit_y = h_ - bottom_h_;
    const bool on_line =
        split_h_ ? (std::abs(y - split_y_) <= 6 && y > editor_top_ && y < limit_y)
                 : (std::abs(x - split_x_) <= 6 && x > editor_x_ && x < content_right_);
    if (on_line) {
      split_drag_ = true;
      return;
    }
  }
  // 点到编辑区就把键盘焦点从文件树上收回来
  if (sidebar_focus_) {
    sidebar_focus_ = false;
    sidebar_.set_focused(false);
  }
  // 分屏时先决定这次交互落在哪一侧
  focus_right_ = split_on() && (split_h_ ? y >= split_y_ : x >= split_x_);
  // Ctrl+点击跳定义不该带出拖选；Alt+点击加光标，Alt+拖动是竖列选择
  dragging_ = !ctrl;
  block_drag_ = alt;
  if (Tab* t = active()) {
    // 缩略图和滚动条：按下就滚过去，按住拖动跟着走
    const double scroll_y = local_y(y);
    if (t->view->on_minimap(local_x(x), scroll_y)) {
      ed_scroll_drag_ = true;
      ed_scroll_minimap_ = true;
      t->view->scroll_to_frac(scroll_y / t->view->body_height());
      return;
    }
    if (t->view->on_scrollbar(local_x(x), scroll_y)) {
      ed_scroll_drag_ = true;
      ed_scroll_minimap_ = false;
      if (!t->view->scrollbar_grab(scroll_y, ed_scroll_grab_)) ed_scroll_grab_ = 14.0;
      t->view->scrollbar_drag_to(scroll_y, ed_scroll_grab_);
      return;
    }
    // 行号列：按 VS Code 习惯点一下就切换该行断点
    const double lx = local_x(x);
    const double ly = local_y(y);
    // 最左边 22px 是折叠箭头列，交给 EditorView::click 处理；其余行号列才是断点。
    if (lx > 22 && lx < t->view->gutter_width()) {
      size_t off = 0;
      if (t->view->offset_at_point(lx, ly, off)) toggle_breakpoint_at(t->doc->row_of(off) + 1);
      return;
    }
    t->view->click(lx, ly, shift, alt);
    const double click_now = now_ms();
    if (double_click || (click_now - last_click_ms_ < 500 &&
                         std::fabs(x - last_click_x_) < 6 &&
                         std::fabs(y - last_click_y_) < 6)) {
      if (last_click_count_ >= 2) {
        t->view->select_current_line();
        last_click_count_ = 0;
        last_click_ms_ = 0;
      } else {
        t->view->select_word_at_cursor();
        last_click_count_ = 2;
      }
    } else {
      last_click_ms_ = click_now;
      last_click_x_ = x;
      last_click_y_ = y;
      last_click_count_ = 1;
    }
    if (alt) t->view->block_begin();
    if (ctrl) goto_definition();
  }
}

void Workspace::mouse_move(double x, double y) {
  const int prev_cur = last_cursor_;
  const int prev_hot_tab = hot_tab_;
  const int prev_hot_act = hot_activity_;
  const bool prev_hover = !hover_text_.empty() || sig_box_ || peek_show_;
  const bool any_drag = side_drag_ || panel_drag_ || split_drag_ || ed_scroll_drag_ ||
                        tab_drag_ >= 0 || term_select_ >= 0 || dragging_ ||
                        !tree_drag_path_.empty();
  const bool any_overlay = prompt_.active() || picker_.active() || find_.active() ||
                           dialog_.active() || menu_.open() || ctx_.active() ||
                           settings_.active() || tabs_.empty() ||
                           (search_view_.visible() && search_view_.focus()) ||
                           (problems_view_.visible() && problems_view_.filter_focus());
  move_redraw_ = false;
  // 悬停在分界线上把指针换成双向箭头；已经开始拖了就保持住，别因为手抖跳回箭头
  int cur = drag_edge_at(x, y);
  if (cur == 0 && side_drag_) cur = 1;
  if (cur == 0 && panel_drag_) cur = 2;
  if (cur == 0 && split_drag_) cur = split_h_ ? 2 : 1;
  // 编辑区正文用 I 形文本光标，别让整块区域看起来像不能输入。
  if (cur == 0 && !zen_ && x >= editor_x_ && x < content_right_ && y >= editor_top_ &&
      y < h_ - bottom_h_) {
    if (Tab* t = active()) {
      const double lx = local_x(x);
      const double ly = local_y(y);
      if (lx >= 0 && ly >= 0 && ly < t->view->body_height() &&
          !t->view->on_scrollbar(lx, ly) && !t->view->on_minimap(lx, ly))
        cur = 3;
    }
  }
  if (prompt_.active() && prompt_.hit(x, y)) cur = 3;
  if (cur != last_cursor_) {
    last_cursor_ = cur;
    if (on_cursor) on_cursor(cur);
  }
  if (x != last_x_ || y != last_y_) {
    hover_move_ms_ = now_ms();
    clear_hover();
  }
  last_x_ = x;
  last_y_ = y;
  if (prompt_.active()) {
    prompt_.mouse_move(x, y);
    move_redraw_ = true;
    return;
  }
  if (picker_.active()) {
    picker_.mouse_move(x, y);
    move_redraw_ = true;
    return;
  }
  if (find_.active()) {
    find_.mouse_move(x, y);
    move_redraw_ = true;
    return;
  }
  // 搜索框有焦点时仍然要让侧栏边界拖拽照常生效，否则在搜索页上拉不动宽度。
  if (search_view_.visible() && search_view_.focus() && !side_drag_ && !panel_drag_ &&
      !split_drag_) {
    search_view_.mouse_move(x, y);
    move_redraw_ = true;
    return;
  }
  if (problems_view_.visible() && problems_view_.filter_focus()) {
    problems_view_.mouse_move(x, y);
    move_redraw_ = true;
    return;
  }
  // 欢迎页不能抢正在进行的拖拽，否则空工作区的侧栏只能按下、无法调整。
  if (!zen_ && tabs_.empty() && !side_drag_ && !split_drag_ && !panel_drag_ &&
      !ed_scroll_drag_ && term_select_ < 0) {
    int hover = -1;
    for (const auto& hit : welcome_hits_)
      if (x >= hit.first.x && x <= hit.first.right() && y >= hit.first.y && y <= hit.first.bottom())
        hover = hit.second;
    welcome_hover_ = hover;
    move_redraw_ = true;
    return;
  }
  if (term_select_ >= 0 && term_select_ < static_cast<int>(terms_.size())) {
    terms_[static_cast<size_t>(term_select_)]->mouse_move(x, y);
    move_redraw_ = true;
    return;
  }
  if (ed_scroll_drag_) {
    if (Tab* t = active()) {
      if (ed_scroll_minimap_)
        t->view->scroll_to_frac(local_y(y) / t->view->body_height());
      else
        t->view->scrollbar_drag_to(local_y(y), ed_scroll_grab_);
    }
    move_redraw_ = true;
    return;
  }
  if (side_drag_) {
    side_w_ = std::clamp(sidebar_right_ ? static_cast<double>(w_) - x : x - kActivityW,
                         Sidebar::kMinWidth, Sidebar::kMaxWidth);
    layout_views();
    move_redraw_ = true;
    return;
  }
  if (split_drag_) {
    if (split_h_) {
      const double span = std::max(1.0, h_ - editor_top_ - bottom_h_);
      split_ratio_ = std::clamp((y - editor_top_) / span, 0.15, 0.85);
    } else {
      const double span =
          std::max(1.0, content_w() - (panel_right_ && panel_visible_ ? panel_w_ : 0.0));
      split_ratio_ = std::clamp((x - editor_x_) / span, 0.15, 0.85);
    }
    layout_views();
    move_redraw_ = true;
    return;
  }
  if (panel_drag_) {
    if (panel_right_)
      panel_w_ = std::clamp(content_right_ - x, 240.0, std::max(240.0, content_w() - 240.0));
    else
      panel_h_want_ = std::clamp(h_ - y, 120.0, std::max(120.0, h_ - editor_top_ - 120));
    layout_views();
    move_redraw_ = true;
    return;
  }
  if (tab_drag_ >= 0 && y >= menu_h() && y < menu_h() + tab_h()) {
    for (size_t i = 0; i < tabs_.size(); ++i) {
      if (static_cast<int>(i) == tab_drag_ || !inside(tab_viewport_, x, y) ||
          !inside(tabs_[i].box, x, y))
        continue;
      move_tab(tab_drag_, static_cast<int>(i));
      tab_drag_ = static_cast<int>(i);
      break;
    }
  }
  {
    const int hit = (!zen_ && x >= activity_left() && x < activity_left() + kActivityW)
                        ? activity_hit(x, y)
                        : -1;
    if (hit != hot_activity_) {
      hot_activity_ = hit;
      activity_hover_at_ = std::chrono::steady_clock::now();
    }
  }
  menu_.mouse_move(x, y);
  ctx_.mouse_move(x, y);
  if (menu_.open() || ctx_.active() || prompt_.active() || picker_.active() ||
      dialog_.active() || diff_.visible()) {
    // 顶部下拉菜单或模态浮层打开时，背景控件不能继续响应悬停，否则隔着菜单底下会亮出一行。
    sidebar_.mouse_move(-1, -1);
    if (search_view_.visible()) search_view_.mouse_move(-1, -1);
    scm_.mouse_move(-1, -1);
    debug_panel_.mouse_move(-1, -1);
    outline_.mouse_move(-1, -1);
    problems_view_.mouse_move(-1, -1);
    hot_tab_ = -1;
    hot_bottom_hit_ = -1;
    hot_term_row_ = -1;
    hot_activity_ = -1;
    if (dialog_.active()) dialog_.mouse_move(x, y);
    if (diff_.visible()) diff_.mouse_move(x, y);
    move_redraw_ = true;
    return;
  }
  if (settings_.active()) {
    settings_.mouse_move(x, y);
    if (inside(settings_.area(), x, y)) {
      sidebar_.mouse_move(-1, -1);
      if (search_view_.visible()) search_view_.mouse_move(-1, -1);
      scm_.mouse_move(-1, -1);
      debug_panel_.mouse_move(-1, -1);
      outline_.mouse_move(-1, -1);
      problems_view_.mouse_move(-1, -1);
      hot_tab_ = -1;
      move_redraw_ = true;
      return;
    }
  }
  if (!tree_drag_path_.empty() && !tree_drag_ &&
      (std::fabs(x - tree_drag_x0_) > 5 || std::fabs(y - tree_drag_y0_) > 5))
    tree_drag_ = true;
  sidebar_.mouse_move(x, y);
  if (search_view_.visible()) search_view_.mouse_move(x, y);
  diff_.mouse_move(x, y);
  scm_.mouse_move(x, y);
  debug_panel_.mouse_move(x, y);
  outline_.mouse_move(x, y);
  problems_view_.mouse_move(x, y);
  hot_bottom_hit_ = -1;
  if (!panel_box().empty() && y >= panel_box().y && y < panel_box().y + bottom_tab_h() &&
      x >= panel_box().x && x < panel_box().right()) {
    for (const BottomTabHit& hit : bottom_hits_) {
      if (x >= hit.x && x < hit.x + hit.w) {
        hot_bottom_hit_ = hit.which;
        break;
      }
    }
  }
  hot_term_row_ = -1;
  for (const auto& [row_box, idx] : term_list_hits_) {
    if (inside(row_box, x, y)) {
      hot_term_row_ = idx;
      break;
    }
  }
  hot_tab_ = -1;
  if (y >= menu_h() && y < menu_h() + tab_h()) {
    if (inside(plus_, x, y)) hot_tab_ = -2;
    for (size_t i = 0; i < tabs_.size(); ++i)
      if (inside(tab_viewport_, x, y) && inside(tabs_[i].box, x, y)) hot_tab_ = static_cast<int>(i);
  }
  if (dragging_)
    if (Tab* t = active()) {
      if (block_drag_)
        t->view->block_extend(local_x(x), local_y(y));
      else
        t->view->drag(local_x(x), local_y(y));
    }
  move_redraw_ = any_drag || any_overlay || prev_hover || diff_.visible() ||
                 cur == 1 || cur == 2 || prev_cur == 1 || prev_cur == 2 ||
                 hot_tab_ != prev_hot_tab || hot_activity_ != prev_hot_act ||
                 y < editor_top_ || x < editor_x_ || x >= content_right_ ||
                 y >= h_ - bottom_h_ || split_on();
}

void Workspace::clear_hover() {
  // 收掉的提示占着版面，得让主循环重画一帧，否则框会留在屏幕上
  if (!hover_text_.empty() || sig_box_ || peek_show_) lsp_dirty_ = true;
  hover_text_.clear();
  peek_show_ = false;
  hover_box_ = Rect{};
  hover_pending_ = -1;
  sig_box_ = false;
  sig_pending_ = -1;
  sig_request_ms_ = 0;
}

void Workspace::middle_click(double x, double y) {
  if (zen_ || y < menu_h() || y >= editor_top_) return;
  for (size_t i = 0; i < tabs_.size(); ++i) {
    if (!inside(tab_viewport_, x, y) || !inside(tabs_[i].box, x, y)) continue;
    focus_tab(static_cast<int>(i));
    close_tabs({static_cast<int>(i)});
    return;
  }
}

void Workspace::focus_tab(int index) {
  if (index < 0 || index >= static_cast<int>(tabs_.size())) return;
  if (split_on())
    focus_right_ = index == split_tab_;
  else
    focus_right_ = false;
  active_ = index;
}

bool Workspace::auto_scroll(double x, double y) {
  if (!dragging_ || zen_ || tabs_.empty()) return false;
  if (x < editor_x_ || x >= content_right_) return false;
  const double bottom = static_cast<double>(h_) - bottom_h_ - status_h();
  if (y >= editor_top_ && y <= bottom) return false;
  Tab* t = active();
  if (!t) return false;
  t->view->scroll_rows(y < editor_top_ ? -1 : 1);
  const double cy = std::clamp(y, editor_top_ + 1.0, std::max(editor_top_ + 1.0, bottom - 1.0));
  if (block_drag_)
    t->view->block_extend(local_x(x), local_y(cy));
  else
    t->view->drag(local_x(x), local_y(cy));
  return true;
}

void Workspace::set_ime_preedit(const std::string& text, int cursor_bytes) {
  ime_preedit_ = text;
  ime_preedit_cursor_ = std::clamp(cursor_bytes, 0, static_cast<int>(text.size()));
}

bool Workspace::ime_caret_rect(int& x, int& y, int& h) const {
  const auto overlay_caret = [&](const auto& control) {
    double px = 0;
    double py = 0;
    double ph = 0;
    if (!control.caret_view_rect(px, py, ph)) return false;
    x = static_cast<int>(std::lround(px));
    y = static_cast<int>(std::lround(py + ph));
    h = static_cast<int>(std::lround(ph));
    return true;
  };
  if (picker_.active()) return overlay_caret(picker_);
  if (find_.active()) return overlay_caret(find_);
  if (prompt_.active()) return overlay_caret(prompt_);
  if (dialog_.active()) return overlay_caret(dialog_);
  if (ctx_.active() || settings_.active() || menu_.open() || diff_.visible()) return false;
  if (search_view_.visible() && search_view_.focus()) return overlay_caret(search_view_);
  if (problems_view_.visible() && problems_view_.filter_focus())
    return overlay_caret(problems_view_);
  const Tab* t = active();
  if (!t || zen_) return false;
  double lx = 0, ly = 0, lh = 0;
  if (!t->view->caret_view_rect(lx, ly, lh)) return false;
  const double ox = split_on() && focus_right_ && !split_h_ ? split_x_ + 1 : editor_x_;
  const double oy = split_on() && focus_right_ && split_h_ ? split_y_ + 1 : editor_top_;
  x = static_cast<int>(std::lround(ox + lx));
  y = static_cast<int>(std::lround(oy + ly + lh));
  h = static_cast<int>(std::lround(lh));
  return true;
}

void Workspace::cancel_drags() {
  // 在窗口外松手时 X 不会把 ButtonRelease 发给我们，这些标志就永远挂着：
  // 之后每次点下去都被当成「继续拖」，界面看着完整却点哪都没反应。
  tab_drag_ = -1;
  tree_drag_ = false;
  tree_drag_path_.clear();
  side_drag_ = false;
  split_drag_ = false;
  panel_drag_ = false;
  ed_scroll_drag_ = false;
  dragging_ = false;
  block_drag_ = false;
  term_select_ = -1;
}

void Workspace::mouse_up(double x, double y) {
  if (prompt_.active()) {
    prompt_.mouse_up();
    return;
  }
  if (picker_.active()) {
    picker_.mouse_up();
    return;
  }
  if (find_.active()) {
    find_.mouse_up();
    return;
  }
  if (dialog_.active()) {
    dialog_.mouse_up();
    return;
  }
  // 正在拖侧栏/面板/分屏时先让拖拽收尾，搜索框焦点不能把 mouse_up 吞掉。
  if (search_view_.visible() && search_view_.focus() && !side_drag_ && !panel_drag_ &&
      !split_drag_ && !ed_scroll_drag_) {
    search_view_.mouse_up();
    return;
  }
  if (problems_view_.visible() && problems_view_.filter_focus()) {
    problems_view_.filter_mouse_up();
    return;
  }
  sidebar_.mouse_up();
  if (term_select_ >= 0 && term_select_ < static_cast<int>(terms_.size())) {
    terms_[static_cast<size_t>(term_select_)]->mouse_up();
    term_select_ = -1;
  }
  const int dragged = tab_drag_;
  tab_drag_ = -1;
  // 标签拖进编辑区：落到右半边就分屏，落到左半边就并回单栏
  if (dragged >= 0 && dragged < static_cast<int>(tabs_.size()) && x >= editor_x_ && y > editor_top_) {
    if ((x >= split_x_ || y >= split_y_) && static_cast<int>(tabs_.size()) > 1) {
      split_h_ = y >= split_y_ && split_y_ > editor_top_;
      if (dragged == active_) {
        // 拖的是当前标签：左组换成别的，当前标签落到右侧
        active_ = (active_ + 1) % static_cast<int>(tabs_.size());
        focus_right_ = false;
      } else {
        focus_right_ = true;
      }
      split_tab_ = dragged;
      layout_views();
    } else if (split_tab_ >= 0) {
      split_tab_ = -1;
      focus_right_ = false;
      layout_views();
    }
  }
  if (split_drag_) {
    split_drag_ = false;
    return;
  }
  if (panel_drag_) {
    panel_drag_ = false;
    layout_views();
    return;
  }
  if (ed_scroll_drag_) {
    ed_scroll_drag_ = false;
    return;
  }
  if (side_drag_) {
    side_drag_ = false;
    settings_.set_sidebar_width(side_w_);
    save_settings();
    return;
  }
  // 在文件树里拖动：松手落在目录上就移动过去
  if (tree_drag_ && !tree_drag_path_.empty()) {
    std::string dst;
    bool is_dir = false;
    if (sidebar_.hit(x, y, dst, is_dir)) {
      const std::filesystem::path src = io_path(tree_drag_path_);
      const std::filesystem::path target = is_dir ? io_path(dst) : io_path(dst).parent_path();
      std::error_code ec;
      if (std::filesystem::is_directory(src, ec) && path_within(target, src)) {
        notify("不能把目录移动到它自己或子目录中");
      } else if (!same_path(core::from_path(target), core::from_path(src)) &&
                 !same_path(core::from_path(target), core::from_path(src.parent_path()))) {
        const std::filesystem::path moved = target / src.filename();
        ec.clear();
        std::filesystem::rename(src, moved, ec);
        if (ec) {
          notify("拖拽移动失败：" + from_path(src.filename()));
        } else {
          path_renamed(tree_drag_path_, moved);
          sidebar_.reload();
        }
      }
    }
    tree_drag_ = false;
    tree_drag_path_.clear();
    dragging_ = false;
    block_drag_ = false;
    return;
  }
  dragging_ = false;
  block_drag_ = false;
}

void Workspace::scroll_at(double x, double y, double rows, bool horizontal) {
  last_x_ = x;
  last_y_ = y;
  if (prompt_.active() || picker_.active() || settings_.active() || dialog_.active() ||
      menu_.open() || ctx_.active() || diff_.visible() || md_.visible()) {
    scroll(rows, horizontal);
    return;
  }
  if (!zen_ && inside(tab_viewport_, x, y)) {
    tab_scroll_ = std::max(0.0, tab_scroll_ + rows * 60.0);
    return;
  }
  scroll(rows, horizontal);
}

void Workspace::scroll(double rows, bool horizontal) {
  if (picker_.active()) {
    picker_.scroll(rows);
    return;
  }
  if (settings_.active() && (settings_.area().empty() || inside(settings_.area(), last_x_, last_y_))) {
    if (!horizontal && rows != 0) settings_.scroll(rows);
    return;
  }
  if (prompt_.active()) return;
  if (dialog_.active()) {
    if (!horizontal && rows != 0) dialog_.scroll(rows);
    return;
  }
  if (!zen_ && menu_.open()) {
    if (menu_.hit(last_x_, last_y_)) menu_.scroll(rows);
    return;
  }
  if (ctx_.active()) {
    if (ctx_.hit(last_x_, last_y_)) ctx_.scroll(rows);
    return;
  }
  if (diff_.visible()) {
    diff_.scroll(rows, horizontal);
    return;
  }
  if (md_.visible()) {
    if (md_.in_scratch(last_x_, last_y_)) md_.scroll(static_cast<int>(rows * lh_));
    return;
  }
  if (horizontal) {
    if (rows == 0 || last_x_ < editor_x_ || last_x_ >= content_right_ ||
        last_y_ < editor_top_ || last_y_ >= h_ - bottom_h_)
      return;
    if (Tab* t = active()) t->view->scroll_horizontal(rows * lh_ * 2);
    return;
  }
  const double side_min = sidebar_right_ ? content_right_ : (activity_hidden_ ? 0.0 : kActivityW);
  const double side_max =
      sidebar_right_ ? (activity_hidden_ ? static_cast<double>(w_) : activity_left()) : editor_x_;
  const bool in_side =
      !zen_ && sidebar_open_ && last_y_ >= menu_h() && last_x_ >= side_min && last_x_ < side_max;
  if (in_side && search_view_.visible()) {
    search_view_.scroll(rows);
    return;
  }
  if (in_side && debug_panel_.visible()) {
    debug_panel_.scroll(rows);
    return;
  }
  if (in_side && outline_.visible()) {
    outline_.scroll(rows);
    return;
  }
  if (problems_view_.visible() && last_y_ >= h_ - static_cast<int>(problems_view_.height())) {
    problems_view_.scroll(rows);
    return;
  }
  if (ports_view_.visible() && last_y_ >= h_ - static_cast<int>(ports_view_.height())) {
    ports_view_.scroll(rows);
    return;
  }
  if (in_side && scm_.visible()) {
    scm_.scroll(rows);
    return;
  }
  if (in_side && sidebar_.visible()) {
    sidebar_.scroll(rows);
    return;
  }
  if (rows == 0) return;
  if (Tab* t = active()) t->view->scroll_rows(static_cast<int>(rows));
}

std::string Workspace::title() const {
  if (const Tab* t = active()) {
    std::string s = "quanta — " + (t->doc->name().empty() ? "未命名" : t->doc->name());
    if (tabs_.size() > 1) s += "  (" + std::to_string(active_ + 1) + "/" + std::to_string(tabs_.size()) + ")";
    if (t->doc->dirty()) s += " ●";
    return s;
  }
  if (!root_dir_.empty()) {
    const std::string name = std::filesystem::path(root_dir_).filename().string();
    if (!name.empty()) return "quanta — " + name;
  }
  return "quanta";
}

void Workspace::request_quit() {
  save_settings();
  if (!dirty()) {
    quit_ = true;
    return;
  }
  int unsaved = 0;
  for (const Tab& t : tabs_)
    if (t.doc->dirty()) ++unsaved;
  const std::string what = "有 " + std::to_string(unsaved) + " 个文件未保存";
  ctx_.open(editor_x_ + 40, menu_h() + 30,
            {{what + "：全部保存并退出",
              [this] {
                save_all();
                // 只读文件、磁盘失败和未命名标签都可能仍然脏，不能把“保存并退出”当强制退出。
                if (dirty()) {
                  notify("仍有文件未保存，已取消退出；请先另存或处理保存错误");
                  return;
                }
                save_settings();
                quit_ = true;
              }},
             {"不保存，直接退出",
              [this] {
                // 用户明确丢弃修改：先写一份空 recovery，下次启动不能把它们复活。
                suppress_recovery_ = true;
                save_settings();
                suppress_recovery_ = false;
                quit_ = true;
              }},
             {"取消", [] {}}});
}

bool Workspace::dirty() const {
  for (const Tab& t : tabs_)
    if (t.doc->dirty()) return true;
  return false;
}

bool Workspace::animating() const {
  if (const Tab* t = active()) return t->view->animating();
  return false;
}

bool Workspace::needs_highlight() const {
  if (diff_.visible() || md_.visible()) return false;
  if (const Tab* t = active())
    if (t->view->needs_highlight()) return true;
  if (split_on() && split_tab_ >= 0 && split_tab_ < static_cast<int>(tabs_.size()) &&
      tabs_[static_cast<size_t>(split_tab_)].view->needs_highlight())
    return true;
  return false;
}


core::LspPosition Workspace::document_position() const {
  const Tab* t = active();
  if (!t) return {0, 0};
  const int row = t->view->cursor_row();
  const size_t lb = t->doc->line_begin(row);
  const size_t caret = t->view->caret();
  const std::string line = t->doc->text().substr(lb, caret - lb);
  return {row, byte_to_utf16(line, line.size())};
}

void Workspace::request_completion(bool manual, char trigger) {
  Tab* t = active();
  if (!t) return;
  double cx = 0;
  double cy = 0;
  t->view->cursor_screen(cx, cy);
  comp_.x = editor_x_ + cx;
  comp_.y = editor_top_ + cy + lh_ + 2;
  // CMake 没有语言服务器，用内置词表补全命令与常用变量；其余语言仍走 LSP。
  if (t->view->lang() == core::Lang::CMake) {
    const std::string prefix = t->view->word_before_caret();
    std::string lower = prefix;
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    std::vector<core::LspCompletion> items;
    for (const std::string_view word : core::cmake_completion_words()) {
      std::string lowered(word);
      for (char& c : lowered) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      if (lowered.rfind(lower, 0) != 0) continue;
      const bool variable = word.find("CMAKE_") == 0 || word.find("PROJECT_") == 0;
      items.push_back({std::string(word), std::string(word),
                       variable ? "CMake 变量" : "CMake 命令", variable ? 6 : 3});
    }
    comp_.pending = false;
    comp_.request = -1;
    comp_.items = std::move(items);
    comp_.selected = 0;
    comp_.active = !comp_.items.empty();
    lsp_dirty_ = true;
    return;
  }
  const std::string path = absolute_path(t->doc->path());
  core::LspClient* c = lsp_for(path);
  if (!c || !c->running()) return;
  comp_.pending = true;
  comp_.selected = 0;
  comp_sent_ms_ = now_ms();
  comp_.request = c->completion(path, document_position(), trigger);
}

void Workspace::on_lsp_completion(int id, std::vector<core::LspCompletion> items) {
  if (!comp_.pending || id != comp_.request) return;
  comp_.pending = false;
  comp_.request = -1;
  if (items.empty()) return;
  if (items.size() > 100) items.resize(100);
  comp_.items = std::move(items);
  comp_.selected = 0;
  comp_.active = true;
  lsp_dirty_ = true;
}

void Workspace::close_completion() {
  comp_.active = false;
  comp_.pending = false;
  comp_.request = -1;
  comp_.items.clear();
  lsp_dirty_ = true;
}

void Workspace::accept_completion() {
  Tab* t = active();
  if (!t || !comp_.active || comp_.items.empty()) return;
  const core::LspCompletion& item = comp_.items[comp_.selected];
  const std::string text = item.insert_text.empty() ? item.label : item.insert_text;
  const std::string prefix = t->view->word_before_caret();
  for (size_t i = 0; i < prefix.size(); ++i) t->view->backspace();
  t->view->insert_text(text);
  close_completion();
}

// 只有标识符字符或成员访问符之后才自动弹补全，避免每敲一个空格都发请求
bool Workspace::completion_prefix_ok(char ch) const {
  const unsigned char c = static_cast<unsigned char>(ch);
  if (ch == '.' || ch == ':') return true;
  if (!(std::isalnum(c) || c == '_' || c >= 0x80)) return false;
  const Tab* t = active();
  if (!t) return false;
  const std::string word = t->view->word_before_caret();
  return !word.empty() && word.size() <= 32;
}

void Workspace::reset_lsp_pending() {
  comp_.active = false;
  comp_.pending = false;
  comp_.request = -1;
  comp_.items.clear();
  comp_sent_ms_ = 0;
  def_pending_ = false;
  def_request_ = -1;
  def_sent_ms_ = 0;
  peek_pending_ = false;
  refs_pending_ = false;
  refs_request_ = -1;
  refs_sent_ms_ = 0;
  call_pending_ = false;
  call_request_ = -1;
  call_sent_ms_ = 0;
  call_incoming_ = true;
  call_item_ = {};
  type_pending_ = false;
  type_request_ = -1;
  type_sent_ms_ = 0;
  type_super_ = true;
  type_item_ = {};
  syms_pending_ = false;
  syms_request_ = -1;
  syms_sent_ms_ = 0;
  rename_pending_ = false;
  rename_request_ = -1;
  rename_sent_ms_ = 0;
  code_action_pending_ = false;
  code_action_request_ = -1;
  code_action_sent_ms_ = 0;
  hover_pending_ = -1;
  hover_sent_ms_ = 0;
  sig_pending_ = -1;
  sig_request_ms_ = 0;
  sig_sent_ms_ = 0;
}

void Workspace::expire_lsp_pending() {
  constexpr double kTimeoutMs = 10000;
  const double now = now_ms();
  const auto due = [&](double sent) { return sent > 0 && now - sent >= kTimeoutMs; };
  bool expired = false;
  if (comp_.pending && due(comp_sent_ms_)) {
    comp_.pending = false;
    comp_.active = false;
    comp_.request = -1;
    comp_.items.clear();
    comp_sent_ms_ = 0;
    expired = true;
  }
  if (def_pending_ && due(def_sent_ms_)) {
    def_pending_ = false;
    def_request_ = -1;
    def_sent_ms_ = 0;
    peek_pending_ = false;
    expired = true;
  }
  if (refs_pending_ && due(refs_sent_ms_)) {
    refs_pending_ = false;
    refs_request_ = -1;
    refs_sent_ms_ = 0;
    expired = true;
  }
  if (call_pending_ && due(call_sent_ms_)) {
    call_pending_ = false;
    call_request_ = -1;
    call_sent_ms_ = 0;
    call_incoming_ = true;
    notify("调用层级查询超时");
    expired = true;
  }
  if (type_pending_ && due(type_sent_ms_)) {
    type_pending_ = false;
    type_request_ = -1;
    type_sent_ms_ = 0;
    type_super_ = true;
    notify("类型层级查询超时");
    expired = true;
  }
  if (syms_pending_ && due(syms_sent_ms_)) {
    syms_pending_ = false;
    syms_request_ = -1;
    syms_sent_ms_ = 0;
    expired = true;
  }
  if (rename_pending_ && due(rename_sent_ms_)) {
    rename_pending_ = false;
    rename_request_ = -1;
    rename_sent_ms_ = 0;
    expired = true;
  }
  if (code_action_pending_ && due(code_action_sent_ms_)) {
    code_action_pending_ = false;
    code_action_request_ = -1;
    code_action_sent_ms_ = 0;
    expired = true;
  }
  if (hover_pending_ >= 0 && due(hover_sent_ms_)) {
    hover_pending_ = -1;
    hover_sent_ms_ = 0;
    expired = true;
  }
  if (sig_pending_ >= 0 && due(sig_sent_ms_)) {
    sig_pending_ = -1;
    sig_sent_ms_ = 0;
    expired = true;
  }
  if (expired) notify("语言服务器请求超时，请重试");
}

void Workspace::close_lsp_document() {
  reset_lsp_pending();
  if (lsp_synced_path_.empty()) return;
  if (core::LspClient* client = lsp_for(lsp_synced_path_); client && client->running())
    client->did_close(lsp_synced_path_);
  lsp_synced_path_.clear();
  lsp_synced_version_ = 0;
  lsp_observed_version_ = 0;
}

// 输入后立刻把脏缓冲区同步给服务器，否则补全基于旧文本
void Workspace::lsp_sync_now() {
  Tab* t = active();
  if (!t || t->doc->path().empty()) return;
  const std::string path = absolute_path(t->doc->path());
  core::LspClient* c = lsp_for(path);
  if (!c || !c->running() || lsp_synced_path_ != path) return;
  if (lsp_synced_version_ == t->doc->version()) return;
  c->did_change(path, t->doc->text());
  lsp_synced_version_ = t->doc->version();
}

bool Workspace::completion_key(const KeyEvent& ev) {
  if (!comp_.active) return false;
  const int count = static_cast<int>(comp_.items.size());
  switch (ev.key) {
    case Key::Down:
      comp_.selected = (comp_.selected + 1) % count;
      return true;
    case Key::Up:
      comp_.selected = (comp_.selected + count - 1) % count;
      return true;
    case Key::Tab:
      // 片段优先于补全：输完 "for" 按 Tab 该展开循环模板，而不是补 std::ranges 里的名字
      if (Tab* t = active()) {
        if (t->view->try_expand_snippet(std::filesystem::path(t->doc->path()).extension().string())) {
          close_completion();
          return true;
        }
      }
      accept_completion();
      return true;
    case Key::Enter:
      accept_completion();
      return true;
    case Key::Escape:
      close_completion();
      return true;
    default:
      break;
  }
  // 继续打字时保留弹窗（text() 会用新前缀重新请求）；导航键则关掉
  if (ev.text.empty()) close_completion();
  return false;
}

void Workspace::draw_completion(Painter& p) {
  if (!comp_.active || comp_.items.empty()) return;
  UiFontScope ui_font(p);
  const int visible = std::min<int>(10, static_cast<int>(comp_.items.size()));
  double width = 220;
  for (int i = 0; i < visible; ++i) width = std::max(width, p.text_width(comp_.items[i].label) + 100);
  width = std::min(width, 520.0);
  const double height = visible * 20 + 8;
  double x = comp_.x;
  if (x + width > w_ - 8) x = std::max(8.0, w_ - 8 - width);
  double y = comp_.y;
  if (y + height > h_ - 8) y = std::max(36.0, comp_.y - height - lh_ - 6);
  int first = 0;
  if (comp_.selected >= visible) first = comp_.selected - visible + 1;

  p.fill({x, y, width, height}, theme_->elevated);
  // 边框比 hairline 重一档，否则白底浮层压在浅色背景上几乎看不出边界。
  p.frame({x, y, width, height}, theme_->border, 1);
  for (int i = 0; i < visible; ++i) {
    const int index = first + i;
    const double ry = y + 4 + i * 20;
    if (index == comp_.selected) p.fill({x + 1, ry, width - 2, 20}, theme_->selection);
    const core::LspCompletion& item = comp_.items[index];
    p.text(x + 10, ry + 14, item.label, theme_->text_primary);
    if (!item.detail.empty()) {
      const double label_end = x + 10 + p.text_width(item.label) + 12;
      const double detail_x = x + width - 10 - p.text_width(item.detail);
      if (detail_x > label_end) p.text(detail_x, ry + 14, item.detail, theme_->text_tertiary);
    }
  }
}

void Workspace::show_hover_at_cursor() {
  Tab* t = active();
  if (!t) return;
  const std::string path = absolute_path(t->doc->path());
  core::LspClient* c = lsp_for(path);
  if (!c) return;
  lsp_sync_now();  // 刚敲的字要先同步，否则服务器看到的是旧文本
  const size_t off = t->view->caret();
  const int row = t->doc->row_of(off);
  const size_t lb = t->doc->line_begin(row);
  const std::string before = t->doc->text().substr(lb, off > lb ? off - lb : 0);
  core::LspPosition pos;
  pos.line = row;
  pos.character = byte_to_utf16(before, before.size());
  hover_pending_ = c->hover(path, pos);
  hover_sent_ms_ = now_ms();
  hover_move_ms_ = 0;
}

void Workspace::request_navigation(int kind, bool peek) {
  Tab* t = active();
  if (!t) return;
  const std::string path = absolute_path(t->doc->path());
  core::LspClient* c = lsp_for(path);
  if (!c || !c->running()) return;
  lsp_sync_now();  // 位置必须对应服务器刚收到的文本，不能落在防抖队列里。
  if (!peek) remember_cursor();
  def_pending_ = true;
  def_kind_ = kind;
  peek_pending_ = peek;
  def_sent_ms_ = now_ms();
  const core::LspPosition pos = document_position();
  switch (kind) {
    case 1: def_request_ = c->declaration(path, pos); break;
    case 2: def_request_ = c->type_definition(path, pos); break;
    case 3: def_request_ = c->implementation(path, pos); break;
    default: def_request_ = c->definition(path, pos); break;
  }
}

void Workspace::peek_definition() { request_navigation(0, true); }

void Workspace::evaluate_expression() {
  if (!dap_ || !debug_active_) {
    panel_.append("当前没有调试会话\n");
    panel_.set_visible(true);
    return;
  }
  panel_.set_title("调试控制台");
  prompt_.open("调试控制台：在当前栈顶帧求值", "", [this](const std::string& expr) {
    if (expr.empty() || !dap_) return;
    ++manual_evals_;
    dap_->evaluate(expr);
  });
}

void Workspace::focus_cycle(int dir) {
  std::vector<int> order{0};
  if (sidebar_.visible()) order.push_back(1);
  if (term().visible()) order.push_back(2);
  const int cur = term_focus_ ? 2 : (sidebar_focus_ ? 1 : 0);
  size_t idx = 0;
  for (size_t i = 0; i < order.size(); ++i) {
    if (order[i] == cur) idx = i;
  }
  const size_t step = dir > 0 ? 1 : order.size() - 1;
  const int next = order[(idx + step) % order.size()];
  term_focus_ = next == 2;
  sidebar_focus_ = next == 1;
  sidebar_.set_focused(next == 1);
  if (next == 1) sidebar_.focus_row();
  lsp_dirty_ = true;
}

void Workspace::open_debug_console() {
  panel_.set_visible(true);
  panel_.set_title("调试控制台");
  if (!dap_ || !debug_active_) {
    panel_.append("当前没有调试会话\n");
    return;
  }
  evaluate_expression();
}

void Workspace::goto_definition() { request_navigation(0, false); }
void Workspace::goto_declaration() { request_navigation(1, false); }
void Workspace::goto_type_definition() { request_navigation(2, false); }
void Workspace::goto_implementation() { request_navigation(3, false); }

void Workspace::switch_header_source() {
  Tab* t = active();
  if (!t || t->doc->path().empty()) {
    notify("请先打开一个 C/C++ 源文件或头文件");
    return;
  }
  const std::string full = absolute_path(t->doc->path());
  const std::vector<std::string> candidates = core::switch_header_candidates(full);
  if (candidates.empty()) {
    notify("没有找到同名的头文件或源文件");
    return;
  }
  if (candidates.size() == 1) {
    open_or_focus(candidates.front());
    return;
  }
  std::vector<Picker::Item> items;
  for (const std::string& candidate : candidates) {
    items.push_back({from_path(to_path(candidate).filename()), candidate,
                     [this, candidate] { open_or_focus(candidate); }});
  }
  picker_.open("切换头/源文件", std::move(items));
}

void Workspace::find_references() {
  Tab* t = active();
  if (!t) return;
  const std::string path = absolute_path(t->doc->path());
  core::LspClient* c = lsp_for(path);
  if (!c || !c->running()) return;
  lsp_sync_now();
  refs_pending_ = true;
  refs_sent_ms_ = now_ms();
  refs_request_ = c->references(path, document_position());
}

std::vector<Picker::Item> Workspace::symbol_items() {
  Tab* t = active();
  if (!t) return {};
  std::vector<Picker::Item> items;
  for (const EditorView::Symbol& s : t->view->outline()) {
    Picker::Item item;
    item.label = std::string(static_cast<size_t>(s.depth) * 2, ' ') + s.name;
    item.detail = "行 " + std::to_string(s.row + 1);
    const int row = s.row;
    item.run = [this, row] {
      Tab* tab = active();
      if (!tab) return;
      remember_cursor();
      const size_t lb = tab->doc->line_begin(row);
      const std::string line = tab->doc->text().substr(lb, tab->doc->line_end(row) - lb);
      size_t col = line.find_first_not_of(" \t");
      if (col == std::string::npos) col = 0;
      tab->view->goto_position(row, col);
      lsp_dirty_ = true;
    };
    items.push_back(std::move(item));
  }
  return items;
}

void Workspace::open_symbol_picker(const std::vector<core::LspDocumentSymbol>& symbols) {
  std::vector<Picker::Item> items;
  items.reserve(symbols.size());
  const std::string path = doc_syms_path_;
  for (const core::LspDocumentSymbol& symbol : symbols) {
    Picker::Item item;
    item.label = std::string(static_cast<size_t>(std::max(0, symbol.depth)) * 2, ' ') + symbol.name;
    item.detail = "第 " + std::to_string(symbol.row + 1) + " 行";
    const int row = symbol.row;
    item.run = [this, path, row] {
      open_or_focus(path);
      if (Tab* tab = active()) tab->view->goto_position(row, 0);
      lsp_dirty_ = true;
    };
    items.push_back(std::move(item));
  }
  picker_.open("符号", std::move(items));
}

void Workspace::show_symbols() {
  Tab* t = active();
  if (!t) return;
  const std::string path = absolute_path(t->doc->path());
  const unsigned version = t->doc->version();
  if (!path.empty() && doc_syms_path_ == path && doc_syms_version_ == version &&
      !doc_syms_cache_.empty()) {
    open_symbol_picker(doc_syms_cache_);
    return;
  }
  if (!path.empty()) {
    core::LspClient* client = lsp_for(path);
    if (client && client->running()) {
      doc_syms_pending_ = true;
      doc_syms_request_ = client->document_symbols(path);
      doc_syms_path_ = path;
      doc_syms_version_ = version;
      doc_syms_sent_ms_ = now_ms();
      return;
    }
  }
  auto items = symbol_items();
  if (items.empty()) {
    panel_.set_visible(true);
    panel_.append("这个文件里没认出符号\n");
    layout_views();
    return;
  }
  picker_.open("符号", std::move(items));
}

namespace {

bool sym_ident_start(char c) {
  return std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_';
}
bool sym_ident_char(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

/// 从一行里认一个符号名；认不出返回空。只看行首到第一个 ( 之间的标识符。
std::string symbol_in_line(const std::string& line, const std::string& ext) {
  const size_t i = line.find_first_not_of(" \t");
  if (i == std::string::npos) return {};
  if (i > 8) return {};  // 缩进太深的多半是语句，不是声明
  if (line[i] == '/' || line[i] == '*' || line[i] == '#') return {};
  const auto read_word = [&](size_t& p) {
    const size_t b = p;
    if (p >= line.size() || !sym_ident_start(line[p])) return std::string();
    while (p < line.size() && sym_ident_char(line[p])) ++p;
    return line.substr(b, p - b);
  };
  size_t p = i;
  if (ext == ".py" || ext == ".pyw") {
    if (line.compare(p, 4, "def ") == 0) {
      p += 4;
      return read_word(p);
    }
    if (line.compare(p, 6, "class ") == 0) {
      p += 6;
      return read_word(p);
    }
    if (line.compare(p, 6, "async ") == 0) {
      p += 6;
      while (p < line.size() && line[p] == ' ') ++p;
      if (line.compare(p, 4, "def ") == 0) {
        p += 4;
        return read_word(p);
      }
    }
    return {};
  }
  static const std::set<std::string> kScope{"class", "struct", "enum", "namespace", "union",
                                            "interface", "function"};
  const std::string first = read_word(p);
  if (kScope.count(first) != 0) {
    while (p < line.size() && line[p] == ' ') ++p;
    if (p < line.size() && (line[p] == '[' || line[p] == '(' || line[p] == '<')) return {};
    return read_word(p);
  }
  // C/C++ 函数定义：行内有 ( 而没有 ;，名字落在 ( 之前
  if (line.find('(') == std::string::npos || line.find(';') != std::string::npos) return {};
  static const std::set<std::string> kCtl{"if",      "for",    "while", "switch", "return",
                                          "else",    "catch",  "sizeof", "new",   "delete",
                                          "case",    "do",     "throw",  "static_assert"};
  size_t j = line.find('(');
  while (j > 0 && line[j - 1] == ' ') --j;
  const size_t e = j;
  while (j > 0 && sym_ident_char(line[j - 1])) --j;
  const std::string name = line.substr(j, e - j);
  if (name.empty() || kCtl.count(name) != 0) return {};
  size_t k = j;
  while (k > 0 && line[k - 1] == ' ') --k;
  if (k <= i) return {};  // 行首就是名字：调用语句
  return name;
}

}  // namespace

std::vector<Picker::Item> Workspace::workspace_symbol_items() {
  static const std::set<std::string> kCodeExt{".c",    ".cc",  ".cpp",  ".cxx", ".h",    ".hh",
                                              ".hpp",  ".hxx", ".py",   ".pyw", ".js",   ".mjs",
                                              ".ts",   ".tsx", ".jsx",  ".java", ".go",  ".rs"};
  const std::string root = root_dir_.empty() ? std::filesystem::current_path().string() : root_dir_;
  std::vector<Picker::Item> items;
  int budget = 2000;
  for (const std::string& path : list_project_files()) {
    if (budget <= 0) break;
    const std::string ext = std::filesystem::path(path).extension().string();
    if (kCodeExt.count(ext) == 0) continue;
    std::ifstream in(io_path(path));
    if (!in) continue;
    std::error_code ec;
    const std::string rel = std::filesystem::relative(path, root, ec).string();
    std::string line;
    int row = 0;
    while (std::getline(in, line)) {
      ++row;
      if (row > 4000) break;
      std::string name = symbol_in_line(line, ext);
      if (name.empty()) continue;
      Picker::Item item;
      item.label = std::move(name);
      item.detail = (ec ? path : rel) + ":" + std::to_string(row);
      const std::string target = path;
      const int at = row - 1;
      item.run = [this, target, at] {
        open_or_focus(target);
        if (Tab* tab = active()) {
          tab->view->goto_position(static_cast<size_t>(at), 0);
          lsp_dirty_ = true;
        }
      };
      items.push_back(std::move(item));
      if (--budget <= 0) break;
    }
  }
  return items;
}

void Workspace::workspace_symbols() {
  auto items = workspace_symbol_items();
  if (items.empty()) {
    panel_.set_visible(true);
    panel_.append("没在项目里认出符号\n");
    layout_views();
    return;
  }
  picker_.open("工作区符号", std::move(items));
}

void Workspace::compare_with_saved() {
  Tab* t = active();
  if (!t) return;
  const std::string path = absolute_path(t->doc->path());
  std::ifstream in(io_path(path));
  if (!in) {
    panel_.set_visible(true);
    panel_.append("文件还没保存到磁盘，没有可比较的版本\n");
    layout_views();
    return;
  }
  const std::string disk((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  diff_.open(std::filesystem::path(path).filename().string() + "  (磁盘 ↔ 编辑区)", disk,
             t->doc->text());
}

void Workspace::compare_files(const std::string& left, const std::string& right) {
  auto slurp = [](const std::string& p) {
    std::ifstream in(io_path(p), std::ios::binary);
    if (!in) return std::string();
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  };
  diff_.open(std::filesystem::path(left).filename().string() + " ↔ " +
                 std::filesystem::path(right).filename().string(),
             slurp(left), slurp(right));
  lsp_dirty_ = true;
}

size_t Workspace::caret_offset() {
  Tab* t = active();
  return t ? t->view->caret() : 0;
}

void Workspace::remember_cursor() {  Tab* t = active();
  if (!t) return;
  CursorSpot spot;
  spot.path = absolute_path(t->doc->path());
  // CursorSpot 存的是字节列（goto_position 的约定）；cursor_column() 是 1 基码点列，
  // 只给状态栏用。混用会让中文行上的「返回上一位置」永远错位。
  const size_t off = t->view->caret();
  spot.row = t->doc->row_of(off);
  spot.col = off - t->doc->line_begin(spot.row);
  if (!cursor_stack_.empty()) {
    const CursorSpot& last = cursor_stack_.back();
    if (last.path == spot.path && last.row == spot.row && last.col == spot.col) return;
  }
  cursor_stack_.push_back(std::move(spot));
  if (cursor_stack_.size() > 64) cursor_stack_.erase(cursor_stack_.begin());
}

void Workspace::cursor_undo() {
  if (cursor_stack_.empty()) return;
  if (Tab* cur = active()) {
    CursorSpot here;
    here.path = absolute_path(cur->doc->path());
    const size_t off = cur->view->caret();
    here.row = cur->doc->row_of(off);
    here.col = off - cur->doc->line_begin(here.row);
    cursor_fwd_.push_back(std::move(here));
    if (cursor_fwd_.size() > 64) cursor_fwd_.erase(cursor_fwd_.begin());
  }
  const CursorSpot spot = cursor_stack_.back();
  cursor_stack_.pop_back();
  if (!spot.path.empty()) open_or_focus(spot.path);
  Tab* t = active();
  if (!t) return;
  t->view->goto_position(std::clamp(spot.row, 0, t->doc->line_count() - 1), spot.col);
  lsp_dirty_ = true;
}

void Workspace::cursor_redo() {
  if (cursor_fwd_.empty()) return;
  if (Tab* cur = active()) {
    CursorSpot here;
    here.path = absolute_path(cur->doc->path());
    const size_t off = cur->view->caret();
    here.row = cur->doc->row_of(off);
    here.col = off - cur->doc->line_begin(here.row);
    cursor_stack_.push_back(std::move(here));
    if (cursor_stack_.size() > 64) cursor_stack_.erase(cursor_stack_.begin());
  }
  const CursorSpot spot = cursor_fwd_.back();
  cursor_fwd_.pop_back();
  if (!spot.path.empty()) open_or_focus(spot.path);
  Tab* t = active();
  if (!t) return;
  t->view->goto_position(std::clamp(spot.row, 0, t->doc->line_count() - 1), spot.col);
  lsp_dirty_ = true;
}

void Workspace::show_file_history() {
  Tab* t = active();
  if (!t) return;
  const std::string full = absolute_path(t->doc->path());
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  std::vector<Picker::Item> items;
  // 本地快照排在前面：这些是没提交过的保存记录，回到旧版本最快
  if (!root_dir_.empty() && !t->doc->path().empty()) {
    std::error_code ec;
    std::string key = std::filesystem::relative(t->doc->path(), root_dir_, ec).string();
    if (ec || key.empty()) key = std::filesystem::path(t->doc->path()).filename().string();
    std::replace(key.begin(), key.end(), '/', '_');
    const std::filesystem::path dir =
        std::filesystem::path(root_dir_) / ".quanta" / "history" / key;
    std::vector<std::filesystem::path> snaps;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
      if (entry.is_regular_file(ec)) snaps.push_back(entry.path());
    }
    std::sort(snaps.begin(), snaps.end());
    for (auto it = snaps.rbegin(); it != snaps.rend(); ++it) {
      long long secs = 0;
      try {
        secs = std::stoll(it->stem().string());
      } catch (const std::exception&) {
        continue;
      }
      const std::time_t when = static_cast<std::time_t>(secs);
      std::tm tm_buf{};
      core::localtime_of(when, tm_buf);
      char stamp[32] = {0};
      std::strftime(stamp, sizeof(stamp), "%m-%d %H:%M:%S", &tm_buf);
      const std::string snapshot_path = it->string();
      items.push_back({std::string("本地快照  ") + stamp, "保存前的内容",
                       [this, snapshot_path] { open_path(snapshot_path); }});
    }
  }
  if (!git_run_ && items.empty()) {
    panel_.set_visible(true);
    panel_.append("没有可用的 git，也没有本地快照\n");
    layout_views();
    return;
  }
  std::string out;
  if (git_run_) {
    out = git_run_("git -C " + shell_quote(root) +
                   " log --follow --date=short --format=%h%x09%ad%x09%s -n 50 -- " +
                   shell_quote(full));
  }
  size_t pos = 0;
  while (pos < out.size()) {
    size_t eol = out.find('\n', pos);
    if (eol == std::string::npos) eol = out.size();
    const std::string line = out.substr(pos, eol - pos);
    pos = eol + 1;
    const size_t t1 = line.find('\t');
    if (t1 == std::string::npos) continue;
    const size_t t2 = line.find('\t', t1 + 1);
    if (t2 == std::string::npos) continue;
    const std::string sha = line.substr(0, t1);
    const std::string date = line.substr(t1 + 1, t2 - t1 - 1);
    const std::string subject = line.substr(t2 + 1);
    Picker::Item item;
    item.label = sha + "  " + subject;
    item.detail = date;
    item.run = [this, sha, full, root] { show_commit_diff(sha, full, root); };
    items.push_back(std::move(item));
  }
  if (items.empty()) {
    panel_.set_visible(true);
    panel_.append("这个文件还没有提交历史\n");
    layout_views();
    return;
  }
  picker_.open("文件历史：" + t->doc->name(), std::move(items));
}

void Workspace::show_commit_diff(const std::string& sha, const std::string& full,
                                 const std::string& root) {
  if (!git_run_) return;
  // git show 要仓库内路径；加 "./" 前缀后即使只打开了子目录也能基于 -C 正确定位文件。
  std::error_code ec;
  std::string use_root = root;
  std::string rel = core::from_path(std::filesystem::relative(to_path(full), to_path(root), ec));
  if (ec || rel.empty() || rel.rfind("..", 0) == 0) {
    use_root = core::from_path(to_path(full).parent_path());
    rel = core::from_path(to_path(full).filename());
  }
  std::replace(rel.begin(), rel.end(), '\\', '/');
  const std::string dir = shell_quote(use_root.empty() ? "." : use_root);
  const std::string before =
      git_run_("git -C " + dir + " show " + shell_quote(sha + "^:./" + rel));
  const std::string after =
      git_run_("git -C " + dir + " show " + shell_quote(sha + ":./" + rel));
  const std::string name = core::from_path(to_path(full).filename());
  diff_.open(sha + "  " + name + "  (提交对比)", before, after);
}

void Workspace::show_shortcuts() {
  std::vector<Picker::Item> items;
  for (const Menu& m : menu_.menus())
    for (const MenuEntry& e : m.entries) {
      if (e.separator || e.accel.empty()) continue;
      Picker::Item item;
      item.label = e.label;
      item.detail = m.title + " · " + e.accel;
      items.push_back(std::move(item));
    }
  // 菜单里没有、但日常也常用的几个
  static const struct {
    const char* label;
    const char* accel;
  } kExtra[] = {
      {"快速打开文件", "Ctrl+P"},         {"命令面板", "Ctrl+Shift+P"},
      {"转到行", "Ctrl+G"},               {"查找", "Ctrl+F"},
      {"替换", "Ctrl+H"},                 {"项目内搜索", "Ctrl+Shift+F"},
      {"工作区符号", "Ctrl+T"},           {"键盘快捷方式", "Ctrl+K Ctrl+S"},
  };
  for (const auto& x : kExtra) items.push_back(Picker::Item{x.label, std::string("通用 · ") + x.accel, {}});
  // 用户自己在 keybindings.json 里配的键位放最前面
  if (!keymap_.empty()) {
    std::vector<Picker::Item> custom;
    for (const auto& [command, keys] : keymap_.entries())
      custom.push_back(Picker::Item{command, "自定义 · " + keys, {}});
    items.insert(items.begin(), custom.begin(), custom.end());
  }
  picker_.open("键盘快捷方式", std::move(items));
}

void Workspace::rename_symbol() {
  Tab* t = active();
  if (!t) return;
  const std::string path = absolute_path(t->doc->path());
  core::LspClient* c = lsp_for(path);
  if (!c || !c->running()) {
    panel_.set_visible(true);
    panel_.append("语言服务器没运行，无法重命名\n");
    layout_views();
    return;
  }
  const std::string word = t->view->word_before_caret();
  if (word.empty()) {
    panel_.set_visible(true);
    panel_.append("光标不在标识符上\n");
    layout_views();
    return;
  }
  prompt_.open("重命名符号", word, [this, path, word](const std::string& name) {
    Tab* tab = active();
    if (!tab || name.empty() || name == word) return;
    core::LspClient* cl = lsp_for(path);
    if (!cl || !cl->running()) return;
    // 请求落在标识符起点上，服务器才认得出是哪个符号
    core::LspPosition pos = document_position();
    pos.character -= static_cast<int>(word.size());
    rename_pending_ = true;
    rename_sent_ms_ = now_ms();
    rename_request_ = cl->rename(path, pos, name);
  });
}

void Workspace::show_code_actions() {
  Tab* t = active();
  if (!t) return;
  const std::string path = absolute_path(t->doc->path());
  core::LspClient* c = lsp_for(path);
  if (!c || !c->running()) {
    panel_.set_visible(true);
    panel_.append("语言服务器没运行，没有代码操作\n");
    layout_views();
    return;
  }
  // 范围给光标所在整行：clangd 只回与请求范围相交的诊断的动作
  const int row = t->view->cursor_row();
  const size_t lb = t->doc->line_begin(row);
  const std::string line = t->doc->text().substr(lb, t->doc->line_end(row) - lb);
  core::LspRange range;
  range.start = {row, 0};
  range.end = {row, byte_to_utf16(line, line.size())};
  // clangd 的 quickfix 需要 CodeActionContext.diagnostics：只带与本行相交的诊断。
  core::Json diagnostics = core::Json::array();
  if (const auto found = lsp_diagnostics_.find(path); found != lsp_diagnostics_.end()) {
    for (const core::LspDiagnostic& diag : found->second) {
      if (diag.range.start.line > row || diag.range.end.line < row) continue;
      core::Json start = core::Json::object();
      start.set("line", core::Json(diag.range.start.line));
      start.set("character", core::Json(diag.range.start.character));
      core::Json end = core::Json::object();
      end.set("line", core::Json(diag.range.end.line));
      end.set("character", core::Json(diag.range.end.character));
      core::Json dr = core::Json::object();
      dr.set("start", std::move(start));
      dr.set("end", std::move(end));
      core::Json item = core::Json::object();
      item.set("range", std::move(dr));
      item.set("severity", core::Json(diag.severity));
      item.set("message", core::Json(diag.message));
      diagnostics.push(std::move(item));
    }
  }
  code_action_pending_ = true;
  code_action_sent_ms_ = now_ms();
  code_action_request_ = c->code_action(path, range, std::move(diagnostics));
}

void Workspace::run_code_action(const core::Json& action) {
  if (const core::Json* edit = action.find("edit")) {
    const int applied = apply_workspace_edit(*edit);
    panel_.set_visible(true);
    panel_.append(applied > 0 ? "已应用代码操作\n" : "这条操作没有本地改动\n");
    lsp_dirty_ = true;
    layout_views();
    return;
  }
  const core::Json* command = action.find("command");
  if (!command) {
    panel_.set_visible(true);
    panel_.append("这条代码操作没有可应用的内容\n");
    layout_views();
    return;
  }
  // clangd 的重构（Extract 之类）只给命令，执行后把返回的 WorkspaceEdit 应用回来
  Tab* t = active();
  const std::string path = t ? absolute_path(t->doc->path()) : std::string();
  core::LspClient* c = lsp_for(path);
  if (!c || !c->running()) return;
  c->execute_command(*command);
}

int Workspace::on_lsp_command_done(int id, core::Json edit) {
  (void)id;
  if (edit.is_null()) {
    panel_.set_visible(true);
    panel_.append("这条代码操作没有产生编辑\n");
    layout_views();
    return 0;
  }
  const int applied = apply_workspace_edit(edit);
  panel_.set_visible(true);
  panel_.append(applied > 0 ? "已应用代码操作\n" : "这条操作没有本地改动\n");
  lsp_dirty_ = true;
  layout_views();
  return applied;
}

void Workspace::on_lsp_code_actions(int id, core::Json actions) {
  if (!code_action_pending_ || id != code_action_request_) return;
  code_action_pending_ = false;
  code_action_request_ = -1;
  std::vector<Picker::Item> items;
  if (const auto* list = actions.array_items()) {
    for (const core::Json& action : *list) {
      const core::Json* title = action.find("title");
      if (!title) continue;
      const core::Json* kind = action.find("kind");
      const std::string label = title->str();
      const std::string kind_text = kind ? kind->str() : std::string();
      items.push_back({label, kind_text, [this, action, label] { run_code_action(action); }});
    }
  }
  if (items.empty()) {
    panel_.set_visible(true);
    panel_.append("这个位置没有代码操作\n");
    layout_views();
    return;
  }
  picker_.open("代码操作", std::move(items));
}

void Workspace::on_lsp_rename(int id, core::Json edit) {
  if (!rename_pending_ || id != rename_request_) return;
  rename_pending_ = false;
  rename_request_ = -1;
  if (edit.is_null()) {
    panel_.set_visible(true);
    panel_.append("这个位置没有可重命名的符号\n");
    layout_views();
    return;
  }
  const int applied = apply_workspace_edit(edit);
  panel_.set_visible(true);
  panel_.append(applied > 0 ? "已重命名符号\n" : "重命名没有产生改动\n");
  lsp_dirty_ = true;
  layout_views();
}

int Workspace::apply_workspace_edit(const core::Json& edit) {
  // 收集 路径 → 编辑列表，changes 与 documentChanges 两种格式都认
  std::vector<std::pair<std::string, const core::Json*>> groups;
  if (const core::Json* changes = edit.find("changes")) {
    if (const auto* items = changes->object_items()) {
      for (const auto& [uri, list] : *items)
        groups.push_back({absolute_path(core::uri_to_path(uri)), &list});
    }
  } else if (const core::Json* docs = edit.find("documentChanges")) {
    if (const auto* items = docs->array_items()) {
      for (const core::Json& d : *items) {
        const core::Json* td = d.find("textDocument");
        const core::Json* edits = d.find("edits");
        if (!td || !edits) continue;  // 文件改名之类的资源操作，跳过
        if (const core::Json* uri = td->find("uri"))
          groups.push_back({absolute_path(core::uri_to_path(uri->str())), edits});
      }
    }
  }
  int applied = 0;
  for (const auto& [path, list] : groups) {
    if (path.empty() || !list || !list->is_array()) continue;
    Tab* tab = nullptr;
    for (Tab& t : tabs_) {
      // clangd 的 URI 经常把盘符小写（file:///c:/...），Windows 路径比较必须忽略大小写。
      if (same_path(absolute_path(t.doc->path()), path)) {
        tab = &t;
        break;
      }
    }
    if (!tab) continue;
    struct Item {
      size_t begin = 0;
      size_t end = 0;
      std::string text;
    };
    std::vector<Item> items;
    const std::string& text = tab->doc->text();
    for (const core::Json& e : *list->array_items()) {
      const core::Json* range = e.find("range");
      const core::Json* nt = e.find("newText");
      if (!range || !nt || !nt->is_string()) continue;
      const core::Json* start = range->find("start");
      const core::Json* end = range->find("end");
      if (!start || !end) continue;
      const core::Json* sl_node = start->find("line");
      const core::Json* sc_node = start->find("character");
      const core::Json* el_node = end->find("line");
      const core::Json* ec_node = end->find("character");
      if (!sl_node || !sc_node || !el_node || !ec_node || !sl_node->is_number() ||
          !sc_node->is_number() || !el_node->is_number() || !ec_node->is_number())
        continue;
      const double sl_value = sl_node->number();
      const double sc_value = sc_node->number();
      const double el_value = el_node->number();
      const double ec_value = ec_node->number();
      const int rows = tab->doc->line_count();
      if (!std::isfinite(sl_value) || !std::isfinite(sc_value) || !std::isfinite(el_value) ||
          !std::isfinite(ec_value) || sl_value < 0 || el_value < 0 || sl_value >= rows ||
          el_value >= rows || sc_value < 0 || ec_value < 0 ||
          sc_value > std::numeric_limits<int>::max() ||
          ec_value > std::numeric_limits<int>::max())
        continue;
      const int sl = static_cast<int>(sl_value);
      const int sc = static_cast<int>(sc_value);
      const int el = static_cast<int>(el_value);
      const int ec = static_cast<int>(ec_value);
      const size_t sb = tab->doc->line_begin(sl);
      const size_t eb = tab->doc->line_begin(el);
      Item item;
      item.text = nt->str();
      item.begin = sb + utf16_to_byte(text.substr(sb, tab->doc->line_end(sl) - sb), sc);
      item.end = eb + utf16_to_byte(text.substr(eb, tab->doc->line_end(el) - eb), ec);
      items.push_back(std::move(item));
    }
    if (items.empty()) continue;
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.begin < b.begin; });
    std::string out;
    size_t at = 0;
    for (const Item& it : items) {
      if (it.begin < at || it.end < it.begin) continue;  // 重叠的编辑不重复应用
      out.append(text, at, it.begin - at);
      out += it.text;
      at = it.end;
    }
    out.append(text, at, std::string::npos);
    if (out != text) {
      tab->view->prepare_edit();
      tab->doc->splice(0, text.size(), out);
      tab->view->sync_to_document();
      ++applied;
    }
  }
  return applied;
}

void Workspace::goto_location(const core::LspLocation& loc) {
  open_or_focus(loc.path);
  Tab* t = active();
  if (!t) return;
  const int row = std::clamp(loc.range.start.line, 0, t->doc->line_count() - 1);
  const size_t lb = t->doc->line_begin(row);
  const std::string line = t->doc->text().substr(lb, t->doc->line_end(row) - lb);
  const int character = std::max(0, loc.range.start.character);
  t->view->goto_position(row, utf16_to_byte(line, character));
  lsp_dirty_ = true;
}

void Workspace::show_locations(const std::string& title,
                               const std::vector<core::LspLocation>& locations) {
  std::vector<Picker::Item> items;
  items.reserve(locations.size());
  for (const core::LspLocation& loc : locations) {
    Picker::Item item;
    std::error_code ec;
    std::string rel = std::filesystem::relative(loc.path, root_for(loc.path), ec).string();
    if (ec) rel = loc.path;
    const int line_number = std::max(0, loc.range.start.line) + 1;
    item.label = rel + ":" + std::to_string(line_number);
    item.detail = "行 " + std::to_string(line_number) + "，列 " +
                  std::to_string(std::max(0, loc.range.start.character) + 1);
    item.run = [this, loc] { goto_location(loc); };
    items.push_back(std::move(item));
  }
  const std::string picker_title = title + "（" + std::to_string(items.size()) + "）";
  picker_.open(picker_title, std::move(items));
  lsp_dirty_ = true;
}

void Workspace::on_lsp_definition(int id, std::vector<core::LspLocation> locations) {
  if (!def_pending_ || id != def_request_) return;
  def_pending_ = false;
  def_request_ = -1;
  static const char* kNames[] = {"定义", "声明", "类型定义", "实现"};
  const std::string name = kNames[std::clamp(def_kind_, 0, 3)];
  if (locations.empty()) {
    peek_pending_ = false;
    panel_.append("没有找到" + name + "\n");
    panel_.set_visible(true);
    lsp_dirty_ = true;
    return;
  }
  const core::LspLocation& loc = locations.front();
  if (peek_pending_) {
    peek_pending_ = false;
    std::ifstream in(io_path(loc.path));
    if (!in) return;
    std::string text;
    const int target = std::max(0, loc.range.start.line);
    int row = 0;
    std::string line;
    while (std::getline(in, line)) {
      if (row >= target - 2 && row <= target + 3) text += line + "\n";
      if (row++ > target + 3) break;
    }
    const std::string head = std::filesystem::path(loc.path).filename().string() + ":" +
                             std::to_string(target + 1) + "\n";
    hover_text_ = head + text;
    peek_show_ = true;
    lsp_dirty_ = true;
    return;
  }
  if (locations.size() == 1)
    goto_location(loc);
  else
    show_locations(name, locations);
}

void Workspace::on_lsp_references(int id, std::vector<core::LspLocation> locations) {
  if (!refs_pending_ || id != refs_request_) return;
  refs_pending_ = false;
  refs_request_ = -1;
  if (locations.empty()) {
    panel_.append("没有找到引用\n");
    panel_.set_visible(true);
    lsp_dirty_ = true;
    return;
  }
  show_locations("引用", locations);
}

void Workspace::show_call_hierarchy() {
  Tab* t = active();
  if (!t || t->doc->path().empty()) {
    notify("请先打开一个源文件");
    return;
  }
  const std::string path = absolute_path(t->doc->path());
  core::LspClient* c = lsp_for(path);
  if (!c || !c->running()) {
    notify("语言服务器未运行，无法查询调用层级");
    return;
  }
  lsp_sync_now();
  call_pending_ = true;
  call_sent_ms_ = now_ms();
  call_request_ = c->prepare_call_hierarchy(path, document_position());
}

void Workspace::request_calls(bool incoming) {
  Tab* t = active();
  if (!t || call_item_.raw.is_null()) return;
  const std::string path = absolute_path(t->doc->path());
  core::LspClient* c = lsp_for(path);
  if (!c || !c->running()) {
    notify("语言服务器未运行");
    return;
  }
  call_incoming_ = incoming;
  call_pending_ = true;
  call_sent_ms_ = now_ms();
  call_request_ = incoming ? c->incoming_calls(call_item_) : c->outgoing_calls(call_item_);
}

void Workspace::on_lsp_call_hierarchy(int id, std::vector<core::LspCallItem> items) {
  if (!call_pending_ || id != call_request_) return;
  call_pending_ = false;
  call_request_ = -1;
  if (items.empty()) {
    notify("光标处没有可查询的符号");
    return;
  }
  const auto choose_direction = [this](const core::LspCallItem& item) {
    call_item_ = item;
    std::vector<Picker::Item> dirs;
    dirs.push_back({"调用者（谁调用了它）", item.name,
                    [this] { request_calls(true); }});
    dirs.push_back({"被调用（它调用了谁）", item.name,
                    [this] { request_calls(false); }});
    picker_.open("调用层级：" + item.name, std::move(dirs));
  };
  if (items.size() == 1) {
    choose_direction(items.front());
    return;
  }
  std::vector<Picker::Item> picks;
  for (const core::LspCallItem& item : items) {
    Picker::Item pick;
    pick.label = item.name;
    pick.detail = item.detail.empty() ? from_path(to_path(item.path).filename()) : item.detail;
    const core::LspCallItem copy = item;
    pick.run = [choose_direction, copy] { choose_direction(copy); };
    picks.push_back(std::move(pick));
  }
  picker_.open("选择符号", std::move(picks));
}

void Workspace::on_lsp_calls(int id, std::vector<core::LspCall> calls) {
  if (!call_pending_ || id != call_request_) return;
  call_pending_ = false;
  call_request_ = -1;
  const bool incoming = call_incoming_;
  if (calls.empty()) {
    notify(incoming ? "没有找到调用者" : "没有找到被调用函数");
    return;
  }
  std::vector<Picker::Item> items;
  items.reserve(calls.size());
  for (const core::LspCall& call : calls) {
    std::error_code ec;
    std::string rel =
        std::filesystem::relative(call.item.path, root_for(call.item.path), ec).string();
    if (ec) rel = call.item.path;
    const core::LspRange target =
        call.call_ranges.empty() ? call.item.range : call.call_ranges.front();
    const int line = std::max(0, target.start.line) + 1;
    Picker::Item item;
    item.label = call.item.name + " — " + rel + ":" + std::to_string(line);
    item.detail = incoming ? "调用者" : "被调用";
    const core::LspLocation loc{call.item.path, target};
    item.run = [this, loc] { goto_location(loc); };
    items.push_back(std::move(item));
  }
  const std::string title = (incoming ? "调用者（" : "被调用（") + std::to_string(items.size()) +
                          "）";
  picker_.open(title, std::move(items));
  lsp_dirty_ = true;
}

void Workspace::show_type_hierarchy() {
  Tab* t = active();
  if (!t || t->doc->path().empty()) {
    notify("请先打开一个源文件");
    return;
  }
  const std::string path = absolute_path(t->doc->path());
  core::LspClient* c = lsp_for(path);
  if (!c || !c->running()) {
    notify("语言服务器未运行，无法查询类型层级");
    return;
  }
  lsp_sync_now();
  type_pending_ = true;
  type_sent_ms_ = now_ms();
  type_request_ = c->prepare_type_hierarchy(path, document_position());
}

void Workspace::request_types(bool super) {
  Tab* t = active();
  if (!t || type_item_.raw.is_null()) return;
  const std::string path = absolute_path(t->doc->path());
  core::LspClient* c = lsp_for(path);
  if (!c || !c->running()) {
    notify("语言服务器未运行");
    return;
  }
  type_super_ = super;
  type_pending_ = true;
  type_sent_ms_ = now_ms();
  type_request_ = super ? c->supertypes(type_item_) : c->subtypes(type_item_);
}

void Workspace::on_lsp_type_hierarchy(int id, std::vector<core::LspCallItem> items) {
  if (!type_pending_ || id != type_request_) return;
  type_pending_ = false;
  type_request_ = -1;
  if (items.empty()) {
    notify("光标处没有可查询的类型");
    return;
  }
  const auto choose_direction = [this](const core::LspCallItem& item) {
    type_item_ = item;
    std::vector<Picker::Item> dirs;
    dirs.push_back({"父类型（它继承/实现了谁）", item.name,
                    [this] { request_types(true); }});
    dirs.push_back({"子类型（谁继承/实现了它）", item.name,
                    [this] { request_types(false); }});
    picker_.open("类型层级：" + item.name, std::move(dirs));
  };
  if (items.size() == 1) {
    choose_direction(items.front());
    return;
  }
  std::vector<Picker::Item> picks;
  for (const core::LspCallItem& item : items) {
    Picker::Item pick;
    pick.label = item.name;
    pick.detail = item.detail.empty() ? from_path(to_path(item.path).filename()) : item.detail;
    const core::LspCallItem copy = item;
    pick.run = [choose_direction, copy] { choose_direction(copy); };
    picks.push_back(std::move(pick));
  }
  picker_.open("选择类型", std::move(picks));
}

void Workspace::on_lsp_types(int id, std::vector<core::LspCallItem> items) {
  if (!type_pending_ || id != type_request_) return;
  type_pending_ = false;
  type_request_ = -1;
  const bool super = type_super_;
  if (items.empty()) {
    notify(super ? "没有找到父类型" : "没有找到子类型");
    return;
  }
  std::vector<Picker::Item> list;
  list.reserve(items.size());
  for (const core::LspCallItem& item : items) {
    std::error_code ec;
    std::string rel = std::filesystem::relative(item.path, root_for(item.path), ec).string();
    if (ec) rel = item.path;
    const int line = std::max(0, item.range.start.line) + 1;
    Picker::Item pick;
    pick.label = item.name + " — " + rel + ":" + std::to_string(line);
    pick.detail = item.detail.empty() ? (super ? "父类型" : "子类型") : item.detail;
    const core::LspLocation loc{item.path, item.range};
    pick.run = [this, loc] { goto_location(loc); };
    list.push_back(std::move(pick));
  }
  const std::string title = (super ? "父类型（" : "子类型（") + std::to_string(list.size()) +
                        "）";
  picker_.open(title, std::move(list));
  lsp_dirty_ = true;
}

void Workspace::set_git_runner(std::function<std::string(const std::string&)> runner) {
  git_run_ = std::move(runner);
}

void Workspace::toggle_scm() {
  if (sidebar_open_ && side_tab_ == SideTab::Scm) {
    sidebar_open_ = false;
  } else {
    sidebar_open_ = true;
    side_tab_ = SideTab::Scm;
    scm_refresh();
  }
  layout_views();
}

void Workspace::toggle_problems() {
  const bool on = !problems_view_.visible();
  problems_view_.set_visible(on);
  if (on) {
    for (auto& tm : terms_) tm->set_visible(false);
    term_focus_ = false;
    panel_.set_visible(false);
    refresh_problems();
  }
  layout_views();
}

void Workspace::toggle_ports() {
  const bool on = !ports_view_.visible();
  ports_view_.set_visible(on);
  if (on) {
    for (auto& tm : terms_) tm->set_visible(false);
    term_focus_ = false;
    panel_.set_visible(false);
    problems_view_.set_visible(false);
    refresh_ports();
  }
  layout_views();
}

void Workspace::refresh_ports() {
  ports_view_.set_rows(port_lister_ ? port_lister_() : std::vector<core::PortInfo>{});
}

bool Workspace::ports_tick() {
  if (!ports_view_.visible()) return false;
  const auto now = std::chrono::steady_clock::now();
  if (ports_stamp_.time_since_epoch().count() != 0 &&
      now - ports_stamp_ < std::chrono::milliseconds(1500)) {
    return false;
  }
  ports_stamp_ = now;
  refresh_ports();
  return true;
}

void Workspace::refresh_timeline() {
  std::vector<Sidebar::TimelineItem> items;
  Tab* t = active();
  if (t && !t->doc->path().empty()) {
    const std::string full = absolute_path(t->doc->path());
    const std::string root = root_for(full);
    std::error_code ec;
    std::string key = std::filesystem::relative(t->doc->path(), root_dir_, ec).string();
    if (ec || key.empty()) key = std::filesystem::path(t->doc->path()).filename().string();
    std::replace(key.begin(), key.end(), '/', '_');
    const std::filesystem::path dir = std::filesystem::path(root_dir_) / ".quanta" / "history" / key;
    std::vector<std::filesystem::path> snaps;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
      if (entry.is_regular_file(ec)) snaps.push_back(entry.path());
    }
    std::sort(snaps.begin(), snaps.end());
    for (auto it = snaps.rbegin(); it != snaps.rend(); ++it) {
      long long secs = 0;
      try {
        secs = std::stoll(it->stem().string());
      } catch (const std::exception&) {
        continue;
      }
      const std::time_t when = static_cast<std::time_t>(secs);
      std::tm tm_buf{};
      core::localtime_of(when, tm_buf);
      char stamp[32] = {0};
      std::strftime(stamp, sizeof(stamp), "%m-%d %H:%M:%S", &tm_buf);
      Sidebar::TimelineItem item;
      item.label = std::string("本地 ") + stamp;
      item.detail = "保存前的内容";
      item.key = it->string();
      items.push_back(std::move(item));
    }
    if (git_run_) {
      const std::string out =
          git_run_("git -C " + shell_quote(root) +
                   " log --follow --date=short --format=%h%x09%ad%x09%s -n 20 -- " + shell_quote(full));
      size_t pos = 0;
      while (pos < out.size()) {
        size_t eol = out.find('\n', pos);
        if (eol == std::string::npos) eol = out.size();
        const std::string line = out.substr(pos, eol - pos);
        pos = eol + 1;
        const size_t sep1 = line.find('\t');
        if (sep1 == std::string::npos) continue;
        const size_t sep2 = line.find('\t', sep1 + 1);
        if (sep2 == std::string::npos) continue;
        Sidebar::TimelineItem item;
        item.label = line.substr(0, sep1) + "  " + line.substr(sep1 + 1, sep2 - sep1 - 1);
        item.detail = line.substr(sep2 + 1);
        item.key = "git:" + line.substr(0, sep1) + "|" + full + "|" + root;
        items.push_back(std::move(item));
      }
    }
  }
  sidebar_.set_timeline(std::move(items));
}

std::vector<Problems::Row> Workspace::problem_rows() {
  std::vector<Problems::Row> rows;
  // 直接读诊断源，不能从打开标签反推，否则关标签会丢项，合并标记还会重复计数。
  for (const auto& [full, diagnostics] : lsp_diagnostics_) {
    const core::Document* doc = nullptr;
    for (const Tab& t : tabs_) {
      if (absolute_path(t.doc->path()) == full) {
        doc = t.doc.get();
        break;
      }
    }
    const std::string name = std::filesystem::path(full).filename().string();
    for (const core::ResolvedLspDiagnostic& d : core::resolve_lsp_diagnostics(doc, diagnostics)) {
      rows.push_back(Problems::Row{full, name, d.row, static_cast<int>(d.col), d.severity,
                                   d.message, d.character});
    }
  }
  for (const Problem& problem : problems_) {
    const std::string full = absolute_path(problem.path);
    rows.push_back(Problems::Row{full, std::filesystem::path(full).filename().string(),
                                 problem.row, problem.col, problem.severity, problem.message});
  }
  std::stable_sort(rows.begin(), rows.end(), [](const Problems::Row& a, const Problems::Row& b) {
    if (a.path != b.path) return a.path < b.path;
    if (a.row != b.row) return a.row < b.row;
    return a.col < b.col;
  });
  return rows;
}

void Workspace::refresh_problems() { problems_view_.set_rows(problem_rows()); }

void Workspace::open_problem_row(const Problems::Row& row) {
  open_or_focus(row.path);
  Tab* t = active();
  if (t && absolute_path(t->doc->path()) == row.path) {
    size_t col = static_cast<size_t>(std::max(0, row.col));
    if (row.character >= 0 && t->doc->line_count() > 0) {
      const int line_row = std::clamp(row.row, 0, t->doc->line_count() - 1);
      const size_t begin = t->doc->line_begin(line_row);
      const std::string_view line(t->doc->text().data() + begin,
                                  t->doc->line_end(line_row) - begin);
      col = core::lsp_utf16_to_byte(line, row.character);
    }
    t->view->goto_position(row.row, col);
    lsp_dirty_ = true;
  }
}

void Workspace::open_problem(int index) {
  if (index < 0 || index >= problems_view_.shown_count()) return;
  // 打开文件可能重建诊断列表，先复制行，避免引用失效。
  const Problems::Row row = problems_view_.row_for(index);
  open_problem_row(row);
}

void Workspace::toggle_outline() {
  if (sidebar_open_ && side_tab_ == SideTab::Outline) {
    sidebar_open_ = false;
  } else {
    sidebar_open_ = true;
    side_tab_ = SideTab::Outline;
    outline_version_ = 0;
  }
  layout_views();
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

void Workspace::scm_refresh() {
  if (!git_run_) return;
  const uint64_t generation = ++scm_generation_;
  if (scm_running_) {
    scm_pending_ = true;
    return;
  }
  scm_pending_ = false;
  std::vector<std::string> roots = workspace_roots();
  if (roots.empty()) roots.push_back(".");
  if (scm_thread_.joinable()) scm_thread_.join();
  scm_running_ = true;
  auto runner = git_run_;
  scm_thread_ = std::thread([this, roots, generation, runner] {
    std::string out;
    for (size_t i = 0; i < roots.size(); ++i) {
      const std::string cmd = "git -C " + shell_quote(roots[i]) +
                              (i == 0 ? " status --porcelain=v1 -b" : " status --porcelain=v1");
      out += runner(cmd);
      out += "\n@@ROOT\n";
    }
    {
      std::lock_guard<std::mutex> lk(scm_mu_);
      scm_out_ = std::move(out);
      scm_result_generation_ = generation;
    }
    scm_ready_ = true;
  });
}

void Workspace::poll_scm() {
  if (!scm_ready_) return;
  std::string out;
  uint64_t generation = 0;
  {
    std::lock_guard<std::mutex> lk(scm_mu_);
    out.swap(scm_out_);
    generation = scm_result_generation_;
  }
  scm_ready_ = false;
  scm_running_ = false;
  if (generation == scm_generation_) {
    std::vector<std::string> roots = workspace_roots();
    if (roots.empty()) roots.push_back(".");
    std::map<std::string, char> marks;
    static const std::string kSep = "\n@@ROOT\n";
    size_t pos = 0;
    size_t idx = 0;
    while (pos <= out.size()) {
      const size_t cut = out.find(kSep, pos);
      const std::string porcelain =
          out.substr(pos, cut == std::string::npos ? std::string::npos : cut - pos);
      // 面板只显示第一个根的分支状态；文件徽标要把每个根都收一遍
      if (idx == 0) scm_.set_status(porcelain);
      const std::string& root = roots[std::min(idx, roots.size() - 1)];
      for (size_t p0 = 0; p0 < porcelain.size();) {
        const size_t eol = porcelain.find('\n', p0);
        const std::string line =
            porcelain.substr(p0, eol == std::string::npos ? std::string::npos : eol - p0);
        p0 = eol == std::string::npos ? porcelain.size() : eol + 1;
        if (line.size() < 4) continue;
        if (line[0] == '#' || line[1] == '#') continue;
        char code = 'M';
        if (line[0] == '?' || line[1] == '?') code = 'U';
        else if (line[0] == 'A' || line[1] == 'A') code = 'A';
        else if (line[0] == 'D' || line[1] == 'D') code = 'D';
        std::string rel = line.substr(3);
        const size_t arrow = rel.find(" -> ");
        if (arrow != std::string::npos) rel = rel.substr(arrow + 4);
        marks[absolute_path(core::from_path(to_path(root) / rel))] = code;
      }
      if (cut == std::string::npos) break;
      pos = cut + kSep.size();
      ++idx;
    }
    sidebar_.set_marks(std::move(marks));
    lsp_dirty_ = true;
  }
  if (scm_pending_) scm_refresh();
}

void Workspace::refresh_git_marks() {
  ++git_diff_generation_;  // 同一路径也有新旧之分：保存后不能让上一次结果覆盖新状态。
  Tab* t = active();
  if (!t) {
    git_diff_pending_path_.clear();
    return;
  }
  if (!git_run_) {
    git_diff_pending_path_.clear();
    t->view->set_git_marks({});
    return;
  }
  git_diff_pending_path_ = absolute_path(t->doc->path());
  git_diff_pending_root_ = root_for(git_diff_pending_path_);
  git_diff_pending_generation_ = git_diff_generation_;
  poll_git_marks();
}

bool Workspace::poll_git_marks() {
  bool changed = false;
  if (git_diff_ready_.exchange(false)) {
    std::string path;
    uint64_t generation = 0;
    std::map<int, char> marks;
    {
      std::lock_guard<std::mutex> lock(git_diff_mu_);
      path = std::move(git_diff_result_path_);
      generation = git_diff_result_generation_;
      marks = std::move(git_diff_result_marks_);
    }
    if (Tab* t = active(); generation == git_diff_generation_ && t &&
                          absolute_path(t->doc->path()) == path) {
      t->view->set_git_marks(std::move(marks));
      changed = true;
    }
  }
  if (git_diff_running_ || git_diff_pending_path_.empty() || !active()) return changed;

  const std::string full = std::move(git_diff_pending_path_);
  const std::string root = std::move(git_diff_pending_root_);
  const uint64_t generation = git_diff_pending_generation_;
  git_diff_pending_path_.clear();
  git_diff_pending_root_.clear();
  auto runner = git_run_;
  if (git_diff_thread_.joinable()) git_diff_thread_.join();
  git_diff_running_ = true;
  git_diff_thread_ = std::thread([this, full, root, generation, runner = std::move(runner)] {
    const std::string out =
        runner("git -C " + shell_quote(root) + " diff -U0 -- " + shell_quote(full));
    std::map<int, char> marks;
    size_t pos = 0;
    while ((pos = out.find("@@", pos)) != std::string::npos) {
      const size_t head_end = out.find("@@", pos + 2);
      if (head_end == std::string::npos) break;
      const std::string hunk = out.substr(pos + 2, head_end - pos - 2);
      pos = head_end + 2;
      const size_t plus = hunk.find('+');
      if (plus == std::string::npos) continue;
      // 旧侧 "-a" 表示改 1 行，"-a,0" 表示纯插入，"-a,b" 表示改 b 行
      const size_t minus = hunk.find('-');
      int ostart = 0;
      int ocount = 1;
      if (minus != std::string::npos) {
        const int got = std::sscanf(hunk.c_str() + minus + 1, "%d,%d", &ostart, &ocount);
        if (got < 1) ocount = 0;
        else if (got == 1) ocount = 1;
      }
      int start = 0;
      int count = 1;
      if (std::sscanf(hunk.c_str() + plus + 1, "%d,%d", &start, &count) != 2) count = 1;
      if (count <= 0) continue;  // 纯删除没有新行可标
      const char kind = ocount > 0 ? '~' : '+';
      for (int i = 0; i < count; ++i) marks[start - 1 + i] = kind;
    }
    {
      std::lock_guard<std::mutex> lock(git_diff_mu_);
      git_diff_result_path_ = full;
      git_diff_result_generation_ = generation;
      git_diff_result_marks_ = std::move(marks);
    }
    git_diff_ready_ = true;
    git_diff_running_ = false;
  });
  return changed;
}

void Workspace::scm_act(const std::string& path, bool unstage) {
  if (!git_run_) return;
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  const std::string cmd = unstage
      ? "git -C " + shell_quote(root) + " restore --staged -- " + shell_quote(path)
      : "git -C " + shell_quote(root) + " add -- " + shell_quote(path);
  const std::string out = git_run_(cmd);
  scm_.set_message(out.size() > 40 ? out.substr(0, 40) : out);
  scm_refresh();
}

void Workspace::scm_commit(const std::string& message) {
  if (!git_run_ || message.empty()) return;
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  const std::string out =
      git_run_("git -C " + shell_quote(root) + " commit -m " + shell_quote(message));
  if (out.empty()) {
    scm_.set_message("已提交");
  } else {
    const size_t nl = out.find('\n');
    scm_.set_message(out.substr(0, nl == std::string::npos ? out.size() : nl));
  }
  scm_refresh();
}

void Workspace::set_lsp_servers(core::LspClient* cpp, core::LspClient* python) {
  lsp_cpp_ = cpp;
  lsp_py_ = python;
  for (core::LspClient* c : {lsp_cpp_, lsp_py_}) {
    if (!c) continue;
    c->on_change = [this] { lsp_dirty_ = true; };
    c->on_diagnostics = [this](const std::string& path, std::vector<core::LspDiagnostic> diags) {
      lsp_on_diagnostics(path, std::move(diags));
    };
    c->on_completion = [this](int id, std::vector<core::LspCompletion> items) {
      on_lsp_completion(id, std::move(items));
    };
    c->on_hover = [this](int id, std::string text) {
      if (id != hover_pending_) return;
      hover_pending_ = -1;
      if (text.empty()) return;
      hover_text_ = std::move(text);
      peek_show_ = false;
      hover_box_ = Rect{};
      lsp_dirty_ = true;
    };
    c->on_signature = [this](int id, std::string text) {
      if (id != sig_pending_) return;
      sig_pending_ = -1;
      if (text.empty()) {
        if (sig_box_) clear_hover();
        return;
      }
      hover_text_ = std::move(text);
      hover_box_ = Rect{};
      sig_box_ = true;
      lsp_dirty_ = true;
    };
    c->on_definition = [this](int id, std::vector<core::LspLocation> locations) {
      on_lsp_definition(id, std::move(locations));
    };
    c->on_references = [this](int id, std::vector<core::LspLocation> locations) {
      on_lsp_references(id, std::move(locations));
    };
    c->on_call_hierarchy = [this](int id, std::vector<core::LspCallItem> items) {
      on_lsp_call_hierarchy(id, std::move(items));
    };
    c->on_incoming_calls = [this](int id, std::vector<core::LspCall> calls) {
      call_incoming_ = true;
      on_lsp_calls(id, std::move(calls));
    };
    c->on_outgoing_calls = [this](int id, std::vector<core::LspCall> calls) {
      call_incoming_ = false;
      on_lsp_calls(id, std::move(calls));
    };
    c->on_type_hierarchy = [this](int id, std::vector<core::LspCallItem> items) {
      on_lsp_type_hierarchy(id, std::move(items));
    };
    c->on_supertypes = [this](int id, std::vector<core::LspCallItem> items) {
      type_super_ = true;
      on_lsp_types(id, std::move(items));
    };
    c->on_subtypes = [this](int id, std::vector<core::LspCallItem> items) {
      type_super_ = false;
      on_lsp_types(id, std::move(items));
    };
    c->on_symbols = [this](int id, std::vector<core::LspSymbol> syms) {
      on_lsp_symbols(id, std::move(syms));
    };
    c->on_document_symbols = [this](int id, std::vector<core::LspDocumentSymbol> syms) {
      on_lsp_document_symbols(id, std::move(syms));
    };
    c->on_folding_ranges = [this](int id, std::vector<core::LspFoldingRange> ranges) {
      on_lsp_folding_ranges(id, std::move(ranges));
    };
    c->on_rename = [this](int id, core::Json edit) { on_lsp_rename(id, std::move(edit)); };
    c->on_code_action = [this](int id, core::Json actions) {
      on_lsp_code_actions(id, std::move(actions));
    };
    c->on_command_done = [this](int id, core::Json edit) {
      on_lsp_command_done(id, std::move(edit));
    };
    c->on_apply_edit = [this](core::Json edit) {
      return on_lsp_command_done(0, std::move(edit)) > 0;
    };
    c->on_log = [](const std::string& message) {
      if (message.empty()) return;
      std::fprintf(stderr, "[lsp] %s\n", message.c_str());
    };
  }
}

core::LspClient* Workspace::lsp_for(const std::string& path) const {
  const size_t dot = path.rfind('.');
  if (dot == std::string::npos) return nullptr;
  const std::string ext = path.substr(dot);
  if (ext == ".cpp" || ext == ".cc" || ext == ".cxx" || ext == ".c" || ext == ".h" || ext == ".hpp")
    return lsp_cpp_;
  if (ext == ".py") return lsp_py_;
  return nullptr;
}

/// 要一次参数提示：光标所在调用的签名。自动触发（敲 ( 和 ,）和
/// Ctrl+Shift+Space 手动触发都走这里。
void Workspace::request_signature() {
  Tab* t = active();
  if (!t || t->doc->path().empty()) return;
  const std::string path = absolute_path(t->doc->path());
  core::LspClient* c = lsp_for(path);
  if (!c || !c->running()) return;
  lsp_sync_now();  // 先把刚敲的括号同步过去，否则服务器看到的还是旧文本
  const size_t off = t->view->caret();
  const int row = t->doc->row_of(off);
  const size_t lb = t->doc->line_begin(row);
  const std::string before = t->doc->text().substr(lb, off > lb ? off - lb : 0);
  core::LspPosition pos;
  pos.line = row;
  pos.character = byte_to_utf16(before, before.size());
  sig_sent_ms_ = now_ms();
  sig_pending_ = c->signature_help(path, pos);
}

void Workspace::restart_language_server() {
  Tab* t = active();
  if (!t || t->doc->path().empty()) {
    notify("请先打开一个 C++ 或 Python 文件");
    return;
  }
  core::LspClient* client = lsp_for(absolute_path(t->doc->path()));
  if (!client) {
    notify("当前文件类型没有对应的语言服务器");
    return;
  }
  close_lsp_document();
  client->stop();
  LspStartState& state = lsp_start_state_[client];
  state.retry_ms = 0;  // 用户明确要求重启时不必等自动退避结束。
  state.notified = false;
  notify("正在重新启动语言服务器");
  lsp_dirty_ = true;
  lsp_tick();
}

bool Workspace::lsp_tick() {
  bool repaint = lsp_dirty_;
  lsp_dirty_ = false;
  expire_lsp_pending();
  if (doc_syms_pending_ && now_ms() - doc_syms_sent_ms_ > 3000) {
    doc_syms_pending_ = false;
    doc_syms_request_ = -1;
    if (!picker_.active()) {
      auto items = symbol_items();
      if (!items.empty()) picker_.open("符号", std::move(items));
    }
  }
  // 大文件查找防抖到期：统一在这里做一次全量扫描，避免每次按键都卡一下。
  if (find_refresh_due_ > 0 && now_ms() >= find_refresh_due_) {
    find_refresh_due_ = 0;
    refresh_find(true);
    repaint = true;
  }
  // 查找栏开着时文档可能被撤销/删行/注释改掉；命中表按版本失效，避免高亮与替换错位。
  if (find_.active()) {
    const Tab* t = active();
    if (t && find_version_ != t->doc->version()) {
      refresh_find(false);
      repaint = true;
    }
  }
  // 自动保存：编辑停手 800ms 后落盘（主循环每 200ms 走一次这里）
  if (settings_.auto_save() && dirty()) {
    const auto idle = std::chrono::steady_clock::now() - last_edit_;
    if (idle > std::chrono::milliseconds(800)) {
      save_all();
      scm_refresh();
      repaint = true;
    }
  }
  // 热退出快照：只处理脏文档，版本变化停稳一秒后落盘，异常退出也能恢复。
  size_t recovery_sig = tabs_.size() * 131;
  for (const Tab& tab : tabs_) {
    recovery_sig = recovery_sig * 131 + std::hash<std::string>{}(tab.doc->path());
    recovery_sig = recovery_sig * 131 + tab.doc->version();
    recovery_sig = recovery_sig * 131 + (tab.doc->dirty() ? 1u : 0u);
  }
  if (recovery_sig != recovery_sig_) {
    recovery_sig_ = recovery_sig;
    recovery_ms_ = now_ms() + 1000;
  }
  if (recovery_ms_ > 0 && now_ms() >= recovery_ms_) {
    save_settings();
    recovery_ms_ = 0;
  }
  Tab* t = active();
  // 没有语言服务器时不要每帧都 close_lsp_document()：它会顺手 reset 掉补全浮层，
  // CMake 这类靠内置词表补全的语言就永远弹不出来。
  if (!t || t->doc->path().empty()) {
    if (!lsp_synced_path_.empty()) close_lsp_document();
    return repaint;
  }
  const std::string path = absolute_path(t->doc->path());
  core::LspClient* c = lsp_for(path);
  if (!c) {
    if (!lsp_synced_path_.empty()) close_lsp_document();
    return repaint;
  }

  if (!c->running()) {
    close_lsp_document();
    LspStartState& state = lsp_start_state_[c];
    if (now_ms() < state.retry_ms) return repaint;
    const std::string root = root_dir_.empty()
                                 ? std::filesystem::path(path).parent_path().string()
                                 : root_dir_;
    const bool cpp = c == lsp_cpp_;
    const std::string cmd = cpp ? "clangd --background-index=false --log=error"
                                : python_launcher(root) + " -m pylsp";
    // 语言服务器的 cwd 也走 ASCII 影子：clangd/pylsp 的 CreateProcess 不认超长/中文 cwd，
    // 但文件本身仍用真实路径的 URI，响应里的路径也按真实路径映射。
    std::string launch_root = root;
    if (ascii_alias_factory && !root.empty()) {
      const std::string alias = ascii_alias_factory(root);
      if (!alias.empty()) launch_root = alias;
    }
    state.retry_ms = now_ms() + 30000;  // 进程立即退出时也不能每个 tick 都重新拉起。
    if (!c->start(cmd, launch_root.empty() ? "." : launch_root, root)) {
      if (!state.notified) {
        notify(std::string("语言服务器不可用：") + (cpp ? "clangd" : "pylsp") +
               "，30 秒后重试；编辑功能不受影响");
        state.notified = true;
      }
      return true;  // 未运行状态与通知要立即显示，不等用户下一次输入。
    }
    state.notified = false;
    lsp_observed_version_ = t->doc->version();
    lsp_change_ms_ = now_ms();
    return true;
  }

  const unsigned version = t->doc->version();
  if (lsp_synced_path_ != path) {
    // 切文件：先关闭旧文档，再全量同步新文档。
    close_lsp_document();
    c->did_open(path, t->doc->text());
    lsp_synced_path_ = path;
    lsp_synced_version_ = version;
    lsp_observed_version_ = version;
    lsp_change_ms_ = now_ms();
    folds_lsp_version_ = ~0u;
    folds_lsp_pending_ = false;
    folds_lsp_request_ = -1;
    folds_change_ms_ = 0;
    return repaint;
  }

  // 参数提示：刚敲完 ( 或 , 就问一次光标所在的签名
  if (sig_request_ms_ > 0 && now_ms() >= sig_request_ms_) {
    sig_request_ms_ = 0;
    request_signature();
  }

  // 悬停提示：鼠标在正文里静置 600ms 且没有已显示的提示，就问一次服务器
  if (hover_text_.empty() && hover_pending_ < 0 && hover_move_ms_ > 0 &&
      now_ms() - hover_move_ms_ > 600 && now_ms() - lsp_change_ms_ > 1500 &&
      last_x_ >= editor_x_ && last_y_ >= editor_top_ &&
      last_y_ < h_ - bottom_h_ - status_h()) {
    size_t off = 0;
    if (t->view->offset_at_point(local_x(last_x_), last_y_ - editor_top_, off)) {
      const int row = t->doc->row_of(off);
      const size_t lb = t->doc->line_begin(row);
      const std::string line = t->doc->text().substr(lb, off > lb ? off - lb : 0);
      core::LspPosition pos;
      pos.line = row;
      pos.character = byte_to_utf16(line, line.size());
      hover_pending_ = c->hover(path, pos);
      hover_sent_ms_ = now_ms();
      hover_move_ms_ = 0;  // 这次位置已问过，等鼠标再动才问新的
    }
  }

  if (version != lsp_observed_version_) {
    lsp_observed_version_ = version;
    lsp_change_ms_ = now_ms();
    return repaint;
  }
  if (version != lsp_synced_version_ && now_ms() - lsp_change_ms_ >= 180.0) {
    c->did_change(path, t->doc->text());
    lsp_synced_version_ = version;
  }
  // 折叠区间：只在折叠开启、文件已同步后请求；停手 300ms 再发，避免每次按键都问。
  if (t->view->folds_on() && version == lsp_synced_version_) {
    if (!folds_lsp_pending_ && version != folds_lsp_version_) {
      if (folds_change_ms_ == 0) folds_change_ms_ = now_ms();
      if (now_ms() - folds_change_ms_ >= 300) {
        folds_lsp_pending_ = true;
        folds_lsp_request_ = c->folding_ranges(path);
        folds_lsp_version_ = version;
        folds_lsp_ms_ = now_ms();
        folds_change_ms_ = 0;
      }
    }
    if (folds_lsp_pending_ && now_ms() - folds_lsp_ms_ > 10000) {
      folds_lsp_pending_ = false;
      folds_lsp_request_ = -1;
    }
  }
  return repaint;
}

void Workspace::lsp_on_diagnostics(const std::string& path, std::vector<core::LspDiagnostic> diags) {
  lsp_dirty_ = true;
  // clangd 也会推送未打开头文件的诊断；先原样保存，不能依赖对应标签存在。
  lsp_diagnostics_[absolute_path(path)] = std::move(diags);
  apply_problem_marks();
  if (problems_view_.visible()) refresh_problems();
}

void Workspace::draw_lsp_status(Painter& p) {
  if (status_hidden_ || zen_ || status_h() <= 0) return;
  UiFontScope ui_font(p);
  const Tab* t = active();
  if (!t || !t->view) return;
  int errors = 0;
  int warnings = 0;
  for (const EditorView::Mark& m : t->view->marks()) {
    if (m.severity <= 1)
      ++errors;
    else if (m.severity == 2)
      ++warnings;
  }
  core::LspClient* client = lsp_for(absolute_path(t->doc->path()));
  const auto state = lsp_start_state_.find(client);
  const bool down = client && !client->running() && state != lsp_start_state_.end() &&
                    state->second.retry_ms > 0;
  if (errors == 0 && warnings == 0 && !down) return;

  double pane_x = editor_x_;
  double pane_w = content_w();
  double pane_bottom = h_ - bottom_h_;
  if (split_on()) {
    if (split_h_) {
      if (!focus_right_) pane_bottom = split_y_;
    } else if (focus_right_) {
      pane_x = split_x_ + 1;
      pane_w = std::max(0.0, static_cast<double>(w_) - split_x_ - 1);
    } else {
      pane_w = std::max(0.0, split_x_ - editor_x_ - 1);
    }
  }

  // 紧跟在 Ln/Col 和 Spaces: N 之后，不能写死偏移量导致压字。
  const double left_end =
      std::max(t->view->status_ln_rect().right(), t->view->status_indent_rect().right());
  double x = pane_x + (left_end > 0 ? left_end + 20.0 : 20.0);
  double right_limit = pane_w - 14.0;
  for (const Rect& r : {t->view->status_encoding_rect(), t->view->status_eol_rect(),
                        t->view->status_lang_rect()}) {
    if (r.w > 0) right_limit = std::min(right_limit, r.x - 14.0);
  }
  const double max_x = pane_x + right_limit;
  if (x >= max_x) return;

  const double status_y = pane_bottom - status_h();
  const double baseline = status_y + 17;
  p.save();
  p.clip({x, status_y, max_x - x, status_h()});
  if (errors) {
    const std::string text = "× " + std::to_string(errors);
    p.text(x, baseline, text, theme_->syntax_error);
    x += p.text_width(text) + 14;
  }
  if (warnings && x < max_x) {
    const std::string text = "! " + std::to_string(warnings);
    p.text(x, baseline, text, theme_->syntax_type);
    x += p.text_width(text) + 14;
  }
  if (down && x < max_x) {
    const std::string name = client == lsp_py_ ? "pylsp" : "clangd";
    p.text(x, baseline, name + " 未运行 · 命令面板可重启", theme_->syntax_type);
  }
  p.restore();
}

}  // namespace ui

