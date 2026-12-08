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

std::vector<std::pair<size_t, size_t>> slice_wrapped(const std::string& text, double max_w,
                                                     double adv, double adv_wide) {
  std::vector<std::pair<size_t, size_t>> slices;
  if (text.empty()) {
    slices.emplace_back(0, 0);
    return slices;
  }
  const double limit = std::max(adv, max_w);
  size_t line_start = 0;
  size_t pos = 0;
  size_t last_space_end = std::string::npos;
  double width = 0;
  while (pos < text.size()) {
    const size_t len = std::min(core::utf8_len(static_cast<unsigned char>(text[pos])),
                                text.size() - pos);
    const double cw = core::utf8_wide(text, pos) ? adv_wide : adv;
    if (pos > line_start && width + cw > limit) {
      size_t split = pos;
      if (last_space_end != std::string::npos && last_space_end > line_start) {
        split = last_space_end;
      }
      slices.emplace_back(line_start, split - line_start);
      line_start = split;
      pos = split;
      last_space_end = std::string::npos;
      width = 0;
      continue;
    }
    width += cw;
    if (text[pos] == ' ') last_space_end = pos + len;
    pos += len;
  }
  if (line_start < text.size()) slices.emplace_back(line_start, text.size() - line_start);
  return slices;
}

}  // namespace

void DiffView::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  if (adv_ != advance || adv_wide_ != advance_wide) wrap_dirty_ = true;
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void DiffView::set_word_wrap(bool on) {
  if (wrap_ == on) return;
  const int anchor_row =
      wrap_ ? (scroll_ >= 0 && scroll_ < static_cast<int>(wrapped_.size()) ? wrapped_[scroll_].row
                                                                          : 0)
            : scroll_;
  wrap_ = on;
  wrap_dirty_ = true;
  if (wrap_) {
    scroll_x_ = 0;
    pending_anchor_row_ = anchor_row;
  } else {
    pending_anchor_row_ = -1;
    scroll_ = anchor_row;
  }
  clamp_scroll();
}

void DiffView::open(std::string title, const std::string& old_text, const std::string& new_text) {
  title_ = std::move(title);
  build(old_text, new_text);
  scroll_ = 0;
  scroll_x_ = 0;
  hot_close_ = false;
  hot_wrap_ = false;
  wrap_dirty_ = true;
  visible_ = true;
  // 若首个差异离顶部很远，打开时直接滚到首个差异前几行，省得先翻几页白板。
  first_diff_row_ = -1;
  for (int i = 0; i < static_cast<int>(rows_.size()); ++i) {
    if (rows_[static_cast<size_t>(i)].kind != Kind::Same) {
      first_diff_row_ = i;
      break;
    }
  }
  pending_jump_diff_ = first_diff_row_ >= 0 && wrap_;
  pending_anchor_row_ = -1;
  const int vis = rows_visible();
  if (!wrap_ && first_diff_row_ >= 0 && first_diff_row_ >= vis - 2) {
    scroll_ = std::max(0, first_diff_row_ - 3);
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

void DiffView::rebuild_wrap(double code_w) {
  if (!wrap_) {
    wrapped_.clear();
    wrap_dirty_ = false;
    return;
  }
  if (!wrap_dirty_ && std::abs(wrapped_w_ - code_w) <= 0.5) return;
  wrapped_.clear();
  wrapped_w_ = code_w;
  wrap_dirty_ = false;
  int jump_visual = -1;
  int anchor_visual = -1;
  for (int i = 0; i < static_cast<int>(rows_.size()); ++i) {
    const Row& r = rows_[static_cast<size_t>(i)];
    if (i == first_diff_row_ && jump_visual < 0) {
      jump_visual = static_cast<int>(wrapped_.size());
    }
    if (i == pending_anchor_row_ && anchor_visual < 0) {
      anchor_visual = static_cast<int>(wrapped_.size());
    }
    const auto sa = r.a >= 0 ? slice_wrapped(r.text_a, code_w, adv_, adv_wide_)
                             : std::vector<std::pair<size_t, size_t>>{{0, 0}};
    const auto sb = r.b >= 0 ? slice_wrapped(r.text_b, code_w, adv_, adv_wide_)
                             : std::vector<std::pair<size_t, size_t>>{{0, 0}};
    const size_t n = std::max(sa.size(), sb.size());
    for (size_t k = 0; k < n; ++k) {
      VisualRow vr;
      vr.row = i;
      vr.head = k == 0;
      if (r.a >= 0 && k < sa.size()) {
        vr.a_off = sa[k].first;
        vr.a_len = sa[k].second;
      }
      if (r.b >= 0 && k < sb.size()) {
        vr.b_off = sb[k].first;
        vr.b_len = sb[k].second;
      }
      wrapped_.push_back(vr);
    }
  }
  if (pending_jump_diff_) {
    pending_jump_diff_ = false;
    const int vis = rows_visible();
    if (jump_visual >= 0 && jump_visual >= vis - 2) scroll_ = std::max(0, jump_visual - 3);
  } else if (pending_anchor_row_ >= 0) {
    if (anchor_visual >= 0) scroll_ = anchor_visual;
    pending_anchor_row_ = -1;
  }
  clamp_scroll();
}

int DiffView::total_rows() const {
  return wrap_ ? static_cast<int>(wrapped_.size()) : static_cast<int>(rows_.size());
}

double DiffView::title_height() const { return std::max(kTitleH, lh_ + 10.0); }

int DiffView::rows_visible() const {
  const int h = static_cast<int>(std::max(0.0, area_.h - title_height()));
  return std::max(1, static_cast<int>(h / lh_));
}

void DiffView::clamp_scroll() {
  const int max_scroll = std::max(0, total_rows() - rows_visible());
  scroll_ = std::clamp(scroll_, 0, max_scroll);
  scroll_x_ = wrap_ ? 0.0 : std::clamp(scroll_x_, 0.0, std::max(0.0, max_scroll_x_));
}

void DiffView::scroll(double rows, bool horizontal) {
  if (horizontal) {
    if (!wrap_) scroll_x_ += rows * adv_ * 4.0;
  } else {
    scroll_ += static_cast<int>(rows);
  }
  clamp_scroll();
}

bool DiffView::mouse_down(double x, double y) {
  if (!visible_) return false;
  if (inside(wrap_box_, x, y)) {
    set_word_wrap(!wrap_);
    return true;
  }
  if (inside(close_box_, x, y)) {
    close();
    return true;
  }
  return false;
}

void DiffView::mouse_move(double x, double y) {
  if (!visible_) return;
  hot_wrap_ = inside(wrap_box_, x, y);
  hot_close_ = inside(close_box_, x, y);
}

bool DiffView::key(const KeyEvent& ev) {
  if (!visible_) return false;
  if (ev.alt && (ev.code == 'z' || ev.code == 'Z')) {
    set_word_wrap(!wrap_);
    return true;
  }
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

  // 标题条：标题、Word Wrap 开关、增删统计与关闭按钮
  const double th = title_height();
  p.fill({area_.x, area_.y, area_.w, th}, t.panel);
  p.fill({area_.x, area_.y + th - 1, area_.w, 1}, t.hairline);
  close_box_ = Rect{area_.right() - 28, area_.y + 4, 20, th - 8};
  if (hot_close_) p.fill_rounded(close_box_, 4, ui_hover(t));
  wrap_box_ = Rect{};
  {
    UiFontScope ui_font(p);
    const double title_base = area_.y + (th - lh_) / 2 + asc_;
    const double close_w = p.text_width("×");
    p.text(close_box_.x + (close_box_.w - close_w) / 2, title_base, "×", t.text_secondary);

    const std::string stats = "+" + std::to_string(added_) + "  -" + std::to_string(removed_);
    const double stats_w = p.text_width(stats);
    const double stats_x = close_box_.x - 10 - stats_w;
    p.text(stats_x, title_base, stats, t.text_secondary);

    constexpr std::string_view kWrapLabel = "Word Wrap";
    const double wrap_w = p.text_width(kWrapLabel) + 18.0;
    const double wrap_h = std::max(20.0, th - 10.0);
    wrap_box_ = Rect{stats_x - 12 - wrap_w, area_.y + (th - wrap_h) / 2, wrap_w, wrap_h};
    if (wrap_box_.x > area_.x + 120) {
      const Color bg = wrap_ ? ui_active_row(t) : (hot_wrap_ ? ui_hover(t) : t.elevated);
      p.fill_rounded(wrap_box_, 5, bg);
      p.frame_rounded(wrap_box_, 5, wrap_ ? t.accent : t.border.with_alpha(0.75), 1);
      p.text(wrap_box_.x + 9, title_base, kWrapLabel, wrap_ ? t.text_primary : t.text_secondary);
    } else {
      wrap_box_ = Rect{};
    }
    const double title_right = (wrap_box_.w > 0 ? wrap_box_.x : stats_x) - 10;
    text_fit(p, area_.x + 12, title_right, title_base, title_, t.text_primary);
  }

  const double top = area_.y + th;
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
  // 留出右侧垂直滚动条 10px 空间，开启折行时文本绝不压到滚动条底下。
  const double code_w =
      std::max(adv_ * 4.0, std::min(left_pane.w, right_pane.w) - gutter_w - code_pad - 12.0);
  if (wrap_) rebuild_wrap(code_w);

  const int vis = rows_visible();
  const int count = total_rows();
  const int end = std::min(count, scroll_ + vis + 1);
  const double pad_top = std::max(1.0, (lh_ - asc_) * 0.5);

  // 第一遍画背景色块与行号，左右两栏代码各自独立裁剪后再画，避免长行越过中线互相覆盖。
  double longest_line = 0;
  for (int i = scroll_; i < end; ++i) {
    const Row& r = wrap_ ? rows_[static_cast<size_t>(wrapped_[static_cast<size_t>(i)].row)]
                         : rows_[static_cast<size_t>(i)];
    const bool draw_num = !wrap_ || wrapped_[static_cast<size_t>(i)].head;
    const double y = top + (i - scroll_) * lh_;
    const Rect left{left_pane.x, y, left_pane.w, lh_};
    const Rect right{right_pane.x, y, right_pane.w, lh_};
    if (r.kind == Kind::Del || r.kind == Kind::Change)
      p.fill(left, t.syntax_error.with_alpha(0.16));
    if (r.kind == Kind::Add || r.kind == Kind::Change)
      p.fill(right, t.syntax_type.with_alpha(0.16));
    if (draw_num) {
      const double base = y + pad_top + asc_;
      if (r.a >= 0) {
        const std::string num = std::to_string(r.a + 1);
        p.text(left_pane.x + gutter_w - 8 - p.text_width(num), base, num, t.text_tertiary);
        if (!wrap_ && !r.text_a.empty()) longest_line = std::max(longest_line, p.text_width(r.text_a));
      }
      if (r.b >= 0) {
        const std::string num = std::to_string(r.b + 1);
        p.text(right_pane.x + gutter_w - 8 - p.text_width(num), base, num, t.text_tertiary);
        if (!wrap_ && !r.text_b.empty()) longest_line = std::max(longest_line, p.text_width(r.text_b));
      }
    }
  }
  max_scroll_x_ = wrap_ ? 0.0 : std::max(0.0, longest_line - code_w + 20.0);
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
      const double y = top + (i - scroll_) * lh_;
      std::string_view sv;
      if (wrap_) {
        const VisualRow& vr = wrapped_[static_cast<size_t>(i)];
        const Row& r = rows_[static_cast<size_t>(vr.row)];
        if (r.a < 0 || vr.a_len == 0) continue;
        sv = std::string_view(r.text_a).substr(vr.a_off, vr.a_len);
      } else {
        const Row& r = rows_[static_cast<size_t>(i)];
        if (r.a < 0 || r.text_a.empty()) continue;
        sv = r.text_a;
      }
      p.text(left_pane.x + gutter_w + code_pad - scroll_x_, y + pad_top + asc_, sv, t.syntax_plain);
    }
    p.restore();
  }

  // 右栏代码（严格裁剪在右栏代码区内）
  const Rect right_code{right_pane.x + gutter_w + 1, top,
                        std::max(0.0, right_pane.w - gutter_w - 10), body_h};
  if (right_code.w > 0) {
    p.save();
    p.clip(right_code);
    for (int i = scroll_; i < end; ++i) {
      const double y = top + (i - scroll_) * lh_;
      std::string_view sv;
      if (wrap_) {
        const VisualRow& vr = wrapped_[static_cast<size_t>(i)];
        const Row& r = rows_[static_cast<size_t>(vr.row)];
        if (r.b < 0 || vr.b_len == 0) continue;
        sv = std::string_view(r.text_b).substr(vr.b_off, vr.b_len);
      } else {
        const Row& r = rows_[static_cast<size_t>(i)];
        if (r.b < 0 || r.text_b.empty()) continue;
        sv = r.text_b;
      }
      p.text(right_pane.x + gutter_w + code_pad - scroll_x_, y + pad_top + asc_, sv, t.syntax_plain);
    }
    p.restore();
  }

  // 右侧垂直滚动条
  if (count > vis && body_h > 24) {
    const double thumb_h = std::max(
        24.0, body_h * static_cast<double>(vis) / static_cast<double>(count));
    const double max_s = static_cast<double>(count - vis);
    const double thumb_y = top + (body_h - thumb_h) * (static_cast<double>(scroll_) / max_s);
    p.fill(Rect{area_.right() - 8, top, 6, body_h}, t.text_tertiary.with_alpha(0.08));
    p.fill(Rect{area_.right() - 7, thumb_y, 4, thumb_h}, t.text_tertiary.with_alpha(0.45));
  }

  p.restore();
}

}  // namespace ui
