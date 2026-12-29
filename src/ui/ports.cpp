#include "ui/ports.h"

#include <algorithm>

#include "core/text.h"

namespace ui {
namespace {

std::string fit_port_text(const Painter& p, const std::string& text, double max_w) {
  if (max_w <= 0.0) return {};
  if (p.text_width(text) <= max_w) return text;
  const std::string ell = "…";
  const double ew = p.text_width(ell);
  if (ew > max_w) return {};
  std::string out;
  double used = 0.0;
  for (size_t i = 0; i < text.size();) {
    const size_t len = std::max<size_t>(1, core::utf8_len(static_cast<unsigned char>(text[i])));
    const std::string part = text.substr(i, len);
    const double w = p.text_width(part);
    if (used + w + ew > max_w) break;
    out += part;
    used += w;
    i += len;
  }
  return out + ell;
}

}  // namespace

void Ports::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void Ports::resize(Rect area) { area_ = area; }

void Ports::scroll(double rows) {
  const double vis_rows = std::max(1.0, (area_.h - header_h_) / lh_);
  scroll_.wheel_by_rows(rows, lh_, lh_, static_cast<int>(rows_.size()), vis_rows);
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

  const double body_h = std::max(0.0, area_.h - header_h_);
  const double vis_rows = std::max(1.0, body_h / lh_);
  const int n_rows = static_cast<int>(rows_.size());
  scroll_.clamp(n_rows, vis_rows);
  p.save();
  p.clip(Rect{area_.x, area_.y + header_h_, area_.w, body_h});
  scroll_.step_frame();
  const int first = scroll_.draw_first_row(n_rows);
  const int end = scroll_.draw_end_row(n_rows, vis_rows);
  const double frac_y = scroll_.draw_frac_y(lh_, p.pixel_scale());
  for (int i = first; i < end; ++i) {
    const core::PortInfo& row = rows_[static_cast<size_t>(i)];
    const double y = area_.y + header_h_ + (i - first) * lh_ - frac_y;
    p.text(col_port, y + p.ascent(), std::to_string(row.port), t.accent);
    const std::string who = row.process.empty() ? "-" : row.process + " (" + std::to_string(row.pid) + ")";
    p.text(col_pid, y + p.ascent(),
           fit_port_text(p, who, std::max(10.0, col_addr - col_pid - 10.0)), t.text_primary);
    p.text(col_addr, y + p.ascent(),
           fit_port_text(p, row.address, std::max(10.0, area_.right() - 10.0 - col_addr)),
           t.text_tertiary);
  }
  p.restore();
}

}  // namespace ui
