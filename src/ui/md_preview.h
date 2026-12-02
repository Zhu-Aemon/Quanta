#pragma once

#include <string>
#include <vector>

#include "ui/painter.h"
#include "ui/theme.h"

namespace ui {

/// Markdown 预览（Ctrl+Shift+V）：盖住编辑区，按宽度折行，滚轮/PageUp/Down 翻。
/// 只做最常见的语法：标题、列表、引用、代码块、分隔线，行内 `code` 与 **粗体** 去掉标记。
class MdPreview {
 public:
  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void resize(Rect area);
  void set_text(std::string markdown);
  void set_title(std::string title) { title_ = std::move(title); }
  void clear();
  void show() { visible_ = true; }
  void hide() { visible_ = false; }
  bool visible() const { return visible_; }
  void scroll(int delta);
  void page(int dir);
  bool in_scratch(double x, double y) const;

  void draw(Painter& p, const Theme& t);

 private:
  struct Line {
    std::string text;
    int indent = 0;       // 额外缩进的字符数
    int scale = 0;        // 0 正文；1..6 标题级别
    bool bold = false;
    bool code = false;    // 代码块内
    bool quote = false;
    bool bullet = false;
    bool rule = false;
  };

  void layout();
  void clamp_scroll();
  double line_h(const Line& l) const;
  double text_x(const Line& l) const;
  std::string strip_inline(const std::string& s) const;

  std::vector<Line> lines_;    // 解析后的逻辑行
  std::vector<Line> display_;  // 按宽度折好、直接画的行
  Rect area_;
  std::string title_;
  std::string source_;
  int scroll_ = 0;
  double wrap_w_ = 0;
  bool visible_ = false;

  double adv_ = 8;
  double adv_wide_ = 16;
  double lh_ = 20;
  double asc_ = 14;
};

}  // namespace ui
