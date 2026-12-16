#include "ui/workspace_internal.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <utility>

#include "core/build.h"
#include "core/file.h"
#include "core/languages/language.h"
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
    if (which < static_cast<int>(term_pending_.size()) &&
        !terms_[static_cast<size_t>(which)]->running()) {
      term_pending_[static_cast<size_t>(which)] = 1;
    }
    if (term_split_on() && !terms_[static_cast<size_t>(term_split_)]->running()) {
      term_pending_[static_cast<size_t>(term_split_)] = 1;
    }
    panel_.set_visible(false);
    problems_view_.set_visible(false);
    ports_view_.set_visible(false);
    set_focus(FocusArea::Terminal);
  } else if (which == 1000) {
    const bool already = panel_.visible();
    term().set_visible(false);
    if (term_focused()) set_focus(FocusArea::Editor);
    problems_view_.set_visible(false);
    ports_view_.set_visible(false);
    panel_.set_visible(!already);
  } else if (which == 1001) {
    const bool already = problems_view_.visible();
    term().set_visible(false);
    if (term_focused()) set_focus(FocusArea::Editor);
    panel_.set_visible(false);
    ports_view_.set_visible(false);
    problems_view_.set_visible(!already);
    if (!already) refresh_problems();
  } else {
    const bool already = ports_view_.visible();
    term().set_visible(false);
    if (term_focused()) set_focus(FocusArea::Editor);
    panel_.set_visible(false);
    problems_view_.set_visible(false);
    ports_view_.set_visible(!already);
    if (!already) refresh_ports();
  }
  layout_views();
}


int Workspace::ensure_repl_terminal(bool focus_terminal) {
  int idx = -1;
  for (size_t i = 0; i < term_ids_.size(); ++i) {
    if (term_ids_[i] == repl_term_id_) {
      idx = static_cast<int>(i);
      break;
    }
  }
  const bool created = idx < 0;
  if (created) {
    term_new_tab();
    idx = term_active_;
    if (idx >= 0 && idx < static_cast<int>(term_ids_.size())) {
      repl_term_id_ = term_ids_[static_cast<size_t>(idx)];
    }
    if (idx >= 0 && idx < static_cast<int>(terms_.size())) {
      terms_[static_cast<size_t>(idx)]->feed("\x1b]0;IPython\x07");
      std::string bin;
      const std::string ipy_pref = std::string(is_remote() ? "ipython3" : core::shell::kIpython);
      if (tool_checker && tool_checker(ipy_pref))
        bin = ipy_pref;
      else if (tool_checker && tool_checker("ipython"))
        bin = "ipython";
      else if (tool_checker && tool_checker("ipython3"))
        bin = "ipython3";
      const std::string ipydir = is_remote()
                                     ? vfs_ref().join_path(vfs_ref().home_dir(), ".cache/quanta/ipython")
                                     : core::cache_dir() + "/ipython";
      const std::string cmd =
          python_utf8_env(is_remote()) +
          (!bin.empty()
               ? core::shell::target_env_prefix(is_remote(), "IPYTHONDIR", ipydir) + bin +
                     " --no-banner --no-confirm-exit\n"
               : std::string(is_remote() ? "python3" : core::shell::kPython) + " -i\n");
      terms_[static_cast<size_t>(idx)]->text(cmd);
    }
  } else {
    term_active_ = idx;
    if (term_split_ == idx) {
      term_focus_right_ = true;
    } else {
      term_focus_right_ = false;
    }
  }
  panel_.set_visible(false);
  problems_view_.set_visible(false);
  ports_view_.set_visible(false);
  repl_on_ = false;
  panel_visible_ = true;
  if (focus_terminal) {
    set_focus(FocusArea::Terminal);
  } else if (term_focused() || repl_focused()) {
    set_focus(FocusArea::Editor);
  }
  sync_term_views();
  layout_views();
  full_repaint_ = true;
  return idx;
}


void Workspace::toggle_repl() {
  if (!repl_) {
    ensure_repl_terminal(true);
    return;
  }
  if (!repl_->running()) {
    const std::string ipydir = core::cache_dir() + "/ipython";
    // --simple-prompt 才用纯文本提示符；不确认退出，关窗口时直接杀
    const std::string cmd = python_utf8_env(false) + core::shell::env_prefix("IPYTHONDIR", ipydir) +
                            std::string(core::shell::kIpython) +
                            " --simple-prompt --no-banner --no-confirm-exit";
    panel_.set_title("Python 交互");
    panel_.clear();
    panel_.set_visible(true);
    panel_.append("$ " + cmd + "\n\n");
    repl_->start(cmd);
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
  if (!repl_) {
    const int idx = ensure_repl_terminal(false);
    if (idx < 0 || idx >= static_cast<int>(terms_.size())) return;
    // 多行交给 exec()，保留缩进和换行，且不切走编辑器焦点。
    const std::string payload =
        text.find('\n') != std::string::npos ? "exec(" + quote_for_python(text) + ")" : text;
    terms_[static_cast<size_t>(idx)]->text(payload + "\n");
    full_repaint_ = true;
    return;
  }
  if (!repl_->running()) {
    toggle_repl();
    if (!repl_->running()) return;
  }
  // 发送代码是为了继续在编辑器里写，不把键盘焦点切到 REPL。
  if (repl_focused()) set_focus(FocusArea::Editor);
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
  if (root.empty() && t && !t->doc->path().empty()) root = ws_parent(ws_abs(t->doc->path()));
  if (root.empty()) {
    notify("没有工作区，无法读取 .vscode/launch.json");
    return;
  }
  std::string text;
  if (!ws_read_file(ws_join(root, ".vscode/launch.json"), text)) {
    notify("没有找到 .vscode/launch.json");
    return;
  }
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
  const std::string path = ws_abs(t->doc->path());
  const std::string ext = ws_ext(path);
  // .vscode/launch.json：优先匹配当前语言，再读取 program / args / env / cwd / stopOnEntry
  const std::string fdir = ws_parent(path);
  const std::string lroot = root_dir_.empty() ? fdir : root_dir_;
  std::string cfg_program, cfg_cwd, cfg_prelaunch, cfg_stop = "false";
  std::string cfg_request = "launch", cfg_host = "127.0.0.1";
  int cfg_port = 0;
  std::vector<std::string> cfg_args;
  std::vector<std::pair<std::string, std::string>> cfg_env;
  {
    std::string text;
    if (ws_read_file(ws_join(lroot, ".vscode/launch.json"), text)) {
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
        // 用户用「选择调试配置…」显式选过就优先用那一条，否则按当前语言猜。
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
        const std::string folder = ws_abs(lroot);
        const std::string folder_name = ws_filename(folder);
        const std::string base = ws_filename(path);
        const std::string stem = ws_stem(path);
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
              try {
                cfg_port = std::stoi(p->str());
              } catch (...) {
                cfg_port = 0;
              }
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
          const std::string env_path = vfs_ref().normalize_path(expand(v->str()), lroot);
          std::string env_text;
          if (ws_read_file(env_path, env_text)) {
            size_t pos = 0;
            while (pos < env_text.size()) {
              const size_t eol = env_text.find('\n', pos);
              std::string line = env_text.substr(
                  pos, eol == std::string::npos ? std::string::npos : eol - pos);
              pos = eol == std::string::npos ? env_text.size() : eol + 1;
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
  // debugpy 与远端 Linux 均原生按 UTF-8 处理路径，不需要也不走本地影子。
  if (ext != ".py" && !is_remote())
    setup_ascii_alias(ws_inside(path, root_dir_) ? root_dir_ : fdir);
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
    command = python_launcher(lroot, vfs_) + " -m debugpy.adapter";
    if (!cfg_program.empty()) program = cfg_program;
  } else if (ext == ".cpp" || ext == ".cc" || ext == ".cxx" || ext == ".c") {
    const std::string stem = ws_stem(path);
    const std::string bin_dir = single_file_bin_dir(fdir);
    // 和 Ctrl+B 一致：单文件可执行文件放到用户缓存目录，不再在源码目录建 .quanta/；launch.json 可另行指定。
    program = cfg_program.empty()
                  ? ws_join(bin_dir, core::shell::target_exe_name(is_remote(), stem))
                  : cfg_program;
    // 没有可执行文件、或者它比源文件还旧：先编译，成功后再起调试（相当于 preLaunchTask）
    const core::FileStat src_st = ws_stat(path);
    const core::FileStat bin_st = ws_stat(program);
    const bool missing = !bin_st.exists;
    const bool stale = !missing && src_st.mtime_ns > bin_st.mtime_ns;
    if (missing || stale) {
      const std::string qp = core::shell::target_quote(is_remote(), path);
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
      panel_.set_visible(true);
      panel_.set_title("编译 · " + ws_filename(path));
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
    command = is_remote() || cpp_dap_command_.empty()
                  ? std::string(core::shell::kGdb) + " -q --interpreter=dap"
                  : cpp_dap_command_;
  }

  if (!cfg_program.empty()) {
    program = is_remote() ? ws_abs(cfg_program)
                          : from_path(to_path(cfg_program).lexically_normal().make_preferred());
  }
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
  if (ext != ".py" && cpp_dap_warn_non_ascii_ &&
      (has_non_ascii(launch_program) || has_non_ascii(launch_cwd))) {
    panel_.append("提示：无法为非 ASCII 路径创建 ASCII 影子，gdb 可能启动失败；"
                  "把工程或可执行文件移到纯 ASCII 路径可绕开。\n");
  }
  if (!dap_->start(command, launch_cwd)) {
    panel_.append("启动调试适配器失败，请检查 gdb／lldb-dap／debugpy 是否可用\n");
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
  // 仅隐藏底部面板时保留终端分屏配对关系，再次唤起时原样恢复左右分屏。
  if (term_focused() || repl_focused() || focus_area_ == FocusArea::ProblemsFilter ||
      focus_area_ == FocusArea::ProblemsList) {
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
  problems_view_.set_visible(false);
  ports_view_.set_visible(false);
  sync_term_views();
  set_focus(FocusArea::Terminal);
  if (!term().running()) term_pending_[static_cast<size_t>(term_active_)] = 1;
  if (term_split_on() && !terms_[static_cast<size_t>(term_split_)]->running()) {
    term_pending_[static_cast<size_t>(term_split_)] = 1;
  }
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
  set_focus(FocusArea::Terminal);
  if (term_split_ >= 0 && !terms_[static_cast<size_t>(term_split_)]->running()) {
    term_pending_[static_cast<size_t>(term_split_)] = 1;
  }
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
  if (full_repaint_ || zen_ || !term().visible()) return false;
  for (const auto& tm : terms_) {
    if (tm->visible() && tm->render_held()) return true;
  }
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


void Workspace::open_debug_console() {
  panel_.set_visible(true);
  panel_.set_title("调试控制台");
  if (!dap_ || !debug_active_) {
    panel_.append("当前没有调试会话\n");
    return;
  }
  evaluate_expression();
}


void Workspace::toggle_ports() {
  const bool on = !ports_view_.visible();
  ports_view_.set_visible(on);
  if (on) {
    for (auto& tm : terms_) tm->set_visible(false);
    if (term_focused()) set_focus(FocusArea::Editor);
    panel_.set_visible(false);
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
