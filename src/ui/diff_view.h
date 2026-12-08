#pragma once

#include <string>
#include <vector>

#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/theme.h"

namespace ui {

/// 自绘的并排差异视图：左侧旧版本、右侧新版本。
/// 只做行级对齐（公共前缀/后缀 + 中间段逐行配对），够看清改动。
class DiffView {
 public:
  /// 打开比较；title 用于标题栏展示。两边内容都按 LF 切行。
  void open(std::string title, const std::string& old_text, const std::string& new_text);
  void close() { visible_ = false; }
  bool visible() const { return visible_; }

  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void place(Rect area) { area_ = area; }
  void draw(Painter& p, const Theme& t);
  /// 返回 true 表示事件被吃掉了。
  bool key(const KeyEvent& ev);
  void scroll(double rows, bool horizontal = false);
  bool mouse_down(double x, double y);
  void mouse_move(double x, double y);

 private:
  enum class Kind { Same, Del, Add, Change };
  struct Row {
    Kind kind = Kind::Same;
    int a = -1;  // 左侧行号（0 基），-1 表示空行
    int b = -1;
    std::string text_a;
    std::string text_b;
  };

  void build(const std::string& old_text, const std::string& new_text);
  int rows_visible() const;
  void clamp_scroll();

  std::string title_;
  std::vector<Row> rows_;
  bool visible_ = false;
  int scroll_ = 0;
  double scroll_x_ = 0;
  double max_scroll_x_ = 0;
  int added_ = 0;
  int removed_ = 0;
  int max_line_ = 1;
  Rect close_box_;
  bool hot_close_ = false;

  Rect area_;
  double adv_ = 8;
  double adv_wide_ = 16;
  double lh_ = 20;
  double asc_ = 14;
};

}  // namespace ui
