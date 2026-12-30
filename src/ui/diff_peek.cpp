#include "ui/diff_peek.h"

#include <algorithm>
#include <cmath>

#include "ui/syntax_paint.h"

namespace ui {

namespace {

Color peek_surface(const Theme& t) {
  if (is_light_theme(t)) {
    const int d = std::abs(t.elevated.r - t.window.r) + std::abs(t.elevated.g - t.window.g) +
                  std::abs(t.elevated.b - t.window.b);
    return d < 18 ? Color::hex(0xF5F7FA) : t.elevated;
  }
  const int d = std::abs(t.elevated.r - t.window.r) + std::abs(t.elevated.g - t.window.g) +
                std::abs(t.elevated.b - t.window.b);
  return d < 12 ? Color::hex(0x252932) : t.elevated;
}

}  // namespace

void DiffPeek::open(std::string title, core::Lang lang, std::vector<core::GitDiffHunk> hunks,
                    int hunk_index, double anchor_y, Actions actions) {
  hunks_ = std::move(hunks);
  if (hunks_.empty()) {
    close();
    return;
  }
  active_ = true;
  title_ = std::move(title);
  lang_ = lang;
  hunk_index_ = std::clamp(hunk_index, 0, static_cast<int>(hunks_.size()) - 1);
  anchor_y_ = anchor_y;
  actions_ = std::move(actions);
  hot_btn_ = -1;
  rebuild_lines();
}

void DiffPeek::close() {
  active_ = false;
  hunks_.clear();
  lines_.clear();
  actions_ = {};
  hot_btn_ = -1;
}

void DiffPeek::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void DiffPeek::rebuild_lines() {
  lines_.clear();
  scroll_.reset(0.0);
  if (hunk_index_ < 0 || hunk_index_ >= static_cast<int>(hunks_.size())) return;
  const core::GitDiffHunk& h = hunks_[static_cast<size_t>(hunk_index_)];
  int o = h.old_start;
  int n = h.new_start;
  for (const std::string& raw : h.lines) {
    if (raw.empty()) continue;
    const char ch = raw[0];
    if (ch == '\\') continue;
    DiffLine dl;
    dl.kind = (ch == '+' || ch == '-') ? ch : ' ';
    dl.text = raw.size() > 1 ? raw.substr(1) : "";
    if (dl.kind == '-') {
      dl.old_line = o++;
    } else if (dl.kind == '+') {
      dl.new_line = n++;
    } else {
      dl.old_line = o++;
      dl.new_line = n++;
    }
    lines_.push_back(std::move(dl));
  }
}

Rect DiffPeek::box() const {
  const double bw = std::clamp(area_.w - 48.0, 320.0, 760.0);
  const double hdr_h = std::max(34.0, lh_ + 14.0);
  const int vis = std::clamp(static_cast<int>(lines_.size()), 2, 12);
  const double body_h = vis * lh_ + 14.0;
  const double bh = std::min(hdr_h + body_h, std::max(120.0, area_.h - 24.0));
  const double bx = area_.x + 24.0;
  double by = anchor_y_ + lh_ + 6.0;
  if (by + bh > area_.bottom() - 8.0) {
    const double above = anchor_y_ - bh - 6.0;
    by = above >= area_.y + 6.0 ? above : std::max(area_.y + 6.0, area_.bottom() - bh - 8.0);
  }
  return Rect{bx, by, bw, bh};
}

void DiffPeek::draw(Painter& p, const Theme& t) {
  if (!active_ || hunks_.empty()) return;
  const Rect b = box();
  const Color bg = peek_surface(t);
  draw_soft_shadow(p, b, 10.0);
  p.fill_rounded(b, 10.0, bg);
  p.frame_rounded(b, 10.0, t.border, 1.0);

  const double hdr_h = std::max(34.0, lh_ + 14.0);
  const core::GitDiffHunk& h = hunks_[static_cast<size_t>(hunk_index_)];
  int adds = 0;
  int dels = 0;
  for (const DiffLine& l : lines_) {
    if (l.kind == '+') ++adds;
    else if (l.kind == '-') ++dels;
  }

  {
    UiFontScope ui_font(p);
    const double ulh = p.line_height();
    const double uasc = p.ascent();

    const Color hdr_bg = is_light_theme(t) ? t.sidebar : t.panel;
    p.fill_rounded(Rect{b.x + 1.0, b.y + 1.0, b.w - 2.0, hdr_h - 1.0}, 9.0, hdr_bg);
    p.fill(Rect{b.x + 1.0, b.y + hdr_h - 8.0, b.w - 2.0, 8.0}, hdr_bg);
    p.fill(Rect{b.x + 1.0, b.y + hdr_h, b.w - 2.0, 1.0}, t.hairline);

    const Color dot = adds > 0 && dels > 0 ? Color::hex(0x268BD2)
                      : dels > 0           ? Color::hex(0xDC322F)
                                           : Color::hex(0x2DA44E);
    p.fill_rounded(Rect{b.x + 12.0, b.y + (hdr_h - 8.0) / 2.0, 8.0, 8.0}, 4.0, dot);

    std::string label = "工作区更改";
    if (hunks_.size() > 1) {
      label += " (" + std::to_string(hunk_index_ + 1) + "/" + std::to_string(hunks_.size()) + ")";
    }
    double hx = b.x + 26.0;
    p.text(hx, b.y + (hdr_h - ulh) / 2.0 + uasc, label, t.text_primary);
    hx += p.text_width(label) + 10.0;
    if (adds > 0) {
      const std::string a = "+" + std::to_string(adds);
      p.text(hx, b.y + (hdr_h - ulh) / 2.0 + uasc, a, Color::hex(0x2DA44E));
      hx += p.text_width(a) + 6.0;
    }
    if (dels > 0) {
      const std::string d = "-" + std::to_string(dels);
      p.text(hx, b.y + (hdr_h - ulh) / 2.0 + uasc, d, Color::hex(0xDC322F));
    }

    // 右侧操作按钮：×、完整对比、还原、↓、↑
    const double bh = 22.0;
    const double by = b.y + (hdr_h - bh) / 2.0;
    double rx = b.right() - 8.0;
    auto place_btn = [&](Rect& out, std::string_view txt, int id, Color fg, bool accent_bg) {
      const double w = std::max(22.0, p.text_width(txt) + 12.0);
      rx -= w;
      out = Rect{rx, by, w, bh};
      if (hot_btn_ == id)
        p.fill_rounded(out, 5.0, accent_bg ? t.accent.with_alpha(0.22) : ui_hover(t));
      else if (accent_bg)
        p.fill_rounded(out, 5.0, t.accent.with_alpha(0.12));
      p.text(out.x + (out.w - p.text_width(txt)) / 2.0,
             out.y + (bh - ulh) / 2.0 + uasc, txt,
             hot_btn_ == id ? t.text_primary : fg);
      rx -= 4.0;
    };
    place_btn(close_box_, "×", 4, t.text_tertiary, false);
    place_btn(full_box_, "完整对比", 3, t.accent, true);
    place_btn(revert_box_, "还原此块", 2, t.text_secondary, false);
    if (hunks_.size() > 1) {
      place_btn(next_box_, "↓", 1, t.text_secondary, false);
      place_btn(prev_box_, "↑", 0, t.text_secondary, false);
    } else {
      prev_box_ = Rect{};
      next_box_ = Rect{};
    }
    (void)h;
  }

  // Diff 正文
  const Rect body{b.x + 1.0, b.y + hdr_h + 1.0, b.w - 2.0, std::max(0.0, b.h - hdr_h - 2.0)};
  p.fill_rounded(body, 9.0, t.window);
  p.fill(Rect{body.x, body.y, body.w, 8.0}, t.window);
  const double vis = std::max(1.0, (body.h - 12.0) / lh_);
  scroll_.clamp(static_cast<int>(lines_.size()), vis);

  std::vector<std::string> raw_lines;
  raw_lines.reserve(lines_.size());
  for (const DiffLine& dl : lines_) raw_lines.push_back(dl.text);
  const std::vector<std::vector<SyntaxSpan>> per_line =
      highlight_document_lines(raw_lines, lang_);

  p.save();
  p.clip(body);
  const double gutter_w = 56.0;
  p.fill(Rect{body.x + gutter_w, body.y, 1.0, body.h}, t.hairline);
  const double code_x = body.x + gutter_w + 18.0;
  const double code_right = body.right() - 12.0;
  const Color add_bg = Color::hex(0x2DA44E, is_light_theme(t) ? 0.11 : 0.18);
  const Color del_bg = Color::hex(0xDC322F, is_light_theme(t) ? 0.11 : 0.18);

  const int first = std::max(0, static_cast<int>(std::floor(scroll_.pos)));
  for (int i = first; i < static_cast<int>(lines_.size()); ++i) {
    const DiffLine& dl = lines_[static_cast<size_t>(i)];
    const double ry = body.y + 6.0 + (i - scroll_.pos) * lh_;
    if (ry >= body.bottom()) break;
    if (ry + lh_ <= body.y) continue;
    if (dl.kind == '+')
      p.fill(Rect{body.x, ry, body.w, lh_}, add_bg);
    else if (dl.kind == '-')
      p.fill(Rect{body.x, ry, body.w, lh_}, del_bg);

    const int lnum = dl.kind == '-' ? dl.old_line : dl.new_line;
    if (lnum > 0) {
      const std::string ns = std::to_string(lnum);
      p.text(body.x + gutter_w - 8.0 - p.text_width(ns), ry + asc_, ns, t.text_tertiary);
    }
    if (dl.kind == '+' || dl.kind == '-') {
      const std::string sign(1, dl.kind);
      p.text(body.x + gutter_w + 6.0, ry + asc_, sign,
             dl.kind == '+' ? Color::hex(0x2DA44E) : Color::hex(0xDC322F));
    }
    draw_highlighted_line_slice(p, t, code_x, code_x, code_right, ry + asc_, dl.text,
                                per_line[static_cast<size_t>(i)], 0, dl.text.size(), adv_,
                                adv_wide_);
  }

  if (static_cast<double>(lines_.size()) > vis) {
    const double track_h = std::max(1.0, body.h - 10.0);
    const double thumb_h =
        std::max(18.0, track_h * vis / static_cast<double>(lines_.size()));
    const double max_pos = std::max(0.001, static_cast<double>(lines_.size()) - vis);
    const double frac = std::clamp(scroll_.pos / max_pos, 0.0, 1.0);
    p.fill_rounded(Rect{body.right() - 6.0, body.y + 5.0, 3.0, track_h}, 1.5,
                   t.text_tertiary.with_alpha(0.12));
    p.fill_rounded(Rect{body.right() - 6.0, body.y + 5.0 + (track_h - thumb_h) * frac, 3.0, thumb_h},
                   1.5, t.text_tertiary.with_alpha(0.45));
  }
  p.restore();
}

bool DiffPeek::key(const KeyEvent& ev) {
  if (!active_) return false;
  if (ev.key == Key::Escape) {
    close();
    return true;
  }
  if (ev.key == Key::Up || ev.key == Key::Down) {
    return scroll(ev.key == Key::Up ? -2.0 : 2.0);
  }
  return false;
}

bool DiffPeek::scroll(double rows) {
  if (!active_) return false;
  const Rect b = box();
  const double hdr_h = std::max(34.0, lh_ + 14.0);
  const double vis = std::max(1.0, (b.h - hdr_h - 14.0) / lh_);
  const double prev = scroll_.pos;
  scroll_.scroll_by(rows, static_cast<int>(lines_.size()), vis);
  return scroll_.pos != prev;
}

bool DiffPeek::hit(double x, double y) const {
  if (!active_) return false;
  const Rect b = box();
  return x >= b.x && x <= b.right() && y >= b.y && y <= b.bottom();
}

bool DiffPeek::mouse_down(double x, double y) {
  if (!active_) return false;
  const Rect b = box();
  if (x < b.x || x > b.right() || y < b.y || y > b.bottom()) {
    close();
    return false;
  }
  auto hit = [&](const Rect& r) {
    return !r.empty() && x >= r.x && x <= r.right() && y >= r.y && y <= r.bottom();
  };
  if (hit(close_box_)) {
    close();
    return true;
  }
  if (hit(prev_box_) && hunks_.size() > 1) {
    hunk_index_ = (hunk_index_ - 1 + static_cast<int>(hunks_.size())) %
                  static_cast<int>(hunks_.size());
    rebuild_lines();
    return true;
  }
  if (hit(next_box_) && hunks_.size() > 1) {
    hunk_index_ = (hunk_index_ + 1) % static_cast<int>(hunks_.size());
    rebuild_lines();
    return true;
  }
  if (hit(revert_box_) && hunk_index_ >= 0 && hunk_index_ < static_cast<int>(hunks_.size())) {
    const core::GitDiffHunk h = hunks_[static_cast<size_t>(hunk_index_)];
    auto cb = actions_.on_revert_hunk;
    close();
    if (cb) cb(h);
    return true;
  }
  if (hit(full_box_)) {
    auto cb = actions_.on_open_full_diff;
    close();
    if (cb) cb();
    return true;
  }
  return true;
}

bool DiffPeek::mouse_move(double x, double y) {
  if (!active_) return false;
  auto hit = [&](const Rect& r) {
    return !r.empty() && x >= r.x && x <= r.right() && y >= r.y && y <= r.bottom();
  };
  int next = -1;
  if (hit(prev_box_)) next = 0;
  else if (hit(next_box_)) next = 1;
  else if (hit(revert_box_)) next = 2;
  else if (hit(full_box_)) next = 3;
  else if (hit(close_box_)) next = 4;
  if (next == hot_btn_) return false;
  hot_btn_ = next;
  return true;
}

}  // namespace ui
