#include "ui/problems.h"

#include <algorithm>

namespace ui {

void Problems::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  (void)ascent;
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
}

void Problems::resize(Rect area) { area_ = area; }

void Problems::set_rows(std::vector<Row> rows) {
  rows_ = std::move(rows);
  first_row_ = 0;
  hot_row_ = -1;
}

void Problems::clear() {
  rows_.clear();
  first_row_ = 0;
  hot_row_ = -1;
}

int Problems::row_at(double y) const {
  const double top = area_.y + header_h_;
  if (y < top || y >= area_.bottom()) return -1;
  const int index = static_cast<int>((y - top) / lh_) + first_row_;
  return (index >= 0 && index < static_cast<int>(rows_.size())) ? index : -1;
}

void Problems::mouse_move(double x, double y) {
  (void)x;
  hot_row_ = visible_ ? row_at(y) : -1;
}

void Problems::scroll(int delta) {
  if (!visible_) return;
  const int visible_rows = std::max(1, static_cast<int>((area_.h - header_h_) / lh_));
  const int max_first = std::max(0, static_cast<int>(rows_.size()) - visible_rows);
  first_row_ = std::clamp(first_row_ + delta, 0, max_first);
}

int Problems::mouse_down(double x, double y) {
  if (!visible_ || x < area_.x || x >= area_.right() || y < area_.y) return -1;
  return row_at(y);
}

void Problems::draw(Painter& p, const Theme& t) {
  if (!visible_) return;
  p.fill(area_, t.panel);
  if (header_h_ > 0) {
    p.fill(Rect{area_.x, area_.y, area_.w, header_h_}, t.elevated);
    p.fill(Rect{area_.x, area_.y + header_h_ - 1, area_.w, 1}, t.hairline);
    std::string title = "问题";
    if (!rows_.empty()) title += " " + std::to_string(rows_.size());
    p.text(area_.x + 14, area_.y + (header_h_ - lh_) / 2 + p.ascent(), title, t.text_primary);
  }

  if (rows_.empty()) {
    p.text(area_.x + 14, area_.y + header_h_ + lh_ / 2 + p.ascent(), "没有发现问题",
           t.text_tertiary);
    return;
  }

  const int visible_rows = std::max(1, static_cast<int>((area_.h - header_h_) / lh_));
  const int end = std::min(static_cast<int>(rows_.size()), first_row_ + visible_rows);
  for (int i = first_row_; i < end; ++i) {
    const Row& row = rows_[static_cast<size_t>(i)];
    const double y = area_.y + header_h_ + (i - first_row_) * lh_;
    if (i == hot_row_) p.fill(Rect{area_.x, y, area_.w, lh_}, t.hover);
    const Color bullet = row.severity <= 1 ? t.syntax_error : t.syntax_type;
    p.fill(Rect{area_.x + 14, y + lh_ / 2 - 3, 6, 6}, bullet);
    const std::string where =
        row.name + ":" + std::to_string(row.row + 1) + ":" + std::to_string(row.col + 1);
    p.text(area_.x + 26, y + p.ascent(), where, t.text_secondary);
    const double offset = 26 + p.text_width(where) + 14;
    p.text(area_.x + offset, y + p.ascent(), row.message, t.text_primary.with_alpha(0.85));
  }
}

}  // namespace ui
