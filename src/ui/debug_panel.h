#pragma once

#include <string>
#include <vector>

#include "core/dap_client.h"
#include "ui/painter.h"
#include "ui/theme.h"

namespace ui {

/// 侧边栏的“运行和调试”视图：上面列变量，下面列调用栈。
class DebugPanel {
 public:
  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void resize(Rect area) { area_ = area; }
  bool visible() const { return visible_; }
  void set_visible(bool v) { visible_ = v; }

  void set_frames(std::vector<core::DapFrame> frames);
  void set_variables(std::vector<core::DapVar> vars);
  void clear();
  bool empty() const { return frames_.empty() && vars_.empty(); }

  void draw(Painter& p, const Theme& t);
  void mouse_move(double x, double y);
  void scroll(double rows);
  /// 命中调用栈里的一帧时返回它的序号（0 基），否则 -1。
  int mouse_down(double x, double y);

  static constexpr double kWidth = 240;
  static constexpr double kHeaderH = 34;

 private:
  double row_h() const { return lh_ + 6; }
  int total_rows() const;
  Rect body() const { return Rect{area_.x, area_.y + kHeaderH, area_.w, area_.h - kHeaderH}; }

  std::vector<core::DapFrame> frames_;
  std::vector<core::DapVar> vars_;
  Rect area_;
  bool visible_ = false;
  int scroll_ = 0;
  int hot_ = -1;
  double adv_ = 9;
  double adv_wide_ = 18;
  double lh_ = 20;
  double asc_ = 15;
};

}  // namespace ui
