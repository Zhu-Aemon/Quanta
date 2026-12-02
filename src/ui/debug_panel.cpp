#include "ui/debug_panel.h"

#include <algorithm>

namespace ui {

void DebugPanel::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void DebugPanel::set_breakpoints(std::vector<BreakpointRow> rows) {
  breaks_ = std::move(rows);
  scroll_ = 0;
}

void DebugPanel::set_frames(std::vector<core::DapFrame> frames) {
  frames_ = std::move(frames);
  scroll_ = 0;
}

void DebugPanel::set_watches(std::vector<WatchRow> rows) { watches_ = std::move(rows); }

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

int DebugPanel::row_at(double y) const {
  const Rect b = body();
  if (y < b.y || y >= b.bottom()) return -1;
  return static_cast<int>((y - b.y) / row_h()) + scroll_;
}

void DebugPanel::mouse_move(double x, double y) {
  (void)x;
  if (!visible_) return;
  const int idx = row_at(y);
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
  const int idx = row_at(y);
  if (idx < 0 || idx >= total_rows()) return -1;
  if (idx >= 1 && idx < head_rows()) return -(idx - 1) - 1;
  if (idx >= frames_first_row()) {
    const int frame = idx - frames_first_row();
    if (frame < static_cast<int>(frames_.size())) return frame;
  }
  return -1;
}

void DebugPanel::set_exception_flags(bool uncaught, bool caught) {
  exc_uncaught_ = uncaught;
  exc_caught_ = caught;
}

int DebugPanel::mouse_exception(double x, double y) {
  if (!visible_) return -1;
  const int idx = row_at(y);
  if (idx != exc_uncaught_row() && idx != exc_caught_row()) return -1;
  const Rect b = body();
  if (x < b.x || x > b.x + b.w) return -1;
  return idx == exc_uncaught_row() ? 0 : 1;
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
    if (i == hot_) p.fill(Rect{area_.x, y, area_.w, rh}, t.hover);

    if (i == 0) {
      p.text(area_.x + 12, baseline, "断点", t.text_tertiary);
      continue;
    }
    if (i < head_rows()) {
      const BreakpointRow& bp = breaks_[static_cast<size_t>(i - 1)];
      p.fill(Rect{area_.x + 6, baseline - 6, 6, 6},
             bp.log_message.empty() ? t.syntax_error : t.syntax_keyword);
      p.text(area_.x + 20, baseline, bp.name + ":" + std::to_string(bp.line),
             t.text_primary.with_alpha(0.9));
      if (!bp.log_message.empty())
        p.text(area_.x + 20, baseline + lh_, bp.log_message, t.syntax_comment);
      else if (!bp.condition.empty())
        p.text(area_.x + 20, baseline + lh_, bp.condition, t.syntax_comment);
      continue;
    }
    if (i == exc_uncaught_row() || i == exc_caught_row()) {
      const bool on = i == exc_uncaught_row() ? exc_uncaught_ : exc_caught_;
      const Rect box{area_.x + 14, baseline - 8, 11, 11};
      p.fill(box, on ? t.accent : t.elevated);
      if (on) p.text(box.x + 2, baseline - 1, "v", t.window);
      p.text(area_.x + 32, baseline, i == exc_uncaught_row() ? "未捕获异常" : "已捕获异常",
             t.text_primary.with_alpha(0.9));
      continue;
    }
    if (i == vars_title_row()) {
      p.text(area_.x + 12, baseline, "变量", t.text_tertiary);
      continue;
    }
    if (i >= vars_first_row() && i < watch_title_row()) {
      const core::DapVar& v = vars_[static_cast<size_t>(i - vars_first_row())];
      const double x = area_.x + 18;
      p.text(x, baseline, v.name, t.text_primary.with_alpha(0.9));
      p.text(x + adv_ * static_cast<double>(v.name.size()) + adv_, baseline, "= " + v.value,
             t.syntax_string);
      continue;
    }
    if (i == watch_title_row()) {
      p.text(area_.x + 12, baseline, "监视", t.text_tertiary);
      continue;
    }
    if (i >= watch_first_row() && i < frames_title_row()) {
      const WatchRow& w = watches_[static_cast<size_t>(i - watch_first_row())];
      const double wx = area_.x + 18;
      p.text(wx, baseline, w.expr, t.text_primary.with_alpha(0.9));
      p.text(wx + adv_ * static_cast<double>(w.expr.size()) + adv_, baseline,
             "= " + (w.value.empty() ? "…" : w.value), t.syntax_string);
      continue;
    }
    if (i == frames_title_row()) {
      p.text(area_.x + 12, baseline, "调用栈", t.text_tertiary);
      continue;
    }
    const int fi = i - frames_first_row();
    if (fi >= 0 && fi < static_cast<int>(frames_.size())) {
      const core::DapFrame& f = frames_[static_cast<size_t>(fi)];
      p.text(area_.x + 18, baseline, f.name.empty() ? "?" : f.name,
             fi == 0 ? t.text_primary : t.text_secondary);
      p.text(area_.x + 18 + adv_ * static_cast<double>(f.name.size() + 1), baseline,
             ":" + std::to_string(f.line), t.text_tertiary);
    }
  }
  p.restore();
}

}  // namespace ui
