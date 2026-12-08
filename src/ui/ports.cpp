#include "ui/ports.h"

#include <algorithm>

namespace ui {

void Ports::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void Ports::resize(Rect area) { area_ = area; }

void Ports::scroll(int delta) {
  const int visible_rows = std::max(1, static_cast<int>((area_.h - header_h_) / lh_));
  const int max_first = std::max(0, static_cast<int>(rows_.size()) - visible_rows);
  scroll_ = std::clamp(scroll_ + delta, 0, max_first);
}

void Ports::draw(Painter& p, const Theme& t) {
  if (!visible_) return;
  UiFontScope ui_font(p);
  p.fill(area_, t.panel);
  if (header_h_ > 0) {
    p.fill(Rect{area_.x, area_.y, area_.w, header_h_}, t.elevated);
    p.fill(Rect{area_.x, area_.y + header_h_ - 1, area_.w, 1}, t.hairline);
    std::string title = "端口";
    if (!rows_.empty()) title += " " + std::to_string(rows_.size());
    p.text(area_.x + 14, area_.y + (header_h_ - lh_) / 2 + p.ascent(), title, t.text_primary);
  }

  const double col_port = area_.x + 14;
  const double col_pid = col_port + p.text_width("00000") + 18;
  const double col_addr = col_pid + p.text_width("0000000") + 18;

  if (rows_.empty()) {
    p.text(area_.x + 14, area_.y + header_h_ + lh_ / 2 + p.ascent(), "没有监听中的端口",
           t.text_tertiary);
    return;
  }

  const int visible_rows = std::max(1, static_cast<int>((area_.h - header_h_) / lh_));
  scroll_ = std::clamp(scroll_, 0, std::max(0, static_cast<int>(rows_.size()) - visible_rows));
  const int end = std::min(static_cast<int>(rows_.size()), scroll_ + visible_rows);
  for (int i = scroll_; i < end; ++i) {
    const core::PortInfo& row = rows_[static_cast<size_t>(i)];
    const double y = area_.y + header_h_ + (i - scroll_) * lh_;
    p.text(col_port, y + p.ascent(), std::to_string(row.port), t.accent);
    const std::string who = row.process.empty() ? "-" : row.process + " (" + std::to_string(row.pid) + ")";
    p.text(col_pid, y + p.ascent(), who, t.text_primary);
    p.text(col_addr, y + p.ascent(), row.address, t.text_tertiary);
  }
}

}  // namespace ui
