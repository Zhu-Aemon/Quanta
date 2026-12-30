#pragma once

#include <string>
#include <vector>

#include "core/ports.h"
#include "ui/painter.h"
#include "ui/scroll_model.h"
#include "ui/theme.h"

namespace ui {

/// 底部“端口”面板：列出本机正在监听的 TCP 端口和占用它的进程。
class Ports {
 public:
  static constexpr double kHeight = 220;
  static constexpr double kHeaderH = 26;

  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void resize(Rect area);
  void set_visible(bool on) {
    if (visible_ == on) return;
    visible_ = on;
    ++ui_rev_;
  }
  bool visible() const { return visible_; }
  /// 有底部标签栏时代管标题，隐藏自己那一条。
  void set_show_header(bool v) {
    show_header_ = v;
    header_h_ = v ? kHeaderH : 0;
  }
  double height() const { return visible_ ? kHeight : 0; }

  void set_rows(std::vector<core::PortInfo> rows) {
    rows_ = std::move(rows);
    ++ui_rev_;
  }
  const std::vector<core::PortInfo>& rows() const { return rows_; }
  uint64_t revision() const { return rev_mix(ui_rev_, scroll_.rev); }

  void draw(Painter& p, const Theme& t);
  void scroll(double rows);
  bool animating() const { return scroll_.animating(); }
  void set_anim_dt_ms(double dt_ms) { scroll_.set_dt_ms(dt_ms); }
  void set_smooth_scroll(bool on) {
    scroll_.smooth_enabled = on;
    if (!on) scroll_.reset(scroll_.pos);
  }

 private:
  Rect area_;
  std::vector<core::PortInfo> rows_;
  bool visible_ = false;
  uint64_t ui_rev_ = 0;
  bool show_header_ = true;
  double header_h_ = kHeaderH;
  ScrollModel scroll_;

  double adv_ = 8;
  double adv_wide_ = 16;
  double lh_ = 20;
  double asc_ = 14;
};

}  // namespace ui
