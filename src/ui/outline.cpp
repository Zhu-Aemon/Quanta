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
  scroll_.reset(0);
  hot_row_ = -1;
  ++ui_rev_;
}

void Outline::clear() {
  entries_.clear();
  scroll_.reset(0);
  hot_row_ = -1;
  ++ui_rev_;
}

int Outline::row_at(double y) const {
  const double top = area_.y + header_h();
  if (y < top || y >= area_.bottom()) return -1;
  return scroll_.hit_row(y - top, lh_, static_cast<int>(entries_.size()));
}

void Outline::mouse_move(double x, double y) {
  const int prev = hot_row_;
  if (!visible_ || x < area_.x || x >= area_.right() || y < area_.y || y >= area_.bottom()) {
    hot_row_ = -1;
  } else {
    hot_row_ = row_at(y);
  }
  if (hot_row_ != prev) ++ui_rev_;
}

void Outline::scroll(double rows) {
  if (!visible_) return;
  const double vis_rows = std::max(1.0, (area_.h - header_h()) / lh_);
  scroll_.wheel_by_rows(rows, lh_, lh_, static_cast<int>(entries_.size()), vis_rows);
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

  const double body_h = std::max(0.0, area_.h - hh);
  const double vis_rows = std::max(1.0, body_h / lh_);
  const int n_entries = static_cast<int>(entries_.size());
  scroll_.clamp(n_entries, vis_rows);
  p.save();
  p.clip(Rect{area_.x, area_.y + hh, area_.w, body_h});
  scroll_.step_frame();
  const int first = scroll_.draw_first_row(n_entries);
  const int end = scroll_.draw_end_row(n_entries, vis_rows);
  const double frac_y = scroll_.draw_frac_y(lh_, p.pixel_scale());
  for (int i = first; i < end; ++i) {
    const Entry& entry = entries_[static_cast<size_t>(i)];
    const double y = area_.y + hh + (i - first) * lh_ - frac_y;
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
  p.restore();
  p.fill(Rect{area_.right() - 1, area_.y, 1, area_.h}, t.border);
  p.restore();
}

}  // namespace ui
