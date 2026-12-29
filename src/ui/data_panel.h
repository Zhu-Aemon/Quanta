#pragma once

#include <memory>
#include <string>
#include <vector>

#include "core/ipython_bridge.h"
#include "ui/painter.h"
#include "ui/scroll_model.h"
#include "ui/tab_content.h"
#include "ui/theme.h"

namespace ui {

/// 数据面板里一次点击命中的条目。
struct DataPanelHit {
  enum class Kind { Nothing, Variable, Figure };
  Kind kind = Kind::Nothing;
  int index = -1;

  bool operator==(const DataPanelHit& other) const {
    return kind == other.kind && index == other.index;
  }
  bool operator!=(const DataPanelHit& other) const { return !(*this == other); }
};

/// 侧边栏“IPython 数据”视图：只读列出变量摘要与 matplotlib 图。
class DataPanel {
 public:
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
  double row_h() const { return lh_ + 6; }
  double header_h() const { return lh_ <= 21 ? kHeaderH : std::round(lh_ + 16.0); }
  Rect body() const {
    const double hh = header_h();
    return Rect{area_.x, area_.y + hh, area_.w, area_.h - hh};
  }
  int error_row() const { return snapshot_.error.empty() ? -1 : 0; }
  int vars_header_row() const { return snapshot_.error.empty() ? 0 : 1; }
  int vars_first_row() const { return vars_header_row() + 1; }
  int figs_header_row() const {
    return vars_first_row() + static_cast<int>(snapshot_.variables.size()) * 2;
  }
  int figs_first_row() const { return figs_header_row() + 1; }
  int total_rows() const { return figs_first_row() + static_cast<int>(snapshot_.figures.size()); }
  DataPanelHit hit_for_row(int row) const;
  DataPanelHit hit_at(double x, double y) const;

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
};

/// 只读变量预览标签页：头部元信息 + 等宽表格文本，支持纵向滚动。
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
  double visible_rows() const;
  void scroll_by_rows(double rows);

  std::string key_;
  std::string title_;
  std::vector<Line> lines_;
  uint64_t ui_rev_ = 0;
  ScrollModel scroll_;
  Rect pane_{};
  double adv_ = 9;
  double adv_wide_ = 18;
  double lh_ = 20;
  double asc_ = 15;
};

std::unique_ptr<TabContent> make_data_preview_tab_content(const core::IpythonVariable& variable);

}  // namespace ui
