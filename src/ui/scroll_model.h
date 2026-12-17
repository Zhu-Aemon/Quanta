#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "ui/retained.h"

namespace ui {

/// 统一的可滚动视口/列表亚行位置模型：兼容滚轮整行步进与触控板惯性亚行连续偏移。
/// 每次 pos 实际变化时自动递增 rev，任何使用 ScrollModel 的控件天然具备滚动脏通知。
struct ScrollModel {
  double pos = 0.0;
  uint64_t rev = 0;

  static double max_scroll(int total_items, double visible_rows) {
    const double vis = std::max(1.0, std::floor(visible_rows));
    return std::max(0.0, static_cast<double>(total_items) - vis);
  }

  void clamp(int total_items, double visible_rows) {
    const double prev = pos;
    pos = std::clamp(pos, 0.0, max_scroll(total_items, visible_rows));
    if (pos != prev) ++rev;
  }

  void scroll_by(double delta_rows, int total_items, double visible_rows) {
    const double prev = pos;
    pos = std::clamp(pos + delta_rows, 0.0, max_scroll(total_items, visible_rows));
    if (pos != prev) ++rev;
  }

  void scroll_to(double target_row, int total_items, double visible_rows) {
    const double prev = pos;
    pos = std::clamp(target_row, 0.0, max_scroll(total_items, visible_rows));
    if (pos != prev) ++rev;
  }

  void ensure_visible(int row, int total_items, double visible_rows) {
    if (row < 0 || total_items <= 0) return;
    const double prev = pos;
    const double vis = std::max(1.0, std::floor(visible_rows));
    if (static_cast<double>(row) < pos) {
      pos = static_cast<double>(row);
    } else if (static_cast<double>(row + 1) > pos + vis) {
      pos = static_cast<double>(row + 1) - vis;
    }
    pos = std::clamp(pos, 0.0, max_scroll(total_items, vis));
    if (pos != prev) ++rev;
  }

  int first_row(int total_items) const {
    if (total_items <= 0) return 0;
    return std::clamp(static_cast<int>(std::floor(pos)), 0, total_items - 1);
  }

  int end_row(int total_items, double visible_rows) const {
    if (total_items <= 0) return 0;
    const int first = first_row(total_items);
    const int count = static_cast<int>(std::ceil(std::max(1.0, visible_rows))) + 2;
    return std::min(total_items, first + count);
  }

  double frac_y(double row_h) const { return (pos - std::floor(pos)) * row_h; }

  int hit_row(double offset_y, double row_h, int total_items) const {
    if (offset_y < 0 || row_h <= 0 || total_items <= 0) return -1;
    const int i = static_cast<int>(std::floor(pos + offset_y / row_h));
    return (i >= 0 && i < total_items) ? i : -1;
  }

  double ratio(int total_items, double visible_rows) const {
    const double mx = max_scroll(total_items, visible_rows);
    return mx > 0.0 ? std::clamp(pos / mx, 0.0, 1.0) : 0.0;
  }
};

}  // namespace ui
