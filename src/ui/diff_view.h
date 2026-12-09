#pragma once

#include <string>
#include <vector>

#include "core/highlight.h"
#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/scroll_model.h"
#include "ui/syntax_paint.h"
#include "ui/theme.h"

namespace ui {

/// 自绘的并排差异视图：左侧旧版本、右侧新版本。
/// 只做行级对齐（公共前缀/后缀 + 中间段逐行配对），够看清改动。
class DiffView {
 public:
  /// 打开比较；title 用于标题栏展示。两边内容都按 LF 切行。
  void open(std::string title, const std::string& old_text, const std::string& new_text,
            core::Lang lang = core::Lang::Plain);
  void open(std::string title, const std::string& old_text, const std::string& new_text,
            core::Lang lang_a, core::Lang lang_b);
  void close() { visible_ = false; }
  bool visible() const { return visible_; }

  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void place(Rect area) { area_ = area; }
  void set_word_wrap(bool on);
  bool word_wrap() const { return wrap_; }
  void draw(Painter& p, const Theme& t);
  /// 返回 true 表示事件被吃掉了。
  bool key(const KeyEvent& ev);
  void scroll(double rows, bool horizontal = false);
  double scroll_pos() const { return vscroll_.pos; }
  const std::string& title() const { return title_; }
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
    std::vector<SyntaxSpan> spans_a;
    std::vector<SyntaxSpan> spans_b;
  };
  struct VisualRow {
    int row = 0;
    size_t a_off = 0;
    size_t a_len = 0;
    size_t b_off = 0;
    size_t b_len = 0;
    bool head = true;
  };

  void build(const std::string& old_text, const std::string& new_text, core::Lang lang_a,
             core::Lang lang_b);
  void rebuild_wrap(double code_w);
  int total_rows() const;
  double title_height() const;
  int rows_visible() const;
  void clamp_scroll();

  std::string title_;
  std::vector<Row> rows_;
  std::vector<VisualRow> wrapped_;
  bool visible_ = false;
  bool wrap_ = false;
  bool wrap_dirty_ = true;
  bool pending_jump_diff_ = false;
  int pending_anchor_row_ = -1;
  double wrapped_w_ = 0;
  int first_diff_row_ = -1;
  ScrollModel vscroll_;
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
