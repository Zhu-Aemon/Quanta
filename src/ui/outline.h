#pragma once

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "ui/painter.h"
#include "ui/retained.h"
#include "ui/scroll_model.h"
#include "ui/theme.h"

namespace ui {

/// 侧边栏的大纲视图：当前文件里的类与函数，按层级缩进，点一行跳过去。
class Outline {
 public:
  struct Entry {
    std::string name;
    int row = 0;
    int depth = 0;
  };

  static constexpr double kWidth = 240;
  static constexpr double kHeaderH = 34;

  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void resize(Rect area);
  void set_visible(bool on) {
    if (visible_ == on) return;
    visible_ = on;
    ++ui_rev_;
  }
  bool visible() const { return visible_; }
  void set_entries(std::vector<Entry> entries);
  void set_active_row(int row) {
    if (active_row_ == row) return;
    active_row_ = row;
    ++ui_rev_;
  }
  void clear();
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
  /// 返回被点中的条目行号（0 基），没点到返回 -1。
  int mouse_down(double x, double y);

 private:
  double header_h() const { return lh_ <= 21 ? kHeaderH : std::round(lh_ + 16.0); }
  int row_at(double y) const;

  Rect area_;
  std::vector<Entry> entries_;
  bool visible_ = false;
  uint64_t ui_rev_ = 0;
  ScrollModel scroll_;
  int hot_row_ = -1;
  int active_row_ = 0;
  double adv_ = 9;
  double adv_wide_ = 16;
  double lh_ = 20;
};

}  // namespace ui
