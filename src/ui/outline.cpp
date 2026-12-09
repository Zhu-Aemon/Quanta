#include "ui/outline.h"

#include <algorithm>

namespace ui {

void Outline::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  (void)ascent;
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
}

void Outline::resize(Rect area) { area_ = area; }

void Outline::set_entries(std::vector<Entry> entries) {
  entries_ = std::move(entries);
  first_row_ = 0;
  hot_row_ = -1;
}

void Outline::clear() {
  entries_.clear();
  first_row_ = 0;
  hot_row_ = -1;
}

int Outline::row_at(double y) const {
  const double top = area_.y + header_h();
  if (y < top || y >= area_.bottom()) return -1;
  const int index = static_cast<int>((y - top) / lh_) + first_row_;
  return (index >= 0 && index < static_cast<int>(entries_.size())) ? index : -1;
}

void Outline::mouse_move(double x, double y) {
  if (!visible_ || x < area_.x || x >= area_.right() || y < area_.y || y >= area_.bottom()) {
    hot_row_ = -1;
    return;
  }
  hot_row_ = row_at(y);
}

void Outline::scroll(int delta) {
  if (!visible_) return;
  const int visible_rows = std::max(1, static_cast<int>((area_.h - header_h()) / lh_));
  const int max_first = std::max(0, static_cast<int>(entries_.size()) - visible_rows);
  first_row_ = std::clamp(first_row_ + delta, 0, max_first);
}

int Outline::mouse_down(double x, double y) {
  if (!visible_ || x < area_.x || x >= area_.right() || y < area_.y) return -1;
  const int index = row_at(y);
  if (index < 0) return -1;
  return entries_[static_cast<size_t>(index)].row;
}

void Outline::draw(Painter& p, const Theme& t) {
  if (!visible_) return;
  UiFontScope ui_font(p);
  p.save();
  p.clip(area_);
  p.fill(area_, t.sidebar);
  const double hh = header_h();
  p.fill(Rect{area_.x, area_.y, area_.w, hh}, t.sidebar);
  p.fill(Rect{area_.x, area_.y + hh - 1, area_.w, 1}, t.hairline);
  p.text(area_.x + 14, area_.y + (hh - lh_) / 2 + p.ascent(), "大纲", t.text_secondary);

  const int visible_rows = std::max(1, static_cast<int>((area_.h - hh) / lh_));
  const int end = std::min(static_cast<int>(entries_.size()), first_row_ + visible_rows);
  for (int i = first_row_; i < end; ++i) {
    const Entry& entry = entries_[static_cast<size_t>(i)];
    const double y = area_.y + hh + (i - first_row_) * lh_;
    const Rect row{area_.x + 6, y + 1, std::max(0.0, area_.w - 13), lh_ - 2};
    if (entry.row == active_row_)
      p.fill_rounded(row, 5, ui_active_row(t));
    else if (i == hot_row_)
      p.fill_rounded(row, 5, ui_hover(t));
    const double indent = 14 + entry.depth * 14;
    p.text(area_.x + indent, y + p.ascent(), entry.name,
           entry.row == active_row_ ? t.text_primary : t.text_secondary);
  }
  if (entries_.empty()) {
    p.text(area_.x + 14, area_.y + hh + lh_ / 2 + p.ascent(), "无符号",
           t.text_tertiary);
  }
  p.fill(Rect{area_.right() - 1, area_.y, 1, area_.h}, t.border);
  p.restore();
}

}  // namespace ui
