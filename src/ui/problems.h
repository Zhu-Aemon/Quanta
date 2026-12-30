#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/retained.h"
#include "ui/scroll_model.h"
#include "ui/theme.h"

namespace ui {

class Clipboard;

/// 底部“问题”面板：把各文件里的诊断汇成一列，点一行跳过去。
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
  static constexpr double kHeaderH = 26;
  static constexpr double kFilterH = 24;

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
  /// 有底部标签栏时代管标题，隐藏自己那一条。
  void set_show_header(bool v) {
    show_header_ = v;
    header_h_ = v ? kHeaderH : 0;
    // 标题条被底部标签栏接管时，筛选框自己占一行
    filter_h_ = v ? 0 : kFilterH;
  }
  double height() const { return visible_ ? kHeight : 0; }
  void set_rows(std::vector<Row> rows);
  const std::vector<Row>& rows() const { return rows_; }
  /// 在已按路径、行、列排序的诊断里选择下一个错误/警告，到末尾后循环。
  static int next_problem(const std::vector<Row>& rows, const std::string& path,
                          int row, int col, int direction);
  /// 筛选后的第 i 行（mouse_down 与绘制都用这套下标）。
  const Row& row_for(int i) const;
  int shown_count() const { return static_cast<int>(shown_.size()); }
  void clear();

  /// 标题栏上的筛选框：只留名字/路径/消息里含这段文字的行。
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
  int selected_row() const { return selected_row_; }
  /// 返回是否吃掉按键；回车通过 open_row 返回要打开的行。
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
  /// 返回被点中的行号索引，没点到返回 -1。
  int mouse_down(double x, double y);

 private:
  int row_at(double y) const;
  int visible_rows() const;
  void ensure_selected_visible();
  void rebuild_shown();
  double measure(std::string_view text) const;
  size_t filter_offset_at(double x) const;
  bool filter_has_selection() const { return filter_cursor_ != filter_anchor_; }
  void filter_selection(size_t& begin, size_t& end) const;
  void filter_replace_selection(std::string_view text);
  void filter_move_cursor(size_t pos, bool selecting);
  double list_top() const { return area_.y + header_h_ + filter_h_; }

  Rect area_;
  std::vector<Row> rows_;
  std::vector<int> shown_;  // rows_ 里通过筛选的下标
  std::string filter_;
  size_t filter_cursor_ = 0;
  size_t filter_anchor_ = 0;
  double filter_scroll_ = 0;
  bool filter_dragging_ = false;
  Clipboard* clipboard_ = nullptr;
  bool filter_focus_ = false;
  bool list_focus_ = false;
  int selected_row_ = -1;
  bool visible_ = false;
  uint64_t ui_rev_ = 0;
  bool show_header_ = true;
  double header_h_ = kHeaderH;
  double filter_h_ = 0;
  ScrollModel scroll_;
  int hot_row_ = -1;
  double adv_ = 9;
  double adv_wide_ = 16;
  double lh_ = 20;
};

}  // namespace ui
