#pragma once

#include <cmath>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/retained.h"
#include "ui/scroll_model.h"
#include "ui/theme.h"

namespace ui {

class Clipboard;

/// 底部“问题”面板：按文件分组展示（对标 VS Code Problems 树），点击分组头折叠，
/// 点击诊断行跳转到对应位置并展开/收起长错误全文。
class Problems {
 public:
  struct Row {
    std::string path;
    std::string name;
    int row = 0;
    int col = 0;
    int severity = 1;
    std::string message;
    /// LSP 原始 UTF-16 列；编译诊断为 -1，点击时无需再次换算。
    int character = -1;
    bool operator==(const Row&) const = default;
  };

  static constexpr double kHeight = 220;
  static constexpr double kHeaderH = 30;
  static constexpr double kFilterH = 32;

  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void resize(Rect area);
  void set_visible(bool on) {
    if (visible_ != on) ++ui_rev_;
    visible_ = on;
    if (!on) clear_focus();
  }
  bool visible() const { return visible_; }
  uint64_t revision() const { return rev_mix(ui_rev_, scroll_.rev); }
  void set_clipboard(Clipboard* clipboard) { clipboard_ = clipboard; }
  /// 有底部标签栏时代管标题，隐藏自己那一条标题栏。
  void set_show_header(bool v) {
    show_header_ = v;
    header_h_ = v ? kHeaderH : 0;
    filter_h_ = v ? 0 : kFilterH;
  }
  double height() const { return visible_ ? kHeight : 0; }
  void set_rows(std::vector<Row> rows);
  const std::vector<Row>& rows() const { return rows_; }
  /// 在已按路径、行、列排序的诊断里选择下一个错误/警告，到末尾后循环。
  static int next_problem(const std::vector<Row>& rows, const std::string& path,
                          int row, int col, int direction);
  /// 筛选后的第 i 条诊断（mouse_down 返回值与 Workspace 跳转都用这套下标）。
  const Row& row_for(int i) const;
  int shown_count() const { return static_cast<int>(shown_.size()); }
  void clear();

  /// 标题/工具栏右侧的圆角筛选框：只留名字/路径/消息里含这段文字的诊断。
  Rect filter_rect() const;
  bool filter_focus() const { return filter_focus_; }
  void set_filter_focus(bool v) {
    if (filter_focus_ != v) ++ui_rev_;
    filter_focus_ = v;
    if (v) list_focus_ = false;
    if (!v) filter_dragging_ = false;
  }
  void clear_focus();
  const std::string& filter() const { return filter_; }
  void filter_text(std::string_view s);
  bool filter_key(const KeyEvent& ev);
  void filter_backspace();
  void filter_clear();
  void filter_mouse_down(double x, bool shift = false);
  void filter_mouse_move(double x);
  void filter_mouse_up();
  bool caret_view_rect(double& x, double& y, double& h) const;

  bool list_focus() const { return list_focus_; }
  /// 当前选中的诊断下标（对应 `shown_` / `row_for()`，无选中时为 -1）。
  int selected_row() const { return selected_row_; }
  /// 当前展开显示多行全文的诊断下标（无展开时为 -1）。
  int expanded_row() const { return expanded_row_; }
  /// 返回是否吃掉按键；回车通过 open_row 返回要打开的诊断下标（`shown_`）。
  bool list_key(const KeyEvent& ev, int& open_row);

  void draw(Painter& p, const Theme& t);
  void draw_filter(Painter& p, const Theme& t);
  void mouse_move(double x, double y);
  void scroll(double rows);
  bool animating() const { return scroll_.animating(); }
  void set_anim_dt_ms(double dt_ms) { scroll_.set_dt_ms(dt_ms); }
  void set_smooth_scroll(bool on) {
    scroll_.smooth_enabled = on;
    if (!on) scroll_.reset(scroll_.pos);
  }
  /// 返回被点中的诊断下标（对应 `shown_`）；点击分组头折叠或未命中返回 -1。
  int mouse_down(double x, double y);

 private:
  /// 扁平展示节点：要么是可折叠的文件分组头，要么是缩进其下的单条诊断。
  struct DisplayItem {
    bool is_group = false;
    int shown_index = -1;     // 非分组节点对应 shown_ 下标
    int group_count = 0;      // 分组节点包含的诊断数
    std::string group_key;    // 分组唯一键（path 或 name）
    std::string group_name;   // 文件名
    std::string group_dir;    // 父目录简称（紧跟文件名后展示）
  };

  int display_at(double y) const;
  int display_index_of_shown(int shown_idx) const;
  double item_height_for(int display_idx) const;
  double total_content_height() const;
  double msg_width_for(const Row& row, double right_edge) const;
  int visible_rows() const;
  void ensure_selected_visible();
  void rebuild_shown(bool reset_scroll = true);
  void rebuild_display_items();
  double measure(std::string_view text) const;
  size_t filter_offset_at(double x) const;
  bool filter_has_selection() const { return filter_cursor_ != filter_anchor_; }
  void filter_selection(size_t& begin, size_t& end) const;
  void filter_replace_selection(std::string_view text);
  void filter_move_cursor(size_t pos, bool selecting);
  double list_top() const { return area_.y + header_h_ + filter_h_; }
  double row_h() const { return std::max(lh_, std::round(lh_ * 1.32)); }
  double filter_pad_left() const { return 28.0; }
  double filter_pad_right() const { return 8.0; }

  Rect area_;
  std::vector<Row> rows_;
  std::vector<int> shown_;
  std::vector<DisplayItem> display_;
  std::unordered_set<std::string> collapsed_;
  int file_count_ = 0;
  int selected_row_ = -1;
  int expanded_row_ = -1;
  int hot_display_ = -1;
  std::string filter_;
  size_t filter_cursor_ = 0;
  size_t filter_anchor_ = 0;
  double filter_scroll_ = 0;
  bool filter_dragging_ = false;
  Clipboard* clipboard_ = nullptr;
  bool filter_focus_ = false;
  bool list_focus_ = false;
  bool visible_ = false;
  uint64_t ui_rev_ = 0;
  bool show_header_ = true;
  double header_h_ = kHeaderH;
  double filter_h_ = 0;
  ScrollModel scroll_;
  double adv_ = 9;
  double adv_wide_ = 16;
  double lh_ = 20;
};

}  // namespace ui
