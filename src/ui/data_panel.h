#pragma once

#include <array>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "core/ipython_bridge.h"
#include "ui/painter.h"
#include "ui/scroll_model.h"
#include "ui/tab_content.h"
#include "ui/theme.h"

namespace ui {

/// 数据面板里一次点击命中的条目。
struct DataPanelHit {
  enum class Kind { Nothing, Variable, Figure, PageTab, Filter, PlotAction };
  Kind kind = Kind::Nothing;
  int index = -1;

  bool operator==(const DataPanelHit& other) const {
    return kind == other.kind && index == other.index;
  }
  bool operator!=(const DataPanelHit& other) const { return !(*this == other); }
};

/// 右侧 IPython dock 上半：变量浏览器（表格 + 过滤 + 结构化查看）与 Plots 绘图面板。
class DataPanel {
 public:
  enum class Page { Variables, Figures };
  enum class PlotAction { Prev = 0, Next, ZoomIn, ZoomOut, Fit, Save, SaveAll, Copy, Clear };

  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void resize(Rect area) { area_ = area; }
  bool visible() const { return visible_; }
  void set_visible(bool v) {
    if (visible_ == v) return;
    visible_ = v;
    ++ui_rev_;
  }

  void set_snapshot(core::IpythonDataSnapshot snapshot);
  void clear();
  const core::IpythonDataSnapshot& snapshot() const { return snapshot_; }
  bool has_data() const { return !snapshot_.variables.empty() || !snapshot_.figures.empty(); }
  double scroll_pos() const { return scroll_.pos; }
  uint64_t revision() const { return rev_mix(ui_rev_, scroll_.rev); }

  /// 页签：变量 / 图。
  void set_page(Page page);
  Page page() const { return page_; }
  /// 变量过滤输入框（名称/类型/值子串匹配，忽略大小写）。
  const std::string& filter() const { return filter_; }
  void set_filter_focus(bool v);
  bool filter_focused() const { return filter_focused_; }
  void filter_append(std::string_view text);
  void filter_backspace();
  bool filter_caret_rect(double& x, double& y, double& h) const;

  /// Plots 面板状态。
  int plot_index() const { return plot_index_; }
  void plot_step(int delta);
  void plot_zoom_step(int dir);
  void plot_fit();
  double plot_zoom() const { return plot_zoom_; }
  void set_plot_image(std::vector<unsigned char> pixels, int width, int height, std::string key);
  void clear_figures();

  void draw(Painter& p, const Theme& t);
  void mouse_move(double x, double y);
  void scroll(double rows);
  bool animating() const { return scroll_.animating(); }
  void set_anim_dt_ms(double dt_ms) { scroll_.set_dt_ms(dt_ms); }
  void set_smooth_scroll(bool on) {
    scroll_.smooth_enabled = on;
    if (!on) scroll_.reset(scroll_.pos);
  }
  DataPanelHit mouse_down(double x, double y);

  static constexpr double kWidth = 240;
  static constexpr double kHeaderH = 34;

 private:
  struct Row {
    enum class Kind { Error, VarHeader, Variable, FigureHeader, Figure, EmptyVars };
    Kind kind = Kind::Error;
    int index = -1;
    bool second = false;
  };
  double header_h() const { return lh_ <= 21 ? kHeaderH : std::round(lh_ + 16.0); }
  double tabs_h() const { return 24.0; }
  double filter_h() const { return 24.0; }
  double colhead_h() const { return 20.0; }
  double toolbar_h() const { return 24.0; }
  double row_h() const { return lh_ + 6; }
  Rect body() const {
    const double hh = header_h();
    return Rect{area_.x, area_.y + hh, area_.w, area_.h - hh};
  }
  Rect tabs_area() const;
  Rect tab_rect(int index) const;
  Rect filter_rect() const;
  Rect colhead_rect() const;
  double list_top() const;
  Rect plot_toolbar_area() const;
  Rect plot_action_rect(int action) const;
  Rect plot_info_rect() const;
  Rect plot_area_rect() const;
  double measure(std::string_view text) const;
  bool matches_filter(const core::IpythonVariable& variable) const;
  std::vector<int> filtered_vars() const;
  std::vector<Row> build_rows() const;
  int visible_results() const;
  DataPanelHit hit_at(double x, double y) const;
  double plot_fit_scale() const;

  core::IpythonDataSnapshot snapshot_;
  Rect area_;
  bool visible_ = false;
  uint64_t ui_rev_ = 0;
  ScrollModel scroll_;
  DataPanelHit hot_;
  double adv_ = 9;
  double adv_wide_ = 18;
  double lh_ = 20;
  double asc_ = 15;
  Page page_ = Page::Variables;
  std::string filter_;
  bool filter_focused_ = false;
  int plot_index_ = 0;
  double plot_zoom_ = 0.0;  // <= 0 表示适应面板
  std::vector<unsigned char> plot_pixels_;
  int plot_w_ = 0;
  int plot_h_ = 0;
  std::string plot_key_;
};

/// 只读变量预览标签页：头部元信息 + 等宽表格文本/结构化网格，支持纵向与横向滚动。
class DataPreviewTabContent final : public TabContent {
 public:
  explicit DataPreviewTabContent(const core::IpythonVariable& variable);
  void set_variable(const core::IpythonVariable& variable);

  TabKind kind() const override { return TabKind::DataPreview; }
  std::string key() const override { return key_; }
  std::string title() const override { return title_; }
  IconStyle tab_icon(const Theme&, const std::string&) const override { return {"\uf7f5", 0}; }
  bool is_virtual() const override { return true; }
  double scroll_pos() const override { return scroll_.pos; }
  uint64_t content_revision() const override { return ui_rev_; }
  uint64_t scroll_revision() const override { return scroll_.rev; }
  bool animating() const override { return scroll_.animating(); }
  void set_anim_dt_ms(double dt_ms) override { scroll_.set_dt_ms(dt_ms); }
  void set_smooth_scroll(bool on) override {
    scroll_.smooth_enabled = on;
    if (!on) scroll_.reset(scroll_.pos);
  }
  void set_metrics(double advance, double advance_wide, double line_height, double ascent) override;
  void place(const Rect& pane) override { pane_ = pane; }
  void draw(Painter& p, const Theme& t, const Rect& pane, bool allow_scroll_blit) override;

  bool mouse_down(int x, int y, bool double_click, bool ctrl, bool shift) override;
  bool scroll(double rows, bool horizontal, bool ctrl, int x, int y) override;
  bool key(const KeyEvent& ev) override;

  DataPreviewTabContent* as_data_preview() override { return this; }
  const DataPreviewTabContent* as_data_preview() const override { return this; }

 private:
  struct Line {
    std::string text;
    int kind = 0;  // 0 标题/正文、1 元信息、2 表格预览
  };
  double row_h() const { return lh_ + 4; }
  int total_rows() const;
  double visible_rows() const;
  void scroll_by_rows(double rows);
  double measure(std::string_view text) const;
  double table_total_width() const;
  double index_col_width() const;
  std::vector<double> table_col_widths() const;
  void clamp_scroll_x();

  std::string key_;
  std::string title_;
  std::vector<Line> lines_;
  bool has_table_ = false;
  bool table_truncated_ = false;
  std::vector<std::string> table_columns_;
  std::vector<std::string> table_index_;
  std::vector<std::vector<std::string>> table_rows_;
  int meta_lines_ = 0;
  double scroll_x_ = 0.0;
  Rect pane_;
  ScrollModel scroll_;
  uint64_t ui_rev_ = 0;
  double adv_ = 9;
  double adv_wide_ = 18;
  double lh_ = 20;
  double asc_ = 15;
};

std::unique_ptr<TabContent> make_data_preview_tab_content(const core::IpythonVariable& variable);

}  // namespace ui
