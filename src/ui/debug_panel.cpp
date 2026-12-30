#include "ui/debug_panel.h"

#include <algorithm>

#include "core/text.h"

namespace ui {
namespace {

void text_fit(Painter& p, double x, double right, double baseline, std::string_view text,
              Color color) {
  const double available = right - x;
  if (available <= 0 || text.empty()) return;
  if (p.text_width(text) <= available) {
    p.text(x, baseline, text, color);
    return;
  }
  constexpr std::string_view ellipsis = "…";
  const double budget = available - p.text_width(ellipsis);
  size_t cut = 0;
  while (cut < text.size()) {
    const size_t next =
        std::min(text.size(), cut + std::max<size_t>(1, core::utf8_len(text[cut])));
    if (p.text_width(text.substr(0, next)) > budget) break;
    cut = next;
  }
  p.text(x, baseline, std::string(text.substr(0, cut)) + std::string(ellipsis), color);
}

}  // namespace

void DebugPanel::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void DebugPanel::set_breakpoints(std::vector<BreakpointRow> rows) {
  breaks_ = std::move(rows);
  scroll_.reset(0);
  ++ui_rev_;
}

void DebugPanel::set_frames(std::vector<core::DapFrame> frames) {
  frames_ = std::move(frames);
  scroll_.reset(0);
  ++ui_rev_;
}

void DebugPanel::set_watches(std::vector<WatchRow> rows) {
  watches_ = std::move(rows);
  ++ui_rev_;
}

void DebugPanel::set_variables(std::vector<core::DapVar> vars) {
  std::vector<VariableRow> rows;
  rows.reserve(vars.size());
  for (const core::DapVar& v : vars) {
    VariableRow row;
    row.var = v;
    row.expandable = v.variables_reference > 0;
    row.key = v.name;
    rows.push_back(std::move(row));
  }
  set_variable_rows(std::move(rows));
  scroll_.reset(0);
}

void DebugPanel::set_variable_rows(std::vector<VariableRow> rows) {
  var_rows_ = std::move(rows);
  ++ui_rev_;
}

void DebugPanel::clear() {
  frames_.clear();
  var_rows_.clear();
  scroll_.reset(0);
  hot_ = -1;
  ++ui_rev_;
}

std::string DebugPanel::variable_key_at(double x, double y) const {
  if (!visible_) return {};
  const int idx = row_at(y);
  if (idx < vars_first_row() || idx >= watch_title_row()) return {};
  const int vi = idx - vars_first_row();
  if (vi < 0 || vi >= static_cast<int>(var_rows_.size())) return {};
  if (x < area_.x || x >= area_.right()) return {};
  return var_rows_[static_cast<size_t>(vi)].key;
}

int DebugPanel::row_at(double y) const {
  const Rect b = body();
  if (y < b.y || y >= b.bottom()) return -1;
  return scroll_.hit_row(y - b.y, row_h(), total_rows());
}

void DebugPanel::mouse_move(double x, double y) {
  if (!visible_) return;
  const int prev = hot_;
  if (x < area_.x || x >= area_.right() || y < area_.y || y >= area_.bottom()) {
    hot_ = -1;
  } else {
    hot_ = row_at(y);
  }
  if (hot_ != prev) ++ui_rev_;
}

void DebugPanel::scroll(double rows) {
  const double rh = row_h();
  const double vis_rows = std::max(1.0, body().h / rh);
  scroll_.wheel_by_rows(rows, lh_, rh, total_rows(), vis_rows);
}

int DebugPanel::breakpoint_at(double x, double y) const {
  if (!visible_) return -1;
  const int idx = row_at(y);
  if (idx >= 1 && idx < head_rows()) return idx - 1;
  return -1;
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
  if (exc_uncaught_ == uncaught && exc_caught_ == caught) return;
  exc_uncaught_ = uncaught;
  exc_caught_ = caught;
  ++ui_rev_;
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
  UiFontScope ui_font(p);
  p.fill(area_, t.sidebar);
  const double hh = header_h();
  p.fill(Rect{area_.x, area_.y, area_.w, hh}, t.sidebar);
  p.fill(Rect{area_.x, area_.y + hh - 1, area_.w, 1}, t.hairline);
  const double hb = area_.y + (hh - lh_) / 2 + asc_;
  p.text(area_.x + 14, hb, "运行和调试", t.text_secondary);

  const Rect b = body();
  const int total = total_rows();
  const double rh = row_h();
  const double vis_rows = std::max(1.0, b.h / rh);
  scroll_.clamp(total, vis_rows);
  p.save();
  p.clip(b);
  scroll_.step_frame();
  const int first = scroll_.draw_first_row(total);
  const int end = scroll_.draw_end_row(total, vis_rows);
  const double frac_y = scroll_.draw_frac_y(rh, p.pixel_scale());
  for (int i = first; i < end; ++i) {
    const double y = b.y + (i - first) * rh - frac_y;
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
      std::string label = bp.name + ":" + std::to_string(bp.line);
      if (!bp.log_message.empty())
        label += "  " + bp.log_message;
      else if (!bp.condition.empty())
        label += "  " + bp.condition;
      text_fit(p, area_.x + 20, area_.right() - 8, baseline, label,
               t.text_primary.with_alpha(0.9));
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
      const VariableRow& row = var_rows_[static_cast<size_t>(i - vars_first_row())];
      const core::DapVar& v = row.var;
      const double indent = static_cast<double>(row.depth) * 12.0;
      const double arrow_x = area_.x + 16 + indent;
      if (row.expandable)
        p.text(arrow_x, baseline, row.expanded ? "\uf282" : "\uf285", t.text_tertiary);
      const double x = arrow_x + 14.0;
      const double right = area_.right() - 8;
      const double name_w = std::min(adv_ * static_cast<double>(v.name.size() + 1),
                                     std::max(20.0, (right - x) * 0.45));
      text_fit(p, x, x + name_w, baseline, v.name, t.text_primary.with_alpha(0.9));
      text_fit(p, x + name_w, right, baseline, "= " + v.value, t.syntax_string);
      continue;
    }
    if (i == watch_title_row()) {
      p.text(area_.x + 12, baseline, "监视", t.text_tertiary);
      continue;
    }
    if (i >= watch_first_row() && i < frames_title_row()) {
      const WatchRow& w = watches_[static_cast<size_t>(i - watch_first_row())];
      const double wx = area_.x + 18;
      const double right = area_.right() - 8;
      const double expr_w = std::min(adv_ * static_cast<double>(w.expr.size() + 1),
                                     (right - wx) * 0.45);
      text_fit(p, wx, wx + expr_w, baseline, w.expr, t.text_primary.with_alpha(0.9));
      text_fit(p, wx + expr_w, right, baseline,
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
      const std::string suffix = ":" + std::to_string(f.line);
      const double right = area_.right() - 8 - p.text_width(suffix);
      text_fit(p, area_.x + 18, right - 4, baseline, f.name.empty() ? "?" : f.name,
               fi == 0 ? t.text_primary : t.text_secondary);
      p.text(right, baseline, suffix, t.text_tertiary);
    }
  }
  p.restore();
  p.fill(Rect{area_.right() - 1, area_.y, 1, area_.h}, t.border);
}

}  // namespace ui
