#pragma once

#include <string>
#include <vector>

#include "ui/painter.h"
#include "ui/theme.h"

namespace ui {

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
  };

  static constexpr double kHeight = 200;
  static constexpr double kHeaderH = 26;
  static constexpr double kFilterH = 24;

  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void resize(Rect area);
  void set_visible(bool on) { visible_ = on; }
  bool visible() const { return visible_; }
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
  /// 筛选后的第 i 行（mouse_down 与绘制都用这套下标）。
  const Row& row_for(int i) const;
  int shown_count() const { return static_cast<int>(shown_.size()); }
  void clear();

  /// 标题栏上的筛选框：只留名字/路径/消息里含这段文字的行。
  Rect filter_rect() const;
  bool filter_focus() const { return filter_focus_; }
  void set_filter_focus(bool v) {
    filter_focus_ = v;
    first_row_ = 0;
  }
  void filter_text(const std::string& s);
  void filter_backspace();
  void filter_clear();

  void draw(Painter& p, const Theme& t);
  void draw_filter(Painter& p, const Theme& t);
  void mouse_move(double x, double y);
  void scroll(int delta);
  /// 返回被点中的行号索引，没点到返回 -1。
  int mouse_down(double x, double y);

 private:
  int row_at(double y) const;
  void rebuild_shown();
  double list_top() const { return area_.y + header_h_ + filter_h_; }

  Rect area_;
  std::vector<Row> rows_;
  std::vector<int> shown_;  // rows_ 里通过筛选的下标
  std::string filter_;
  bool filter_focus_ = false;
  bool visible_ = false;
  bool show_header_ = true;
  double header_h_ = kHeaderH;
  double filter_h_ = 0;
  int first_row_ = 0;
  int hot_row_ = -1;
  double adv_ = 9;
  double adv_wide_ = 16;
  double lh_ = 20;
};

}  // namespace ui
