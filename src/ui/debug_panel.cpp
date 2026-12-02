#include "ui/debug_panel.h"

#include <algorithm>

namespace ui {

void DebugPanel::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void DebugPanel::set_frames(std::vector<core::DapFrame> frames) {
  frames_ = std::move(frames);
  scroll_ = 0;
}

void DebugPanel::set_variables(std::vector<core::DapVar> vars) {
  vars_ = std::move(vars);
  scroll_ = 0;
}

void DebugPanel::clear() {
  frames_.clear();
  vars_.clear();
  scroll_ = 0;
  hot_ = -1;
}

int DebugPanel::total_rows() const {
  // 变量区 1 行标题 + N 行；空一行；调用栈 1 行标题 + M 行
  return 1 + static_cast<int>(vars_.size()) + 1 + 1 + static_cast<int>(frames_.size());
}

void DebugPanel::mouse_move(double x, double y) {
  (void)x;
  if (!visible_) return;
  const Rect b = body();
  if (y < b.y || y >= b.bottom()) {
    hot_ = -1;
    return;
  }
  const int idx = static_cast<int>((y - b.y) / row_h()) + scroll_;
  hot_ = (idx >= 0 && idx < total_rows()) ? idx : -1;
}

void DebugPanel::scroll(double rows) {
  const int visible_rows = std::max(1, static_cast<int>(body().h / row_h()));
  const int max_scroll = std::max(0, total_rows() - visible_rows);
  scroll_ = std::clamp(scroll_ + static_cast<int>(rows), 0, max_scroll);
}

int DebugPanel::mouse_down(double x, double y) {
  (void)x;
  if (!visible_) return -1;
  const Rect b = body();
  if (y < b.y || y >= b.bottom()) return -1;
  const int idx = static_cast<int>((y - b.y) / row_h()) + scroll_;
  const int vars_block = 1 + static_cast<int>(vars_.size()) + 1;
  const int frame_idx = idx - vars_block;
  if (frame_idx < 0 || frame_idx >= static_cast<int>(frames_.size())) return -1;
  return frame_idx;
}

void DebugPanel::draw(Painter& p, const Theme& t) {
  if (!visible_) return;
  p.fill(area_, t.sidebar);
  p.fill(Rect{area_.x, area_.y, area_.w, kHeaderH}, t.sidebar);
  p.fill(Rect{area_.x, area_.y + kHeaderH - 1, area_.w, 1}, t.hairline);
  const double hb = area_.y + (kHeaderH - lh_) / 2 + asc_;
  p.text(area_.x + 14, hb, "运行和调试", t.text_secondary);

  const Rect b = body();
  p.save();
  p.clip(b);
  const double rh = row_h();
  const int visible_rows = static_cast<int>(b.h / rh) + 1;
  int row = 0;
  for (int i = scroll_; i < total_rows() && i < scroll_ + visible_rows; ++i, ++row) {
    const double y = b.y + row * rh;
    const double baseline = y + (rh - lh_) / 2 + asc_;
    const bool is_hot = i == hot_;
    if (is_hot) p.fill(Rect{area_.x, y, area_.w, rh}, t.hover);

    int k = i;
    if (k == 0) {
      p.text(area_.x + 12, baseline, "变量", t.text_tertiary);
      continue;
    }
    k -= 1;
    if (k < static_cast<int>(vars_.size())) {
      const core::DapVar& v = vars_[static_cast<size_t>(k)];
      double x = area_.x + 18;
      p.text(x, baseline, v.name, t.text_primary.with_alpha(0.9));
      x += adv_ * static_cast<double>(v.name.size()) + adv_;
      p.text(x, baseline, "= " + v.value, t.syntax_string);
      continue;
    }
    k -= static_cast<int>(vars_.size());
    if (k == 0) {
      p.text(area_.x + 12, baseline, "调用栈", t.text_tertiary);
      continue;
    }
    k -= 1;
    if (k < static_cast<int>(frames_.size())) {
      const core::DapFrame& f = frames_[static_cast<size_t>(k)];
      p.text(area_.x + 18, baseline, f.name.empty() ? "?" : f.name,
             k == 0 ? t.text_primary : t.text_secondary);
      const std::string where = ":" + std::to_string(f.line);
      p.text(area_.x + 18 + adv_ * static_cast<double>(f.name.size() + 1), baseline, where,
             t.text_tertiary);
    }
  }
  p.restore();
}

}  // namespace ui
