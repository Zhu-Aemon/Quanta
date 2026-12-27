#pragma once

#include <string>
#include <vector>

#include "ui/painter.h"
#include "ui/theme.h"

namespace ui {

/// Markdown 预览（Ctrl+Shift+V 或右上角图标切换）：基于 md4c 解析，原生 Cairo 自绘。
/// 支持标题、段落、粗体/斜体/删除线、行内代码、代码块、引用、嵌套列表、
/// 任务列表、表格、分隔线、链接与图片 alt 文本。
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
  bool on_scrollbar(double x, double y) const;
  bool scrollbar_grab(double y, double& grab) const;
  void scrollbar_drag_to(double y, double grab);

  void draw(Painter& p, const Theme& t);

 private:
  struct Style {
    bool bold = false;
    bool italic = false;
    bool code = false;
    bool strike = false;
    bool underline = false;
    bool link = false;
    bool image = false;
    std::string href;
    bool operator==(const Style& o) const {
      return bold == o.bold && italic == o.italic && code == o.code && strike == o.strike &&
             underline == o.underline && link == o.link && image == o.image && href == o.href;
    }
  };
  struct Run {
    std::string text;
    Style style;
    bool hard_break = false;
  };
  struct Cell {
    std::vector<Run> runs;
    int align = 0;
  };
  struct Block {
    enum class Type { Paragraph, Heading, Code, Rule, Table };
    Type type = Type::Paragraph;
    int level = 0;
    int quote_depth = 0;
    int list_depth = 0;
    int marker = 0;  // 0 无标记，1 无序圆点，2 有序编号，3 未勾选任务，4 已勾选任务
    int marker_num = 0;
    std::string code_lang;
    std::string code_text;
    std::vector<Run> runs;
    std::vector<std::vector<Cell>> rows;
    int col_count = 0;
    int header_rows = 1;
  };
  struct WrappedLine {
    std::vector<Run> runs;
    int marker = 0;
    int marker_num = 0;
    int quote_depth = 0;
    bool code = false;
    bool quote_first = false;
    bool quote_last = false;
    double indent = 0;
    double width = 0;
    double line_h = 0;
  };
  struct TableLayout {
    std::vector<double> col_w;
    std::vector<std::vector<std::vector<WrappedLine>>> cells;  // row → col → lines
    std::vector<std::vector<int>> aligns;
    std::vector<double> row_h;
    std::vector<bool> header;
    double width = 0;
  };
  struct LayoutBlock {
    Block::Type type = Block::Type::Paragraph;
    int heading = 0;
    int quote_depth = 0;
    int list_depth = 0;
    bool code = false;
    std::string code_lang;
    double block_indent = 0;
    std::vector<WrappedLine> lines;
    TableLayout table;
    double y = 0;
    double height = 0;
  };
  friend struct MdPreviewBuilder;

  void parse_markdown();
  void layout(Painter& p);
  void clamp_scroll();
  void scrollbar_geom(double& track_x, double& track_y, double& track_h, double& thumb_h,
                      double& thumb_y, double& max_scroll) const;
  double heading_line_h(int level) const;
  double code_line_h() const;
  double block_gap_before(Block::Type type, int heading) const;
  double block_gap_after(Block::Type type) const;

  std::vector<Block> blocks_;
  std::vector<LayoutBlock> layout_;
  double total_h_ = 0;
  Rect area_;
  std::string title_;
  std::string source_;
  int scroll_ = 0;
  bool visible_ = false;
  bool layout_dirty_ = true;
  double wrap_w_ = 0;
  double adv_ = 8;
  double adv_wide_ = 16;
  double lh_ = 20;
  double asc_ = 14;
};

}  // namespace ui
