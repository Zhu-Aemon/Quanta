#include "ui/workspace_internal.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <set>

#include "core/file.h"
#include "core/json.h"
#include "core/languages/builtin.h"
#include "core/header_switch.h"
#include "core/languages/language.h"
#include "core/text.h"
#include "core/time.h"

namespace ui {
using namespace ws_detail;

namespace {
/// 外部格式化器失败通常是没有安装；指出具体工具比只报路径更可操作。
std::string format_failure(const std::string& path) {
  const char* tool = "当前类型对应的格式化器";
  if (core::lang_of(path) == core::Lang::Cpp) tool = "clang-format";
  if (core::lang_of(path) == core::Lang::Python) tool = "black";
  return "格式化失败：" + path + "；请检查 " + tool + " 是否安装并可用";
}

/// 编译器加 -fdiagnostics-color=always 时诊断里夹着 ANSI 转义；按行解析前剥掉，
/// 输出面板仍用原始文本保留着色。
std::string strip_ansi_escapes(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (static_cast<unsigned char>(s[i]) != 0x1b) {
      out.push_back(s[i]);
      continue;
    }
    if (++i >= s.size()) break;
    const char kind = s[i];
    if (kind == '[') {  // CSI：参数/中间字节到 0x40..0x7E 结束
      while (++i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c >= 0x40 && c <= 0x7e) break;
      }
    } else if (kind == ']' || kind == 'P' || kind == 'X' || kind == '^' || kind == '_') {
      // OSC/DCS/SOS/PM/APC 等字符串序列：BEL 或 ST（ESC \）结束
      while (++i < s.size()) {
        if (s[i] == '\a') break;
        if (s[i] == '\x1b' && i + 1 < s.size() && s[i + 1] == '\\') {
          ++i;
          break;
        }
      }
    } else if (static_cast<unsigned char>(kind) >= 0x20 &&
               static_cast<unsigned char>(kind) <= 0x2f) {
      // 带中间字节的序列，如 ESC ( B；跳过中间字节和终止字节
      while (i + 1 < s.size() && static_cast<unsigned char>(s[i + 1]) >= 0x20 &&
             static_cast<unsigned char>(s[i + 1]) <= 0x2f)
        ++i;
      if (i + 1 < s.size()) ++i;
    }
    // 其余单字符 ESC 序列连同后面的字符一起丢掉
  }
  return out;
}

}  // namespace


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


void Workspace::format_selection() {
  Tab* t = active();
  if (!t || t->is_virtual()) return;
  const std::string ext = lower_ext(t->doc->path());
  if (ext == ".json" || ext == ".jsonc") {
    format_document();
    return;
  }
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
  const std::string path = ws_abs(t->doc->path());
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
    panel_.append("已格式化 " + ws_filename(path) + " 第 " +
                  std::to_string(first) + "-" + std::to_string(last) + " 行\n");
    lsp_dirty_ = true;
  }
  layout_views();
}


void Workspace::format_document() {
  Tab* t = active();
  if (!t || t->is_virtual()) return;
  const std::string path = ws_abs(t->doc->path());
  const std::string ext = lower_ext(path);
  if (ext == ".json" || ext == ".jsonc") {
    // JSON 自带格式化器（解析后 2 空格缩进输出），不依赖外部工具；
    // 其它类型仍走 clang-format / black。
    panel_.set_visible(true);
    const std::string before = t->doc->text();
    std::string json_error;
    const std::string after = core::format_json_text(before, &json_error);
    if (!json_error.empty()) {
      panel_.append("JSON 格式化失败：" + json_error + "\n");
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
    return;
  }
  if (!formatter_) {
    panel_.set_visible(true);
    panel_.append("没有可用的格式化器\n");
    layout_views();
    return;
  }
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
    panel_.append("已格式化 " + ws_filename(path) + "\n");
    lsp_dirty_ = true;
  }
  layout_views();
}


void Workspace::collect_problems(const std::string& output) {
  problem_carry_ += output;
  // 走 ASCII 影子目录编译时，诊断里的路径是相对名或影子路径；统一还原成真实绝对路径，
  // 否则双击问题会打开一个影子目录下的重复标签。
  const auto resolve_problem_path = [this](std::string path) {
    if (path.empty() || alias_shadow_root_.empty()) return path;
    path = from_shadow_path(path);
    const bool is_abs = (!path.empty() && path.front() == '/') ||
                        (!is_remote() && std::filesystem::path(to_path(path)).is_absolute());
    if (!is_abs && !last_compile_real_dir_.empty())
      path = from_path(to_path(last_compile_real_dir_) / to_path(path));
    return path;
  };
  std::string py_path;
  int py_line = 0;
  size_t start = 0;
  while (true) {
    const size_t nl = problem_carry_.find('\n', start);
    if (nl == std::string::npos) break;
    std::string line = problem_carry_.substr(start, nl - start);
    if (line.find('\x1b') != std::string::npos) line = strip_ansi_escapes(line);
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
    const std::string full = ws_abs(t.doc->path());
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
      if (ws_abs(p.path) != full) continue;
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
  const std::string path = t ? ws_abs(t->doc->path()) : std::string();
  const int row = t ? t->view->cursor_row() : 0;
  const int col = t ? static_cast<int>(t->view->cursor_column()) : 0;
  const int index = Problems::next_problem(rows, path, row, col, dir);
  if (index < 0) {
    notify("工作区没有问题");
    return;
  }
  open_problem_row(rows[static_cast<size_t>(index)]);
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
    std::string rel = ws_rel(s.loc.path, root_for(s.loc.path));
    if (rel.empty()) rel = s.loc.path;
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
  picker_.open("工作区符号（" + std::to_string(items.size()) + "）", std::move(items));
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
  comp_request_ms_ = 0;
  comp_request_trigger_ = 0;
  Tab* t = active();
  if (!t || t->is_virtual()) return;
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
  const std::string path = ws_abs(t->doc->path());
  py_comp_path_.clear();
  // ty / basedpyright / pyright 已在运行时直接走原生 LSP，不再额外拉起 Jedi 辅助进程抢补全与拖慢 SSH。
  const bool modern_py_lsp = lsp_py_ && lsp_py_->running() &&
                             !py_lsp_status_.active_label.empty() &&
                             py_lsp_status_.active_label != "pylsp";
  // Python 在 pylsp 或无 LSP 时优先用项目解释器的 Jedi 辅助进程（远端复用异步缓存，绝不在按键路径同步 stat）。
  if (t->view->lang() == core::Lang::Python && python_completer_ &&
      settings_.python_jedi_assist() && !modern_py_lsp) {
    const std::string pyroot = !root_dir_.empty() ? ws_abs(root_dir_) : ws_parent(path);
    std::string helper_cwd = pyroot;
    if (!is_remote() && ascii_alias_factory && !helper_cwd.empty()) {
      const std::string alias = ascii_alias_factory(helper_cwd);
      if (!alias.empty()) helper_cwd = alias;
    }
    const std::string python = cached_python_launcher(pyroot);
    if (python_completer_->start(python, helper_cwd)) {
      const size_t off = t->view->caret();
      const int row = t->doc->row_of(off);
      const size_t lb = t->doc->line_begin(row);
      const std::string before = t->doc->text().substr(lb, off > lb ? off - lb : 0);
      const int col = static_cast<int>(core::codepoint_count(before, 0, before.size()));
      const int id = python_completer_->complete(t->doc->text(), path, row, col);
      if (id >= 0) {
        comp_.pending = true;
        comp_.selected = 0;
        comp_sent_ms_ = now_ms();
        comp_.request = -1;
        py_comp_request_ = id;
        py_comp_path_ = path;
        return;
      }
    }
  }
  core::LspClient* c = lsp_for(path);
  if (!c || !c->running()) return;
  if (comp_.pending && comp_.request >= 0) {
    // 取消尚未返回的旧补全请求，阻止 ty 继续把旧 250KB 候选列表推过 SSH。
    c->cancel_request(comp_.request);
    comp_.request = -1;
  }
  // 手动 Ctrl+Space 或首次输入可能早于 lsp_tick 的 didOpen：先补齐同步再请求，
  // 否则服务器收到的是旧文档/未打开文档，补全结果为空。
  if (lsp_synced_path_ != path) {
    close_lsp_document();
    c->did_open(path, t->doc->text());
    lsp_synced_path_ = path;
    lsp_synced_version_ = t->doc->version();
    lsp_observed_version_ = lsp_synced_version_;
    lsp_change_ms_ = now_ms();
  } else {
    lsp_sync_now();
  }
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

void Workspace::on_python_completion(int id, std::vector<core::PythonCompletion> items) {
  if (!comp_.pending || id != py_comp_request_) return;
  py_comp_request_ = -1;
  if (!py_comp_path_.empty()) {
    const Tab* active_tab = active();
    if (!active_tab || active_tab->is_virtual() ||
        ws_abs(active_tab->doc->path()) != py_comp_path_) {
      comp_.pending = false;
      py_comp_path_.clear();
      lsp_dirty_ = true;
      return;
    }
  }
  // 辅助进程不可用（缺 jedi/启动失败）：回退 pylsp 补全路径。
  if (items.empty() && python_completer_ && python_completer_->unavailable()) {
    comp_.pending = false;
    comp_.request = -1;
    request_completion(false, 0);
    return;
  }
  comp_.pending = false;
  if (items.empty()) {
    lsp_dirty_ = true;
    return;
  }
  std::vector<core::LspCompletion> converted;
  converted.reserve(std::min<size_t>(items.size(), 100));
  for (const core::PythonCompletion& item : items) {
    core::LspCompletion out;
    out.label = item.label;
    out.insert_text = item.insert_text.empty() ? item.label : item.insert_text;
    out.detail = item.detail;
    converted.push_back(std::move(out));
    if (converted.size() >= 100) break;
  }
  comp_.items = std::move(converted);
  comp_.selected = 0;
  comp_.active = true;
  lsp_dirty_ = true;
}


void Workspace::close_completion() {
  if (comp_.pending && comp_.request >= 0 && !lsp_synced_path_.empty()) {
    if (core::LspClient* c = lsp_for(lsp_synced_path_); c && c->running())
      c->cancel_request(comp_.request);
  }
  comp_.active = false;
  comp_.pending = false;
  comp_.request = -1;
  comp_request_ms_ = 0;
  comp_request_trigger_ = 0;
  py_comp_request_ = -1;
  py_comp_path_.clear();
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

bool Workspace::ipython_prompt_input(std::string& code) const {
  if (!ipython_term_ || !ipython_term_->visible() || !ipython_panel_open_ || zen_) return false;
  return ipython_term_->prompt_input(code);
}

void Workspace::close_ipython_completion() {
  const bool changed = ipy_comp_active_ || ipy_comp_pending_ || ipy_comp_waiting_ ||
                       !ipy_comp_items_.empty() || !ipy_comp_rect_.empty() ||
                       !ipy_comp_hits_.empty();
  ipy_comp_active_ = false;
  ipy_comp_pending_ = false;
  ipy_comp_waiting_ = false;
  ipy_comp_force_ = false;
  ipy_comp_deadline_ = 0;
  ipy_comp_timeout_ = 0;
  ipy_comp_query_.clear();
  ipy_comp_items_.clear();
  ipy_comp_selected_ = 0;
  ipy_comp_rect_ = Rect{};
  ipy_comp_hits_.clear();
  if (changed) {
    lsp_dirty_ = true;
    full_repaint_ = true;
  }
}

void Workspace::schedule_ipython_completion(bool force) {
  if (!ipython_focused() || !ipython_panel_open_ || !ipython_term_ ||
      !ipython_term_->visible() || ipython_bridge_dir_.empty() ||
      !ipython_term_->running())
    return;
  ipy_comp_pending_ = true;
  ipy_comp_force_ = force;
  ipy_comp_deadline_ = now_ms() + (force ? 0.0 : 180.0);
  ipy_comp_waiting_ = false;
  if (ipy_comp_active_ || !ipy_comp_items_.empty()) {
    ipy_comp_active_ = false;
    ipy_comp_items_.clear();
    ipy_comp_selected_ = 0;
    ipy_comp_rect_ = Rect{};
    ipy_comp_hits_.clear();
    lsp_dirty_ = true;
    full_repaint_ = true;
  }
}

void Workspace::accept_ipython_completion() {
  if (!ipy_comp_active_ || ipy_comp_items_.empty() || !ipython_term_) {
    close_ipython_completion();
    return;
  }
  const int index =
      std::clamp(ipy_comp_selected_, 0, static_cast<int>(ipy_comp_items_.size()) - 1);
  const std::string match = ipy_comp_items_[static_cast<size_t>(index)];
  const int delete_chars = std::max(0, ipy_comp_end_ - ipy_comp_start_);
  std::string keys(static_cast<size_t>(delete_chars), '\x7f');
  keys += match;
  close_ipython_completion();
  ipython_term_->text(keys);
  lsp_dirty_ = true;
  full_repaint_ = true;
}

bool Workspace::ipython_completion_key(const KeyEvent& ev) {
  if (!ipython_focused()) return false;
  if (ev.key == Key::Tab) {
    if (ipy_comp_active_) {
      accept_ipython_completion();
      return true;
    }
    if (!ipy_comp_waiting_ && ipython_term_ && ipython_term_->running() &&
        !ipython_bridge_dir_.empty()) {
      schedule_ipython_completion(true);
      return true;
    }
    if (ipy_comp_pending_ || ipy_comp_waiting_) return true;
    return false;
  }
  if (ipy_comp_active_) {
    const int n = static_cast<int>(ipy_comp_items_.size());
    if (ev.key == Key::Down) {
      if (n > 0) ipy_comp_selected_ = (ipy_comp_selected_ + 1) % n;
      lsp_dirty_ = true;
      return true;
    }
    if (ev.key == Key::Up) {
      if (n > 0) ipy_comp_selected_ = (ipy_comp_selected_ + n - 1) % n;
      lsp_dirty_ = true;
      return true;
    }
    if (ev.key == Key::Escape) {
      close_ipython_completion();
      return true;
    }
    if (ev.key == Key::Enter) {
      close_ipython_completion();
      return false;  // 回车照常提交当前输入
    }
    if (ev.key == Key::Backspace || ev.key == Key::Delete || ev.key == Key::Left ||
        ev.key == Key::Right || ev.key == Key::Home || ev.key == Key::End ||
        ev.key == Key::PageUp || ev.key == Key::PageDown) {
      close_ipython_completion();
    }
  } else if (ev.key == Key::Escape && (ipy_comp_pending_ || ipy_comp_waiting_)) {
    close_ipython_completion();
    return false;  // 没有可见候选时 Esc 仍按原逻辑离开控制台
  }
  return false;
}

void Workspace::ipython_completion_tick() {
  const double now = now_ms();
  if (ipy_comp_pending_ && now >= ipy_comp_deadline_) {
    ipy_comp_pending_ = false;
    if (!ipython_focused() || !ipython_panel_open_ || !ipython_term_ ||
        !ipython_term_->visible() || ipython_bridge_dir_.empty() ||
        !ipython_term_->running()) {
      ipy_comp_force_ = false;
      return;
    }
    std::string code;
    if (!ipython_prompt_input(code) || code.empty()) {
      ipy_comp_force_ = false;
      return;
    }
    const unsigned char last = static_cast<unsigned char>(code.back());
    const bool trigger = ipy_comp_force_ || std::isalnum(last) || last == '_' || last == '.' ||
                         last == ']' || last == ')' || last == '\'' || last == '"';
    ipy_comp_force_ = false;
    if (!trigger) return;
    ipy_comp_query_ = code;
    ++ipy_comp_seq_;
    core::Json req = core::Json::object();
    req.set("id", core::Json(static_cast<double>(ipy_comp_seq_)));
    req.set("code", core::Json(code));
    req.set("cursor_pos",
            core::Json(static_cast<double>(core::codepoint_count(code, 0, code.size()))));
    const std::string req_path = vfs_ref().join_path(ipython_bridge_dir_, "complete_request.json");
    if (is_remote()) {
      if (ipy_comp_thread_.joinable()) ipy_comp_thread_.join();
      ipy_comp_async_running_ = true;
      ipy_comp_async_ready_ = false;
      const uint64_t seq = ipy_comp_seq_;
      const std::string body = req.dump();
      const std::string resp_path = vfs_ref().join_path(ipython_bridge_dir_, "complete_response.json");
      core::Vfs* vfs_ptr = &vfs_ref();
      ipy_comp_thread_ = std::thread([this, seq, req_path, resp_path, body, vfs_ptr]() {
        vfs_ptr->write_file_atomic(req_path, body, nullptr);
        std::string resp_body;
        for (int k = 0; k < 25; ++k) {
          std::this_thread::sleep_for(std::chrono::milliseconds(30));
          std::string tmp;
          if (!vfs_ptr->read_file(resp_path, tmp, nullptr) || tmp.empty()) continue;
          std::string perr;
          const core::Json parsed = core::Json::parse(tmp, &perr);
          const core::Json* id_j = parsed.find("id");
          if (perr.empty() && parsed.is_object() && id_j && id_j->is_number() &&
              static_cast<uint64_t>(id_j->number()) == seq) {
            resp_body = std::move(tmp);
            break;
          }
        }
        {
          std::lock_guard<std::mutex> lk(ipy_comp_mu_);
          ipy_comp_async_seq_ = seq;
          ipy_comp_async_body_ = std::move(resp_body);
        }
        ipy_comp_async_ready_ = true;
        ipy_comp_async_running_ = false;
        if (on_async_wake) on_async_wake();
      });
    } else {
      vfs_ref().write_file_atomic(req_path, req.dump(), nullptr);
    }
    ipy_comp_waiting_ = true;
    ipy_comp_timeout_ = now + 2500.0;
  }
  if (!ipy_comp_waiting_) return;
  if (now >= ipy_comp_timeout_) {
    ipy_comp_waiting_ = false;
    lsp_dirty_ = true;
    return;
  }
  std::string body;
  if (is_remote()) {
    if (!ipy_comp_async_ready_.exchange(false)) return;
    uint64_t seq = 0;
    {
      std::lock_guard<std::mutex> lk(ipy_comp_mu_);
      seq = ipy_comp_async_seq_;
      body = std::move(ipy_comp_async_body_);
    }
    if (seq != ipy_comp_seq_ || body.empty()) {
      ipy_comp_waiting_ = false;
      return;
    }
  } else {
    const std::string resp_path = vfs_ref().join_path(ipython_bridge_dir_, "complete_response.json");
    if (!vfs_ref().read_file(resp_path, body, nullptr) || body.empty()) return;
  }
  std::string err;
  const core::Json resp = core::Json::parse(body, &err);
  if (!err.empty() || !resp.is_object()) return;
  const core::Json* id = resp.find("id");
  if (!id || !id->is_number() || static_cast<uint64_t>(id->number()) != ipy_comp_seq_) return;
  ipy_comp_waiting_ = false;
  std::string current;
  if (!ipython_prompt_input(current) || current != ipy_comp_query_) return;
  std::vector<std::string> matches;
  if (const core::Json* list = resp.find("matches"); list && list->is_array()) {
    for (const core::Json& item : *list->array_items()) {
      if (!item.is_string() || item.str().empty()) continue;
      matches.push_back(item.str());
      if (matches.size() >= 80) break;
    }
  }
  if (matches.empty()) return;
  int start = 0;
  int end = 0;
  if (const core::Json* s = resp.find("start"); s && s->is_number())
    start = static_cast<int>(s->number());
  if (const core::Json* e = resp.find("end"); e && e->is_number())
    end = static_cast<int>(e->number());
  ipy_comp_start_ = std::max(0, start);
  ipy_comp_end_ = std::max(ipy_comp_start_, end);
  ipy_comp_items_ = std::move(matches);
  ipy_comp_selected_ = 0;
  ipy_comp_active_ = true;
  lsp_dirty_ = true;
  full_repaint_ = true;
}


void Workspace::reset_lsp_pending() {
  // Python 的 Jedi 补全辅助进程独立于 LSP：无 LSP 或 LSP 未运行时的周期性 close_lsp_document
  // 不应抹掉待触发的补全防抖计时器。
  const Tab* cur = active();
  const bool py_jedi_independent =
      cur && !cur->is_virtual() && cur->view->lang() == core::Lang::Python &&
      python_completer_ && settings_.python_jedi_assist() && lsp_synced_path_.empty();
  if (!py_jedi_independent) {
    comp_request_ms_ = 0;
    comp_request_trigger_ = 0;
  }
  // Python 的 Jedi 补全辅助进程独立于 LSP：pylsp 启动失败/未运行不应取消它。
  if (py_comp_request_ < 0 && py_comp_path_.empty()) {
    if (comp_.pending && comp_.request >= 0 && !lsp_synced_path_.empty()) {
      if (core::LspClient* c = lsp_for(lsp_synced_path_); c && c->running())
        c->cancel_request(comp_.request);
    }
    comp_.active = false;
    comp_.pending = false;
    comp_.request = -1;
    comp_.items.clear();
    comp_sent_ms_ = 0;
  }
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
  const std::string path = ws_abs(t->doc->path());
  core::LspClient* c = lsp_for(path);
  if (!c || !c->running() || lsp_synced_path_ != path) return;
  if (lsp_synced_version_ == t->doc->version()) return;
  c->did_change(path, t->doc->text());
  lsp_synced_version_ = t->doc->version();
}


bool Workspace::completion_key(const KeyEvent& ev) {
  if (!comp_.active) return false;
  if (const Tab* t = active(); t && t->is_virtual()) {
    close_completion();
    return false;
  }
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
        if (t->view->try_expand_snippet(ws_ext(t->doc->path()))) {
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


void Workspace::show_hover_at_cursor() {
  Tab* t = active();
  if (!t) return;
  const std::string path = ws_abs(t->doc->path());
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
  const std::string path = ws_abs(t->doc->path());
  core::LspClient* c = lsp_for(path);
  if (!c || !c->running()) return;
  lsp_sync_now();  // 位置必须对应服务器刚收到的文本，不能落在防抖队列里。
  if (!peek) remember_cursor();
  def_pending_ = true;
  def_kind_ = kind;
  peek_pending_ = peek;
  if (kind != 0 || peek) def_from_click_ = false;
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


bool Workspace::try_open_link_at_cursor() {
  Tab* t = active();
  if (!t || t->is_virtual()) return false;
  const size_t off = t->view->caret();
  const int row = t->doc->row_of(off);
  const size_t lb = t->doc->line_begin(row);
  const size_t le = t->doc->line_end(row);
  if (le <= lb) return false;
  const std::string line = t->doc->text().substr(lb, le - lb);
  const size_t col = off >= lb ? std::min(off - lb, line.size()) : 0;

  std::string raw;
  bool explicit_link = false;

  // 1) Markdown 链接/图片：[...](target) 或 ![...](target)
  size_t pos = 0;
  while (pos < line.size()) {
    const size_t lp = line.find("](", pos);
    if (lp == std::string::npos) break;
    const size_t rp = line.find(')', lp + 2);
    if (rp == std::string::npos) break;
    const size_t lb_br = line.rfind('[', lp);
    const size_t span_start = lb_br == std::string::npos ? lp : lb_br;
    if (col >= span_start && col <= rp) {
      raw = line.substr(lp + 2, rp - (lp + 2));
      explicit_link = true;
      break;
    }
    pos = rp + 1;
  }

  // 2) 引号或空白分隔的本地路径片段
  if (raw.empty()) {
    auto is_delim = [](char c) {
      return c == ' ' || c == '\t' || c == '"' || c == '\'' || c == '`' || c == '<' ||
             c == '>' || c == '(' || c == ')' || c == '[' || c == ']' || c == ',' || c == ';';
    };
    size_t l = col;
    if (l == line.size() && l > 0) --l;
    if (is_delim(line[l]) && col > 0 && !is_delim(line[col - 1])) l = col - 1;
    if (!is_delim(line[l])) {
      size_t r = l + 1;
      while (l > 0 && !is_delim(line[l - 1])) --l;
      while (r < line.size() && !is_delim(line[r])) ++r;
      raw = line.substr(l, r - l);
    }
  }
  while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t' || raw.front() == '<'))
    raw.erase(raw.begin());
  while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t' || raw.back() == '>'))
    raw.pop_back();
  if (explicit_link) {
    // 去掉 Markdown 链接末尾可选的 "title"
    const size_t sp = raw.find_first_of(" \t");
    if (sp != std::string::npos) raw.resize(sp);
  }
  if (raw.empty() || raw.rfind("http://", 0) == 0 || raw.rfind("https://", 0) == 0)
    return false;

  int jump_line = -1;
  int jump_col = 0;
  if (const size_t hash_l = raw.rfind("#L"); hash_l != std::string::npos && hash_l > 0) {
    const std::string tail = raw.substr(hash_l + 2);
    if (!tail.empty() && std::all_of(tail.begin(), tail.end(),
                                     [](unsigned char c) { return std::isdigit(c); })) {
      jump_line = std::max(1, std::atoi(tail.c_str()));
      raw.resize(hash_l);
    }
  } else {
    const size_t colon = raw.rfind(':');
    if (colon != std::string::npos && colon > 1) {
      const std::string tail = raw.substr(colon + 1);
      if (!tail.empty() && std::all_of(tail.begin(), tail.end(),
                                       [](unsigned char c) { return std::isdigit(c); })) {
        jump_line = std::max(1, std::atoi(tail.c_str()));
        raw.resize(colon);
        const size_t colon2 = raw.rfind(':');
        if (colon2 != std::string::npos && colon2 > 1) {
          const std::string tail2 = raw.substr(colon2 + 1);
          if (!tail2.empty() && std::all_of(tail2.begin(), tail2.end(),
                                            [](unsigned char c) { return std::isdigit(c); })) {
            jump_col = std::max(0, jump_line - 1);
            jump_line = std::max(1, std::atoi(tail2.c_str()));
            raw.resize(colon2);
          }
        }
      }
    }
  }

  const bool looks_like_path = explicit_link || raw.find('/') != std::string::npos ||
                               raw.find('\\') != std::string::npos ||
                               raw.find('.') != std::string::npos;
  if (!looks_like_path || raw.empty()) return false;

  std::vector<std::string> bases;
  if (!t->doc->path().empty()) bases.push_back(ws_parent(t->doc->path()));
  if (!root_dir_.empty()) bases.push_back(root_dir_);
  for (const std::string& er : extra_roots_) bases.push_back(er);

  const bool abs_raw = (!raw.empty() && raw.front() == '/') ||
                       (!is_remote() && to_path(raw).is_absolute());
  std::string found;
  if (abs_raw) {
    const std::string norm = ws_abs(raw);
    if (ws_stat(norm).is_regular) found = norm;
  } else {
    for (const std::string& base : bases) {
      const std::string cand = vfs_ref().normalize_path(raw, base);
      if (ws_stat(cand).is_regular) {
        found = cand;
        break;
      }
    }
  }
  if (found.empty()) return false;

  remember_cursor();
  open_or_focus(found);
  if (jump_line > 0) {
    if (Tab* dest = active(); dest && !dest->is_virtual())
      dest->view->goto_position(jump_line - 1, static_cast<size_t>(jump_col));
  }
  lsp_dirty_ = true;
  return true;
}


void Workspace::goto_definition() {
  if (try_open_link_at_cursor()) return;
  request_navigation(0, false);
}

void Workspace::goto_diff_definition(const std::string& diff_key,
                                     const DiffView::NavTarget& target) {
  const int idx = find_diff_tab(diff_key);
  if (idx < 0) return;
  DiffView* dv = tabs_[static_cast<size_t>(idx)].diff();
  if (!dv) return;
  const std::string& raw_path = dv->source_path(target.new_side);
  if (raw_path.empty()) return;
  const std::string path = ws_abs(raw_path);
  core::LspClient* c = lsp_for(path);
  if (!c || !c->running()) return;
  c->did_change(path, dv->raw_text(target.new_side));
  lsp_synced_path_ = path;
  const std::string_view raw = dv->raw_line(target.new_side, target.line);
  core::LspPosition pos;
  pos.line = target.line;
  pos.character =
      byte_to_utf16(std::string(raw), std::min(target.raw_col, raw.size()));
  def_pending_ = true;
  def_kind_ = 0;
  peek_pending_ = false;
  def_from_click_ = true;
  def_click_path_ = path;
  def_click_row_ = target.line;
  def_click_col_ = pos.character;
  def_click_symbol_ = target.word;
  def_sent_ms_ = now_ms();
  def_request_ = c->definition(path, pos);
  lsp_dirty_ = true;
}

void Workspace::goto_declaration() { request_navigation(1, false); }

void Workspace::goto_type_definition() { request_navigation(2, false); }

void Workspace::goto_implementation() { request_navigation(3, false); }


void Workspace::switch_header_source() {
  Tab* t = active();
  if (!t || t->doc->path().empty()) {
    notify("请先打开一个 C/C++ 源文件或头文件");
    return;
  }
  const std::string full = ws_abs(t->doc->path());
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
  const std::string path = ws_abs(t->doc->path());
  core::LspClient* c = lsp_for(path);
  if (!c || !c->running()) return;
  lsp_sync_now();
  size_t wb = 0, we = 0;
  if (t->view->word_span_at(t->view->caret(), wb, we))
    refs_symbol_ = t->doc->text().substr(wb, we - wb);
  else
    refs_symbol_.clear();
  refs_popup_mode_ = true;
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
  const std::string path = for_picker ? doc_syms_path_ : ws_abs(t->doc->path());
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

void Workspace::show_symbols() {
  Tab* t = active();
  if (!t || t->is_virtual()) return;
  const std::string path = ws_abs(t->doc->path());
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


std::vector<Picker::Item> Workspace::workspace_symbol_items() {
  static const std::set<std::string> kCodeExt{".c",    ".cc",  ".cpp",  ".cxx", ".h",    ".hh",
                                              ".hpp",  ".hxx", ".py",   ".pyw", ".js",   ".mjs",
                                              ".ts",   ".tsx", ".jsx",  ".java", ".go",  ".rs"};
  const std::string root = root_dir_.empty() ? ws_abs(".") : root_dir_;
  std::vector<Picker::Item> items;
  int budget = 2000;
  for (const std::string& path : list_project_files()) {
    if (budget <= 0) break;
    const std::string ext = ws_ext(path);
    if (kCodeExt.count(ext) == 0) continue;
    std::string content;
    if (!ws_read_file(path, content)) continue;
    const std::string rel = ws_rel(path, root);
    int row = 0;
    size_t pos = 0;
    while (pos < content.size()) {
      ++row;
      if (row > 4000) break;
      const size_t eol = content.find('\n', pos);
      const size_t len = (eol == std::string::npos ? content.size() : eol) - pos;
      const std::string line = content.substr(pos, len);
      pos = eol == std::string::npos ? content.size() : eol + 1;
      std::string name = symbol_in_line(line, ext);
      if (name.empty()) continue;
      Picker::Item item;
      item.label = std::move(name);
      item.detail = (rel.empty() ? path : rel) + ":" + std::to_string(row);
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


void Workspace::rename_symbol() {
  Tab* t = active();
  if (!t || t->is_virtual()) return;
  const std::string path = ws_abs(t->doc->path());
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
  if (!t || t->is_virtual()) return;
  const std::string path = ws_abs(t->doc->path());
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
    std::string failure;
    const int applied = apply_workspace_edit(*edit, &failure);
    panel_.set_visible(true);
    if (!failure.empty())
      panel_.append("代码操作未完全应用（已更新 " + std::to_string(applied) + " 个文件）：\n" +
                    failure);
    else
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
  const std::string path = t ? ws_abs(t->doc->path()) : std::string();
  core::LspClient* c = lsp_for(path);
  if (!c || !c->running()) return;
  c->execute_command(*command);
}


int Workspace::on_lsp_command_done(int id, core::Json edit, std::string* failure) {
  (void)id;
  if (failure) failure->clear();
  if (edit.is_null()) {
    panel_.set_visible(true);
    panel_.append("这条代码操作没有产生编辑\n");
    if (failure) *failure = "没有产生编辑\n";
    layout_views();
    return 0;
  }
  std::string fail;
  const int applied = apply_workspace_edit(edit, &fail);
  panel_.set_visible(true);
  if (!fail.empty())
    panel_.append("代码操作未完全应用（已更新 " + std::to_string(applied) + " 个文件）：\n" +
                  fail);
  else
    panel_.append(applied > 0 ? "已应用代码操作\n" : "这条操作没有本地改动\n");
  if (failure) *failure = fail;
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
  std::string failure;
  const int applied = apply_workspace_edit(edit, &failure);
  panel_.set_visible(true);
  if (!failure.empty())
    panel_.append("重命名未完全应用（已更新 " + std::to_string(applied) + " 个文件）：\n" +
                  failure);
  else
    panel_.append(applied > 0 ? "已重命名符号\n" : "重命名没有产生改动\n");
  lsp_dirty_ = true;
  layout_views();
}


int Workspace::apply_workspace_edit(const core::Json& edit, std::string* failure) {
  if (failure) failure->clear();
  // 收集 路径 → 编辑列表，changes 与 documentChanges 两种格式都认
  std::vector<std::pair<std::string, const core::Json*>> groups;
  if (const core::Json* changes = edit.find("changes")) {
    if (const auto* items = changes->object_items()) {
      for (const auto& [uri, list] : *items)
        groups.push_back({ws_abs(core::uri_to_path(uri)), &list});
    }
  } else if (const core::Json* docs = edit.find("documentChanges")) {
    if (const auto* items = docs->array_items()) {
      for (const core::Json& d : *items) {
        const core::Json* td = d.find("textDocument");
        const core::Json* edits = d.find("edits");
        if (!td || !edits) continue;  // 文件改名之类的资源操作，跳过
        if (const core::Json* uri = td->find("uri"))
          groups.push_back({ws_abs(core::uri_to_path(uri->str())), edits});
      }
    }
  }
  int applied = 0;
  std::vector<std::string> failures;
  for (const auto& [path, list] : groups) {
    if (path.empty()) {
      failures.push_back("(空路径)：编辑路径无效");
      continue;
    }
    if (!list || !list->is_array()) {
      failures.push_back(path + "：编辑列表格式错误");
      continue;
    }
    Tab* tab = nullptr;
    for (Tab& t : tabs_) {
      if (t.is_virtual() || t.doc->path().empty()) continue;
      if (same_path(t.doc->path(), path)) {
        tab = &t;
        break;
      }
    }
    core::Document disk_doc;
    const core::Document* doc = nullptr;
    if (tab) {
      doc = tab->doc.get();
    } else {
      // 未打开的文件也要应用：先读盘并沿用 Document 的编码/EOL/原子保存事务，
      // 写入成功前不改磁盘，打开过的标签不会被未打开分支覆盖。
      std::error_code ec;
      const auto file = core::io_path(path);
      const bool exists = std::filesystem::exists(file, ec);
      if (ec) {
        failures.push_back(path + "：无法访问文件（" + ec.message() + "）");
        continue;
      }
      if (!exists) {
        failures.push_back(path + "：文件不存在");
        continue;
      }
      if (!std::filesystem::is_regular_file(file, ec) || ec) {
        failures.push_back(path + "：不是文本文件");
        continue;
      }
      {
        std::ifstream in(file, std::ios::binary);
        if (!in) {
          failures.push_back(path + "：读取失败");
          continue;
        }
        char head[4096];
        in.read(head, sizeof head);
        const std::streamsize n = in.gcount();
        // 与 Document 的二进制判定一致：含 NUL 或大量控制字符就不当文本编辑，
        // 否则会把二进制内容当 UTF-8 重写并毁掉原文件。
        size_t control = 0;
        for (std::streamsize i = 0; i < n; ++i) {
          const unsigned char c = static_cast<unsigned char>(head[i]);
          if (c < 0x09 || (c > 0x0D && c < 0x20)) ++control;
        }
        const bool binary = std::find(head, head + n, '\0') != head + n ||
                            (n > 0 && control * 100 > static_cast<size_t>(n));
        if (binary) {
          failures.push_back(path + "：不是文本文件");
          continue;
        }
      }
      try {
        disk_doc = core::Document::open(path);
      } catch (const std::exception& e) {
        failures.push_back(path + "：读取失败（" + e.what() + "）");
        continue;
      }
      doc = &disk_doc;
    }
    struct Item {
      size_t begin = 0;
      size_t end = 0;
      std::string text;
    };
    std::vector<Item> items;
    const std::string& text = doc->text();
    const int rows = doc->line_count();
    bool malformed = false;
    for (const core::Json& e : *list->array_items()) {
      const core::Json* range = e.find("range");
      const core::Json* nt = e.find("newText");
      if (!range || !nt || !nt->is_string()) {
        malformed = true;
        break;
      }
      const core::Json* start = range->find("start");
      const core::Json* end = range->find("end");
      if (!start || !end) {
        malformed = true;
        break;
      }
      const core::Json* sl_node = start->find("line");
      const core::Json* sc_node = start->find("character");
      const core::Json* el_node = end->find("line");
      const core::Json* ec_node = end->find("character");
      if (!sl_node || !sc_node || !el_node || !ec_node || !sl_node->is_number() ||
          !sc_node->is_number() || !el_node->is_number() || !ec_node->is_number()) {
        malformed = true;
        break;
      }
      const double sl_value = sl_node->number();
      const double sc_value = sc_node->number();
      const double el_value = el_node->number();
      const double ec_value = ec_node->number();
      if (!std::isfinite(sl_value) || !std::isfinite(sc_value) || !std::isfinite(el_value) ||
          !std::isfinite(ec_value) || sl_value < 0 || el_value < 0 || sl_value >= rows ||
          el_value >= rows || sc_value < 0 || ec_value < 0 ||
          sc_value > std::numeric_limits<int>::max() ||
          ec_value > std::numeric_limits<int>::max()) {
        malformed = true;
        break;
      }
      const int sl = static_cast<int>(sl_value);
      const int sc = static_cast<int>(sc_value);
      const int el = static_cast<int>(el_value);
      const int ec = static_cast<int>(ec_value);
      const size_t sb = doc->line_begin(sl);
      const size_t eb = doc->line_begin(el);
      Item item;
      item.text = nt->str();
      item.begin = sb + utf16_to_byte(text.substr(sb, doc->line_end(sl) - sb), sc);
      item.end = eb + utf16_to_byte(text.substr(eb, doc->line_end(el) - eb), ec);
      items.push_back(std::move(item));
    }
    if (malformed) {
      failures.push_back(path + "：编辑范围或内容无效");
      continue;
    }
    if (items.empty()) {
      failures.push_back(path + "：没有有效编辑");
      continue;
    }
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.begin < b.begin; });
    bool invalid = false;
    for (size_t i = 0; i < items.size(); ++i) {
      if (items[i].end < items[i].begin || (i > 0 && items[i].begin < items[i - 1].end)) {
        invalid = true;
        break;
      }
    }
    if (invalid) {
      failures.push_back(path + "：编辑区间重叠或无效");
      continue;
    }
    std::string out;
    size_t at = 0;
    for (const Item& it : items) {
      out.append(text, at, it.begin - at);
      out += it.text;
      at = it.end;
    }
    out.append(text, at, std::string::npos);
    if (out == text) continue;
    if (tab) {
      tab->view->prepare_edit();
      tab->doc->splice(0, text.size(), out);
      tab->view->sync_to_document();
      ++applied;
    } else {
      try {
        disk_doc.splice(0, text.size(), out);
        disk_doc.save();
      } catch (const std::exception& e) {
        failures.push_back(path + "：保存失败（" + e.what() + "）");
        continue;
      }
      ++applied;
    }
  }
  if (failure) {
    for (const std::string& line : failures) *failure += line + "\n";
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
  t->view->goto_position_centered(row, utf16_to_byte(line, character));
  lsp_dirty_ = true;
}


void Workspace::show_locations(const std::string& title,
                               const std::vector<core::LspLocation>& locations) {
  std::vector<Picker::Item> items;
  items.reserve(locations.size());
  for (const core::LspLocation& loc : locations) {
    Picker::Item item;
    std::error_code ec;
    std::string rel = ws_rel(loc.path, root_for(loc.path));
    if (rel.empty()) rel = loc.path;
    const int line_number = std::max(0, loc.range.start.line) + 1;
    item.label = rel + ":" + std::to_string(line_number);
    item.detail = "行 " + std::to_string(line_number) + "，列 " +
                  std::to_string(std::max(0, loc.range.start.character) + 1);
    item.run = [this, loc] { goto_location(loc); };
    items.push_back(std::move(item));
  }
  picker_.open(title + "（" + std::to_string(items.size()) + "）", std::move(items));
  lsp_dirty_ = true;
}


void Workspace::show_references_popup(const std::string& symbol,
                                      const std::vector<core::LspLocation>& locations) {
  std::map<std::string, std::vector<std::string>> file_lines;
  auto lines_for = [&](const std::string& p) -> const std::vector<std::string>* {
    auto it = file_lines.find(p);
    if (it != file_lines.end()) return &it->second;
    std::string content;
    // 若文件在当前已打开标签里且有未保存改动，直接读内存缓冲确保行号与预览精准一致
    bool found_open = false;
    for (const Tab& tb : tabs_) {
      if (!tb.is_virtual() && !tb.doc->path().empty() &&
          same_path(ws_abs(tb.doc->path()), p)) {
        content = tb.doc->text();
        found_open = true;
        break;
      }
    }
    if (!found_open && !ws_read_file(p, content)) return nullptr;
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos <= content.size()) {
      const size_t eol = content.find('\n', pos);
      std::string line =
          content.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      out.push_back(std::move(line));
      if (eol == std::string::npos) break;
      pos = eol + 1;
    }
    auto [ins, ok] = file_lines.emplace(p, std::move(out));
    return &ins->second;
  };

  std::vector<RefPopup::Item> items;
  items.reserve(locations.size());
  for (const core::LspLocation& loc : locations) {
    RefPopup::Item item;
    item.path = loc.path;
    item.rel_path = ws_rel(loc.path, root_for(loc.path));
    if (item.rel_path.empty()) item.rel_path = loc.path;
    item.line = std::max(0, loc.range.start.line);
    item.col = std::max(0, loc.range.start.character);
    item.lang = core::lang_of(loc.path);
    // 列表不超过 40 条时预先填好预览行与上下文；更大结果集按选中项懒加载，防止远端卡顿
    if (items.size() < 40) {
      if (const std::vector<std::string>* ls = lines_for(loc.path)) {
        if (item.line < static_cast<int>(ls->size()))
          item.preview_line = (*ls)[static_cast<size_t>(item.line)];
        const int ctx_from = std::max(0, item.line - 3);
        const int ctx_to = std::min(static_cast<int>(ls->size()), item.line + 4);
        item.context_start_line = ctx_from;
        for (int r = ctx_from; r < ctx_to; ++r)
          item.context_lines.push_back((*ls)[static_cast<size_t>(r)]);
      }
    }
    items.push_back(std::move(item));
  }
  ref_popup_.open(
      symbol, std::move(items),
      [this](const RefPopup::Item& chosen) {
        core::LspLocation loc;
        loc.path = chosen.path;
        loc.range.start = {chosen.line, chosen.col};
        loc.range.end = {chosen.line, chosen.col};
        goto_location(loc);
      },
      [this](RefPopup::Item& target) {
        std::string content;
        bool found_open = false;
        for (const Tab& tb : tabs_) {
          if (!tb.is_virtual() && !tb.doc->path().empty() &&
              same_path(ws_abs(tb.doc->path()), target.path)) {
            content = tb.doc->text();
            found_open = true;
            break;
          }
        }
        if (!found_open && !ws_read_file(target.path, content)) return;
        std::vector<std::string> ls;
        size_t pos = 0;
        while (pos <= content.size()) {
          const size_t eol = content.find('\n', pos);
          std::string line =
              content.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
          if (!line.empty() && line.back() == '\r') line.pop_back();
          ls.push_back(std::move(line));
          if (eol == std::string::npos) break;
          pos = eol + 1;
        }
        if (target.line < static_cast<int>(ls.size()))
          target.preview_line = ls[static_cast<size_t>(target.line)];
        const int ctx_from = std::max(0, target.line - 3);
        const int ctx_to = std::min(static_cast<int>(ls.size()), target.line + 4);
        target.context_start_line = ctx_from;
        target.context_lines.clear();
        for (int r = ctx_from; r < ctx_to; ++r)
          target.context_lines.push_back(ls[static_cast<size_t>(r)]);
      });
  lsp_dirty_ = true;
}


void Workspace::on_lsp_definition(int id, std::vector<core::LspLocation> locations) {
  if (!def_pending_ || id != def_request_) return;
  def_pending_ = false;
  def_request_ = -1;
  const bool from_click = def_from_click_;
  def_from_click_ = false;
  static const char* kNames[] = {"定义", "声明", "类型定义", "实现"};
  const std::string name = kNames[std::clamp(def_kind_, 0, 3)];
  if (locations.empty()) {
    peek_pending_ = false;
    // Cmd/Ctrl+点击若已在声明处或 definition 无异处可跳，自动查全部引用并弹出调用弹窗
    if (from_click && !def_click_path_.empty()) {
      if (core::LspClient* c = lsp_for(def_click_path_); c && c->running()) {
        refs_popup_mode_ = true;
        refs_symbol_ = def_click_symbol_;
        refs_pending_ = true;
        refs_sent_ms_ = now_ms();
        refs_request_ = c->references(def_click_path_, {def_click_row_, def_click_col_});
        return;
      }
    }
    panel_.append("没有找到" + name + "\n");
    panel_.set_visible(true);
    lsp_dirty_ = true;
    return;
  }
  const core::LspLocation& loc = locations.front();
  if (from_click && !peek_pending_ && locations.size() == 1 && !def_click_path_.empty() &&
      same_path(loc.path, def_click_path_) &&
      def_click_row_ >= loc.range.start.line - 1 &&
      def_click_row_ <= loc.range.end.line + 1) {
    if (core::LspClient* c = lsp_for(def_click_path_); c && c->running()) {
      refs_popup_mode_ = true;
      refs_symbol_ = def_click_symbol_;
      refs_pending_ = true;
      refs_sent_ms_ = now_ms();
      refs_request_ = c->references(def_click_path_, {def_click_row_, def_click_col_});
      return;
    }
  }
  if (peek_pending_) {
    peek_pending_ = false;
    std::string content;
    if (!ws_read_file(loc.path, content)) return;
    std::string text;
    const int target = std::max(0, loc.range.start.line);
    int row = 0;
    size_t pos = 0;
    while (pos < content.size()) {
      const size_t eol = content.find('\n', pos);
      const size_t len = (eol == std::string::npos ? content.size() : eol) - pos;
      if (row >= target - 2 && row <= target + 3) {
        text += content.substr(pos, len);
        text.push_back('\n');
      }
      pos = eol == std::string::npos ? content.size() : eol + 1;
      if (row++ > target + 3) break;
    }
    const std::string head = ws_filename(loc.path) + ":" + std::to_string(target + 1) + "\n";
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
  const bool popup = refs_popup_mode_;
  refs_popup_mode_ = false;
  if (locations.empty()) {
    notify("没有找到调用或引用");
    lsp_dirty_ = true;
    return;
  }
  if (popup) {
    show_references_popup(refs_symbol_, locations);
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
  const std::string path = ws_abs(t->doc->path());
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
  const std::string path = ws_abs(t->doc->path());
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
    std::string rel = ws_rel(call.item.path, root_for(call.item.path));
    if (rel.empty()) rel = call.item.path;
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
  picker_.open((incoming ? "调用者（" : "被调用（") + std::to_string(items.size()) + "）",
               std::move(items));
  lsp_dirty_ = true;
}


void Workspace::show_type_hierarchy() {
  Tab* t = active();
  if (!t || t->doc->path().empty()) {
    notify("请先打开一个源文件");
    return;
  }
  const std::string path = ws_abs(t->doc->path());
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
  const std::string path = ws_abs(t->doc->path());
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
    std::string rel = ws_rel(item.path, root_for(item.path));
    if (rel.empty()) rel = item.path;
    const int line = std::max(0, item.range.start.line) + 1;
    Picker::Item pick;
    pick.label = item.name + " — " + rel + ":" + std::to_string(line);
    pick.detail = item.detail.empty() ? (super ? "父类型" : "子类型") : item.detail;
    const core::LspLocation loc{item.path, item.range};
    pick.run = [this, loc] { goto_location(loc); };
    list.push_back(std::move(pick));
  }
  picker_.open((super ? "父类型（" : "子类型（") + std::to_string(list.size()) + "）",
               std::move(list));
  lsp_dirty_ = true;
}


void Workspace::toggle_problems() {
  const bool on = !problems_view_.visible();
  problems_view_.set_visible(on);
  if (on) {
    for (auto& tm : terms_) tm->set_visible(false);
    if (term_focused()) set_focus(FocusArea::Editor);
    panel_.set_visible(false);
    debug_out_.set_visible(false);
    ports_view_.set_visible(false);
    refresh_problems();
  }
  layout_views();
}


std::vector<Problems::Row> Workspace::problem_rows() {
  std::vector<Problems::Row> rows;
  // 直接读诊断源，不能从打开标签反推，否则关标签会丢项，合并标记还会重复计数。
  for (const auto& [full, diagnostics] : lsp_diagnostics_) {
    const core::Document* doc = nullptr;
    for (const Tab& t : tabs_) {
      if (ws_abs(t.doc->path()) == full) {
        doc = t.doc.get();
        break;
      }
    }
    const std::string name = ws_filename(full);
    for (const core::ResolvedLspDiagnostic& d : core::resolve_lsp_diagnostics(doc, diagnostics)) {
      rows.push_back(Problems::Row{full, name, d.row, static_cast<int>(d.col), d.severity,
                                   d.message, d.character});
    }
  }
  for (const Problem& problem : problems_) {
    const std::string full = ws_abs(problem.path);
    rows.push_back(Problems::Row{full, ws_filename(full),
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
  if (t && ws_abs(t->doc->path()) == row.path) {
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


void Workspace::set_python_completer(core::PythonCompleter* completer) {
  python_completer_ = completer;
  if (!completer) return;
  completer->on_change = [this] { lsp_dirty_ = true; };
  completer->on_completion = [this](int id, std::vector<core::PythonCompletion> items) {
    on_python_completion(id, std::move(items));
  };
  completer->on_log = [](const std::string& message) {
    if (!message.empty()) std::fprintf(stderr, "[py-complete] %s\n", message.c_str());
  };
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
      if (text.empty() || hit_layer_at(last_x_, last_y_) != UiLayer::EditorPane) return;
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
    c->on_rename = [this](int id, core::Json edit) { on_lsp_rename(id, std::move(edit)); };
    c->on_code_action = [this](int id, core::Json actions) {
      on_lsp_code_actions(id, std::move(actions));
    };
    c->on_command_done = [this](int id, core::Json edit) {
      on_lsp_command_done(id, std::move(edit));
    };
    c->on_apply_edit = [this](core::Json edit, std::string* failure) {
      std::string fail;
      const int applied = on_lsp_command_done(0, std::move(edit), &fail);
      if (applied > 0 && fail.empty()) return true;
      std::string reason = fail.empty() ? std::string("没有可应用到当前工作区的编辑") : fail;
      while (!reason.empty() && (reason.back() == '\n' || reason.back() == '\r')) reason.pop_back();
      if (failure) *failure = std::move(reason);
      return false;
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
  if (!t || t->is_virtual() || t->doc->path().empty()) return;
  const std::string path = ws_abs(t->doc->path());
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
  core::LspClient* client = lsp_for(ws_abs(t->doc->path()));
  if (!client) {
    notify("当前文件类型没有对应的语言服务器");
    return;
  }
  close_lsp_document();
  client->stop();
  LspStartState& state = lsp_start_state_[client];
  state.retry_ms = 0;  // 用户明确要求重启时不必等自动退避结束。
  state.notified = false;
  state.started = false;
  state.fallback_notified = false;
  state.command.clear();
  notify("正在重新启动语言服务器");
  lsp_dirty_ = true;
  lsp_tick();
}


bool Workspace::lsp_tick() {
  ipython_completion_tick();
  bool repaint = lsp_dirty_;
  lsp_dirty_ = false;
  debug_hover_tick(repaint);
  expire_lsp_pending();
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
  if (!t) {
    close_lsp_document();
    return repaint;
  }
  if (comp_request_ms_ > 0 && now_ms() >= comp_request_ms_) {
    comp_request_ms_ = 0;
    const char trig = comp_request_trigger_;
    comp_request_trigger_ = 0;
    lsp_sync_now();
    request_completion(false, trig);
    repaint = true;
  }
  std::string path;
  const std::string* lsp_text_ptr = nullptr;
  unsigned version = 0;
  bool diff_active = false;
  if (t->is_diff() && t->diff()) {
    DiffView* dv = t->diff();
    const bool use_new = !dv->source_path(true).empty();
    const bool use_old = !use_new && !dv->source_path(false).empty();
    if (use_new || use_old) {
      path = ws_abs(use_new ? dv->source_path(true) : dv->source_path(false));
      lsp_text_ptr = &dv->raw_text(use_new);
      version = static_cast<unsigned>((dv->open_serial() * 2u + (use_new ? 1u : 0u)) & 0xffffffffu);
      diff_active = true;
    }
  } else if (!t->doc->path().empty()) {
    path = ws_abs(t->doc->path());
    lsp_text_ptr = &t->doc->text();
    version = t->doc->version();
  }
  if (!lsp_text_ptr) {
    close_lsp_document();
    return repaint;
  }
  const std::string& lsp_text = *lsp_text_ptr;
  core::LspClient* c = lsp_for(path);
  if (!c) {
    close_lsp_document();
    return repaint;
  }

  if (!c->running()) {
    close_lsp_document();
    LspStartState& state = lsp_start_state_[c];
    const double now = now_ms();
    if (state.started && now < state.retry_ms) {
      // start 成功但下一 tick 就死了：在退避期内给出明确原因，不能静默。
      if (!state.notified) {
        const bool cpp = c == lsp_cpp_;
        notify("语言服务器启动后立即退出：" + state.command + "；请检查" +
               (cpp ? " clangd 是否可执行（运行 clangd --version 查看错误）"
                    : "项目解释器是否可用（运行 " + state.command + " --version 查看错误）"));
        state.notified = true;
        return true;
      }
      return repaint;
    }
    if (now < state.retry_ms) return repaint;
    const std::string root = root_dir_.empty() ? ws_parent(path) : root_dir_;
    const bool cpp = c == lsp_cpp_;
    const bool has_probe = static_cast<bool>(tool_probe) || static_cast<bool>(tool_checker);
    auto probe_fn = [this](const std::string& probe_cmd, core::ToolProbeMode mode) {
      if (tool_probe) return tool_probe(probe_cmd, mode);
      return tool_checker ? tool_checker(probe_cmd) : true;
    };
    core::PythonLspResolution res;
    if (cpp) {
      static constexpr core::PythonLspChoice kClangdSpec{
          "clangd", "clangd", "clangd", "Linux: apt install clangd；Windows: MSYS2 clang-tools-extra",
          "clangd", "clangd --background-index=false --log=error", "",
          core::ToolProbeMode::VersionFlag, 0};
      if (!has_probe || probe_fn(kClangdSpec.probe_cmd, kClangdSpec.probe_mode)) {
        res.ok = true;
        res.id = kClangdSpec.id;
        res.label = kClangdSpec.short_label;
        res.command = kClangdSpec.launch_cmd;
      } else {
        res.label = kClangdSpec.short_label;
        res.error_toast = std::string("语言服务器不可用：未找到 clangd，请安装 clangd（") +
                          kClangdSpec.install_hint + "）；编辑功能不受影响";
      }
    } else {
      const std::string py = cached_python_launcher(root);
      res = core::resolve_python_lsp(settings_.python_lsp(), settings_.python_lsp_command(), py,
                                     has_probe, probe_fn);
    }
    if (res.used_fallback && !state.fallback_notified) {
      notify(res.fallback_toast);
      state.fallback_notified = true;
    }
    if (!res.ok) {
      state.started = false;
      state.retry_ms = now + 30000;
      if (!cpp) sync_python_lsp_status(res.label, {}, res.status_text);
      if (!state.notified) {
        notify(res.error_toast);
        state.notified = true;
      }
      return true;
    }
    const std::string cmd = res.command;
    if (!cpp) sync_python_lsp_status(res.label, res.command, res.status_text);
    // 语言服务器的 cwd 也走 ASCII 影子：clangd/pylsp 的 CreateProcess 不认超长/中文 cwd，
    // 但文件本身仍用真实路径的 URI，响应里的路径也按真实路径映射。远端 Linux 不走本地影子。
    std::string launch_root = root;
    if (!is_remote() && ascii_alias_factory && !root.empty()) {
      const std::string alias = ascii_alias_factory(root);
      if (!alias.empty()) launch_root = alias;
    }
    state.started = false;
    state.retry_ms = now + 30000;  // 进程立即退出时也不能每个 tick 都重新拉起。
    if (!c->start(cmd, launch_root.empty() ? "." : launch_root, root)) {
      if (!cpp) {
        sync_python_lsp_status(py_lsp_status_.active_label, {}, "启动失败：" + cmd);
      }
      if (!state.notified) {
        const std::string label =
            cpp ? std::string("clangd")
                : (py_lsp_status_.active_label.empty() ? std::string("Python LSP")
                                                       : py_lsp_status_.active_label);
        notify("语言服务器不可用：" + label + "，30 秒后重试；编辑功能不受影响");
        state.notified = true;
      }
      return true;  // 未运行状态与通知要立即显示，不等用户下一次输入。
    }
    state.started = true;
    state.command = cmd;
    state.notified = false;
    lsp_observed_version_ = version;
    lsp_change_ms_ = now;
    return true;
  }

  if (lsp_synced_path_ != path) {
    // 切文件：先关闭旧文档，再全量同步新文档。
    close_lsp_document();
    c->did_open(path, lsp_text);
    lsp_synced_path_ = path;
    lsp_synced_version_ = version;
    lsp_observed_version_ = version;
    lsp_change_ms_ = now_ms();
    return repaint;
  }

  // 参数提示：刚敲完 ( 或 , 就问一次光标所在的签名
  if (sig_request_ms_ > 0 && now_ms() >= sig_request_ms_) {
    sig_request_ms_ = 0;
    request_signature();
  }

  // 悬停提示：鼠标在顶层编辑区真实代码字符上方静置 600ms 时才请求服务器
  if (!diff_active && !(debug_active_ && debug_paused_) && hover_text_.empty() &&
      hover_pending_ < 0 && hover_move_ms_ > 0 &&
      now_ms() - hover_move_ms_ > 600 && now_ms() - lsp_change_ms_ > 1500 &&
      hit_layer_at(last_x_, last_y_) == UiLayer::EditorPane &&
      last_x_ >= editor_x_ && last_y_ >= editor_top_ &&
      last_y_ < work_bottom() - bottom_h_) {
    size_t off = 0;
    if (t->view->text_offset_at_point(local_x(last_x_), last_y_ - editor_top_, off)) {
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
    c->did_change(path, lsp_text);
    lsp_synced_version_ = version;
  }
  return repaint;
}


void Workspace::lsp_on_diagnostics(const std::string& path, std::vector<core::LspDiagnostic> diags) {
  const std::string key = ws_abs(path);
  auto it = lsp_diagnostics_.find(key);
  if (it != lsp_diagnostics_.end() && it->second.size() == diags.size()) {
    bool same = true;
    for (size_t i = 0; i < diags.size(); ++i) {
      const auto& a = it->second[i];
      const auto& b = diags[i];
      if (a.severity != b.severity || a.range.start.line != b.range.start.line ||
          a.range.start.character != b.range.start.character ||
          a.range.end.line != b.range.end.line ||
          a.range.end.character != b.range.end.character || a.message != b.message) {
        same = false;
        break;
      }
    }
    if (same) return;
  }
  lsp_dirty_ = true;
  // clangd 也会推送未打开头文件的诊断；先原样保存，不能依赖对应标签存在。
  lsp_diagnostics_[key] = std::move(diags);
  apply_problem_marks();
  if (problems_view_.visible()) refresh_problems();
}

}  // namespace ui
