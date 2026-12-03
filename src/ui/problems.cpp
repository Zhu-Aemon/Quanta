#include "ui/problems.h"

#include <algorithm>
#include <cctype>

namespace ui {

namespace {
std::string lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}
}  // namespace

void Problems::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  (void)ascent;
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
}

void Problems::resize(Rect area) { area_ = area; }

void Problems::set_rows(std::vector<Row> rows) {
  rows_ = std::move(rows);
  rebuild_shown();
}

void Problems::clear() {
  rows_.clear();
  rebuild_shown();
}

void Problems::rebuild_shown() {
  shown_.clear();
  const std::string q = lower(filter_);
  for (size_t i = 0; i < rows_.size(); ++i) {
    if (q.empty()) {
      shown_.push_back(static_cast<int>(i));
      continue;
    }
    const Row& r = rows_[i];
    if (lower(r.name + " " + r.path + " " + r.message).find(q) != std::string::npos)
      shown_.push_back(static_cast<int>(i));
  }
  first_row_ = 0;
  hot_row_ = -1;
}

const Problems::Row& Problems::row_for(int i) const {
  const int clamped = std::clamp(i, 0, static_cast<int>(shown_.size()) - 1);
  return rows_[static_cast<size_t>(shown_[static_cast<size_t>(clamped)])];
}

Rect Problems::filter_rect() const {
  const double w = std::min(220.0, std::max(120.0, area_.w * 0.3));
  const double h = std::max(16.0, (header_h_ > 0 ? header_h_ : filter_h_) - 6);
  return Rect{area_.right() - w - 12, area_.y + 3, w, h};
}

void Problems::draw_filter(Painter& p, const Theme& t) {
  const Rect fr = filter_rect();
  p.fill(fr, t.window);
  p.frame(fr, filter_focus_ ? t.accent : t.hairline, 1);
  const bool empty = filter_.empty();
  p.text(fr.x + 8, fr.y + (fr.h - lh_) / 2 + p.ascent(), empty ? "筛选…" : filter_,
         empty ? t.text_tertiary : t.text_primary);
  if (filter_focus_ && !empty)
    p.fill(Rect{fr.x + 8 + p.text_width(filter_) + 1, fr.y + 4, 1, fr.h - 8}, t.accent);
}

void Problems::filter_text(const std::string& s) {
  filter_ += s;
  rebuild_shown();
}

void Problems::filter_backspace() {
  if (filter_.empty()) return;
  // 退掉一个完整的 UTF-8 字符，别把多字节截断
  size_t n = filter_.size() - 1;
  while (n > 0 && (static_cast<unsigned char>(filter_[n]) & 0xC0) == 0x80) --n;
  filter_.erase(n);
  rebuild_shown();
}

void Problems::filter_clear() {
  filter_.clear();
  rebuild_shown();
}

int Problems::row_at(double y) const {
  const double top = list_top();
  if (y < top || y >= area_.bottom()) return -1;
  const int index = static_cast<int>((y - top) / lh_) + first_row_;
  return (index >= 0 && index < static_cast<int>(shown_.size())) ? index : -1;
}

void Problems::mouse_move(double x, double y) {
  (void)x;
  hot_row_ = visible_ ? row_at(y) : -1;
}

void Problems::scroll(int delta) {
  if (!visible_) return;
  const int visible_rows = std::max(1, static_cast<int>((area_.h - header_h_ - filter_h_) / lh_));
  const int max_first = std::max(0, static_cast<int>(shown_.size()) - visible_rows);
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
    if (!rows_.empty()) title += " " + std::to_string(shown_.size());
    p.text(area_.x + 14, area_.y + (header_h_ - lh_) / 2 + p.ascent(), title, t.text_primary);
    draw_filter(p, t);
  } else if (filter_h_ > 0) {
    p.fill(Rect{area_.x, area_.y, area_.w, filter_h_}, t.elevated);
    p.fill(Rect{area_.x, area_.y + filter_h_ - 1, area_.w, 1}, t.hairline);
    draw_filter(p, t);
  }

  if (rows_.empty() || shown_.empty()) {
    p.text(area_.x + 14, list_top() + lh_ / 2 + p.ascent(),
           filter_.empty() ? "没有发现问题" : "没有匹配的问题", t.text_tertiary);
    return;
  }

  const int visible_rows = std::max(1, static_cast<int>((area_.h - header_h_ - filter_h_) / lh_));
  const int end = std::min(static_cast<int>(shown_.size()), first_row_ + visible_rows);
  for (int i = first_row_; i < end; ++i) {
    const Row& row = rows_[static_cast<size_t>(shown_[static_cast<size_t>(i)])];
    const double y = list_top() + (i - first_row_) * lh_;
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
