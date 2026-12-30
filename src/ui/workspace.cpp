#include "ui/workspace_internal.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>

#include "core/build.h"
#include "core/file.h"
#include "core/header_switch.h"
#include "core/languages/builtin.h"
#include "core/languages/language.h"
#include "core/time.h"

namespace ui {
using namespace ws_detail;

namespace {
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

}  // namespace


void Workspace::editor_key(const KeyEvent& ev) {
  Tab* t = active();
  if (!t) {
    if (!ev.text.empty()) new_blank();
    return;
  }
  if (t->is_virtual()) return;
  EditorView& v = *t->view;
  // IPython 执行默认快捷键：Python 文件里 Shift+Enter 发送当前行/选区到 IPython（同 Spyder/Jupyter）。
  if (ev.key == Key::Enter && ev.shift && !ev.ctrl && !ev.alt && !ev.super &&
      v.lang() == core::Lang::Python) {
    send_to_repl();
    return;
  }
  if (ev.alt && (ev.code == 'z' || ev.code == 'Z')) {
    toggle_word_wrap();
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
      } else if (!v.try_expand_snippet(ws_ext(t->doc->path()))) {
        v.tab();
      }
      return;
    default: return;
  }
}


void Workspace::copy_selection(bool cut) {
  if (!cut && output_focused_ && panel_.has_selection()) {
    const std::string sel = panel_.selected_text();
    if (!sel.empty() && clipboard_) {
      clipboard_->set(sel);
      notify("已复制输出选区");
    }
    return;
  }
  Tab* t = active();
  if (!t) return;
  if (!cut) {
    if (DiffView* dv = t->diff(); dv && dv->has_selection()) {
      const std::string sel = dv->selection_text();
      if (!sel.empty() && clipboard_) {
        clipboard_->set(sel);
        notify("已复制对比选区");
      }
      return;
    }
  }
  if (t->is_virtual()) return;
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
  if (!t || t->is_virtual() || !clipboard_) return;
  // 剪贴板里是图片：先落盘成 assets/paste-时间戳.png，再往正文里插链接
  const std::string png = clipboard_->get_image();
  if (!png.empty()) {
    core::Vfs& v = vfs_ref();
    const std::string base = root_dir_.empty() ? ws_abs(".") : root_dir_;
    const std::string assets_dir = v.join_path(base, "assets");
    v.mkdir_p(assets_dir);
    std::time_t now = std::time(nullptr);
    std::tm tm{};
    core::localtime_of(now, tm);
    char stamp[32] = {};
    std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
    const std::string name = std::string("paste-") + stamp + ".png";
    const std::string full = v.join_path(assets_dir, name);
    if (!v.write_file_atomic(full, png)) return;
    const std::string rel = "assets/" + name;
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


void Workspace::right_click(double x, double y) {
  struct ScopeCursorSync {
    Workspace& ws;
    ~ScopeCursorSync() { ws.sync_cursor(); }
  } cursor_sync{*this};
  full_repaint_ = true;
  // 右键打开新菜单前收掉之前左键留下的文件树拖拽候选，避免点击菜单后误触发拖拽移动。
  tree_drag_ = false;
  tree_drag_path_.clear();
  dragging_ = false;
  block_drag_ = false;
  // 模态浮层未关闭时，右键不能落到它下面的编辑器、文件树或终端。
  // 右键隔离按当前可见区为准：切走设置标签页时不再拦截正常文件编辑的快捷键/右键。
  if (dialog_.active() || prompt_.active() || picker_.active() || ref_popup_.active() ||
      diff_peek_.active() ||
      (any_settings_visible() && inside(settings_.area(), x, y)) || menu_.open() || md_.visible())
    return;
  // 左侧「运行和调试」断点列表右键：删除单个断点 / 批量删除断点。
  if (!zen_ && sidebar_open_) {
    const double side_min =
        sidebar_right_ ? content_right_ : (activity_hidden_ ? 0.0 : kActivityW);
    const double side_max =
        sidebar_right_ ? (activity_hidden_ ? static_cast<double>(w_) : activity_left()) : editor_x_;
    if (y >= menu_h() && y < work_bottom() && x >= side_min && x < side_max &&
        debug_panel_.visible()) {
      const int bp_index = debug_panel_.breakpoint_at(x, y);
      std::vector<ContextMenu::Item> items;
      if (bp_index >= 0 && bp_index < static_cast<int>(bp_rows_.size())) {
        const BreakpointRow row = bp_rows_[static_cast<size_t>(bp_index)];
        items.push_back({"删除断点", [this, row] { delete_breakpoint(row.path, row.line); }});
      }
      if (!breakpoints_.empty())
        items.push_back({"删除所有断点", [this] { delete_all_breakpoints(); }});
      if (!items.empty()) {
        ctx_.open(x, y, std::move(items));
        return;
      }
    }
  }
  // 右侧 IPython 面板右键：复制/粘贴/清屏/重启/关闭。
  if (!zen_ && ipython_panel_open_ && !ipython_dock_rect_.empty() &&
      inside(ipython_dock_rect_, x, y)) {
    const bool in_console =
        !ipython_console_rect_.empty() && inside(ipython_console_rect_, x, y);
    if (in_console) set_focus(FocusArea::Ipython);
    std::vector<ContextMenu::Item> items;
    if (in_console && ipython_term_) {
      if (ipython_term_->has_selection()) {
        items.push_back({"复制", [this] {
                           if (!ipython_term_) return;
                           const std::string sel = ipython_term_->selection_text();
                           if (!sel.empty() && clipboard_) clipboard_->set(sel);
                         }});
      }
      items.push_back({"粘贴", [this] {
                         if (ipython_term_ && clipboard_)
                           ipython_term_->send_paste(clipboard_->get());
                       }});
      items.push_back({"清空控制台", [this] { clear_ipython(); }});
      items.push_back({"", {}, true});
    }
    items.push_back({"重启 IPython（清空变量）", [this] { restart_ipython(); }});
    items.push_back({"", {}, true});
    items.push_back({"关闭面板", [this] { close_ipython_panel(); }});
    ctx_.open(x, y, std::move(items));
    return;
  }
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
  // 输出面板右键：复制选区 / 清空输出；拖选后 Ctrl+C 也能复制。
  const Rect pbody_rc = panel_body();
  if (panel_.visible() && !pbody_rc.empty() && inside(pbody_rc, x, y) && !term().visible() &&
      !problems_view_.visible() && !debug_out_.visible() && !ports_view_.visible()) {
    set_focus(FocusArea::Editor);
    output_focused_ = true;
    std::vector<ContextMenu::Item> items;
    if (panel_.has_selection()) {
      items.push_back({"复制", [this] {
                         const std::string sel = panel_.selected_text();
                         if (!sel.empty() && clipboard_) {
                           clipboard_->set(sel);
                           notify("已复制输出选区");
                         }
                       }});
      items.push_back({"", nullptr, true});
    }
    items.push_back({"清空输出", [this] { panel_.clear(); }});
    ctx_.open(x, y, std::move(items));
    return;
  }
  // 终端右键：粘贴 / 清屏 / 新建 / 拆分 / 关闭
  if (term().visible() && !pbody_rc.empty() && x >= pbody_rc.x && y >= pbody_rc.y &&
      y < pbody_rc.bottom()) {
    if (term_split_on()) term_focus_right_ = x >= term().area().right();
    set_focus(FocusArea::Terminal);
    const int clicked_idx = term_focus_index();
    std::vector<ContextMenu::Item> items;
    if (input_term().has_selection()) {
      items.push_back({"复制", [this] {
                         const std::string sel = input_term().selection_text();
                         if (!sel.empty() && clipboard_) clipboard_->set(sel);
                       }});
    }
    items.push_back({"粘贴", [this] {
                       if (clipboard_) input_term().send_paste(clipboard_->get());
                     }});
    items.push_back({"清屏", [this, clicked_idx] {
                       if (clicked_idx >= 0 && clicked_idx < term_tab_count())
                         terms_[static_cast<size_t>(clicked_idx)]->clear();
                     }});
    items.push_back({"", nullptr, true});
    items.push_back({"新建终端", [this] { term_new_tab(); }});
    items.push_back({term_split_on() ? "取消分屏" : "拆分终端", [this] { toggle_term_split(); }});
    items.push_back({"关闭当前终端", [this, clicked_idx] { term_close_tab(clicked_idx); }});
    items.push_back({"", nullptr, true});
    items.push_back({"隐藏底部面板", [this] { hide_bottom(); }});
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
                       }, false, "Ctrl+K W"});
      items.push_back({"", nullptr, true});
      items.push_back({"拆分编辑器", [this, idx] {
                         active_ = idx;
                         toggle_split();
                       }});
      items.push_back({"在侧边打开", [this, idx] { open_to_side(idx); }});
      if (!tabs_[i].is_virtual() && !tabs_[i].doc->path().empty()) {
        items.push_back({"", nullptr, true});
        items.push_back({"在文件树中定位", [this, idx] {
                           if (idx < static_cast<int>(tabs_.size())) {
                             sidebar_open_ = true;
                             side_tab_ = SideTab::Explorer;
                             set_focus(FocusArea::Sidebar);
                             layout_views();
                             const std::string& p = tabs_[static_cast<size_t>(idx)].doc->path();
                             sidebar_.reveal(ws_abs(p));
                           }
                         }});
        items.push_back({"在文件管理器中显示", [this, idx] {
                           if (idx >= static_cast<int>(tabs_.size())) return;
                           const std::string path =
                               ws_abs(tabs_[static_cast<size_t>(idx)].doc->path());
                           if (open_externally)
                             open_externally(core::from_path(to_path(path).parent_path()));
                         }});
        items.push_back({"复制路径", [this, idx] {
                           if (idx >= static_cast<int>(tabs_.size()) || !clipboard_) return;
                           const std::string& p = tabs_[static_cast<size_t>(idx)].doc->path();
                           clipboard_->set(ws_abs(p));
                         }});
      }
      ctx_.open(x, y, std::move(items));
      return;
    }
  }
  // 编辑区里右键：给编辑器自己的上下文菜单，先把光标落到点的位置
  if (!sidebar_open_ || (x >= editor_x_ && x < content_right_)) {
    if (Tab* t = pane_tab_at(x, y); t && y >= editor_top_ && y < work_bottom() - bottom_h_) {
      focus_right_ = split_on() && (split_h_ ? y >= split_y_ : x >= split_x_);
      if (t->content && t->content->right_click(x, y)) return;
      if (t->is_virtual()) return;
      // 已有选区时右键保留选区（右键菜单的复制/在 IPython 中运行选中代码都依赖它）；
      // 没有选区才把光标落到点击位置。
      const bool had_selection = t->view->has_selection();
      if (!had_selection) t->view->click(x - editor_x_, local_y(y), false);
      lsp_dirty_ = true;
      std::vector<ContextMenu::Item> items;
      const std::string ext = lower_ext(t->doc->path());
      if (ext == ".py" || ext == ".ipy") {
        const bool selection_run = had_selection && !t->view->selection_text().empty();
        items.push_back({selection_run ? "在 IPython 中运行选中代码" : "在 IPython 中运行当前文件",
                         [this, selection_run] {
                           if (selection_run)
                             send_to_repl();
                           else
                             run_file_in_ipython();
                         }});
        items.push_back({"", {}, true});
      }
      items.push_back({"剪切", [this] { copy_selection(true); }, false, "Ctrl+X"});
      items.push_back({"复制", [this] { copy_selection(false); }, false, "Ctrl+C"});
      items.push_back({"粘贴", [this] { paste_clipboard(); }, false, "Ctrl+V"});
      items.push_back({"", {}, true});
      items.push_back({"转到定义", [this] { goto_definition(); }, false, "F12"});
      items.push_back({"转到声明", [this] { goto_declaration(); }});
      items.push_back({"转到类型定义", [this] { goto_type_definition(); }});
      items.push_back({"转到实现", [this] { goto_implementation(); }});
      items.push_back({"查找引用", [this] { find_references(); }, false, "Shift+F12"});
      items.push_back({"调用层级", [this] { show_call_hierarchy(); }});
      items.push_back({"类型层级", [this] { show_type_hierarchy(); }});
      items.push_back({"重命名符号", [this] { rename_symbol(); }, false, "F2"});
      items.push_back({"显示悬停信息", [this] { show_hover_at_cursor(); }});
      items.push_back({"", {}, true});
      items.push_back({"切换行注释", [this] { toggle_comment(); }, false, "Ctrl+/"});
      items.push_back({"格式化文档", [this] { format_document(); }});
      items.push_back({"格式化选区", [this] { format_selection(); }});
      items.push_back({"", {}, true});
      items.push_back({"切换断点", [this] { toggle_breakpoint(); }, false, "F9"});
      items.push_back({"条件断点", [this] { set_condition_breakpoint(); }});
      items.push_back({"添加日志点", [this] { set_logpoint(); }});
      items.push_back({"", {}, true});
      items.push_back({"命令面板", [this] { show_commands(); }, false, "Ctrl+Shift+P"});
      ctx_.open(x, y, std::move(items));
      return;
    }
  }
  const UiLayer layer = hit_layer_at(x, y);
  if (layer == UiLayer::ActivityBar || layer == UiLayer::StatusBar ||
      layer == UiLayer::Breadcrumbs || layer == UiLayer::Welcome ||
      layer == UiLayer::FindBar || layer == UiLayer::Completion ||
      layer == UiLayer::MarkdownPreview || layer == UiLayer::MenuBar ||
      layer == UiLayer::ContextMenu) {
    return;
  }
  if (layer == UiLayer::Sidebar) {
    switch (side_tab_) {
      case SideTab::Scm:
        scm_.right_click(x, y);
        return;
      case SideTab::Remote: {
        bool is_conn = false;
        const std::string host = remote_panel_.host_at(x, y, &is_conn);
        std::vector<ContextMenu::Item> ritems;
        if (!host.empty()) {
          if (is_conn) {
            ritems.push_back({"打开远端目录…", [this, host] {
                                if (remote_panel_.actions().on_browse_folder)
                                  remote_panel_.actions().on_browse_folder(host);
                              }});
            ritems.push_back({"断开 SSH", [this] {
                                if (remote_panel_.actions().on_disconnect)
                                  remote_panel_.actions().on_disconnect();
                              }});
          } else {
            ritems.push_back({"连接到 " + host, [this, host] {
                                if (remote_panel_.actions().on_connect_host)
                                  remote_panel_.actions().on_connect_host(host, "");
                              }});
          }
          ritems.push_back({"", nullptr, true});
        } else {
          ritems.push_back({"+ 连接新 SSH 主机…", [this] {
                              if (remote_panel_.actions().on_add_host)
                                remote_panel_.actions().on_add_host();
                            }});
        }
        ritems.push_back({"刷新主机列表", [this] {
                            if (remote_panel_.actions().on_refresh)
                              remote_panel_.actions().on_refresh();
                          }});
        ctx_.open(x, y, std::move(ritems));
        return;
      }
      case SideTab::Explorer:
        break;
      default:
        return;
    }
  }
  if (!sidebar_.visible()) return;
  std::string path;
  bool is_dir = false;
  if (!sidebar_.hit(x, y, path, is_dir)) {
    // 点在资源管理器空白处：只给新建与刷新，不摆重命名/删除这种对根目录无意义的项
    const std::string root = root_dir_.empty() ? "." : root_dir_;
    ctx_.open(x, y, {{"新建文件", [this, root] { prompt_new(root, false); }},
                     {"新建文件夹", [this, root] { prompt_new(root, true); }},
                     {"图片浏览", [this] { open_image_browser(root_dir_); }},
                     {"刷新", [this] {
                        refresh_remote_sidebar_async();
                        scm_refresh();
                      }}});
    return;
  }
  const std::string dir = is_dir ? path : ws_parent(path);
  sidebar_.mouse_move(x, y);
  std::vector<ContextMenu::Item> items;
  if (!is_dir && ws_filename(path) == "CMakeLists.txt") {
    items.push_back({"构建该项目", [this, path] { build_cmake_project(path, false); }});
    items.push_back({"清理并重新构建", [this, path] { build_cmake_project(path, true); }});
    items.push_back({"设为当前 C++ 构建目标", [this, path] { select_cmake_target(path); }});
    items.push_back({"新增 C++ 配置…", [this, path] { add_cpp_launch_config(path); }});
    items.push_back({"", {}, true});
  }
  items.push_back({"新建文件", [this, dir] { prompt_new(dir, false); }});
  items.push_back({"新建文件夹", [this, dir] { prompt_new(dir, true); }});
  items.push_back({"图片浏览", [this, dir] { open_image_browser(dir); }});
  items.push_back({"", {}, true});
  if (!is_dir) {
    items.push_back({"打开文件", [this, path] { open_or_focus_ui(path, false); }, false, "Enter"});
    items.push_back({"选择以比较", [this, path] { compare_path_ = path; }});
    if (!compare_path_.empty() && compare_path_ != path) {
      const std::string other = compare_path_;
      items.push_back({"与 " + ws_filename(other) + " 比较",
                       [this, other, path] { compare_files(other, path); }});
    }
    items.push_back({"", {}, true});
  }
  items.push_back({"复制路径", [this, path] {
                     if (clipboard_) clipboard_->set(path);
                   }});
  items.push_back({"复制相对路径", [this, path] {
                     const std::string rel = ws_rel(path, root_dir_.empty() ? "." : root_dir_);
                     if (clipboard_) clipboard_->set(rel.empty() ? path : rel);
                   }});
  items.push_back({"", {}, true});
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
  items.push_back({"", {}, true});
  items.push_back({"重命名", [this, path] { prompt_rename(path); }, false, "F2"});
  // Ctrl 多选后右键其中一个：删除要作用于整个选区，不能只删右键命中的那一个。
  const std::vector<std::string> sel = sidebar_.selection();
  if (sel.size() > 1 && sidebar_.is_selected(path)) {
    if (sel.size() == 2 && !ws_stat(sel[0]).is_dir && !ws_stat(sel[1]).is_dir) {
      const std::string left = sel[0];
      const std::string right = sel[1];
      items.push_back({"比较所选两个文件", [this, left, right] {
                         compare_files(left, right);
                       }});
    }
    items.push_back({"删除 " + std::to_string(sel.size()) + " 个项目",
                     [this, sel, x, y] { confirm_delete_many(sel, x, y); }, false, "Delete"});
  } else {
    items.push_back({"删除", [this, path, x, y] { confirm_delete(path, x, y); }, false, "Delete"});
  }
  ctx_.open(x, y, std::move(items));
}


void Workspace::toggle_block_comment() {
  Tab* t = active();
  if (!t || t->is_virtual()) return;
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
  if (!t || t->is_virtual()) return;
  if (const char* prefix = line_comment_prefix(t->doc->path())) {
    t->view->toggle_comment(prefix);
  } else {
    panel_.set_visible(true);
    panel_.append("当前语言不支持行注释\n");
    layout_views();
  }
}


void Workspace::key(const KeyEvent& raw_ev) {
  struct ScopeCursorSync {
    Workspace& ws;
    ~ScopeCursorSync() { ws.sync_cursor(); }
  } cursor_sync{*this};
  key_eaten_ = false;
  KeyEvent ev = raw_ev;
  if (ev.super && (!term_focused() || !term().visible() || picker_.active() || find_.active() ||
                   prompt_.active() || ctx_.active() || dialog_.active() || menu_.open())) {
    ev.ctrl = true;
  }
  const bool pending_chord = std::exchange(chord_k_, false);
  const bool overlay_input = prompt_.active() || ctx_.active() || picker_.active() ||
                             ref_popup_.active() || find_.active() || dialog_.active() ||
                             menu_.open();
  const bool plain_editor_key =
      !ev.ctrl && !ev.alt && !ev.super && !pending_chord && keymap_chord_.empty() &&
      focus_area_ == FocusArea::Editor && !term_focused() && !overlay_input && !comp_.active &&
      ev.key != Key::Escape && ev.key != Key::F2 && ev.key != Key::F12 && active() &&
      !active()->is_virtual();
  if (plain_editor_key) {
    mark_region((split_on() && focus_right_ ? kRegSplit : kRegEditor) | kRegStatus);
  } else {
    full_repaint_ = true;
  }
  // Ctrl+K 是组合前缀：在这里一次性取走，任何早退分支都不会把它留到下一次按键。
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
  // 侧栏搜索/问题筛选/SCM 提交框统一经 active_focus_ 路由，拦截编辑键防止泄漏到正文。
  if (!overlay_input && active_focus_ && active_focus_->focus_visible() &&
      (focus_area_ == FocusArea::SearchView || focus_area_ == FocusArea::ProblemsFilter ||
       focus_area_ == FocusArea::ScmCommit || focus_area_ == FocusArea::ProblemsList ||
       focus_area_ == FocusArea::DebugConsole || focus_area_ == FocusArea::DataSearch)) {
    if (active_focus_->handle_key(ev)) return;
  }
  last_edit_ = std::chrono::steady_clock::now();
  if (prompt_.active()) {
    prompt_.key(ev);
    return;
  }
  if (ctx_.active()) {
    ctx_.key(ev);
    return;
  }
  if (!term_focused() && ev.alt && !ev.ctrl && !ev.shift && (ev.code == 'z' || ev.code == 'Z') &&
      !prompt_.active() && !picker_.active() && !dialog_.active() && !menu_.open()) {
    toggle_word_wrap();
    return;
  }
  if (!term_focused() && ev.alt && !ev.ctrl && !ev.shift && (ev.code == 'b' || ev.code == 'B') &&
      !prompt_.active() && !picker_.active() && !dialog_.active() && !menu_.open()) {
    toggle_git_blame();
    return;
  }
  // Alt+F/E/S/G/V/R/T/C/H 展开对应菜单；Alt+B 保留给 Git Blame，生成菜单点击打开。
  if (!zen_ && !native_menu_ && ev.alt && !ev.ctrl && !ev.shift && ev.code != 0 &&
      !find_.active() && !settings_tab_active() && !dialog_.active() && !picker_.active()) {
    int menu_index = -1;
    switch (ev.code) {
      case 'f': menu_index = 0; break;
      case 'e': menu_index = 1; break;
      case 's': menu_index = 2; break;
      case 'g': menu_index = 3; break;
      case 'v': menu_index = 4; break;
      case 'r': menu_index = 6; break;
      case 'd': menu_index = 6; break;
      case 't': menu_index = 7; break;
      case 'c': menu_index = 8; break;
      case 'h': menu_index = 9; break;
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
  if (ev.key == Key::F6 && !picker_.active() && !find_.active()) {
    focus_cycle(ev.shift ? -1 : 1);
    return;
  }
  // 命令面板/查找/弹窗开着时按键归浮层；设置页只占编辑区标签页，终端获焦时仍照常收键
  if (ev.ctrl && ev.shift && ev.code == '5' && !picker_.active()) {
    toggle_term_split();  // Ctrl+Shift+5：终端左右分屏
    return;
  }
  // 焦点在终端或右侧 IPython 控制台时统一走同一套终端按键与 Cmd/Ctrl 路由，避免两边语义分叉。
  const bool term_modal = picker_.active() || find_.active() || prompt_.active() ||
                          ctx_.active() || dialog_.active() || menu_.open();
  if (!term_modal && term_focused() && term().visible()) {
    if (handle_terminal_key(input_term(), ev, false)) return;
  }
  if (!term_modal && ipython_focused() && ipython_panel_open_ && ipython_term_) {
    if (ipython_completion_key(ev)) {
      key_eaten_ = true;
      return;
    }
    if (handle_terminal_key(*ipython_term_, ev, true)) return;
  }
  if (ev.ctrl && ev.shift && !ev.alt && ev.code == '\\' && !picker_.active() &&
      !settings_tab_active()) {
    if (Tab* t = active(); t && !t->is_virtual()) t->view->jump_to_matching_bracket();
    return;
  }
  if (ev.ctrl && ev.shift && !ev.alt && (ev.code == 'h' || ev.code == 'H') && !picker_.active() &&
      !settings_tab_active() && !dialog_.active()) {
    show_replace_in_files();
    return;
  }
  if (ev.ctrl && !ev.shift && !ev.alt && (ev.code == 't' || ev.code == 'T') &&
      !picker_.active() && !find_.active() && !settings_tab_active() && !dialog_.active()) {
    show_workspace_symbols();
    return;
  }
  // Shift+Alt+I：选区每行末尾各加一个光标（VS Code 默认）
  if (ev.alt && ev.shift && !ev.ctrl && (ev.code == 'i' || ev.code == 'I') && !picker_.active() &&
      !find_.active() && !settings_tab_active() && !dialog_.active() && !term_focused()) {
    if (Tab* t = active(); t && !t->is_virtual()) t->view->add_cursor_to_line_ends();
    return;
  }
  if (ev.ctrl && ev.alt && ev.key == Key::Enter && !find_.active()) {
    send_to_repl();
    return;
  }
  if (repl_on_ && repl_focused() && panel_.visible() && !ev.ctrl) {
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
      if (Tab* t = active(); t && !t->is_virtual()) t->view->fold_all();
      return;
    }
    if (chord && ev.ctrl && ev.code >= '1' && ev.code <= '9') {
      if (Tab* t = active(); t && !t->is_virtual()) t->view->fold_to_level(ev.code - '0');
      return;
    }
    if (chord && ev.ctrl && ev.code == 'c') {
      if (Tab* t = active(); t && !t->is_virtual()) {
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
      if (Tab* t = active(); t && !t->is_virtual()) {
        if (const char* prefix = line_comment_prefix(t->doc->path())) t->view->comment_lines(prefix, -1);
      }
      return;
    }
    if (chord && ev.ctrl && ev.code == 'j') {
      if (Tab* t = active(); t && !t->is_virtual()) t->view->unfold_all();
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
      if (Tab* t = active(); t && !t->is_virtual()) t->view->trim_trailing_whitespace();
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
      if (Tab* t = active()) sidebar_.reveal(ws_abs(t->doc->path()));
      layout_views();
      key_eaten_ = true;
      return;
    }
    if (chord && !ev.ctrl && (ev.code == 'p' || ev.code == 'P')) {
      // 复制出去多半是要贴到别处，给绝对路径才用得着
      if (Tab* t = active(); t && clipboard_) clipboard_->set(ws_abs(t->doc->path()));
      key_eaten_ = true;
      return;
    }
  }
  if (sidebar_focused() && ev.ctrl && !ev.alt) {
    if (ev.code == 'c' || ev.code == 'C') {
      tree_copy(false);
      return;
    }
    if (!ev.shift && (ev.code == 'x' || ev.code == 'X')) {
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
  if (sidebar_focused() && !ev.ctrl && !ev.alt) {
    if (ev.key == Key::Escape) {
      if (!sidebar_.filter().empty()) {
        sidebar_.set_filter({});  // 先清过滤，再退焦点
        return;
      }
      set_focus(FocusArea::Editor);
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
      pump_remote_ui_requests();
      if (!opened.empty()) {
        open_or_focus_ui(opened);
        set_focus(FocusArea::Editor);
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
  if (ref_popup_.active()) {
    ref_popup_.key(ev);
    return;
  }
  if (diff_peek_.active() && diff_peek_.key(ev)) {
    return;
  }
  if (picker_.active()) {
    picker_.key(ev);
    return;
  }
  if (settings_tab_active() && !term_focused() && !sidebar_focused() && !ev.ctrl && !ev.alt) {
    settings_.key(ev);
    apply_settings();
    if (!settings_.active()) close_settings_tab();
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
        open_settings_tab();
        return;
      case 'n': new_blank(); return;
      case 'i':
        if (ev.shift)
          if (Tab* t = active(); t && !t->is_virtual()) format_document();
        return;
      case 'm':
        if (ev.shift) toggle_problems();
        return;
      case '.':
        if (Tab* t = active(); t && !t->is_virtual()) show_code_actions();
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
        else
          toggle_sidebar();
        return;
      case 'd':
        if (ev.shift) {
          toggle_debug_panel();
          return;
        }
        if (Tab* t = active(); t && !t->is_virtual()) t->view->select_next_occurrence();
        return;
      case '[':
        if (Tab* t = active(); t && !t->is_virtual()) {
          if (ev.shift)
            t->view->fold_current(false);
          else
            t->view->indent_lines(-1);
        }
        return;
      case ']':
        if (Tab* t = active(); t && !t->is_virtual()) {
          if (ev.shift)
            t->view->fold_current(true);
          else
            t->view->indent_lines(1);
        }
        return;
      case '\\':
        if (ev.shift) {
          if (Tab* t = active(); t && !t->is_virtual()) t->view->goto_matching_bracket();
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
        if (Tab* t = active(); t && !t->is_virtual()) {
          if (ev.shift)
            request_signature();  // Ctrl+Shift+Space：手动要一次参数提示
          else
            request_completion(true);
        }
        return;
      case 'c':
        if (term_focused() && term().visible() && input_term().has_selection()) {
          const std::string sel = input_term().selection_text();
          if (!sel.empty() && clipboard_) clipboard_->set(sel);
          notify("已复制终端选区");
          return;
        }
        copy_selection(false);
        return;
      case 'x':
        if (ev.shift) {
          toggle_ipython_panel();
          if (sidebar_focused()) set_focus(FocusArea::Editor);
          return;
        }
        copy_selection(true);
        return;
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
          if (Tab* t = active(); t && !t->is_virtual()) t->view->delete_lines();
        }
        return;
      case 'l':
        if (Tab* t = active(); t && !t->is_virtual()) {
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
          set_focus(FocusArea::Sidebar);
          if (Tab* t = active()) sidebar_.reveal(ws_abs(t->doc->path()));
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
        if (Tab* t = active(); t && !t->is_virtual()) {
          if (ev.shift)
            t->view->redo();
          else
            t->view->undo();
        }
        return;
      case 'y':
        if (Tab* t = active(); t && !t->is_virtual()) t->view->redo();
        return;
      case 'a':
        if (Tab* t = active(); t && !t->is_virtual()) t->view->select_all();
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
    if (Tab* t = active(); t && t->git_log() && t->git_log()->compare_mode()) {
      t->git_log()->clear_compare();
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
    if (Tab* t = active(); t && t->is_diff()) {
      close_tabs({split_on() && focus_right_ ? split_tab_ : active_});
      return;
    }
    if (Tab* t = active(); t && !t->is_virtual()) t->view->clear_multi();
    return;
  }
  if (md_.visible()) {
    bool scrolled = false;
    if (ev.key == Key::Down || ev.key == Key::PageDown) {
      if (ev.key == Key::Down) md_.scroll(static_cast<int>(lh_));
      else md_.page(1);
      scrolled = true;
    } else if (ev.key == Key::Up || ev.key == Key::PageUp) {
      if (ev.key == Key::Up) md_.scroll(-static_cast<int>(lh_));
      else md_.page(-1);
      scrolled = true;
    } else if (ev.key == Key::Home) {
      md_.scroll(-1000000);
      scrolled = true;
    } else if (ev.key == Key::End) {
      md_.scroll(1000000);
      scrolled = true;
    } else if (ev.key == Key::Unknown && ev.text == " " && !ev.ctrl && !ev.alt) {
      md_.page(ev.shift ? -1 : 1);
      scrolled = true;
    }
    if (scrolled) {
      full_repaint_ = true;
      return;
    }
  }
  if (menu_.open()) {
    menu_.key(ev);
    return;
  }
  if (Tab* t = active(); t && t->content) {
    TabContent* tc = t->content.get();
    if (tc->kind() != TabKind::Editor && tc->key(ev)) {
      if (tc->wants_close()) {
        for (size_t i = 0; i < tabs_.size(); ++i) {
          if (tabs_[i].content.get() == tc) {
            close_tabs({static_cast<int>(i)});
            break;
          }
        }
      }
      return;
    }
    // 虚拟标签（设置/差异/GitLog/变量预览）未消费的键不能落到隐藏的编辑器文档上。
    if (t->is_virtual()) return;
  }
  if (completion_key(ev)) return;
  // 端口面板点击后同样拦截会改正文的按键（Enter/Backspace/Delete/Tab/字符），
  // 侧栏/全局快捷键（Ctrl/Alt/F 键）仍照常工作。
  if (ports_focused_ && !ev.ctrl && !ev.alt && !ev.super &&
      (ev.key == Key::Enter || ev.key == Key::Backspace || ev.key == Key::Delete ||
       ev.key == Key::Tab || !ev.text.empty()))
    return;
  editor_key(ev);
}


void Workspace::text(std::string_view s) {
  chord_k_ = false;  // 开始输入字符就不再等待 Ctrl+K 的第二个键
  // 浮层优先：面板焦点不能把命令面板、查找框或文件对话框的输入吃掉。
  if (picker_.active()) {
    full_repaint_ = true;
    picker_.text(s);
    return;
  }
  if (prompt_.active()) {
    full_repaint_ = true;
    prompt_.text(s);
    return;
  }
  if (find_.active()) {
    full_repaint_ = true;
    find_action(find_.text(s));
    return;
  }
  if (dialog_.active()) {
    full_repaint_ = true;
    KeyEvent ev;
    ev.text = std::string(s);
    dialog_.key(ev);
    consume_dialog_result();
    return;
  }
  if (ctx_.active() || menu_.open()) return;
  // 点击端口面板后键盘输入不应漏进后台编辑器；点其他地方时 set_focus 会清掉该状态。
  if (ports_focused_) return;
  if (focus_area_ == FocusArea::Editor && !term_focused() && active() && !active()->is_virtual()) {
    mark_region((split_on() && focus_right_ ? kRegSplit : kRegEditor) | kRegStatus);
  } else if (focus_area_ == FocusArea::ScmCommit || focus_area_ == FocusArea::SearchView) {
    mark_region(kRegSidebar);
  } else {
    full_repaint_ = true;
  }
  // 当前焦点组件优先接管文本输入（SearchView / ScmCommit / ProblemsFilter / Terminal / Sidebar / Repl / GitLogFilter）。
  if (active_focus_ && active_focus_->focus_visible() && active_focus_->handle_text(s)) return;
  if (Tab* t = active(); t && t->content && t->content->text(s)) return;
  if (Tab* t = active(); t && t->is_virtual()) return;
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
      if (t->view->lang() == core::Lang::CMake || ch == '.' || ch == ':') {
        comp_request_ms_ = 0;
        comp_request_trigger_ = 0;
        lsp_sync_now();
        request_completion(false, (ch == '.' || ch == ':') ? ch : 0);
      } else {
        // 普通标识符连续打字时短防抖合并：避免 SSH + ty 每敲一字发 didChange 与 250KB 补全风暴。
        comp_request_trigger_ = 0;
        comp_request_ms_ = now_ms() + (is_remote() ? 140.0 : 45.0);
      }
    }
  }
}


// 鼠标落在哪条可拖动分界线上：侧栏竖边（1）或底部面板横边（2）。
int Workspace::drag_edge_at(double x, double y) const {
  if (zen_) return 0;
  if (y >= menu_h() && y < work_bottom() && sidebar_open_) {
    const bool on_side =
        sidebar_right_ ? (x >= content_right_ - 2 && x <= content_right_ + 6)
                       : (x >= editor_x_ - 3 && x <= editor_x_ + 8 && editor_x_ > 0);
    if (on_side) return 1;
  }
  if (!zen_ && ipython_panel_open_ && !ipython_dock_rect_.empty() &&
      std::abs(x - ipython_dock_rect_.x) <= 6 && y >= menu_h() && y < work_bottom())
    return 1;
  if (!panel_max_) {
    // 判宽一点：手抖偏两三像素也抓得住，状态栏最后几像素归它。
    // 必须限定在面板自身的水平/垂直范围，否则文件树底部落到面板上边界时会误判成
    // 上下拖拽指针并吃掉点击。
    const Rect pb = panel_box();
    if (!pb.empty()) {
      const bool on_panel =
          panel_right_ ? std::abs(x - pb.x) <= 6 && y >= pb.y && y < pb.bottom()
                       : std::abs(y - pb.y) <= 8 && x >= pb.x && x < pb.right();
      if (on_panel) return 2;
    }
  }
  if (split_on()) {
    const double limit_y = work_bottom() - bottom_h_;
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
  struct ScopeCursorSync {
    Workspace& ws;
    ~ScopeCursorSync() { ws.sync_cursor(); }
  } cursor_sync{*this};
  chord_k_ = false;  // 鼠标操作打断 Ctrl+K 组合
  output_focused_ = false;
  const bool modal_pre = prompt_.active() || ctx_.active() || picker_.active() ||
                         ref_popup_.active() || dialog_.active() || menu_.open() || md_.visible();
  const bool plain_editor_click =
      !modal_pre && !term_list_open_ && !tabs_.empty() && drag_edge_at(x, y) == 0 &&
      x >= editor_x_ && x < content_right_ && y >= editor_top_ &&
      y < work_bottom() - bottom_h_ && !debug_active_ && !diff_peek_.active() &&
      focus_area_ == FocusArea::Editor && active() && !active()->is_virtual();
  if (plain_editor_click) {
    mark_region(split_on() ? (kRegEditor | kRegSplit | kRegStatus | kRegTabs | kRegBreadcrumbs)
                           : (kRegEditor | kRegStatus));
  } else {
    full_repaint_ = true;
  }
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
  const bool modal = prompt_.active() || ctx_.active() || picker_.active() ||
                     ref_popup_.active() || dialog_.active() || menu_.open() || md_.visible();
  {
    const double smin = sidebar_right_ ? content_right_ : (activity_hidden_ ? 0.0 : kActivityW);
    const double smax =
        sidebar_right_ ? (activity_hidden_ ? static_cast<double>(w_) : activity_left()) : editor_x_;
    const bool in_scm_side = !modal && !zen_ && sidebar_open_ && scm_.visible() &&
                             y >= menu_h() && x >= smin && x < smax;
    if (!in_scm_side && focus_area_ == FocusArea::ScmCommit) set_focus(FocusArea::Editor);
  }
  // REPL 输入行只在面板可见、点击落在输入条上时才接管键盘；点别处立刻把焦点还给编辑器。
  if (repl_on_ && panel_.visible()) {
    const double top = h_ - panel_.height();
    const double tx = editor_x_ + 150;
    const bool in_repl_input = w_ > tx + 20 && x >= tx - 8 && y >= top + 2 &&
                               y <= top + OutputPanel::kHeaderH - 2;
    if (in_repl_input) {
      set_focus(FocusArea::Repl);
      lsp_dirty_ = true;
      return;
    }
  }
  if (!modal && repl_focused()) set_focus(FocusArea::Editor);
  if (!modal && !zen_ && tabs_.empty()) {
    for (const auto& hit : welcome_hits_) {
      if (x >= hit.first.x && x <= hit.first.right() && y >= hit.first.y && y <= hit.first.bottom()) {
        welcome_activate(hit.second);
        return;
      }
    }
  }
  // 右侧 IPython dock 左边界：按住拖动改宽度（clamp 在拖动处处理）。
  if (!modal && !zen_ && ipython_panel_open_ && !ipython_dock_rect_.empty() &&
      std::abs(x - ipython_dock_rect_.x) <= 6 && y >= editor_top_ && y < work_bottom()) {
    ipython_drag_ = true;
    return;
  }
  // 弹层未遮挡时才允许拖动分屏、侧栏和面板的分割线。
  if (!modal && split_on()) {
    const double limit_y = work_bottom() - bottom_h_;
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
  if (prompt_.active()) {
    prompt_.mouse_down(x, y, shift);
    return;
  }
  if (ctx_.active()) {
    ctx_.mouse_down(x, y);
    if (!ctx_.active()) {
      if (prompt_.active() || picker_.active() || dialog_.active() || menu_.open()) {
        clear_panel_hover();
        hot_activity_ = -1;
      } else {
        mouse_move(x, y);
      }
    }
    return;
  }
  if (ref_popup_.active()) {
    ref_popup_.mouse_down(x, y, double_click);
    return;
  }
  if (diff_peek_.active()) {
    if (diff_peek_.mouse_down(x, y)) return;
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
  if (!zen_ && !native_menu_ && y < menu_h()) {
    menu_.mouse_down(x, y);
    if (menu_.open()) clear_panel_hover();
    return;
  }
  if (menu_.open()) {
    menu_.mouse_down(x, y);
    return;
  }
  if (!debug_toolbar_rect_.empty() && inside(debug_toolbar_rect_, x, y)) {
    if (!debug_toolbar_grip_rect_.empty() && inside(debug_toolbar_grip_rect_, x, y)) {
      debug_toolbar_drag_ = true;
      debug_toolbar_drag_x0_ = x;
      debug_toolbar_drag_y0_ = y;
      debug_toolbar_drag_off_x0_ = debug_toolbar_off_x_;
      debug_toolbar_drag_off_y0_ = debug_toolbar_off_y_;
      return;
    }
    for (const auto& [rect, id] : debug_toolbar_hits_)
      if (inside(rect, x, y)) {
        on_debug_toolbar_click(id);
        return;
      }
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
  // 右侧 IPython dock：标题栏按钮 / 数据面板命中 / 控制台点击。
  if (!zen_ && ipython_panel_open_ && !ipython_dock_rect_.empty() &&
      inside(ipython_dock_rect_, x, y)) {
    if (ipy_comp_active_ && !ipy_comp_rect_.empty() && inside(ipy_comp_rect_, x, y)) {
      for (const auto& [rect, index] : ipy_comp_hits_) {
        if (!inside(rect, x, y)) continue;
        ipy_comp_selected_ = index;
        accept_ipython_completion();
        return;
      }
      return;
    }
    if (ipy_comp_active_ || ipy_comp_pending_ || ipy_comp_waiting_)
      close_ipython_completion();
    if (!ipython_console_header_rect_.empty() &&
        inside(ipython_console_header_rect_, x, y)) {
      for (size_t i = 0; i < ipy_tab_rects_.size(); ++i) {
        if (!inside(ipy_tab_rects_[i], x, y)) continue;
        if (i < ipy_tab_close_rects_.size() && !ipy_tab_close_rects_[i].empty() &&
            inside(ipy_tab_close_rects_[i], x, y)) {
          set_focus(FocusArea::Ipython);
          close_ipython_console(static_cast<int>(i));
        } else if (double_click) {
          set_focus(FocusArea::Ipython);
          const int idx = static_cast<int>(i);
          prompt_.open("重命名控制台", ipython_console_title(idx),
                       [this, idx](const std::string& name) {
                         rename_ipython_console(idx, name);
                       });
        } else {
          set_focus(FocusArea::Ipython);
          switch_ipython_console(static_cast<int>(i));
        }
        lsp_dirty_ = true;
        return;
      }
      if (!ipy_new_btn_.empty() && inside(ipy_new_btn_, x, y)) {
        new_ipython_console();
        lsp_dirty_ = true;
        return;
      }
      if (inside(ipython_data_toggle_btn_, x, y)) {
        set_focus(FocusArea::Ipython);
        toggle_ipython_data_panel();
      } else if (inside(ipython_restart_btn_, x, y)) {
        set_focus(FocusArea::Ipython);
        restart_ipython();
      } else if (inside(ipython_clear_btn_, x, y)) {
        set_focus(FocusArea::Ipython);
        clear_ipython();
      } else if (inside(ipython_close_btn_, x, y)) {
        close_ipython_panel();
      } else {
        set_focus(FocusArea::Ipython);
      }
      lsp_dirty_ = true;
      return;
    }
    if (!data_dock_rect_.empty() && inside(data_dock_rect_, x, y) && data_panel_.visible()) {
      if (inside(ipython_plot_mode_btn_, x, y)) {
        set_focus(FocusArea::Ipython);
        const std::string current = settings_.ipython_plot_mode();
        const auto choose_mode = [this](const std::string& want) {
          if (settings_.ipython_plot_mode() == want) return;
          settings_.set_ipython_plot_mode(want);
          apply_settings();
          if (ipy_active()) restart_ipython();
          notify(want == "popup" ? "IPython 绘图：弹窗模式（已重启当前控制台）"
                                 : "IPython 绘图：内嵌模式（已重启当前控制台）");
        };
        std::vector<ContextMenu::Item> options;
        options.push_back({"内嵌", [choose_mode] { choose_mode("inline"); }, false,
                           current == "inline" ? "当前" : ""});
        options.push_back({"弹窗", [choose_mode] { choose_mode("popup"); }, false,
                           current == "popup" ? "当前" : ""});
        ctx_.open(ipython_plot_mode_btn_.x, ipython_plot_mode_btn_.bottom() + 2.0,
                  std::move(options));
        return;
      }
      if (inside(ipython_data_close_btn_, x, y)) {
        set_focus(FocusArea::Ipython);
        toggle_ipython_data_panel();
        return;
      }
      const DataPanelHit hit = data_panel_.mouse_down(x, y);
      if (hit.kind == DataPanelHit::Kind::Variable) {
        set_focus(FocusArea::Ipython);
        open_data_variable(hit.index);
      } else if (hit.kind == DataPanelHit::Kind::Figure) {
        set_focus(FocusArea::Ipython);
        open_data_figure(hit.index);
      } else if (hit.kind == DataPanelHit::Kind::PageTab) {
        set_focus(FocusArea::Ipython);
        data_panel_.set_page(hit.index == 1 ? DataPanel::Page::Figures
                                            : DataPanel::Page::Variables);
        plot_image_key_.clear();
        sync_plot_image();
        full_repaint_ = true;
      } else if (hit.kind == DataPanelHit::Kind::Filter) {
        set_focus(FocusArea::DataSearch);
        data_panel_.set_filter_focus(true);
        full_repaint_ = true;
      } else if (hit.kind == DataPanelHit::Kind::PlotAction) {
        set_focus(FocusArea::Ipython);
        handle_data_plot_action(hit.index);
      } else {
        set_focus(FocusArea::Ipython);
      }
      return;
    }
    if (ipython_term_ && !ipython_console_body_rect_.empty() &&
        inside(ipython_console_body_rect_, x, y)) {
      set_focus(FocusArea::Ipython);
      ipython_term_->mouse_down_ex(x, y, shift, ctrl, alt, 1);
      ipython_selecting_ = true;
      lsp_dirty_ = true;
      return;
    }
    return;
  }
  const Rect pbody_hit = panel_body();
  if (problems_view_.visible() && !inside(pbody_hit, x, y) &&
      (focus_area_ == FocusArea::ProblemsFilter || focus_area_ == FocusArea::ProblemsList)) {
    set_focus(FocusArea::Editor);
  }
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
    set_focus(FocusArea::Terminal);
    if (x >= pbody_hit.x) {
      const int target = term_focus_index();
      if (ctrl && !shift && !alt) {
        std::string ref_path;
        int ref_line = 1;
        int ref_col = 1;
        if (terms_[static_cast<size_t>(target)]->link_at(x, y, ref_path, ref_line, ref_col)) {
          std::string p = ref_path;
          const bool is_abs = (!p.empty() && p.front() == '/') ||
                              (!is_remote() && core::to_path(p).is_absolute());
          if (!is_abs) {
            const std::string& tc = terms_[static_cast<size_t>(target)]->cwd();
            if (!tc.empty()) {
              const std::string cand = ws_join(tc, p);
              if (ws_stat(cand).is_regular) p = cand;
            }
            if (!ws_stat(p).is_regular && !root_dir_.empty()) {
              const std::string cand = ws_join(root_dir_, p);
              if (ws_stat(cand).is_regular) p = cand;
            }
          }
          if (ws_stat(p).is_regular) {
            open_path(p);
            if (Tab* tab = active()) tab->view->goto_position(ref_line - 1, ref_col - 1);
            set_focus(FocusArea::Editor);
            return;
          }
        }
      }
      term_select_ = target;
      terms_[static_cast<size_t>(term_select_)]->mouse_down_ex(x, y, shift, ctrl, alt, 1);
      return;
    }
  }
  // 点到终端以外的地方就把键盘焦点收回来，否则打字全进了 shell
  if (term_focused()) set_focus(FocusArea::Editor);
  term_list_open_ = false;
  if (problems_view_.visible() && inside(pbody_hit, x, y)) {
    const Rect fr = problems_view_.filter_rect();
    if (inside(fr, x, y)) {
      problems_view_.set_filter_focus(true);
      set_focus(FocusArea::ProblemsFilter);
      problems_view_.filter_mouse_down(x, shift);
      return;
    }
    const int prob = problems_view_.mouse_down(x, y);
    if (problems_view_.list_focus()) set_focus(FocusArea::ProblemsList);
    open_problem(prob);
    return;
  }
  if (ports_view_.visible() && !pbody_hit.empty() && inside(pbody_hit, x, y)) {
    set_focus(FocusArea::Editor);
    ports_focused_ = true;
    return;
  }
  if (panel_.visible() && !pbody_hit.empty() && inside(pbody_hit, x, y)) {
    set_focus(FocusArea::Editor);
    output_focused_ = true;
    panel_.mouse_down(x, y, shift);
    return;
  }
  if (debug_out_.visible() && !pbody_hit.empty() && inside(pbody_hit, x, y)) {
    set_focus(FocusArea::DebugConsole);
    debug_out_.mouse_down(x, y, shift);
    return;
  }
  // 全局底栏固定在窗口最底边（状态栏始终在终端/输出面板之下）；由声明式命中表统一分发并吞掉点击。
  if (handle_status_bar_click(x, y)) return;
  const double side_min = sidebar_right_ ? content_right_ : (activity_hidden_ ? 0.0 : kActivityW);
  const double side_max =
      sidebar_right_ ? (activity_hidden_ ? static_cast<double>(w_) : activity_left()) : editor_x_;
  const bool in_side = !zen_ && sidebar_open_ && y >= menu_h() && x >= side_min && x < side_max;
  if (in_side && search_view_.visible()) {
    const int hit = search_view_.mouse_down(x, y, shift);
    if (search_view_.focus()) set_focus(FocusArea::SearchView);
    if (hit == -3)
      run_sidebar_search();
    else if (hit == -4)
      replace_in_sidebar();
    else if (hit == -5)
      replace_one_in_sidebar();
    else
      open_search_hit(hit);
    return;
  }
  // 点击搜索视图以外后，后续文本必须回到新目标，不能继续留在搜索框。
  if (search_view_.focus()) set_focus(FocusArea::Editor);
  if (!zen_ && y >= menu_h() && x >= activity_left() && x < activity_left() + kActivityW) {
    const int hit = activity_hit(x, y);
    if (hit == 4) {
      toggle_ipython_panel();
      return;
    }
    if (hit == 6) {
      toggle_terminal();
      return;
    }
    if (hit == 7) {
      if (settings_tab_active())
        close_settings_tab();
      else
        open_settings_tab();
      return;
    }
    if (hit >= 0 && hit <= 5) {
      const SideTab target = hit == 0 ? SideTab::Explorer
                           : hit == 1 ? SideTab::Search
                           : hit == 2 ? SideTab::Scm
                           : hit == 3 ? SideTab::Debug
                                      : SideTab::Remote;
      if (sidebar_open_ && side_tab_ == target) {
        // 与 VS Code 一致：再次点击当前活动栏图标收起侧边栏。
        sidebar_open_ = false;
      } else {
        sidebar_open_ = true;
        side_tab_ = target;
        if (target == SideTab::Scm) scm_refresh();
        if (target == SideTab::Remote && on_remote_panel_open) on_remote_panel_open();
      }
      layout_views();
      if (sidebar_open_ && side_tab_ == SideTab::Search) {
        search_view_.set_focus(true);
        set_focus(FocusArea::SearchView);
      } else {
        set_focus(FocusArea::Editor);
      }
    }
    return;
  }
  if (in_side) {
    if (remote_panel_.visible()) {
      if (remote_panel_.mouse_down(x, y, double_click)) full_repaint_ = true;
      return;
    }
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
        if (dap_ && debug_active_) dispatch_exception_breakpoints();
        lsp_dirty_ = true;
        return;
      }
      const int hit = debug_panel_.mouse_down(x, y);
      const std::string var_key = debug_panel_.variable_key_at(x, y);
      if (!var_key.empty()) {
        toggle_debug_variable(var_key);
        return;
      }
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
      scm_.mouse_down(x, y);
      set_focus(scm_.commit_focused() ? FocusArea::ScmCommit : FocusArea::Editor);
      return;
    }
    std::string opened;
    set_focus(FocusArea::Sidebar);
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
    pump_remote_ui_requests();
    if (hitx && !opened.empty()) {
      open_or_focus_ui(opened, false);  // 双击打开，直接落成正式标签
      set_focus(FocusArea::Editor);
    }
    return;
  }
  if (y < menu_h() + tab_h()) {
    tab_mouse_down(x, y);
    return;
  }
  if (y < editor_top_) {
    for (const BreadcrumbHit& hit : breadcrumb_hits_) {
      if (x >= hit.box.x && x < hit.box.right() && !(hit.box.w <= 0)) {
        if (hit.row >= 0) {
          if (Tab* t = active()) {
            t->view->goto_position(hit.row, 0);
            lsp_dirty_ = true;
          }
        } else if (hit.is_file) {
          picker_.open("转到符号", symbol_items());
        } else if (!hit.path.empty()) {
          open_breadcrumb_dir(hit.path);
        }
        return;
      }
    }
    return;
  }
  if (md_.visible()) {
    if (md_.in_scratch(x, y)) {
      if (md_.on_scrollbar(x, y)) {
        md_scroll_drag_ = true;
        if (!md_.scrollbar_grab(y, md_scroll_grab_)) md_scroll_grab_ = 14.0;
        md_.scrollbar_drag_to(y, md_scroll_grab_);
        full_repaint_ = true;
        return;
      }
      return;
    }
  }
  // 分屏分割线：按住拖动改两侧比例
  if (split_on()) {
    const double limit_y = work_bottom() - bottom_h_;
    const bool on_line =
        split_h_ ? (std::abs(y - split_y_) <= 6 && y > editor_top_ && y < limit_y)
                 : (std::abs(x - split_x_) <= 6 && x > editor_x_ && x < content_right_);
    if (on_line) {
      split_drag_ = true;
      return;
    }
  }
  // 点到编辑区就把键盘焦点从侧栏/底部面板/输入框统一收回编辑器
  set_focus(FocusArea::Editor);
  // 分屏时先决定这次交互落在哪一侧
  focus_right_ = split_on() && (split_h_ ? y >= split_y_ : x >= split_x_);
  if (Tab* t = active(); t && t->content && t->content->kind() != TabKind::Editor) {
    // 回调可能触发 add_tab 扩容 tabs_ 导致原 Tab* t 悬垂，操作后必须按堆指针重查。
    TabContent* tc = t->content.get();
    tc->place(tab_pane_rect(*t));
    if (tc->mouse_down(x, y, double_click, ctrl, shift)) {
      if (tc->wants_close()) {
        for (size_t i = 0; i < tabs_.size(); ++i) {
          if (tabs_[i].content.get() == tc) {
            close_tabs({static_cast<int>(i)});
            break;
          }
        }
        return;
      }
      if (tc->kind() == TabKind::GitLog) {
        if (Tab* cur = active(); cur && cur->content.get() == tc && tc->has_text_focus()) {
          set_focus(FocusArea::GitLogFilter);
        }
      }
      dragging_ = false;
      return;
    }
  }
  // Ctrl+点击跳定义不该带出拖选；Alt+点击加光标，Alt+拖动是竖列选择。
  // 先保持未拖选，只有真正落到正文的 click 才开启 dragging_，
  // 避免滚动条/缩略图/行号列的提前 return 留下 dragging_ 残留。
  dragging_ = false;
  block_drag_ = false;
  if (Tab* t = active()) {
    // 缩略图和滚动条：按下就滚过去，按住拖动跟着走
    const double scroll_y = local_y(y);
    const double scroll_x_local = local_x(x);
    if (t->view->on_hscrollbar(scroll_x_local, scroll_y)) {
      ed_hscroll_drag_ = true;
      ed_scroll_drag_ = false;
      if (!t->view->hscrollbar_grab(scroll_x_local, scroll_y, ed_hscroll_grab_))
        ed_hscroll_grab_ = -1.0;
      t->view->hscrollbar_drag_to(scroll_x_local, ed_hscroll_grab_);
      full_repaint_ = true;
      return;
    }
    if (t->view->on_minimap(local_x(x), scroll_y)) {
      ed_scroll_drag_ = true;
      ed_scroll_minimap_ = true;
      t->view->minimap_grab(scroll_y, ed_scroll_grab_);
      t->view->minimap_drag_to(scroll_y, ed_scroll_grab_);
      return;
    }
    if (t->view->on_scrollbar(local_x(x), scroll_y)) {
      ed_scroll_drag_ = true;
      ed_scroll_minimap_ = false;
      if (!t->view->scrollbar_grab(scroll_y, ed_scroll_grab_)) ed_scroll_grab_ = 14.0;
      t->view->scrollbar_drag_to(scroll_y, ed_scroll_grab_);
      return;
    }
    // 行号列：点击 Git diff 提示条先打开内联 Hunk Diff 预览；其余行号列点一下切换该行断点
    const double lx = local_x(x);
    const double ly = local_y(y);
    int git_row = -1;
    if (t->view->git_mark_at(lx, ly, git_row)) {
      open_gutter_diff_peek(git_row, editor_top_ + ly);
      return;
    }
    // 最左边 22px 是折叠箭头列，交给 EditorView::click 处理；其余行号列才是断点或 Blame。
    if (lx > 22 && lx < t->view->gutter_width()) {
      if (t->view->blame_visible() && t->view->blame_width() > 0 &&
          lx >= t->view->gutter_width() - t->view->blame_width()) {
        const int line = t->view->line_at_y(ly);
        if (const auto* bl = t->view->blame_at_line(line)) {
          const std::string hash = bl->hash;
          open_git_log();
          if (Tab* gt = active(); gt && gt->git_log()) gt->git_log()->select_hash(hash);
        }
        return;
      }
      size_t off = 0;
      if (t->view->offset_at_point(lx, ly, off)) toggle_breakpoint_at(t->doc->row_of(off) + 1);
      return;
    }
    dragging_ = !ctrl;
    block_drag_ = alt;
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
    if (ctrl) {
      def_from_click_ = true;
      def_click_path_ = ws_abs(t->doc->path());
      def_click_row_ = t->view->cursor_row();
      const core::LspPosition lp = document_position();
      def_click_col_ = lp.character;
      size_t wb = 0, we = 0;
      if (t->view->word_span_at(t->view->caret(), wb, we))
        def_click_symbol_ = t->doc->text().substr(wb, we - wb);
      else
        def_click_symbol_.clear();
      goto_definition();
    }
  }
}


void Workspace::set_nav_mod(bool down) {
  if (nav_mod_ == down) return;
  nav_mod_ = down;
  if (last_x_ >= 0 && last_y_ >= 0) {
    update_nav_hover(last_x_, last_y_);
    sync_cursor();
  } else if (!nav_mod_) {
    for (Tab& t : tabs_) {
      t.view->clear_nav_link();
      if (DiffView* dv = t.diff()) dv->clear_nav_link();
    }
  }
}

bool Workspace::has_visual_change() const {
  return full_repaint_ || lsp_dirty_ || dirty_regions_ != kRegNone || overlay_move_dirty_ ||
         current_drawn_state() != drawn_state_;
}

bool Workspace::take_move_redraw() {
  if (overlay_move_dirty_) {
    overlay_move_dirty_ = false;
    return true;
  }
  const DrawnState cur = current_drawn_state();
  const bool need = full_repaint_ || lsp_dirty_ || dirty_regions_ != kRegNone ||
                    cur != drawn_state_;
  if (!need) return false;
  if (move_ack_valid_ && full_repaint_ == move_ack_full_ && lsp_dirty_ == move_ack_lsp_ &&
      dirty_regions_ == move_ack_regs_ && cur == move_ack_state_) {
    return false;
  }
  move_ack_state_ = cur;
  move_ack_full_ = full_repaint_;
  move_ack_lsp_ = lsp_dirty_;
  move_ack_regs_ = dirty_regions_;
  move_ack_valid_ = true;
  return true;
}


Workspace::UiLayer Workspace::hit_layer_at(double x, double y) const {
  if (!zen_ && !native_menu_ && (menu_.open() || (y >= 0 && y < menu_h()))) return UiLayer::MenuBar;
  if (ctx_.active()) return UiLayer::ContextMenu;
  if (prompt_.active()) return UiLayer::Prompt;
  if (dialog_.active()) return UiLayer::FileDialog;
  if (ref_popup_.active()) return UiLayer::RefPopup;
  if (picker_.active()) return UiLayer::Picker;
  if (find_.active() && find_.hit(x, y)) return UiLayer::FindBar;
  if (diff_peek_.active() && diff_peek_.hit(x, y)) return UiLayer::DiffPeek;
  if (!zen_ && debug_active_ && !debug_toolbar_rect_.empty() &&
      inside(debug_toolbar_rect_, x, y))
    return UiLayer::DebugToolbar;
  if (drag_edge_at(x, y) != 0 || side_drag_ || panel_drag_ || split_drag_ || ipython_drag_)
    return UiLayer::Splitter;
  if (!zen_ && !activity_hidden_ && x >= activity_left() && x < activity_left() + kActivityW &&
      y >= menu_h() && y < work_bottom()) {
    return UiLayer::ActivityBar;
  }
  const double side_min = sidebar_right_ ? content_right_ : (activity_hidden_ ? 0.0 : kActivityW);
  const double side_max =
      sidebar_right_ ? (activity_hidden_ ? static_cast<double>(w_) : activity_left()) : editor_x_;
  if (!zen_ && sidebar_open_ && y >= menu_h() && y < work_bottom() && x >= side_min &&
      x < side_max) {
    return UiLayer::Sidebar;
  }
  if (!zen_ && win_status_h() > 0 && y >= work_bottom() && y < h_) return UiLayer::StatusBar;
  if (!zen_ && ipython_panel_open_ && !ipython_dock_rect_.empty() &&
      inside(ipython_dock_rect_, x, y)) {
    return UiLayer::IpythonDock;
  }
  const Rect pbox = panel_box();
  if (!zen_ && panel_visible_ && !pbox.empty() && x >= pbox.x && x < pbox.right() &&
      y >= pbox.y && y < pbox.bottom()) {
    return UiLayer::BottomPanel;
  }
  if (!zen_ && y >= menu_h() && y < menu_h() + tab_h() && x >= editor_x_ && x < content_right_)
    return UiLayer::TabBar;
  if (!zen_ && breadcrumb_h() > 0 && y >= menu_h() + tab_h() && y < editor_top_ &&
      x >= editor_x_ && x < content_right_) {
    return UiLayer::Breadcrumbs;
  }
  if (!zen_ && md_.visible() && x >= editor_x_ && x < content_right_ && y >= editor_top_ &&
      y < work_bottom() - bottom_h_) {
    return UiLayer::MarkdownPreview;
  }
  if (tabs_.empty()) return UiLayer::Welcome;
  return UiLayer::EditorPane;
}


int Workspace::resolve_cursor(double x, double y) const {
  if (side_drag_) return 1;
  if (panel_drag_) return 2;
  if (split_drag_) return split_h_ ? 2 : 1;
  if (ipython_drag_) return 1;
  const UiLayer layer = hit_layer_at(x, y);
  switch (layer) {
    case UiLayer::DebugToolbar:
      return 4;  // 手型指针，不能沿用编辑器正文的工字型文本光标
    case UiLayer::Splitter:
      return drag_edge_at(x, y);
    case UiLayer::Prompt:
      return prompt_.hit_input(x, y) ? 3 : 0;
    case UiLayer::FileDialog:
      return dialog_.hit_input(x, y) ? 3 : 0;
    case UiLayer::Picker:
      return picker_.hit_input(x, y) ? 3 : 0;
    case UiLayer::FindBar:
      return find_.hit_input(x, y) ? 3 : 0;
    case UiLayer::Sidebar:
      if (side_tab_ == SideTab::Search) return search_view_.hit_input(x, y) ? 3 : 0;
      if (side_tab_ == SideTab::Scm) return scm_.hit_input(x, y) ? 3 : 0;
      return 0;
    case UiLayer::IpythonDock:
      return (!ipython_console_body_rect_.empty() && inside(ipython_console_body_rect_, x, y)) ? 3
                                                                                              : 0;
    case UiLayer::BottomPanel: {
      if (win_status_h() > 0 && y >= work_bottom() && y < h_) {
        for (const StatusBarHit& h : status_bar_hits_) {
          if (x >= h.rect.x - h.pad_x && x <= h.rect.right() + h.pad_x &&
              y >= h.rect.y && y <= h.rect.bottom())
            return h.cursor;
        }
        return 0;
      }
      if (problems_view_.visible()) return inside(problems_view_.filter_rect(), x, y) ? 3 : 0;
      const Rect pbody = panel_body();
      if (term().visible() && !pbody.empty() && inside(pbody, x, y)) {
        for (const auto& [rb, _] : term_list_hits_) {
          if (inside(rb, x, y)) return 0;
        }
        return 3;
      }
      return 0;
    }
    case UiLayer::EditorPane: {
      if (zen_ || x < editor_x_ || x >= content_right_ || y < editor_top_ ||
          y >= work_bottom() - bottom_h_) {
        return 0;
      }
      const Tab* t = nullptr;
      if (split_on()) {
        const bool right = split_h_ ? y >= split_y_ : x >= split_x_;
        const int idx = right ? split_tab_ : active_;
        if (idx >= 0 && idx < static_cast<int>(tabs_.size())) t = &tabs_[static_cast<size_t>(idx)];
      } else if (active_ >= 0 && active_ < static_cast<int>(tabs_.size())) {
        t = &tabs_[static_cast<size_t>(active_)];
      }
      if (!t || !t->content) return 0;
      const Tab* act = active_ >= 0 && active_ < static_cast<int>(tabs_.size())
                           ? &tabs_[static_cast<size_t>(active_)]
                           : nullptr;
      const double lx = x - (split_on() && !split_h_ && t != act ? split_x_ + 1 : editor_x_);
      const double ly = y - (split_on() && split_h_ && t != act ? split_y_ + 1 : editor_top_);
      if (const DiffView* dv = t->diff()) {
        if (dv->on_divider(x, y)) return 1;
        if (dv->has_nav_link() && nav_mod_) return 4;
        return dv->over_text(x, y) ? 3 : 0;
      }
      if (!t->is_virtual() && !t->is_image() && !t->is_pdf()) {
        int git_row = -1;
        if (t->view->git_mark_at(lx, ly, git_row)) return 4;
        if (t->view->has_nav_link() && lx >= t->view->gutter_width() && ly >= 0 &&
            ly < t->view->body_height() && !t->view->on_scrollbar(lx, ly) &&
            !t->view->on_minimap(lx, ly) && !t->view->on_hscrollbar(lx, ly)) {
          return 4;
        }
        if (ly >= 0 && ly < t->view->body_height() && !t->view->on_scrollbar(lx, ly) &&
            !t->view->on_minimap(lx, ly) && !t->view->on_hscrollbar(lx, ly)) {
          return t->content->hover_cursor(lx, ly);
        }
        return 0;
      }
      return t->content->hover_cursor(lx, ly);
    }
    default:
      return 0;
  }
}


void Workspace::sync_cursor() {
  if (last_x_ < 0 || last_y_ < 0) return;
  const int cur = resolve_cursor(last_x_, last_y_);
  if (cur != last_cursor_) {
    last_cursor_ = cur;
    if (on_cursor) on_cursor(cur);
  }
}


void Workspace::update_nav_hover(double x, double y) {
  Tab* active_t = active();
  auto clear_all = [&] {
    for (Tab& tb : tabs_) {
      if (tb.view->has_nav_link()) tb.view->clear_nav_link();
      if (DiffView* dv = tb.diff(); dv && dv->has_nav_link()) dv->clear_nav_link();
    }
  };
  if (hit_layer_at(x, y) != UiLayer::EditorPane || !active_t || active_t->is_image() ||
      active_t->is_pdf() || x < editor_x_ || x >= content_right_ || y < editor_top_ ||
      y >= work_bottom() - bottom_h_) {
    clear_all();
    return;
  }
  Tab* target = pane_tab_at(x, y);
  if (!target || target->is_image() || target->is_pdf()) {
    clear_all();
    return;
  }
  if (target->is_diff()) {
    DiffView* target_diff = target->diff();
    for (Tab& tb : tabs_) {
      if (&tb == target) {
        if (target_diff && target_diff->on_divider(x, y))
          target_diff->clear_nav_link();
        else if (target_diff && target_diff->visible())
          target_diff->update_nav_hover(x, y);
        continue;
      }
      if (tb.view->has_nav_link()) tb.view->clear_nav_link();
      if (DiffView* dv = tb.diff(); dv && dv->has_nav_link()) dv->clear_nav_link();
    }
    return;
  }
  // 对比视图里鼠标瞄准符号就自动带下划线；普通编辑器仍沿用 Ctrl/Cmd 悬停。
  if (!nav_mod_) {
    clear_all();
    return;
  }
  if (target->is_virtual()) {
    clear_all();
    return;
  }
  const double ox = split_on() && !split_h_ && target != active_t ? split_x_ + 1 : editor_x_;
  const double oy = split_on() && split_h_ && target != active_t ? split_y_ + 1 : editor_top_;
  const double lx = x - ox;
  const double ly = y - oy;
  size_t begin = 0;
  size_t end = 0;
  size_t off = 0;
  if (lx >= target->view->gutter_width() && ly >= 0 && ly < target->view->body_height() &&
      !target->view->on_scrollbar(lx, ly) && !target->view->on_minimap(lx, ly) &&
      target->view->text_offset_at_point(lx, ly, off)) {
    target->view->word_span_at(off, begin, end);
  }
  for (Tab& tb : tabs_) {
    if (&tb == target) {
      tb.view->set_nav_link(begin, end);
    } else if (tb.view->has_nav_link()) {
      tb.view->clear_nav_link();
    }
    if (DiffView* dv = tb.diff(); dv && dv->has_nav_link()) dv->clear_nav_link();
  }
}


void Workspace::mouse_move(double x, double y) {
  // 单一真相源：仅更新 UI 状态，不再手工维护 move_redraw_ / move_regs 影子表；
  // 是否有可见变化统一由 DrawnState 差异（has_visual_change / draw_retained）裁决。
  const UiLayer hit_layer = hit_layer_at(x, y);
  // 只有当 EditorPane 位于最顶层且不被任何浮层/面板遮挡时，才更新行号槽 Git diff 悬停与 Cmd/Ctrl 下划线
  if (hit_layer == UiLayer::EditorPane && !zen_ && x >= editor_x_ && x < content_right_ &&
      y >= editor_top_ && y < work_bottom() - bottom_h_) {
    if (Tab* t = pane_tab_at(x, y);
        t && t->content && !t->is_virtual() && !t->is_image() && !t->is_pdf()) {
      const double lx = x - (split_on() && !split_h_ && t != &tabs_[static_cast<size_t>(active_)]
                                 ? split_x_ + 1
                                 : editor_x_);
      const double ly = y - (split_on() && split_h_ && t != &tabs_[static_cast<size_t>(active_)]
                                 ? split_y_ + 1
                                 : editor_top_);
      int git_row = -1;
      if (t->view->git_mark_at(lx, ly, git_row)) {
        if (t->view->hot_git_row() != git_row) t->view->set_hot_git_row(git_row);
      } else if (t->view->hot_git_row() != -1) {
        t->view->set_hot_git_row(-1);
      }
    }
  } else if (Tab* t = active(); t && t->view->hot_git_row() != -1) {
    t->view->set_hot_git_row(-1);
  }
  update_nav_hover(x, y);
  // 基于统一的 Z 序分层裁决指针形状，保证弹窗/输入框/代码区指针永不串位
  const int cur = resolve_cursor(x, y);
  if (cur != last_cursor_) {
    last_cursor_ = cur;
    if (on_cursor) on_cursor(cur);
  }
  if (x != last_x_ || y != last_y_) {
    // 只有指针真正停在最顶层编辑区正文上方时才计时触发 LSP 悬停；落在浮层/面板上方立即消隐并停止计时。
    hover_move_ms_ = hit_layer == UiLayer::EditorPane ? now_ms() : 0.0;
    clear_hover();
  }
  last_x_ = x;
  last_y_ = y;
  if (md_scroll_drag_) {
    md_.scrollbar_drag_to(y, md_scroll_grab_);
    full_repaint_ = true;
    return;
  }
  // ContextMenu 优先消费悬停，不能被其他浮层或面板的提前返回分支吃掉。
  if (ctx_.active()) {
    ctx_.mouse_move(x, y);
    overlay_move_dirty_ = true;
    return;
  }
  if (debug_toolbar_drag_) {
    debug_toolbar_off_x_ = debug_toolbar_drag_off_x0_ + (x - debug_toolbar_drag_x0_);
    debug_toolbar_off_y_ = debug_toolbar_drag_off_y0_ + (y - debug_toolbar_drag_y0_);
    full_repaint_ = true;
    return;
  }
  if (ipython_drag_) {
    ipython_panel_w_ = std::clamp(static_cast<double>(w_) - x, 280.0, ipython_dock_max_width());
    layout_views();
    return;
  }
  if (ipython_selecting_ && ipython_term_) ipython_term_->mouse_move(x, y);
  if (panel_.selecting() || panel_.dragging_scrollbar()) {
    panel_.mouse_move(x, y);
    return;
  }
  if (debug_out_.selecting() || debug_out_.dragging_scrollbar()) {
    debug_out_.mouse_move(x, y);
    return;
  }
  hot_ipython_btn_ = 0;
  {
    const int prev_hot_tab = hot_ipy_tab_;
    const bool prev_hot_new = hot_ipy_new_;
    hot_ipy_tab_ = -1;
    hot_ipy_new_ = false;
    if (!zen_ && ipython_panel_open_ && !ipython_dock_rect_.empty()) {
      if (inside(ipython_data_toggle_btn_, x, y))
        hot_ipython_btn_ = 4;
      else if (inside(ipython_restart_btn_, x, y))
        hot_ipython_btn_ = 1;
      else if (inside(ipython_clear_btn_, x, y))
        hot_ipython_btn_ = 2;
      else if (inside(ipython_close_btn_, x, y))
        hot_ipython_btn_ = 3;
      else if (!ipython_data_close_btn_.empty() && inside(ipython_data_close_btn_, x, y))
        hot_ipython_btn_ = 5;
      else if (inside(ipython_plot_mode_btn_, x, y))
        hot_ipython_btn_ = 6;
      if (hot_ipython_btn_ == 0) {
        for (size_t i = 0; i < ipy_tab_rects_.size(); ++i) {
          if (inside(ipy_tab_rects_[i], x, y)) {
            hot_ipy_tab_ = static_cast<int>(i);
            break;
          }
        }
        if (hot_ipy_tab_ < 0 && !ipy_new_btn_.empty() && inside(ipy_new_btn_, x, y))
          hot_ipy_new_ = true;
      }
    }
    if (hot_ipy_tab_ != prev_hot_tab || hot_ipy_new_ != prev_hot_new) full_repaint_ = true;
  }
  hot_debug_toolbar_ = -1;
  for (const auto& [rect, id] : debug_toolbar_hits_)
    if (inside(rect, x, y)) {
      hot_debug_toolbar_ = id;
      break;
    }
  if (hot_debug_toolbar_ < 0 && !debug_toolbar_grip_rect_.empty() &&
      inside(debug_toolbar_grip_rect_, x, y))
    hot_debug_toolbar_ = 100;
  // 顶部菜单展开时先处理标题悬停切换：欢迎页/搜索框等早退分支会提前 return，
  // 不能因此把用户“打开一个菜单后横扫到下一个菜单”的操作吞掉。
  if (menu_.open()) {
    menu_.mouse_move(x, y);
    clear_panel_hover();
    hot_activity_ = -1;
    overlay_move_dirty_ = true;
    return;
  }
  if (prompt_.active()) {
    prompt_.mouse_move(x, y);
    overlay_move_dirty_ = true;
    return;
  }
  if (ref_popup_.active()) {
    if (ref_popup_.mouse_move(x, y)) overlay_move_dirty_ = true;
    return;
  }
  if (diff_peek_.active()) {
    if (diff_peek_.mouse_move(x, y)) overlay_move_dirty_ = true;
  }
  if (picker_.active()) {
    if (picker_.mouse_move(x, y)) overlay_move_dirty_ = true;
    return;
  }
  if (find_.active()) {
    find_.mouse_move(x, y);
    overlay_move_dirty_ = true;
    return;
  }
  // 搜索框有焦点时仍然要让侧栏边界拖拽照常生效，否则在搜索页上拉不动宽度。
  if (search_view_.visible() && search_view_.focus() && !side_drag_ && !panel_drag_ &&
      !split_drag_) {
    search_view_.mouse_move(x, y);
    return;
  }
  if (problems_view_.visible() && problems_view_.filter_focus()) {
    problems_view_.mouse_move(x, y);
    return;
  }
  // 欢迎页仅占用编辑区：绝不能在这里提前 return，否则无标签页时侧栏/活动栏/状态栏的悬停会全部失效。
  if (!zen_ && tabs_.empty() && !side_drag_ && !split_drag_ && !panel_drag_ &&
      !ed_scroll_drag_ && term_select_ < 0) {
    int hover = -1;
    if (x >= editor_x_ && x < content_right_ && y >= editor_top_ &&
        y < work_bottom() - bottom_h_) {
      for (const auto& hit : welcome_hits_)
        if (x >= hit.first.x && x <= hit.first.right() && y >= hit.first.y &&
            y <= hit.first.bottom())
          hover = hit.second;
    }
    welcome_hover_ = hover;
    // 不早退：欢迎页露在右边时，左侧文件树 / 活动栏 / 状态栏的悬停照样要更新。
  } else {
    welcome_hover_ = -1;
  }
  if (term_select_ >= 0 && term_select_ < static_cast<int>(terms_.size())) {
    terms_[static_cast<size_t>(term_select_)]->mouse_move(x, y);
    return;
  }
  if (Tab* t = active(); t && t->image() && t->image()->dragging()) {
    t->image()->place(tab_pane_rect(*t));
    t->image()->mouse_move(x, y);
    full_repaint_ = true;
    return;
  }
  if (ed_hscroll_drag_) {
    if (Tab* t = active()) {
      t->view->hscrollbar_drag_to(local_x(x), ed_hscroll_grab_);
      full_repaint_ = true;
    }
    return;
  }
  if (ed_scroll_drag_) {
    if (Tab* t = active()) {
      if (ed_scroll_minimap_)
        t->view->minimap_drag_to(local_y(y), ed_scroll_grab_);
      else
        t->view->scrollbar_drag_to(local_y(y), ed_scroll_grab_);
    }
    return;
  }
  if (side_drag_) {
    side_w_ = std::clamp(sidebar_right_ ? static_cast<double>(w_) - x : x - kActivityW,
                         Sidebar::kMinWidth, Sidebar::kMaxWidth);
    layout_views();
    return;
  }
  if (split_drag_) {
    if (split_h_) {
      const double span = std::max(1.0, work_bottom() - editor_top_ - bottom_h_);
      split_ratio_ = std::clamp((y - editor_top_) / span, 0.15, 0.85);
    } else {
      const double span =
          std::max(1.0, content_w() - (panel_right_ && panel_visible_ ? panel_w_ : 0.0));
      split_ratio_ = std::clamp((x - editor_x_) / span, 0.15, 0.85);
    }
    layout_views();
    return;
  }
  if (panel_drag_) {
    if (panel_right_)
      panel_w_ = std::clamp(content_right_ - x, 240.0, std::max(240.0, content_w() - 240.0));
    else
      panel_h_want_ =
          std::clamp(work_bottom() - y, 120.0, std::max(120.0, work_bottom() - editor_top_ - 120));
    layout_views();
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
  if (ctx_.active() && !menu_.open() && !prompt_.active() && !picker_.active() &&
      !dialog_.active()) {
    // 右键菜单打开时冻结底层面板 hover（保留触发菜单时的选中/悬停视觉），不清空 sidebar/tab 选区。
    hot_activity_ = -1;
    overlay_move_dirty_ = true;
    return;
  }
  if (menu_.open() || prompt_.active() || picker_.active() || dialog_.active()) {
    // 顶部下拉菜单或模态浮层打开时，背景控件不能继续响应悬停，否则隔着菜单底下会亮出一行。
    clear_panel_hover();
    hot_activity_ = -1;
    if (dialog_.active()) dialog_.mouse_move(x, y);
    overlay_move_dirty_ = true;
    return;
  }
  if (!tree_drag_path_.empty() && !tree_drag_ &&
      (std::fabs(x - tree_drag_x0_) > 10 || std::fabs(y - tree_drag_y0_) > 10))
    tree_drag_ = true;
  sidebar_.mouse_move(x, y);
  if (search_view_.visible()) search_view_.mouse_move(x, y);
  if (Tab* t = active(); t && t->content && t->content->kind() != TabKind::Editor) {
    (void)t->content->mouse_move_changed(x, y);
  }
  if (split_on() && split_tab_ >= 0 && split_tab_ < static_cast<int>(tabs_.size())) {
    Tab& st = tabs_[static_cast<size_t>(split_tab_)];
    if (st.content && st.content->kind() != TabKind::Editor) {
      (void)st.content->mouse_move_changed(x, y);
    }
  }
  scm_.mouse_move(x, y);
  debug_panel_.mouse_move(x, y);
  data_panel_.mouse_move(x, y);
  outline_.mouse_move(x, y);
  (void)remote_panel_.mouse_move(x, y);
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
  hot_breadcrumb_ = -1;
  if (y >= menu_h() && y < menu_h() + tab_h()) {
    if (inside(plus_, x, y)) hot_tab_ = -2;
    for (size_t i = 0; i < tabs_.size(); ++i)
      if (inside(tab_viewport_, x, y) && inside(tabs_[i].box, x, y)) hot_tab_ = static_cast<int>(i);
    if (!md_toggle_btn_.empty() && inside(md_toggle_btn_, x, y)) hot_tab_ = -3;
  }
  if (!zen_ && y >= menu_h() + tab_h() && y < editor_top_) {
    for (size_t i = 0; i < breadcrumb_hits_.size(); ++i) {
      if (inside(breadcrumb_hits_[i].box, x, y)) {
        hot_breadcrumb_ = static_cast<int>(i);
        break;
      }
    }
  }
  if (dragging_)
    if (Tab* t = active()) {
      if (block_drag_)
        t->view->block_extend(local_x(x), local_y(y));
      else
        t->view->drag(local_x(x), local_y(y));
    }
  hot_status_cmake_ = 0;
  if (!status_cmake_project_rect_.empty() && inside(status_cmake_project_rect_, x, y))
    hot_status_cmake_ = 1;
  else if (!status_cmake_build_rect_.empty() && inside(status_cmake_build_rect_, x, y))
    hot_status_cmake_ = 2;
  else if (!status_cmake_debug_rect_.empty() && inside(status_cmake_debug_rect_, x, y))
    hot_status_cmake_ = 3;
  else if (!status_cmake_type_rect_.empty() && inside(status_cmake_type_rect_, x, y))
    hot_status_cmake_ = 4;
}


void Workspace::clear_hover() {
  ++debug_hover_gen_;
  debug_hover_expr_.clear();
  debug_hover_shown_ = false;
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
  full_repaint_ = true;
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
  const int prev = active_;
  if (split_on())
    focus_right_ = index == split_tab_;
  else
    focus_right_ = false;
  active_ = index;
  if (index != prev && md_.visible()) md_.hide();
  if (index != prev && tabs_[static_cast<size_t>(index)].content &&
      !tabs_[static_cast<size_t>(index)].is_virtual()) {
    refresh_git_marks();
  }
  ensure_visible_deferred_tabs_loaded();
}


bool Workspace::auto_scroll(double x, double y) {
  if (!dragging_ || zen_ || tabs_.empty()) return false;
  if (x < editor_x_ || x >= content_right_) return false;
  const double bottom = work_bottom() - bottom_h_;
  if (y >= editor_top_ && y <= bottom) return false;
  Tab* t = active();
  if (!t) return false;
  full_repaint_ = true;
  t->view->scroll_rows(y < editor_top_ ? -1 : 1);
  const double cy = std::clamp(y, editor_top_ + 1.0, std::max(editor_top_ + 1.0, bottom - 1.0));
  if (block_drag_)
    t->view->block_extend(local_x(x), local_y(cy));
  else
    t->view->drag(local_x(x), local_y(cy));
  return true;
}


void Workspace::set_ime_preedit(const std::string& text, int cursor_bytes) {
  const int clamped = std::clamp(cursor_bytes, 0, static_cast<int>(text.size()));
  // 相同内容（尤其是 "" -> ""）不触发整窗重绘，避免 Wayland text-input-v3.done 引发无限重绘回路。
  if (ime_preedit_ == text && ime_preedit_cursor_ == clamped) return;
  full_repaint_ = true;
  ime_preedit_ = text;
  ime_preedit_cursor_ = clamped;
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
  if (ctx_.active() || menu_.open()) return false;
  if (active_focus_ && active_focus_->focus_visible() && active_focus_->ime_caret_rect(x, y, h)) {
    return true;
  }
  if (const Tab* gt = active(); gt && gt->content && gt->content->has_text_focus()) {
    return overlay_caret(*gt->content);
  }
  const Tab* t = active();
  if (!t || t->is_virtual() || zen_) return false;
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
  full_repaint_ = true;
  // 在窗口外松手时 X 不会把 ButtonRelease 发给我们，这些标志就永远挂着：
  // 之后每次点下去都被当成「继续拖」，界面看着完整却点哪都没反应。
  tab_drag_ = -1;
  tree_drag_ = false;
  tree_drag_path_.clear();
  side_drag_ = false;
  split_drag_ = false;
  panel_drag_ = false;
  ipython_drag_ = false;
  ipython_selecting_ = false;
  debug_toolbar_drag_ = false;
  md_scroll_drag_ = false;
  if (ipython_term_) ipython_term_->mouse_up();
  panel_.mouse_up();
  debug_out_.mouse_up();
  ed_scroll_drag_ = false;
  ed_hscroll_drag_ = false;
  for (Tab& tb : tabs_) {
    if (tb.content) tb.content->mouse_up();
  }
  dragging_ = false;
  block_drag_ = false;
  term_select_ = -1;
}


void Workspace::mouse_up(double x, double y) {
  if (!tree_drag_) tree_drag_path_.clear();
  if (md_scroll_drag_) {
    md_scroll_drag_ = false;
    full_repaint_ = true;
    return;
  }
  const bool plain_editor_up =
      (dragging_ || ed_scroll_drag_) && !prompt_.active() && !picker_.active() &&
      !find_.active() && !dialog_.active() && !search_view_.focus() &&
      !problems_view_.filter_focus() && !ipython_selecting_ && !panel_.selecting() &&
      !panel_.dragging_scrollbar() && !debug_out_.selecting() &&
      !debug_out_.dragging_scrollbar() && !debug_toolbar_drag_ && term_select_ < 0 &&
      tab_drag_ < 0 && !split_drag_ && !ipython_drag_ && !panel_drag_ && !side_drag_ &&
      !tree_drag_;
  if (plain_editor_up) {
    mark_region((split_on() && focus_right_ ? kRegSplit : kRegEditor) | kRegStatus);
  } else {
    full_repaint_ = true;
  }
  debug_toolbar_drag_ = false;
  // 无论从哪个早退分支离开 mouse_up，都必须清空拖拽源路径，防止单击释放后残留幽灵拖拽源。
  struct TreeDragClearGuard {
    bool& dragging;
    std::string& path;
    ~TreeDragClearGuard() {
      dragging = false;
      path.clear();
    }
  } tree_drag_clear{tree_drag_, tree_drag_path_};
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
  if (ipython_selecting_ && ipython_term_) {
    ipython_term_->mouse_up();
    ipython_selecting_ = false;
  }
  if (panel_.selecting() || panel_.dragging_scrollbar() || debug_out_.selecting() ||
      debug_out_.dragging_scrollbar()) {
    panel_.mouse_up();
    debug_out_.mouse_up();
    return;
  }
  sidebar_.mouse_up();
  for (Tab& tb : tabs_) {
    if (tb.content) tb.content->mouse_up();
  }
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
  if (ipython_drag_) {
    ipython_drag_ = false;
    layout_views();
    return;
  }
  if (panel_drag_) {
    panel_drag_ = false;
    layout_views();
    return;
  }
  if (ed_hscroll_drag_) {
    ed_hscroll_drag_ = false;
    dragging_ = false;
    block_drag_ = false;
    return;
  }
  if (ed_scroll_drag_) {
    ed_scroll_drag_ = false;
    dragging_ = false;
    block_drag_ = false;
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
      core::Vfs& v = vfs_ref();
      const std::string target = is_dir ? dst : v.parent_path(dst);
      const core::FileStat src_st = v.stat(tree_drag_path_);
      const bool inside_self = src_st.is_dir &&
                               (is_remote() ? v.path_inside(target, tree_drag_path_)
                                            : path_within(io_path(target), io_path(tree_drag_path_)));
      if (inside_self) {
        notify("不能把目录移动到它自己或子目录中");
      } else if (!v.same_path(target, tree_drag_path_) &&
                 !v.same_path(target, v.parent_path(tree_drag_path_))) {
        const std::string moved = v.join_path(target, v.filename(tree_drag_path_));
        if (!v.rename_path(tree_drag_path_, moved)) {
          notify("拖拽移动失败：" + v.filename(tree_drag_path_));
        } else {
          notify("已移动 " + v.filename(tree_drag_path_) + " → " + v.filename(target));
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


void Workspace::scroll_at(double x, double y, double rows, bool horizontal, bool shift,
                          bool precise) {
  last_x_ = x;
  last_y_ = y;
  if (prompt_.active() || picker_.active() || ref_popup_.active() || diff_peek_.active() ||
      dialog_.active() || menu_.open() || ctx_.active() || md_.visible()) {
    full_repaint_ = true;
    scroll(rows, horizontal, shift, precise);
    return;
  }
  if (!zen_ && !tab_wrap_ && inside(tab_viewport_, x, y)) {
    const double next_scroll = std::clamp(tab_scroll_ + rows * 60.0, 0.0, tab_max_scroll_);
    if (std::abs(next_scroll - tab_scroll_) > 0.01) {
      tab_scroll_ = next_scroll;
      mark_region(kRegTabs);
    }
    return;
  }
  scroll(rows, horizontal, shift, precise);
}


void Workspace::scroll(double rows, bool horizontal, bool shift, bool precise) {
  if (rows == 0) return;
  ScrollModel::PreciseScope precise_scope(precise);
  const Rect pbody_sc = panel_body();
  const bool over_panel = !zen_ && !pbody_sc.empty() && inside(pbody_sc, last_x_, last_y_);
  const bool in_editor_body =
      !picker_.active() && !ref_popup_.active() && !diff_peek_.active() &&
      !prompt_.active() && !dialog_.active() && !(!zen_ && menu_.open()) && !ctx_.active() &&
      !md_.visible() && !over_panel;
  if (in_editor_body && last_x_ >= editor_x_ && last_x_ < content_right_ &&
      last_y_ >= editor_top_ && last_y_ < work_bottom() - bottom_h_) {
    if (Tab* t = pane_tab_at(last_x_, last_y_)) {
      if (t->content && t->content->kind() != TabKind::Editor) {
        t->content->place(tab_pane_rect(*t));
        const bool img_horiz = t->is_image() ? (horizontal || shift) : horizontal;
        if (t->content->scroll(rows, img_horiz, false, static_cast<int>(last_x_),
                               static_cast<int>(last_y_))) {
          mark_region(t == active() ? kRegEditor : kRegSplit);
          return;
        }
      }
      if (horizontal) {
        if (!t->is_virtual()) {
          const double before_x = t->view->horizontal_scroll();
          t->view->scroll_horizontal(rows * lh_ * 2);
          if (std::abs(t->view->horizontal_scroll() - before_x) > 1e-6) full_repaint_ = true;
        }
        return;
      }
    }
  } else if (in_editor_body && horizontal) {
    return;
  }

  // 编辑区、差异视图及所有基于 ScrollModel 的侧栏/底栏列表直接消费浮点亚行增量；
  // 仅菜单/选择器/终端 PTY 回滚这类按整行步进的协议需要在此累计小数。
  auto discrete_rows = [&]() -> double {
    if (!precise && std::fabs(rows - std::round(rows)) < 1e-6) {
      discrete_scroll_accum_ = 0;
      return rows;
    }
    discrete_scroll_accum_ += rows;
    const int whole = static_cast<int>(discrete_scroll_accum_);
    if (whole == 0) return 0.0;
    discrete_scroll_accum_ -= whole;
    return static_cast<double>(whole);
  };

  if (ref_popup_.active()) {
    if (!horizontal) {
      full_repaint_ = true;
      ref_popup_.scroll(rows);
    }
    return;
  }
  if (diff_peek_.active()) {
    if (!horizontal) {
      full_repaint_ = true;
      diff_peek_.scroll(rows);
    }
    return;
  }
  if (picker_.active()) {
    if (horizontal && !shift) return;
    full_repaint_ = true;
    picker_.scroll(rows);
    return;
  }
  if (prompt_.active()) return;
  if (dialog_.active()) {
    if (horizontal && !shift) return;
    full_repaint_ = true;
    const double dr = discrete_rows();
    if (dr != 0) dialog_.scroll(dr);
    return;
  }
  if (!zen_ && menu_.open()) {
    if (horizontal && !shift) return;
    full_repaint_ = true;
    const double dr = discrete_rows();
    if (dr != 0 && menu_.hit(last_x_, last_y_)) menu_.scroll(dr);
    return;
  }
  if (ctx_.active()) {
    if (horizontal && !shift) return;
    full_repaint_ = true;
    const double dr = discrete_rows();
    if (dr != 0 && ctx_.hit(last_x_, last_y_)) ctx_.scroll(dr);
    return;
  }
  if (md_.visible()) {
    if (horizontal && !shift) return;
    full_repaint_ = true;
    if (md_.in_scratch(last_x_, last_y_)) md_.scroll(static_cast<int>(rows * lh_));
    return;
  }
  if (!zen_ && ipython_panel_open_ && !ipython_dock_rect_.empty() &&
      inside(ipython_dock_rect_, last_x_, last_y_)) {
    mark_region(kRegIpython);
    if (!data_dock_rect_.empty() && inside(data_dock_rect_, last_x_, last_y_)) {
      if (horizontal && !shift) return;
      data_panel_.scroll(rows);
      return;
    }
    if (ipython_term_ && !ipython_console_body_rect_.empty() &&
        inside(ipython_console_body_rect_, last_x_, last_y_)) {
      if (horizontal && !shift) return;
      const double dr = discrete_rows();
      if (dr != 0) ipython_term_->scroll(last_x_, last_y_, dr, shift);
    }
    return;
  }
  if (over_panel) {
    // 终端仅支持纵向历史回滚：触控板横向微漂移（horizontal && !shift）不能折算成垂直行滚动。
    if (horizontal && !shift) return;
    mark_region(kRegBottom);
    // 输出 / 问题 / 端口 / 调试控制台：不管面板停底部还是右侧，滚轮都归面板自己。
    if (problems_view_.visible()) {
      problems_view_.scroll(rows);
      return;
    }
    if (ports_view_.visible()) {
      ports_view_.scroll(rows);
      return;
    }
    const double dr = discrete_rows();
    if (dr == 0) return;
    if (term().visible()) {
      for (auto& tm : terms_) {
        if (tm->visible() && tm->scroll(last_x_, last_y_, dr, shift)) return;
      }
      return;
    }
    if (debug_out_.visible()) {
      debug_out_.scroll(dr);
      return;
    }
    if (panel_.visible()) {
      panel_.scroll(dr);
      return;
    }
    return;
  }
  const double side_min = sidebar_right_ ? content_right_ : (activity_hidden_ ? 0.0 : kActivityW);
  const double side_max =
      sidebar_right_ ? (activity_hidden_ ? static_cast<double>(w_) : activity_left()) : editor_x_;
  const bool in_side =
      !zen_ && sidebar_open_ && last_y_ >= menu_h() && last_x_ >= side_min && last_x_ < side_max;
  if (dispatch_panel_scroll(in_side, rows, horizontal, shift)) return;
  if (Tab* t = pane_tab_at(last_x_, last_y_)) {
    const unsigned pane_reg = (t == active()) ? kRegEditor : kRegSplit;
    if (t->content && t->content->kind() != TabKind::Editor) {
      t->content->place(tab_pane_rect(*t));
      const bool img_horiz = t->is_image() ? (horizontal || shift) : horizontal;
      if (t->content->scroll(rows, img_horiz, false, static_cast<int>(last_x_),
                             static_cast<int>(last_y_))) {
        mark_region(pane_reg);
      }
      return;
    }
    if (split_on()) mark_region(pane_reg);
    if (precise || std::fabs(rows - std::round(rows)) > 1e-6)
      t->view->scroll_precise(rows);
    else
      t->view->scroll_rows(static_cast<int>(rows));
  }
}


void Workspace::open_breadcrumb_dir(const std::string& dir) {
  core::Vfs& v = vfs_ref();
  if (!ws_stat(dir).is_dir) return;
  struct Entry {
    std::string name;
    std::string full;
    bool is_dir = false;
  };
  std::vector<Entry> entries;
  for (const core::DirEntry& de : v.list_dir(dir)) {
    if (de.name.empty() || de.name == ".git") continue;
    entries.push_back({de.name, ws_join(dir, de.name), de.dir});
  }
  std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
    if (a.is_dir != b.is_dir) return a.is_dir;
    return a.name < b.name;
  });
  std::vector<Picker::Item> items;
  const std::string abs_dir = ws_abs(dir);
  if (!root_dir_.empty() && !ws_same(abs_dir, root_dir_)) {
    const std::string pstr = ws_parent(abs_dir);
    if (!pstr.empty() && !ws_same(pstr, abs_dir)) {
      items.push_back({"..", "上一级目录", [this, pstr] { open_breadcrumb_dir(pstr); }});
    }
  }
  for (const Entry& e : entries) {
    if (e.is_dir) {
      items.push_back({e.name + "/", "目录", [this, full = e.full] { open_breadcrumb_dir(full); }});
    } else {
      items.push_back({e.name, "", [this, full = e.full] { open_or_focus_ui(full); }});
    }
  }
  const std::string title = ws_filename(abs_dir);
  picker_.open(title.empty() ? dir : title, std::move(items));
}


void Workspace::clear_panel_hover() {
  sidebar_.mouse_move(-1, -1);
  if (search_view_.visible()) search_view_.mouse_move(-1, -1);
  scm_.mouse_move(-1, -1);
  debug_panel_.mouse_move(-1, -1);
  data_panel_.mouse_move(-1, -1);
  outline_.mouse_move(-1, -1);
  remote_panel_.clear_hover();
  problems_view_.mouse_move(-1, -1);
  hot_tab_ = -1;
  hot_breadcrumb_ = -1;
  hot_bottom_hit_ = -1;
  hot_term_row_ = -1;
  hot_ipython_btn_ = 0;
  hot_ipy_tab_ = -1;
  hot_ipy_new_ = false;
  hot_debug_toolbar_ = -1;
  if (ipython_term_) ipython_term_->mouse_move(-1, -1);
}

bool Workspace::dispatch_panel_scroll(bool in_side, double rows, bool horizontal, bool shift) {
  auto handle_vert = [&](auto& panel, bool hit, unsigned reg) -> bool {
    if (!hit) return false;
    if (horizontal && !shift) return true;
    mark_region(reg);
    panel.scroll(rows);
    return true;
  };
  if (handle_vert(search_view_, in_side && search_view_.visible(), kRegSidebar)) return true;
  if (handle_vert(debug_panel_, in_side && debug_panel_.visible(), kRegSidebar)) return true;
  if (handle_vert(outline_, in_side && outline_.visible(), kRegSidebar)) return true;
  if (handle_vert(remote_panel_, in_side && remote_panel_.visible(), kRegSidebar)) return true;
  if (handle_vert(scm_, in_side && scm_.visible(), kRegSidebar)) return true;
  if (handle_vert(sidebar_, in_side && sidebar_.visible(), kRegSidebar)) return true;
  if (handle_vert(problems_view_, problems_view_.visible() &&
                                      last_y_ >= work_bottom() - problems_view_.height() &&
                                      last_y_ < work_bottom(),
                  kRegBottom)) {
    return true;
  }
  if (handle_vert(ports_view_, ports_view_.visible() &&
                                   last_y_ >= work_bottom() - ports_view_.height() &&
                                   last_y_ < work_bottom(),
                  kRegBottom)) {
    return true;
  }
  return false;
}

FocusTarget* Workspace::focus_target_for(FocusArea target) {
  const size_t idx = static_cast<size_t>(target);
  if (idx == 0 || idx >= focus_targets_.size()) return nullptr;
  if (focus_targets_[idx]) return focus_targets_[idx].get();

  class FnFocusTarget final : public FocusTarget {
   public:
    FnFocusTarget(std::function<bool()> vis, std::function<void()> lost,
                  std::function<bool(const KeyEvent&)> key,
                  std::function<bool(std::string_view)> text,
                  std::function<bool(int&, int&, int&)> caret)
        : vis_(std::move(vis)),
          lost_(std::move(lost)),
          key_(std::move(key)),
          text_(std::move(text)),
          caret_(std::move(caret)) {}
    bool focus_visible() const override { return vis_ ? vis_() : false; }
    void on_focus_lost() override {
      if (lost_) lost_();
    }
    bool handle_key(const KeyEvent& ev) override { return key_ ? key_(ev) : false; }
    bool handle_text(std::string_view s) override { return text_ ? text_(s) : false; }
    bool ime_caret_rect(int& x, int& y, int& h) const override {
      return caret_ ? caret_(x, y, h) : false;
    }

   private:
    std::function<bool()> vis_;
    std::function<void()> lost_;
    std::function<bool(const KeyEvent&)> key_;
    std::function<bool(std::string_view)> text_;
    std::function<bool(int&, int&, int&)> caret_;
  };

  auto caret_from = [](const auto& control, int& x, int& y, int& h) -> bool {
    double px = 0, py = 0, ph = 0;
    if (!control.caret_view_rect(px, py, ph)) return false;
    x = static_cast<int>(std::lround(px));
    y = static_cast<int>(std::lround(py + ph));
    h = static_cast<int>(std::lround(ph));
    return true;
  };

  switch (target) {
    case FocusArea::Sidebar:
      focus_targets_[idx] = std::make_unique<FnFocusTarget>(
          [this] { return sidebar_.visible() && !zen_; },
          [this] { sidebar_.set_focused(false); },
          nullptr,
          [this](std::string_view s) {
            sidebar_.jump_to_letter(s);
            return true;
          },
          nullptr);
      break;
    case FocusArea::SearchView:
      focus_targets_[idx] = std::make_unique<FnFocusTarget>(
          [this] { return search_view_.visible() && search_view_.focus(); },
          [this] { search_view_.set_focus(false); },
          [this](const KeyEvent& ev) {
            if (ev.key == Key::Escape) {
              side_tab_ = SideTab::Explorer;
              set_focus(FocusArea::Editor);
              layout_views();
              return true;
            }
            if (ev.key == Key::Enter && ev.ctrl && ev.alt && !ev.shift && !ev.super) {
              replace_in_sidebar();
              return true;
            }
            if (ev.key == Key::Enter) {
              if (search_view_.replace_field_focused() && !ev.ctrl && !ev.alt && !ev.shift) {
                replace_one_in_sidebar();
                return true;
              }
              const int selected = search_view_.selected_hit();
              if (selected >= 0)
                open_search_hit(selected);
              else
                run_sidebar_search();
              return true;
            }
            if (search_view_.key(ev)) {
              if (search_view_.take_options_changed()) run_sidebar_search();
              return true;
            }
            return false;
          },
          [this](std::string_view s) {
            search_view_.text(std::string(s));
            if (search_view_.take_options_changed()) run_sidebar_search();
            return true;
          },
          [this, caret_from](int& x, int& y, int& h) {
            return caret_from(search_view_, x, y, h);
          });
      break;
    case FocusArea::ScmCommit:
      focus_targets_[idx] = std::make_unique<FnFocusTarget>(
          [this] { return scm_.visible() && scm_.commit_focused(); },
          [this] { scm_.clear_focus(); },
          [this](const KeyEvent& ev) {
            const char sc =
                ev.code >= 'A' && ev.code <= 'Z' ? static_cast<char>(ev.code - 'A' + 'a') : ev.code;
            if ((ev.ctrl || ev.super) && !ev.alt) {
              if (sc == 'a') {
                scm_.select_all_commit();
                return true;
              }
              if (sc == 'c') {
                std::string txt;
                if (scm_.copy_commit_text(txt) && clipboard_) clipboard_->set(txt);
                return true;
              }
              if (sc == 'x') {
                std::string txt;
                if (scm_.cut_commit_text(txt) && clipboard_) clipboard_->set(txt);
                return true;
              }
              if (sc == 'v') {
                if (clipboard_) {
                  std::string raw = clipboard_->get();
                  std::string clean;
                  clean.reserve(raw.size());
                  for (size_t i = 0; i < raw.size(); ++i) {
                    if (raw[i] == '\r') {
                      if (i + 1 < raw.size() && raw[i + 1] == '\n') continue;
                      clean.push_back('\n');
                    } else {
                      clean.push_back(raw[i]);
                    }
                  }
                  scm_.text(clean);
                }
                return true;
              }
            }
            return scm_.key(ev);
          },
          [this](std::string_view s) {
            scm_.text(std::string(s));
            return true;
          },
          [this, caret_from](int& x, int& y, int& h) { return caret_from(scm_, x, y, h); });
      break;
    case FocusArea::DataSearch:
      focus_targets_[idx] = std::make_unique<FnFocusTarget>(
          [this] {
            return data_panel_.visible() && data_panel_.page() == DataPanel::Page::Variables &&
                   data_panel_.filter_focused();
          },
          [this] { data_panel_.set_filter_focus(false); },
          [this](const KeyEvent& ev) {
            if (ev.key == Key::Escape) {
              data_panel_.set_filter_focus(false);
              set_focus(FocusArea::Ipython);
              return true;
            }
            if (ev.key == Key::Enter) {
              data_panel_.set_filter_focus(false);
              set_focus(FocusArea::Ipython);
              return true;
            }
            if (ev.key == Key::Backspace) {
              data_panel_.filter_backspace();
              return true;
            }
            if (ev.ctrl || ev.alt || ev.super) return false;
            return true;  // 其余按键不泄漏到后台编辑器
          },
          [this](std::string_view s) {
            data_panel_.filter_append(s);
            return true;
          },
          [this](int& x, int& y, int& h) {
            double cx = 0, cy = 0, ch = 0;
            if (!data_panel_.filter_caret_rect(cx, cy, ch)) return false;
            x = static_cast<int>(std::lround(cx));
            y = static_cast<int>(std::lround(cy));
            h = static_cast<int>(std::lround(ch));
            return true;
          });
      break;
    case FocusArea::Terminal:
      focus_targets_[idx] = std::make_unique<FnFocusTarget>(
          [this] { return term().visible() && !zen_; },
          nullptr,
          nullptr,
          [this](std::string_view s) {
            if (input_term().search_open())
              input_term().search_text(s);
            else
              input_term().text(s);
            return true;
          },
          [this](int& x, int& y, int& h) {
            const Rect cr = input_term().cursor_rect();
            if (cr.empty()) return false;
            x = static_cast<int>(std::lround(cr.x));
            y = static_cast<int>(std::lround(cr.bottom()));
            h = static_cast<int>(std::lround(cr.h));
            return true;
          });
      break;
    case FocusArea::Repl:
      focus_targets_[idx] = std::make_unique<FnFocusTarget>(
          [this] { return repl_on_ && panel_.visible(); },
          nullptr,
          nullptr,
          [this](std::string_view s) {
            if (const Tab* t = active(); t && t->is_virtual()) return false;
            repl_input_ += std::string(s);
            lsp_dirty_ = true;
            return true;
          },
          nullptr);
      break;
    case FocusArea::Ipython:
      focus_targets_[idx] = std::make_unique<FnFocusTarget>(
          [this] {
            return ipython_term_ && ipython_panel_open_ && !zen_ && ipython_term_->visible();
          },
          [this] {
            if (ipython_term_) ipython_term_->set_focused(false);
          },
          nullptr,
          [this](std::string_view s) {
            if (!ipython_term_) return false;
            if (ipython_term_->search_open()) {
              ipython_term_->search_text(s);
            } else {
              ipython_term_->text(s);
              if (!s.empty()) schedule_ipython_completion();
            }
            return true;
          },
          [this](int& x, int& y, int& h) {
            if (!ipython_term_) return false;
            const Rect cr = ipython_term_->cursor_rect();
            if (cr.empty()) return false;
            x = static_cast<int>(std::lround(cr.x));
            y = static_cast<int>(std::lround(cr.bottom()));
            h = static_cast<int>(std::lround(cr.h));
            return true;
          });
      break;
    case FocusArea::ProblemsFilter:
      focus_targets_[idx] = std::make_unique<FnFocusTarget>(
          [this] { return problems_view_.visible() && problems_view_.filter_focus(); },
          [this] { problems_view_.clear_focus(); },
          [this](const KeyEvent& ev) {
            if (ev.key == Key::Escape) {
              set_focus(FocusArea::Editor);
              return true;
            }
            return problems_view_.filter_key(ev);
          },
          [this](std::string_view s) {
            problems_view_.filter_text(s);
            return true;
          },
          [this, caret_from](int& x, int& y, int& h) {
            return caret_from(problems_view_, x, y, h);
          });
      break;
    case FocusArea::ProblemsList:
      focus_targets_[idx] = std::make_unique<FnFocusTarget>(
          [this] { return problems_view_.visible() && problems_view_.list_focus(); },
          [this] { problems_view_.clear_focus(); },
          [this](const KeyEvent& ev) {
            int row = -1;
            if (problems_view_.list_key(ev, row)) {
              if (row >= 0) open_problem(row);
              return true;
            }
            return false;
          },
          nullptr,
          nullptr);
      break;
    case FocusArea::GitLogFilter:
      focus_targets_[idx] = std::make_unique<FnFocusTarget>(
          [this] {
            const Tab* gt = active();
            return gt && gt->content && gt->content->has_text_focus();
          },
          [this] {
            for (Tab& tb : tabs_) {
              if (tb.content) tb.content->clear_focus();
            }
          },
          nullptr,
          nullptr,
          [this, caret_from](int& x, int& y, int& h) {
            const Tab* gt = active();
            return gt && gt->content && caret_from(*gt->content, x, y, h);
          });
      break;
    case FocusArea::DebugConsole:
      focus_targets_[idx] = std::make_unique<FnFocusTarget>(
          [this] { return debug_out_.visible() && !zen_; }, nullptr,
          [this](const KeyEvent& ev) {
            if (ev.key >= Key::F1 && ev.key <= Key::F12 && !ev.ctrl && !ev.alt && !ev.shift)
              return false;  // F5/F10/F11 等全局调试键仍可用
            if (ev.key == Key::Escape) {
              set_focus(FocusArea::Editor);
              return true;
            }
            if (ev.key == Key::Enter) {
              submit_debug_command();
              return true;
            }
            if (ev.key == Key::Backspace) {
              if (!debug_input_.empty()) {
                size_t cut = debug_input_.size() - 1;
                while (cut > 0 && (static_cast<unsigned char>(debug_input_[cut]) & 0xC0) == 0x80)
                  --cut;
                debug_input_.erase(cut);
                lsp_dirty_ = true;
              }
              return true;
            }
            if (ev.key == Key::Up) {
              if (!debug_input_history_.empty()) {
                if (debug_input_hist_ < 0)
                  debug_input_hist_ = static_cast<int>(debug_input_history_.size()) - 1;
                else
                  debug_input_hist_ = std::max(0, debug_input_hist_ - 1);
                debug_input_ = debug_input_history_[static_cast<size_t>(debug_input_hist_)];
                lsp_dirty_ = true;
              }
              return true;
            }
            if (ev.key == Key::Down) {
              if (debug_input_hist_ >= 0) {
                if (debug_input_hist_ + 1 >= static_cast<int>(debug_input_history_.size())) {
                  debug_input_hist_ = -1;
                  debug_input_.clear();
                } else {
                  ++debug_input_hist_;
                  debug_input_ = debug_input_history_[static_cast<size_t>(debug_input_hist_)];
                }
                lsp_dirty_ = true;
              }
              return true;
            }
            if (ev.ctrl || ev.super) {
              const char sc =
                  ev.code >= 'A' && ev.code <= 'Z' ? static_cast<char>(ev.code - 'A' + 'a')
                                                   : ev.code;
              if (sc == 'v' && clipboard_) {
                std::string pasted = clipboard_->get();
                pasted.erase(std::remove(pasted.begin(), pasted.end(), '\r'), pasted.end());
                for (char& ch : pasted)
                  if (ch == '\n') ch = ' ';
                debug_input_ += pasted;
                lsp_dirty_ = true;
              } else if (sc == 'u') {
                debug_input_.clear();
                lsp_dirty_ = true;
              } else if (sc == 'a') {
                debug_input_.clear();
                lsp_dirty_ = true;
              }
              return true;
            }
            if (ev.alt) return false;
            // 普通字符由 text() 送入；这里吃掉按键避免泄漏到编辑器。
            return true;
          },
          [this](std::string_view s) {
            debug_input_ += std::string(s);
            lsp_dirty_ = true;
            return true;
          },
          [this](int& x, int& y, int& h) {
            if (debug_input_caret_.empty()) return false;
            x = static_cast<int>(std::lround(debug_input_caret_.x));
            y = static_cast<int>(std::lround(debug_input_caret_.bottom()));
            h = static_cast<int>(std::lround(debug_input_caret_.h));
            return true;
          });
      break;
    case FocusArea::Editor:
      break;
  }
  return focus_targets_[idx].get();
}

void Workspace::set_focus(FocusArea target) {
  output_focused_ = false;
  ports_focused_ = false;
  if (active_focus_ && target != focus_area_) active_focus_->on_focus_lost();
  focus_area_ = target;
  if (target != FocusArea::Ipython &&
      (ipy_comp_active_ || ipy_comp_pending_ || ipy_comp_waiting_))
    close_ipython_completion();
  active_focus_ = focus_target_for(target);
  sidebar_.set_focused(target == FocusArea::Sidebar);
  // 若有绕过 set_focus 直接聚焦的遗留状态，切换时兜底同步一次清理。
  if (target != FocusArea::ScmCommit) scm_.clear_focus();
  if (target != FocusArea::SearchView) search_view_.set_focus(false);
  if (target != FocusArea::DataSearch) data_panel_.set_filter_focus(false);
  if (target != FocusArea::ProblemsFilter && target != FocusArea::ProblemsList) {
    problems_view_.clear_focus();
  }
  if (target != FocusArea::GitLogFilter) {
    for (Tab& tb : tabs_) {
      if (tb.content) tb.content->clear_focus();
    }
  }
  sync_term_focus();
}


void Workspace::focus_cycle(int dir) {
  std::vector<int> order{0};
  if (sidebar_.visible()) order.push_back(1);
  if (term().visible()) order.push_back(2);
  if (ipython_panel_open_ && ipython_term_ && ipython_term_->visible()) order.push_back(3);
  const int cur = ipython_focused() ? 3 : (term_focused() ? 2 : (sidebar_focused() ? 1 : 0));
  size_t idx = 0;
  for (size_t i = 0; i < order.size(); ++i) {
    if (order[i] == cur) idx = i;
  }
  const size_t step = dir > 0 ? 1 : order.size() - 1;
  const int next = order[(idx + step) % order.size()];
  set_focus(next == 3 ? FocusArea::Ipython
                      : (next == 2 ? FocusArea::Terminal
                                   : (next == 1 ? FocusArea::Sidebar : FocusArea::Editor)));
  if (next == 1) sidebar_.focus_row();
  lsp_dirty_ = true;
}

bool Workspace::handle_terminal_key(Terminal& tm, const KeyEvent& ev_in, bool is_ipython) {
  KeyEvent ev = ev_in;
  if (tm.search_open()) {
    if ((ev.ctrl || ev.super) && !ev.shift && (ev.code == 'f' || ev.code == 'F')) {
      tm.close_search();
      key_eaten_ = true;
      return true;
    }
    KeyEvent sev = ev;
    if (sev.super) sev.ctrl = true;
    if (tm.search_key(sev)) {
      key_eaten_ = true;
      return true;
    }
  }
  if (is_ipython && ev.ctrl && !ev.shift && !ev.alt && !ev.super &&
      (ev.code == 'v' || ev.code == 'V') && clipboard_) {
    // Windows 的 IPython 使用 --simple-prompt，没有 prompt_toolkit 的 Ctrl+V 粘贴；统一走终端粘贴。
    tm.send_paste(clipboard_->get());
    key_eaten_ = true;
    return true;
  }
  if (is_ipython && ev.key == Key::Escape) {
    if (tm.search_open()) tm.close_search();
    set_focus(FocusArea::Editor);
    key_eaten_ = true;
    return true;
  }
  if (ev.super) {
    if (ev.code == '`') {
      if (ev.shift)
        term_new_tab();
      else
        toggle_terminal();
      key_eaten_ = true;
      return true;
    }
    if (!is_ipython && ev.shift && ev.code == '5') {
      toggle_term_split();
      key_eaten_ = true;
      return true;
    }
    if (ev.code == 'c' || ev.code == 'C') {
      const std::string sel = tm.selection_text();
      if (!sel.empty() && clipboard_) {
        clipboard_->set(sel);
        if (!is_ipython) notify("已复制终端选区");
      }
      key_eaten_ = true;
      return true;  // Cmd+C 只复制选区，绝不当成 Ctrl+C 发 SIGINT 给 PTY
    }
    if (ev.code == 'v' || ev.code == 'V') {
      if (clipboard_) tm.send_paste(clipboard_->get());
      key_eaten_ = true;
      return true;
    }
    if (ev.code == 'f' || ev.code == 'F') {
      tm.open_search();
      key_eaten_ = true;
      return true;
    }
    if (ev.key == Key::Backspace) {
      tm.text("\x15");  // Cmd+Delete -> Ctrl+U (VKILL) 删除整行输入
      key_eaten_ = true;
      return true;
    }
    if (!tm.alt_screen() && !ev.shift && !ev.alt) {
      if (ev.key == Key::Left) {
        tm.text("\x01");
        key_eaten_ = true;
        return true;
      }
      if (ev.key == Key::Right) {
        tm.text("\x05");
        key_eaten_ = true;
        return true;
      }
    }
    const char lc = static_cast<char>(std::tolower(static_cast<unsigned char>(ev.code)));
    if (lc == 'z' || lc == 'y' || lc == 'x' || lc == 'a' || lc == 'd' || lc == 'l' ||
        lc == '/') {
      key_eaten_ = true;
      return true;
    }
    ev.ctrl = true;
  }
  if (ev.ctrl && ev.code == '`') {
    if (ev.shift)
      term_new_tab();
    else
      toggle_terminal();
    key_eaten_ = true;
    return true;
  }
  if (is_ipython && ev.ctrl && ev.shift && (ev.code == 'x' || ev.code == 'X')) {
    toggle_ipython_panel();
    key_eaten_ = true;
    return true;
  }
  if (ev.ctrl && !ev.shift && (ev.code == 'f' || ev.code == 'F')) {
    if (tm.search_open())
      tm.close_search();
    else
      tm.open_search();
    key_eaten_ = true;
    return true;
  }
  if (ev.ctrl && ev.shift && (ev.code == 'v' || ev.code == 'V')) {
    if (clipboard_) tm.send_paste(clipboard_->get());
    key_eaten_ = true;
    return true;
  }
  if (ev.ctrl && ev.shift && (ev.code == 'c' || ev.code == 'C')) {
    const std::string sel = tm.selection_text();
    if (!sel.empty() && clipboard_) clipboard_->set(sel);
    key_eaten_ = true;
    return true;
  }
  if (is_ipython && ev.key == Key::Enter && ev.shift && !ev.ctrl && !ev.alt) {
    KeyEvent submit;
    submit.key = Key::Enter;
    close_ipython_completion();
    tm.key(submit);
    key_eaten_ = true;
    return true;
  }
  const bool keep_global_f =
      is_ipython ? (ev.key == Key::F1 || ev.key == Key::F6)
                 : ((ev.key == Key::F1 || ev.key == Key::F6) ||
                    (!tm.alt_screen() && ev.key >= Key::F1 && ev.key <= Key::F12));
  const bool is_palette = ev.ctrl && (ev.code == 'p' || ev.code == 'P');
  if (!keep_global_f && !is_palette && !(ev.ctrl && ev.code == 's')) {
    tm.key(ev);
    if (is_ipython) {
      if (ev.key == Key::Backspace) schedule_ipython_completion();
      if (ev.key == Key::Enter) close_ipython_completion();
    }
    if (ev.key != Key::Unknown || ev.ctrl || ev.alt) key_eaten_ = true;
    return true;
  }
  return false;
}

void Workspace::add_status_bar_hit(const Rect& rect, double pad_x, int cursor,
                                   std::function<void()> on_click) {
  if (rect.empty() || !on_click) return;
  status_bar_hits_.push_back(StatusBarHit{rect, pad_x, cursor, std::move(on_click)});
}

void Workspace::rebuild_status_bar_hits() {
  status_bar_hits_.clear();
  add_status_bar_hit(status_remote_rect_, 0.0, 4, [this] {
    if (on_remote_action) on_remote_action();
  });
  add_status_bar_hit(status_git_rect_, 0.0, 4, [this] { show_branch_picker(); });
  add_status_bar_hit(status_git_graph_rect_, 0.0, 4, [this] { open_git_log(); });
  add_status_bar_hit(status_cmake_project_rect_, 0.0, 4,
                     [this] { open_cmake_project_menu(status_cmake_project_rect_); });
  add_status_bar_hit(status_cmake_build_rect_, 0.0, 4,
                     [this] { open_cmake_build_menu(status_cmake_build_rect_); });
  add_status_bar_hit(status_cmake_debug_rect_, 0.0, 4,
                     [this] { open_cmake_debug_menu(status_cmake_debug_rect_); });
  add_status_bar_hit(status_cmake_type_rect_, 0.0, 4,
                     [this] { open_cmake_type_menu(status_cmake_type_rect_); });
  add_status_bar_hit(status_cmake_action_build_rect_, 0.0, 4, [this] {
    if (process_running())
      stop_process();
    else
      build_project();
  });
  add_status_bar_hit(status_cmake_action_debug_rect_, 0.0, 4,
                     [this] { debug_start_or_continue(); });
  add_status_bar_hit(status_csv_toggle_rect_, 0.0, 4, [this] { csv_toggle_active(); });
  add_status_bar_hit(status_python_rect_, 0.0, 4,
                     [this] { open_python_interpreter_menu(status_python_rect_); });
  add_status_bar_hit(status_lsp_rect_, 0.0, 4, [this] { toggle_problems(); });
  add_status_bar_hit(status_lsp_down_rect_, 0.0, 4, [this] {
    if (Tab* t = active(); t && t->view && t->view->lang() == core::Lang::Python) {
      restart_python_lsp();
      notify("正在重启 Python 语言服务器…");
    } else {
      show_commands();
    }
  });

  Tab* t = active();
  if (!t || t->is_virtual()) return;
  add_status_bar_hit(t->view->status_ln_rect(), 6.0, 4, [this] { show_goto_line(); });
  const Rect indent_r = t->view->status_indent_rect();
  add_status_bar_hit(indent_r, 6.0, 4, [this, indent_r] {
    auto pick = [this](int n) {
      settings_.set_indent(n);
      apply_settings_now();
      save_settings();
      for (Tab& tb : tabs_) tb.view->set_indent_width(n);
    };
    ctx_.open(last_x_ - 40, indent_r.y - 92, {{"缩进 2 个空格", [pick] { pick(2); }},
                                              {"缩进 4 个空格", [pick] { pick(4); }},
                                              {"缩进 8 个空格", [pick] { pick(8); }}});
  });
  const Rect enc_r = t->view->status_encoding_rect();
  add_status_bar_hit(enc_r, 6.0, 4, [this, enc_r] {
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
    if (Tab* cur = active(); cur && cur->doc->encoding() == "UTF-8") {
      const bool remove = cur->doc->has_utf8_bom();
      items.push_back({remove ? "移除 UTF-8 BOM" : "保留 UTF-8 BOM", [this] {
                         if (Tab* current = active()) {
                           current->doc->set_utf8_bom(!current->doc->has_utf8_bom());
                           lsp_dirty_ = true;
                         }
                       }});
    }
    ctx_.open(last_x_ - 60, enc_r.y - 100, std::move(items));
  });
  const Rect eol_r = t->view->status_eol_rect();
  add_status_bar_hit(eol_r, 6.0, 4, [this, eol_r] {
    auto set_eol = [this](const char* eol) {
      if (Tab* tb = active()) {
        tb->doc->set_eol(eol);
        lsp_dirty_ = true;
      }
    };
    ctx_.open(last_x_ - 40, eol_r.y - 92, {{"LF（\\n）", [set_eol] { set_eol("\n"); }},
                                           {"CRLF（\\r\\n）", [set_eol] { set_eol("\r\n"); }}});
  });
  const Rect lang_r = t->view->status_lang_rect();
  add_status_bar_hit(lang_r, 6.0, 4, [this, lang_r] {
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
    ctx_.open(last_x_ - 120, lang_r.y - 300, std::move(lang_items));
  });
}

bool Workspace::handle_status_bar_click(double x, double y) {
  if (win_status_h() <= 0 || y < work_bottom() || y >= h_) return false;
  rebuild_status_bar_hits();
  for (const StatusBarHit& h : status_bar_hits_) {
    if (x >= h.rect.x - h.pad_x && x <= h.rect.right() + h.pad_x &&
        y >= h.rect.y && y <= h.rect.bottom()) {
      last_x_ = x;
      h.on_click();
      return true;
    }
  }
  if (Tab* t = active(); t && t->content && t->content->click_status_info()) {
    if (x >= editor_x_ && x <= editor_x_ + 260.0) {
      t->content->place(tab_pane_rect(*t));
      full_repaint_ = true;
    }
  }
  // 恒定吞掉底栏区域所有未命中点击，严禁穿透到编辑区。
  return true;
}

}  // namespace ui
