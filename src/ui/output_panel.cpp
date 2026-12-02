#include "ui/output_panel.h"

#include <algorithm>

namespace ui {

void OutputPanel::append(std::string_view text) {
  partial_.append(text);
  size_t start = 0;
  for (;;) {
    const size_t nl = partial_.find('\n', start);
    if (nl == std::string::npos) break;
    std::string line = partial_.substr(start, nl - start);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    lines_.push_back(std::move(line));
    start = nl + 1;
  }
  partial_.erase(0, start);
  if (lines_.size() > 5000) lines_.erase(lines_.begin(), lines_.begin() + 2000);
  scroll_ = 0;  // 新输出回到跟随尾部
  clamp_scroll();
}

void OutputPanel::clear() {
  lines_.clear();
  partial_.clear();
  scroll_ = 0;
  exit_code_ = -2;
}

void OutputPanel::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void OutputPanel::resize(Rect area) { area_ = area; }

void OutputPanel::clamp_scroll() {
  const int visible = static_cast<int>((area_.h - header_h_) / lh_);
  const int max_scroll = std::max(0, static_cast<int>(lines_.size()) - visible);
  scroll_ = std::clamp(scroll_, 0, max_scroll);
}

void OutputPanel::scroll(double rows) {
  scroll_ -= static_cast<int>(rows);
  clamp_scroll();
}

void OutputPanel::draw(Painter& p, const Theme& t, int exit_code) {
  if (!visible_) return;
  exit_code_ = exit_code;
  clamp_scroll();

  p.fill(area_, t.panel);
  p.fill(Rect{area_.x, area_.y, area_.w, 1}, t.hairline);

  // 标题行：左边是面板名，右边是状态
  if (header_h_ > 0) {
    const double hb = area_.y + (header_h_ - lh_) / 2 + asc_;
    p.text(area_.x + 14, hb, title_, t.text_secondary);
    std::string status;
    if (exit_code == -1)
      status = "运行中…";
    else if (exit_code >= 0)
      status = exit_code == 0 ? "完成（退出码 0）" : "失败（退出码 " + std::to_string(exit_code) + "）";
    if (!status.empty()) {
      const Color c = exit_code == -1 ? t.text_tertiary : (exit_code == 0 ? t.accent : t.syntax_string);
      p.text(area_.right() - 18 - p.text_width(status), hb, status, c);
    }
  }

  p.save();
  p.clip(Rect{area_.x, area_.y + header_h_, area_.w, std::max(0.0, area_.h - header_h_)});
  const int total = static_cast<int>(lines_.size());
  const int visible = static_cast<int>((area_.h - header_h_) / lh_);
  const int first = std::max(0, total - visible - scroll_);
  double y = area_.y + header_h_;
  for (int i = first; i < total && i < first + visible + 1; ++i) {
    const std::string& line = lines_[static_cast<size_t>(i)];
    p.text(area_.x + 14, y + (lh_ - lh_) / 2 + asc_, line, t.text_primary.with_alpha(0.9));
    y += lh_;
  }
  if (!partial_.empty() && total - first < visible) p.text(area_.x + 14, y + asc_, partial_, t.text_primary);
  p.restore();
}

}  // namespace ui
