#include "ui/diff_view.h"

#include <algorithm>

namespace ui {

namespace {

constexpr double kTitleH = 28;

std::vector<std::string> split_lines(const std::string& text) {
  std::vector<std::string> out;
  size_t b = 0;
  while (b <= text.size()) {
    const size_t e = text.find('\n', b);
    if (e == std::string::npos) {
      if (b < text.size()) out.push_back(text.substr(b));
      break;
    }
    out.push_back(text.substr(b, e - b));
    b = e + 1;
  }
  return out;
}

}  // namespace

void DiffView::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void DiffView::open(std::string title, const std::string& old_text, const std::string& new_text) {
  title_ = std::move(title);
  build(old_text, new_text);
  scroll_ = 0;
  visible_ = true;
}

void DiffView::build(const std::string& old_text, const std::string& new_text) {
  rows_.clear();
  added_ = 0;
  removed_ = 0;
  const std::vector<std::string> a = split_lines(old_text);
  const std::vector<std::string> b = split_lines(new_text);
  // 先跳过完全相同的开头和结尾，只对中间段做逐行配对
  size_t head = 0;
  while (head < a.size() && head < b.size() && a[head] == b[head]) ++head;
  size_t tail = 0;
  while (tail < a.size() - head && tail < b.size() - head &&
         a[a.size() - 1 - tail] == b[b.size() - 1 - tail])
    ++tail;
  for (size_t i = 0; i < head; ++i) {
    Row r;
    r.kind = Kind::Same;
    r.a = static_cast<int>(i);
    r.b = static_cast<int>(i);
    r.text_a = a[i];
    r.text_b = b[i];
    rows_.push_back(std::move(r));
  }
  const size_t a_mid = a.size() - head - tail;
  const size_t b_mid = b.size() - head - tail;
  for (size_t i = 0; i < std::max(a_mid, b_mid); ++i) {
    Row r;
    const bool ha = i < a_mid;
    const bool hb = i < b_mid;
    r.a = ha ? static_cast<int>(head + i) : -1;
    r.b = hb ? static_cast<int>(head + i) : -1;
    if (ha) r.text_a = a[head + i];
    if (hb) r.text_b = b[head + i];
    if (ha && hb && r.text_a == r.text_b) {
      r.kind = Kind::Same;
    } else if (ha && hb) {
      r.kind = Kind::Change;
      ++added_;
      ++removed_;
    } else if (ha) {
      r.kind = Kind::Del;
      ++removed_;
    } else {
      r.kind = Kind::Add;
      ++added_;
    }
    rows_.push_back(std::move(r));
  }
  for (size_t i = tail; i > 0; --i) {
    Row r;
    r.kind = Kind::Same;
    r.a = static_cast<int>(a.size() - i);
    r.b = static_cast<int>(b.size() - i);
    r.text_a = a[a.size() - i];
    r.text_b = b[b.size() - i];
    rows_.push_back(std::move(r));
  }
}

int DiffView::rows_visible() const {
  const int h = static_cast<int>(std::max(0.0, area_.h - kTitleH));
  return std::max(1, static_cast<int>(h / lh_));
}

void DiffView::clamp_scroll() {
  const int max_scroll = std::max(0, static_cast<int>(rows_.size()) - rows_visible());
  scroll_ = std::clamp(scroll_, 0, max_scroll);
}

void DiffView::scroll(double rows) {
  const bool was = visible_;
  scroll_ += static_cast<int>(rows);
  clamp_scroll();
  visible_ = was;
}

bool DiffView::key(const KeyEvent& ev) {
  if (!visible_) return false;
  if (ev.key == Key::Escape) {
    close();
    return true;
  }
  if (ev.key == Key::PageDown) {
    scroll(rows_visible() - 1);
    return true;
  }
  if (ev.key == Key::PageUp) {
    scroll(-(rows_visible() - 1));
    return true;
  }
  if (ev.key == Key::Down) {
    scroll(1);
    return true;
  }
  if (ev.key == Key::Up) {
    scroll(-1);
    return true;
  }
  return true;  // 差异视图只读，吞掉其余按键
}

void DiffView::draw(Painter& p, const Theme& t) {
  if (!visible_) return;
  p.fill(area_, t.window);
  p.frame(area_, t.hairline, 1);
  // 标题条：文件名与增删统计
  p.fill({area_.x, area_.y, area_.w, kTitleH}, t.panel);
  p.fill({area_.x, area_.y + kTitleH - 1, area_.w, 1}, t.hairline);
  const std::string stats = "  +" + std::to_string(added_) + "  -" + std::to_string(removed_);
  p.text(area_.x + 12, area_.y + kTitleH / 2 + asc_ / 2 - 3, title_ + "  (磁盘 ↔ 编辑区)", t.text_primary);
  p.text(area_.right() - 14 - p.text_width(stats), area_.y + kTitleH / 2 + asc_ / 2 - 3, stats,
         t.text_secondary);

  const double top = area_.y + kTitleH;
  const double body_h = std::max(0.0, area_.bottom() - top);
  p.save();
  p.clip({area_.x + 1, top, area_.w - 2, body_h});
  const double half = (area_.w - 2) / 2;
  const double mid = area_.x + 1 + half;
  p.fill({mid, top, 1, body_h}, t.hairline);
  const int vis = rows_visible();
  const int end = std::min(static_cast<int>(rows_.size()), scroll_ + vis + 1);
  for (int i = scroll_; i < end; ++i) {
    const Row& r = rows_[static_cast<size_t>(i)];
    const double y = top + (i - scroll_) * lh_;
    const Rect left{area_.x + 1, y, half - 1, lh_};
    const Rect right{mid + 1, y, area_.w - 2 - half - 1, lh_};
    if (r.kind == Kind::Del || r.kind == Kind::Change)
      p.fill(left, t.syntax_error.with_alpha(0.16));
    if (r.kind == Kind::Add || r.kind == Kind::Change)
      p.fill(right, t.syntax_type.with_alpha(0.16));
    const double base = y + asc_ + 3;
    if (r.a >= 0) {
      const std::string num = std::to_string(r.a + 1);
      p.text(left.x + 4, base, num, t.text_tertiary);
      p.text(left.x + 40, base, r.text_a, t.syntax_plain);
    }
    if (r.b >= 0) {
      const std::string num = std::to_string(r.b + 1);
      p.text(right.x + 4, base, num, t.text_tertiary);
      p.text(right.x + 40, base, r.text_b, t.syntax_plain);
    }
  }
  p.restore();
}

}  // namespace ui
