#pragma once

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "core/dap_client.h"
#include "ui/painter.h"
#include "ui/retained.h"
#include "ui/scroll_model.h"
#include "ui/theme.h"

namespace ui {

/// 侧边栏“运行和调试”里的一行断点。
struct BreakpointRow {
  std::string path;
  std::string name;
  int line = 1;
  std::string condition;
  std::string log_message;
};

/// 一行监视表达式及其最近一次求值结果。
struct WatchRow {
  std::string expr;
  std::string value;
};

/// 侧边栏的“运行和调试”视图：断点、变量、监视、调用栈四段。
class DebugPanel {
 public:
  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void resize(Rect area) { area_ = area; }
  bool visible() const { return visible_; }
  void set_visible(bool v) {
    if (visible_ == v) return;
    visible_ = v;
    ++ui_rev_;
  }
  uint64_t revision() const { return rev_mix(ui_rev_, scroll_.rev); }

  void set_breakpoints(std::vector<BreakpointRow> rows);
  /// 异常断点两行的勾选状态（未捕获 / 已捕获）。
  void set_exception_flags(bool uncaught, bool caught);
  /// 点了哪一行异常断点：0 未捕获、1 已捕获；不是异常行返回 -1。
  int mouse_exception(double x, double y);
  void set_frames(std::vector<core::DapFrame> frames);
  struct VariableRow {
    core::DapVar var;
    int depth = 0;
    bool expanded = false;
    bool expandable = false;
    std::string key;
  };
  void set_variables(std::vector<core::DapVar> vars);
  void set_variable_rows(std::vector<VariableRow> rows);
  const std::vector<VariableRow>& variable_rows() const { return var_rows_; }
  /// 鼠标落在变量行时返回该行 key（用于展开/折叠），否则返回空串。
  std::string variable_key_at(double x, double y) const;
  void set_watches(std::vector<WatchRow> rows);
  void clear();

  void draw(Painter& p, const Theme& t);
  void mouse_move(double x, double y);
  void scroll(double rows);
  bool animating() const { return scroll_.animating(); }
  void set_anim_dt_ms(double dt_ms) { scroll_.set_dt_ms(dt_ms); }
  void set_smooth_scroll(bool on) {
    scroll_.smooth_enabled = on;
    if (!on) scroll_.reset(scroll_.pos);
  }
  /// 点断点行返回 -(i+1)，点调用栈帧返回 i，未命中返回 -1。
  int mouse_down(double x, double y);
  /// 鼠标落在第几个断点行（0 起）；不是断点行返回 -1（供右键菜单使用）。
  int breakpoint_at(double x, double y) const;

  static constexpr double kWidth = 240;
  static constexpr double kHeaderH = 34;

 private:
  double row_h() const { return lh_ + 6; }
  int head_rows() const { return 1 + static_cast<int>(breaks_.size()); }
  int exc_uncaught_row() const { return head_rows(); }
  int exc_caught_row() const { return head_rows() + 1; }
  int vars_title_row() const { return head_rows() + 2; }
  int vars_first_row() const { return vars_title_row() + 1; }
  int watch_title_row() const { return vars_first_row() + static_cast<int>(var_rows_.size()); }
  int watch_first_row() const { return watch_title_row() + 1; }
  int frames_title_row() const { return watch_first_row() + static_cast<int>(watches_.size()); }
  int frames_first_row() const { return frames_title_row() + 1; }
  int total_rows() const { return frames_first_row() + static_cast<int>(frames_.size()); }
  double header_h() const { return lh_ <= 21 ? kHeaderH : std::round(lh_ + 16.0); }
  Rect body() const {
    const double hh = header_h();
    return Rect{area_.x, area_.y + hh, area_.w, area_.h - hh};
  }
  int row_at(double y) const;

  std::vector<BreakpointRow> breaks_;
  std::vector<core::DapFrame> frames_;
  std::vector<VariableRow> var_rows_;
  std::vector<WatchRow> watches_;
  bool exc_uncaught_ = false;
  bool exc_caught_ = false;
  Rect area_;
  bool visible_ = false;
  uint64_t ui_rev_ = 0;
  ScrollModel scroll_;
  int hot_ = -1;
  double adv_ = 9;
  double adv_wide_ = 18;
  double lh_ = 20;
  double asc_ = 15;
};

}  // namespace ui
