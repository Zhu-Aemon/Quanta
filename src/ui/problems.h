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

  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void resize(Rect area);
  void set_visible(bool on) { visible_ = on; }
  bool visible() const { return visible_; }
  /// 有底部标签栏时代管标题，隐藏自己那一条。
  void set_show_header(bool v) {
    show_header_ = v;
    header_h_ = v ? kHeaderH : 0;
  }
  double height() const { return visible_ ? kHeight : 0; }
  void set_rows(std::vector<Row> rows);
  const std::vector<Row>& rows() const { return rows_; }
  void clear();

  void draw(Painter& p, const Theme& t);
  void mouse_move(double x, double y);
  void scroll(int delta);
  /// 返回被点中的行号索引，没点到返回 -1。
  int mouse_down(double x, double y);

 private:
  int row_at(double y) const;

  Rect area_;
  std::vector<Row> rows_;
  bool visible_ = false;
  bool show_header_ = true;
  double header_h_ = kHeaderH;
  int first_row_ = 0;
  int hot_row_ = -1;
  double adv_ = 9;
  double adv_wide_ = 16;
  double lh_ = 20;
};

}  // namespace ui
