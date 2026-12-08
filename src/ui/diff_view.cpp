#include "ui/diff_view.h"

#include <algorithm>
#include <cmath>

#include "core/text.h"

namespace ui {

namespace {

constexpr double kTitleH = 28;

bool inside(const Rect& r, double x, double y) {
  return x >= r.x && x < r.right() && y >= r.y && y < r.bottom();
}

std::vector<std::string> split_lines(const std::string& text) {
  std::vector<std::string> out;
  size_t b = 0;
  while (b <= text.size()) {
    size_t e = text.find('\n', b);
    if (e == std::string::npos) {
      if (b < text.size()) {
        std::string line = text.substr(b);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        out.push_back(std::move(line));
      }
      break;
    }
    std::string line = text.substr(b, e - b);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    out.push_back(std::move(line));
    b = e + 1;
  }
  return out;
}

std::string expand_tabs(const std::string& s) {
  if (s.find('\t') == std::string::npos) return s;
  std::string out;
  out.reserve(s.size() + 8);
  for (char c : s) {
    if (c == '\t')
      out.append(4, ' ');
    else
      out.push_back(c);
  }
  return out;
}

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
  scroll_x_ = 0;
  hot_close_ = false;
  visible_ = true;
  // 若首个差异离顶部很远，打开时直接滚到首个差异前几行，省得先翻几页白板。
  int first_diff = -1;
  for (int i = 0; i < static_cast<int>(rows_.size()); ++i) {
    if (rows_[static_cast<size_t>(i)].kind != Kind::Same) {
      first_diff = i;
      break;
    }
  }
  const int vis = rows_visible();
  if (first_diff >= 0 && first_diff >= vis - 2) {
    scroll_ = std::max(0, first_diff - 3);
    clamp_scroll();
  }
}

void DiffView::build(const std::string& old_text, const std::string& new_text) {
  rows_.clear();
  added_ = 0;
  removed_ = 0;
  max_line_ = 1;
  const std::vector<std::string> a = split_lines(old_text);
  const std::vector<std::string> b = split_lines(new_text);
  max_line_ = std::max<int>({1, static_cast<int>(a.size()), static_cast<int>(b.size())});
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
    r.text_a = expand_tabs(a[i]);
    r.text_b = expand_tabs(b[i]);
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
    const std::string raw_a = ha ? a[head + i] : std::string();
    const std::string raw_b = hb ? b[head + i] : std::string();
    if (ha && hb && raw_a == raw_b) {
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
    if (ha) r.text_a = expand_tabs(raw_a);
    if (hb) r.text_b = expand_tabs(raw_b);
    rows_.push_back(std::move(r));
  }
  for (size_t i = tail; i > 0; --i) {
    Row r;
    r.kind = Kind::Same;
    r.a = static_cast<int>(a.size() - i);
    r.b = static_cast<int>(b.size() - i);
    r.text_a = expand_tabs(a[a.size() - i]);
    r.text_b = expand_tabs(b[b.size() - i]);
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
  scroll_x_ = std::clamp(scroll_x_, 0.0, std::max(0.0, max_scroll_x_));
}

void DiffView::scroll(double rows, bool horizontal) {
  if (horizontal) {
    scroll_x_ += rows * adv_ * 4.0;
  } else {
    scroll_ += static_cast<int>(rows);
  }
  clamp_scroll();
}

bool DiffView::mouse_down(double x, double y) {
  if (!visible_) return false;
  if (inside(close_box_, x, y)) {
    close();
    return true;
  }
  return false;
}

void DiffView::mouse_move(double x, double y) {
  if (!visible_) return;
  hot_close_ = inside(close_box_, x, y);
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
  if (ev.key == Key::Left) {
    scroll(-1, true);
    return true;
  }
  if (ev.key == Key::Right) {
    scroll(1, true);
    return true;
  }
  if (ev.key == Key::Home) {
    scroll_x_ = 0;
    return true;
  }
  return true;  // 差异视图只读，吞掉其余按键
}

void DiffView::draw(Painter& p, const Theme& t) {
  if (!visible_) return;
  p.fill(area_, t.window);
  p.frame(area_, t.hairline, 1);

  // 标题条：标题、增删统计与关闭按钮
  p.fill({area_.x, area_.y, area_.w, kTitleH}, t.panel);
  p.fill({area_.x, area_.y + kTitleH - 1, area_.w, 1}, t.hairline);
  close_box_ = Rect{area_.right() - 28, area_.y + 4, 20, kTitleH - 8};
  if (hot_close_) p.fill(close_box_, t.hover);
  {
    UiFontScope ui_font(p);
    const double title_base = area_.y + (kTitleH - lh_) / 2 + asc_;
    const double close_w = p.text_width("×");
    p.text(close_box_.x + (close_box_.w - close_w) / 2, title_base, "×", t.text_secondary);

    const std::string stats = "+" + std::to_string(added_) + "  -" + std::to_string(removed_);
    const double stats_w = p.text_width(stats);
    const double stats_x = close_box_.x - 10 - stats_w;
    p.text(stats_x, title_base, stats, t.text_secondary);
    text_fit(p, area_.x + 12, stats_x - 10, title_base, title_, t.text_primary);
  }

  const double top = area_.y + kTitleH;
  const double body_h = std::max(0.0, area_.bottom() - top - 1);
  if (body_h <= 0 || area_.w <= 4) return;

  p.save();
  p.clip({area_.x + 1, top, area_.w - 2, body_h});

  const double half = std::floor((area_.w - 2) / 2);
  const double mid = area_.x + 1 + half;
  const Rect left_pane{area_.x + 1, top, std::max(0.0, half), body_h};
  const Rect right_pane{mid + 1, top, std::max(0.0, area_.right() - 1 - (mid + 1)), body_h};

  const int digits = std::max(3, static_cast<int>(std::to_string(max_line_).size()));
  const double gutter_w =
      std::max(44.0, p.text_width(std::string(static_cast<size_t>(digits), '8')) + 18.0);
  const double code_pad = 10.0;
  const double code_w = std::max(1.0, std::min(left_pane.w, right_pane.w) - gutter_w - code_pad - 6);

  const int vis = rows_visible();
  const int end = std::min(static_cast<int>(rows_.size()), scroll_ + vis + 1);
  const double pad_top = std::max(1.0, (lh_ - asc_) * 0.5);

  // 第一遍画背景色块与行号，左右两栏代码各自独立裁剪后再画，避免长行越过中线互相覆盖。
  double longest_line = 0;
  for (int i = scroll_; i < end; ++i) {
    const Row& r = rows_[static_cast<size_t>(i)];
    const double y = top + (i - scroll_) * lh_;
    const Rect left{left_pane.x, y, left_pane.w, lh_};
    const Rect right{right_pane.x, y, right_pane.w, lh_};
    if (r.kind == Kind::Del || r.kind == Kind::Change)
      p.fill(left, t.syntax_error.with_alpha(0.16));
    if (r.kind == Kind::Add || r.kind == Kind::Change)
      p.fill(right, t.syntax_type.with_alpha(0.16));
    const double base = y + pad_top + asc_;
    if (r.a >= 0) {
      const std::string num = std::to_string(r.a + 1);
      p.text(left_pane.x + gutter_w - 8 - p.text_width(num), base, num, t.text_tertiary);
      if (!r.text_a.empty()) longest_line = std::max(longest_line, p.text_width(r.text_a));
    }
    if (r.b >= 0) {
      const std::string num = std::to_string(r.b + 1);
      p.text(right_pane.x + gutter_w - 8 - p.text_width(num), base, num, t.text_tertiary);
      if (!r.text_b.empty()) longest_line = std::max(longest_line, p.text_width(r.text_b));
    }
  }
  max_scroll_x_ = std::max(0.0, longest_line - code_w + 20.0);
  if (scroll_x_ > max_scroll_x_) scroll_x_ = max_scroll_x_;

  // 行号槽分隔线与中线
  p.fill({left_pane.x + gutter_w, top, 1, body_h}, t.hairline);
  p.fill({right_pane.x + gutter_w, top, 1, body_h}, t.hairline);
  p.fill({mid, top, 1, body_h}, t.hairline);

  // 左栏代码（严格裁剪在左栏代码区内）
  const Rect left_code{left_pane.x + gutter_w + 1, top,
                       std::max(0.0, left_pane.w - gutter_w - 2), body_h};
  if (left_code.w > 0) {
    p.save();
    p.clip(left_code);
    for (int i = scroll_; i < end; ++i) {
      const Row& r = rows_[static_cast<size_t>(i)];
      if (r.a < 0 || r.text_a.empty()) continue;
      const double y = top + (i - scroll_) * lh_;
      p.text(left_pane.x + gutter_w + code_pad - scroll_x_, y + pad_top + asc_, r.text_a,
             t.syntax_plain);
    }
    p.restore();
  }

  // 右栏代码（严格裁剪在右栏代码区内）
  const Rect right_code{right_pane.x + gutter_w + 1, top,
                        std::max(0.0, right_pane.w - gutter_w - 2), body_h};
  if (right_code.w > 0) {
    p.save();
    p.clip(right_code);
    for (int i = scroll_; i < end; ++i) {
      const Row& r = rows_[static_cast<size_t>(i)];
      if (r.b < 0 || r.text_b.empty()) continue;
      const double y = top + (i - scroll_) * lh_;
      p.text(right_pane.x + gutter_w + code_pad - scroll_x_, y + pad_top + asc_, r.text_b,
             t.syntax_plain);
    }
    p.restore();
  }

  // 右侧垂直滚动条
  if (static_cast<int>(rows_.size()) > vis && body_h > 24) {
    const double thumb_h = std::max(
        24.0, body_h * static_cast<double>(vis) / static_cast<double>(rows_.size()));
    const double max_s = static_cast<double>(rows_.size() - vis);
    const double thumb_y = top + (body_h - thumb_h) * (static_cast<double>(scroll_) / max_s);
    p.fill(Rect{area_.right() - 8, top, 6, body_h}, t.text_tertiary.with_alpha(0.08));
    p.fill(Rect{area_.right() - 7, thumb_y, 4, thumb_h}, t.text_tertiary.with_alpha(0.45));
  }

  p.restore();
}

}  // namespace ui
