#include "ui/search_view.h"

#include <algorithm>

#include "core/text.h"

namespace ui {
namespace {

/// 按像素宽度从尾部截断，避免把 UTF-8 字符切成半个。
std::string elide(Painter& p, std::string text, double avail) {
  if (p.text_width(text) <= avail) return text;
  while (!text.empty() && p.text_width(text + "...") > avail)
    text.erase(core::prev_codepoint(text, text.size()));
  return text + "...";
}

}  // namespace

void SearchView::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void SearchView::text(const std::string& s) {
  query_ += s;
  scroll_ = 0;
}

void SearchView::backspace() {
  while (!query_.empty()) {
    const unsigned char c = static_cast<unsigned char>(query_.back());
    query_.pop_back();
    if ((c & 0xC0) != 0x80) break;  // 只删一个 UTF-8 字符
  }
  scroll_ = 0;
}

void SearchView::set_results(std::vector<Hit> hits, std::string note) {
  hits_ = std::move(hits);
  note_ = std::move(note);
  scroll_ = 0;
  hot_ = -1;
}

void SearchView::clear_results() {
  hits_.clear();
  note_.clear();
  scroll_ = 0;
}

Rect SearchView::input_rect() const {
  return Rect{area_.x + 10, area_.y + kHeaderH + 7, area_.w - 20, kInputH};
}

void SearchView::draw(Painter& p, const Theme& t) {
  if (!visible_) return;
  p.fill(Rect{area_.x, area_.y, area_.w, area_.h}, t.sidebar);
  p.fill(Rect{area_.right() - 1, area_.y, 1, area_.h}, t.border);

  const double lh = p.line_height();
  const double asc = p.ascent();
  p.text(area_.x + 12, area_.y + (kHeaderH - lh) / 2 + asc, "搜索", t.text_primary);
  p.fill(Rect{area_.x, area_.y + kHeaderH, area_.w, 1}, t.hairline);

  const Rect box = input_rect();
  p.fill(box, t.elevated);
  p.frame(box, focus_ ? t.accent : t.hairline, 1);
  const std::string shown = query_.empty() ? "输入关键字后回车" : query_;
  p.text(box.x + 8, box.y + (box.h - lh) / 2 + asc, shown, query_.empty() ? t.text_tertiary : t.text_primary);

  const double list_top = box.bottom() + 10;
  if (query_.empty()) {
    p.text(area_.x + 12, list_top + lh, "支持子串匹配，最多 200 条", t.text_tertiary);
    return;
  }
  if (hits_.empty()) {
    const std::string msg = note_.empty() ? "回车开始搜索" : ("没有匹配：" + note_);
    p.text(area_.x + 12, list_top + lh, msg, t.text_tertiary);
    return;
  }

  const std::string head = std::to_string(hits_.size()) + " 条结果";
  p.text(area_.x + 12, list_top + asc, head, t.text_secondary);

  const double body = area_.bottom() - (list_top + lh + 6);
  const int rows = std::max(1, static_cast<int>(body / row_h()));
  const int max_scroll = std::max(0, static_cast<int>(hits_.size()) - rows);
  scroll_ = std::clamp(scroll_, 0, max_scroll);

  p.save();
  p.clip(Rect{area_.x, list_top + lh + 6, area_.w, body});
  double y = list_top + lh + 6;
  for (int i = scroll_; i < static_cast<int>(hits_.size()) && y < area_.bottom(); ++i) {
    if (i == hot_) p.fill(Rect{area_.x, y, area_.w - 1, row_h()}, t.hover);
    const Hit& h = hits_[static_cast<size_t>(i)];
    const std::string loc = elide(p, h.rel + ":" + std::to_string(h.line), area_.w - 24);
    p.text(area_.x + 12, y + asc, loc, t.text_primary);
    if (row_h() > lh + 2) {
      p.text(area_.x + 12, y + lh + asc - 2,
             elide(p, h.text, area_.w - 24 - 4), t.text_secondary);
    }
    y += row_h();
  }
  p.restore();
}

int SearchView::mouse_down(double x, double y) {
  if (!visible_) return -1;
  const Rect box0 = input_rect();
  if (x >= box0.x && x < box0.right() && y >= box0.y && y < box0.bottom()) {
    focus_ = true;
    return -2;
  }
  focus_ = false;
  const Rect box = input_rect();
  const double top = box.bottom() + 16 + lh_;
  if (y < top) return -1;
  const int idx = static_cast<int>((y - top) / row_h()) + scroll_;
  if (idx < 0 || idx >= static_cast<int>(hits_.size())) return -1;
  return idx;
}

void SearchView::scroll(double rows) {
  scroll_ = std::max(0, scroll_ - static_cast<int>(rows));
}

}  // namespace ui
