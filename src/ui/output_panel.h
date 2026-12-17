#pragma once

#include <string>
#include <vector>

#include "ui/painter.h"
#include "ui/retained.h"
#include "ui/theme.h"

namespace ui {

/// 底部输出面板：显示编译器/程序输出，跟着滚动到底，也能手动往上翻。
class OutputPanel {
 public:
  void append(std::string_view text);
  void clear();
  bool empty() const { return lines_.empty(); }
  bool visible() const { return visible_; }
  /// 有底部标签栏时代管标题，隐藏自己那一条。
  void set_show_header(bool v) {
    show_header_ = v;
    header_h_ = v ? kHeaderH : 0;
  }
  void set_visible(bool v) {
    if (visible_ == v) return;
    visible_ = v;
    ++ui_rev_;
  }
  void toggle() {
    visible_ = !visible_;
    ++ui_rev_;
  }
  uint64_t revision() const { return rev_mix(ui_rev_, static_cast<uint64_t>(scroll_)); }
  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void resize(Rect area);
  double height() const { return visible_ ? kHeight : 0; }
  void draw(Painter& p, const Theme& t, int exit_code);
  void scroll(double rows);
  /// 输出文字支持拖选与复制（Ctrl+C / 编辑菜单「复制」）。
  bool selecting() const { return selecting_; }
  bool has_selection() const;
  std::string selected_text() const;
  void clear_selection();
  void mouse_down(double x, double y, bool shift);
  void mouse_move(double x, double y);
  void mouse_up();
  bool dragging_scrollbar() const { return scroll_drag_; }
  const std::string& title() const { return title_; }
  void set_title(std::string tab_title) {
    if (title_ == tab_title) return;
    title_ = std::move(tab_title);
    ++ui_rev_;
  }

  static constexpr double kHeight = 220;
  static constexpr double kHeaderH = 26;

 private:
  void clamp_scroll();
  bool scrollbar_geom(double& top, double& track_h, double& thumb_y, double& thumb_h) const;
  void drag_scrollbar_to(double y);
  struct TextPos {
    int line = -1;
    size_t off = 0;
  };
  struct LayoutLine {
    int line = -1;
    double x = 0;
    double y = 0;
    std::vector<size_t> offsets;
    std::vector<double> xs;
  };
  TextPos pos_at(double x, double y) const;
  void selection_bounds(int& l1, size_t& o1, int& l2, size_t& o2) const;

  /// 一行输出：text 已剥掉 ANSI 转义；tone 是 0..7 的 ANSI 基本色
  struct Line {
    std::string text;
    int tone = 0;
  };
  std::vector<Line> lines_;
  std::string title_ = "输出";
  std::string partial_;  // 还没收到换行的半行
  bool visible_ = false;
  bool show_header_ = true;
  double header_h_ = kHeaderH;
  int scroll_ = 0;
  int exit_code_ = -2;  // -2 未运行、-1 运行中、>=0 退出码

  Rect area_;
  double adv_ = 8;
  double adv_wide_ = 16;
  double lh_ = 20;
  double asc_ = 14;
  std::vector<LayoutLine> layout_;
  TextPos sel_anchor_;
  TextPos sel_focus_;
  bool selecting_ = false;
  uint64_t ui_rev_ = 0;
  bool scroll_drag_ = false;
  double scroll_grab_ = 0.0;

 public:
  void set_exit(int code) {
    if (exit_code_ == code) return;
    exit_code_ = code;
    ++ui_rev_;
  }
  int exit_code() const { return exit_code_; }
};

}  // namespace ui
