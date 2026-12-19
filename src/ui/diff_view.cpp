#include "ui/diff_view.h"

#include <algorithm>
#include <cmath>

#include "core/diff.h"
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

void compute_inline_diff(std::string_view a, std::string_view b, size_t& a_off, size_t& a_len,
                         size_t& b_off, size_t& b_len) {
  a_off = 0;
  a_len = 0;
  b_off = 0;
  b_len = 0;
  if (a.empty() || b.empty()) return;
  size_t pre = 0;
  const size_t min_sz = std::min(a.size(), b.size());
  while (pre < min_sz && a[pre] == b[pre]) ++pre;
  // 回退到 UTF-8 码点起始，避免把多字节汉字劈开。
  while (pre > 0 && (static_cast<unsigned char>(a[pre]) & 0xC0) == 0x80) --pre;
  size_t suf = 0;
  while (pre + suf < a.size() && pre + suf < b.size() &&
         a[a.size() - 1 - suf] == b[b.size() - 1 - suf]) {
    ++suf;
  }
  while (suf > 0 && (static_cast<unsigned char>(a[a.size() - suf]) & 0xC0) == 0x80) --suf;
  a_off = pre;
  a_len = a.size() > pre + suf ? a.size() - pre - suf : 0;
  b_off = pre;
  b_len = b.size() > pre + suf ? b.size() - pre - suf : 0;
}

double slice_advance(std::string_view s, size_t begin, size_t end, double adv, double adv_wide) {
  double w = 0.0;
  size_t pos = std::min(begin, s.size());
  const size_t stop = std::min(end, s.size());
  while (pos < stop) {
    const size_t len = std::min(core::utf8_len(static_cast<unsigned char>(s[pos])), stop - pos);
    w += core::utf8_wide(s, pos) ? adv_wide : adv;
    pos += len;
  }
  return w;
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
  const int cur_row = static_cast<int>(std::floor(vscroll_.pos));
  const int anchor_row =
      wrap_ ? (cur_row >= 0 && cur_row < static_cast<int>(wrapped_.size()) ? wrapped_[cur_row].row
                                                                          : 0)
            : cur_row;
  wrap_ = on;
  wrap_dirty_ = true;
  if (wrap_) {
    scroll_x_ = 0;
    pending_anchor_row_ = anchor_row;
  } else {
    pending_anchor_row_ = -1;
    vscroll_.pos = static_cast<double>(anchor_row);
    ++vscroll_.rev;
  }
  clamp_scroll();
  ++ui_rev_;
}

void DiffView::open(std::string title, const std::string& old_text, const std::string& new_text,
                    core::Lang lang) {
  open(std::move(title), old_text, new_text, lang, lang);
}

void DiffView::open(std::string title, const std::string& old_text, const std::string& new_text,
                    core::Lang lang_a, core::Lang lang_b) {
  title_ = std::move(title);
  hunk_actions_.reset();
  hunk_hits_.clear();
  hot_hunk_btn_ = -1;
  hover_hunk_row_ = -1;
  hover_known_ = false;
  hover_ever_ = false;
  build(old_text, new_text, lang_a, lang_b);
  vscroll_.pos = 0;
  ++vscroll_.rev;
  scroll_x_ = 0;
  hot_close_ = false;
  wrap_dirty_ = true;
  visible_ = true;
  ++ui_rev_;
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
    vscroll_.pos = static_cast<double>(std::max(0, first_diff_row_ - 3));
    clamp_scroll();
  }
}

void DiffView::build(const std::string& old_text, const std::string& new_text,
                     core::Lang lang_a, core::Lang lang_b) {
  rows_.clear();
  added_ = 0;
  removed_ = 0;
  max_line_ = 1;
  const std::vector<std::string> a = split_lines(old_text);
  const std::vector<std::string> b = split_lines(new_text);
  std::vector<std::string> exp_a;
  exp_a.reserve(a.size());
  for (const std::string& s : a) exp_a.push_back(expand_tabs(s));
  std::vector<std::string> exp_b;
  exp_b.reserve(b.size());
  for (const std::string& s : b) exp_b.push_back(expand_tabs(s));
  auto per_line_a = highlight_document_lines(exp_a, lang_a);
  auto per_line_b = highlight_document_lines(exp_b, lang_b);

  max_line_ = std::max<int>({1, static_cast<int>(a.size()), static_cast<int>(b.size())});
  // 行级 LCS 对齐（core 里可单测）：中间插入一行不会再让后半段全部标成改动。
  for (const core::DiffLine& line : core::line_diff(a, b)) {
    Row row;
    switch (line.kind) {
      case core::DiffLineKind::Same: row.kind = Kind::Same; break;
      case core::DiffLineKind::Del:
        row.kind = Kind::Del;
        ++removed_;
        break;
      case core::DiffLineKind::Add:
        row.kind = Kind::Add;
        ++added_;
        break;
      case core::DiffLineKind::Change:
        row.kind = Kind::Change;
        ++added_;
        ++removed_;
        break;
    }
    row.a = line.a;
    row.b = line.b;
    if (line.a >= 0) {
      row.text_a = std::move(exp_a[static_cast<size_t>(line.a)]);
      row.spans_a = std::move(per_line_a[static_cast<size_t>(line.a)]);
    }
    if (line.b >= 0) {
      row.text_b = std::move(exp_b[static_cast<size_t>(line.b)]);
      row.spans_b = std::move(per_line_b[static_cast<size_t>(line.b)]);
    }
    if (row.kind == Kind::Change) {
      compute_inline_diff(row.text_a, row.text_b, row.diff_a_off, row.diff_a_len,
                          row.diff_b_off, row.diff_b_len);
    }
    rows_.push_back(std::move(row));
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
    if (jump_visual >= 0 && jump_visual >= vis - 2)
      vscroll_.pos = static_cast<double>(std::max(0, jump_visual - 3));
  } else if (pending_anchor_row_ >= 0) {
    if (anchor_visual >= 0) vscroll_.pos = static_cast<double>(anchor_visual);
    pending_anchor_row_ = -1;
  }
  clamp_scroll();
}

void DiffView::set_hunk_actions(std::optional<HunkActions> actions) {
  hunk_actions_ = std::move(actions);
  ++ui_rev_;
  for (Row& r : rows_) {
    r.hunk_idx = -1;
    r.hunk_head = false;
  }
  if (!hunk_actions_) return;
  for (size_t hi = 0; hi < hunk_actions_->hunks.size(); ++hi) {
    const core::GitDiffHunk& h = hunk_actions_->hunks[hi];
    const int a0 = std::max(0, h.old_start - 1);
    const int a1 = a0 + std::max(1, h.old_count);
    const int b0 = std::max(0, h.new_start - 1);
    const int b1 = b0 + std::max(1, h.new_count);
    bool marked_head = false;
    for (Row& r : rows_) {
      if (r.kind == Kind::Same) continue;
      const bool in_a = r.a >= a0 && r.a < a1;
      const bool in_b = r.b >= b0 && r.b < b1;
      if (in_a || in_b) {
        r.hunk_idx = static_cast<int>(hi);
        if (!marked_head) {
          r.hunk_head = true;
          marked_head = true;
        }
      }
    }
  }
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
  vscroll_.clamp(total_rows(), rows_visible());
  scroll_x_ = wrap_ ? 0.0 : std::clamp(scroll_x_, 0.0, std::max(0.0, max_scroll_x_));
}

void DiffView::scroll(double rows, bool horizontal) {
  if (horizontal) {
    if (!wrap_) scroll_x_ += rows * adv_ * 4.0;
    clamp_scroll();
  } else {
    vscroll_.scroll_by(rows, total_rows(), rows_visible());
  }
}

bool DiffView::scrollbar_geom(double& top, double& track_h, double& thumb_y,
                              double& thumb_h) const {
  const double th = title_height();
  top = area_.y + th;
  const double body_h = std::max(0.0, area_.bottom() - top - 1);
  const int count = total_rows();
  const int vis = rows_visible();
  if (count <= vis || body_h <= 24) return false;
  track_h = body_h;
  thumb_h = std::max(24.0, body_h * static_cast<double>(vis) / static_cast<double>(count));
  thumb_y = top + (body_h - thumb_h) * vscroll_.ratio(count, vis);
  return true;
}

void DiffView::drag_scrollbar_to(double y) {
  double top = 0, track_h = 0, thumb_y = 0, thumb_h = 0;
  if (!scrollbar_geom(top, track_h, thumb_y, thumb_h)) return;
  const double usable = std::max(1.0, track_h - thumb_h);
  const double frac = std::clamp((y - scroll_grab_ - top) / usable, 0.0, 1.0);
  const double max_pos = ScrollModel::max_scroll(total_rows(), rows_visible());
  vscroll_.pos = frac * max_pos;
  clamp_scroll();
  ++vscroll_.rev;
}

bool DiffView::mouse_down(double x, double y) {
  if (!visible_) return false;
  if (inside(close_box_, x, y)) {
    close();
    return true;
  }
  if (hunk_actions_) {
    for (const HunkBtnHit& hit : hunk_hits_) {
      if (inside(hit.box, x, y)) {
        if (hit.action == 1 && hunk_actions_->on_toggle_hunk)
          hunk_actions_->on_toggle_hunk(hit.hunk_idx);
        else if (hit.action == 2 && hunk_actions_->on_discard_hunk)
          hunk_actions_->on_discard_hunk(hit.hunk_idx);
        else if (hit.action == 3 && hunk_actions_->on_toggle_file)
          hunk_actions_->on_toggle_file();
        else if (hit.action == 4 && hunk_actions_->on_open_file)
          hunk_actions_->on_open_file();
        return true;
      }
    }
  }
  // 右侧滚动条：按滑块拖动 / 点轨道跳过去并继续拖
  double top = 0, track_h = 0, thumb_y = 0, thumb_h = 0;
  if (scrollbar_geom(top, track_h, thumb_y, thumb_h) && x >= area_.right() - 14 &&
      x <= area_.right()) {
    if (y >= thumb_y && y <= thumb_y + thumb_h) {
      scroll_drag_ = true;
      scroll_grab_ = y - thumb_y;
    } else if (y >= top && y <= top + track_h) {
      scroll_drag_ = true;
      scroll_grab_ = thumb_h / 2.0;
      drag_scrollbar_to(y);
    }
    if (scroll_drag_) return true;
  }
  return false;
}

void DiffView::mouse_move(double x, double y) { (void)mouse_move_changed(x, y); }

bool DiffView::mouse_move_changed(double x, double y) {
  const bool prev_close = hot_close_;
  const int prev_hunk = hot_hunk_btn_;
  const int prev_row = hover_hunk_row_;
  const bool prev_ever = hover_ever_;
  const bool prev_known = hover_known_;
  if (!visible_) {
    hot_close_ = false;
    hot_hunk_btn_ = -1;
    return hot_close_ != prev_close || hot_hunk_btn_ != prev_hunk;
  }
  if (scroll_drag_) {
    const uint64_t prev_rev = vscroll_.rev;
    drag_scrollbar_to(y);
    return vscroll_.rev != prev_rev;
  }
  hot_close_ = inside(close_box_, x, y);
  hot_hunk_btn_ = -1;
  for (size_t i = 0; i < hunk_hits_.size(); ++i) {
    if (inside(hunk_hits_[i].box, x, y)) {
      hot_hunk_btn_ = static_cast<int>(i);
      break;
    }
  }
  hover_hunk_row_ = -1;
  hover_ever_ = hunk_actions_.has_value();
  hover_known_ = hover_ever_ && inside(area_, x, y);
  if (hover_known_) {
    const double th = title_height();
    const double top = area_.y + th;
    const double body_h = std::max(0.0, area_.bottom() - top - 1);
    if (body_h > 0 && y >= top) {
      const int vis = rows_visible();
      const int count = total_rows();
      const int first = vscroll_.first_row(count);
      const int row_i = first + static_cast<int>(std::floor((y - top + vscroll_.frac_y(lh_)) / lh_));
      (void)vis;
      if (row_i >= 0 && row_i < count) {
        const int real = wrap_ && row_i < static_cast<int>(wrapped_.size())
                             ? wrapped_[static_cast<size_t>(row_i)].row
                             : row_i;
        if (real >= 0 && real < static_cast<int>(rows_.size())) {
          const Row& r = rows_[static_cast<size_t>(real)];
          if (r.hunk_head && r.hunk_idx >= 0) hover_hunk_row_ = r.hunk_idx;
        }
      }
    }
  }
  const bool hover_changed =
      hunk_actions_.has_value() &&
      (hover_hunk_row_ != prev_row || hover_ever_ != prev_ever || hover_known_ != prev_known);
  const bool changed = hot_close_ != prev_close || hot_hunk_btn_ != prev_hunk || hover_changed;
  if (changed) ++ui_rev_;
  return changed;
}

void DiffView::mouse_up() { scroll_drag_ = false; }

bool DiffView::key(const KeyEvent& ev) {
  if (!visible_) return false;
  if (ev.alt && (ev.code == 'z' || ev.code == 'Z')) return false;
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
  if (show_title_) p.frame(area_, t.hairline, 1);

  const bool light = is_light_theme(t);
  const Color add_bg = light ? Color::hex(0x2EA043, 0.11) : Color::hex(0x2EA043, 0.15);
  const Color add_word = light ? Color::hex(0x2EA043, 0.24) : Color::hex(0x2EA043, 0.34);
  const Color add_bar = light ? Color::hex(0x1A7F37) : Color::hex(0x3FB950);
  const Color del_bg = light ? Color::hex(0xCF222E, 0.10) : Color::hex(0xF85149, 0.14);
  const Color del_word = light ? Color::hex(0xCF222E, 0.22) : Color::hex(0xF85149, 0.32);
  const Color del_bar = light ? Color::hex(0xCF222E) : Color::hex(0xF85149);
  const Color empty_bg = light ? Color::hex(0x8C959F, 0.08) : Color::hex(0x000000, 0.18);

  // 标题条：增删彩色统计、操作按钮与关闭按钮（Hosted 在标签内时不重复绘制标题文字）。
  hunk_hits_.clear();
  const double th = title_height();
  const double half = std::floor((area_.w - 2) / 2);
  const double mid = area_.x + 1 + half;
  p.fill({area_.x, area_.y, area_.w, th}, t.panel);
  p.fill({area_.x, area_.y + th - 1, area_.w, 1}, t.hairline);
  if (!show_title_) p.fill({mid, area_.y + 4, 1, th - 8}, t.hairline);
  close_box_ = Rect{area_.right() - 28, area_.y + 4, 20, th - 8};
  if (hot_close_) p.fill_rounded(close_box_, 4, ui_hover(t));
  {
    UiFontScope ui_font(p);
    const double title_base = area_.y + (th - lh_) / 2 + asc_;
    const double close_w = p.text_width("×");
    p.text(close_box_.x + (close_box_.w - close_w) / 2, title_base, "×", t.text_secondary);

    const std::string add_stat = "+" + std::to_string(added_);
    const std::string del_stat = "-" + std::to_string(removed_);
    const double del_w = p.text_width(del_stat);
    const double add_w = p.text_width(add_stat);
    const double del_x = close_box_.x - 10.0 - del_w;
    const double add_x = del_x - 8.0 - add_w;
    p.text(add_x, title_base, add_stat, add_bar);
    p.text(del_x, title_base, del_stat, del_bar);
    double left_limit = add_x - 12.0;

    if (hunk_actions_) {
      const double bh = std::max(18.0, th - 8.0);
      const double by = area_.y + (th - bh) / 2.0;
      const char* open_lbl = "打开文件";
      const double ow = p.text_width(open_lbl) + 14.0;
      left_limit -= ow;
      Rect ob{left_limit, by, ow, bh};
      const int oi = static_cast<int>(hunk_hits_.size());
      hunk_hits_.push_back({ob, -1, 4});
      p.fill_rounded(ob, 4, hot_hunk_btn_ == oi ? ui_hover(t) : t.window);
      p.frame_rounded(ob, 4, t.border, 1.0);
      p.text(ob.x + 7.0, title_base, open_lbl, t.text_secondary);
      left_limit -= 6.0;

      const char* st_lbl = hunk_actions_->staged ? "取消暂存文件" : "暂存文件";
      const double sw = p.text_width(st_lbl) + 14.0;
      left_limit -= sw;
      Rect sb{left_limit, by, sw, bh};
      const int si = static_cast<int>(hunk_hits_.size());
      hunk_hits_.push_back({sb, -1, 3});
      p.fill_rounded(sb, 4, t.accent.with_alpha(hot_hunk_btn_ == si ? 0.28 : 0.16));
      p.frame_rounded(sb, 4, t.accent.with_alpha(0.55), 1.0);
      p.text(sb.x + 7.0, title_base, st_lbl, t.accent);
      left_limit -= 10.0;
    }

    if (show_title_) {
      text_fit(p, area_.x + 12, left_limit, title_base, title_, t.text_primary);
    } else {
      text_fit(p, area_.x + 12, mid - 8, title_base, "修改前", t.text_tertiary);
      text_fit(p, mid + 12, left_limit, title_base, "修改后", t.text_tertiary);
    }
  }

  const double top = area_.y + th;
  const double body_h = std::max(0.0, area_.bottom() - top - (show_title_ ? 1.0 : 0.0));
  if (body_h <= 0 || area_.w <= 4) return;

  p.save();
  p.clip({area_.x + (show_title_ ? 1.0 : 0.0), top, area_.w - (show_title_ ? 2.0 : 0.0), body_h});

  const Rect left_pane{area_.x + (show_title_ ? 1.0 : 0.0), top, std::max(0.0, half), body_h};
  const Rect right_pane{mid + 1, top,
                        std::max(0.0, area_.right() - (show_title_ ? 1.0 : 0.0) - (mid + 1)),
                        body_h};

  const int digits = std::max(3, static_cast<int>(std::to_string(max_line_).size()));
  const double gutter_w =
      std::max(46.0, p.text_width(std::string(static_cast<size_t>(digits), '8')) + 22.0);
  const double code_pad = 10.0;
  // 留出右侧垂直滚动条 10px 空间，开启折行时文本绝不压到滚动条底下。
  const double code_w =
      std::max(adv_ * 4.0, std::min(left_pane.w, right_pane.w) - gutter_w - code_pad - 12.0);
  if (wrap_) rebuild_wrap(code_w);

  const int vis = rows_visible();
  const int count = total_rows();
  const int first = vscroll_.first_row(count);
  const double frac_y = vscroll_.frac_y(lh_);
  const int end = vscroll_.end_row(count, vis);
  const double pad_top = std::max(1.0, (lh_ - asc_) * 0.5);

  // 第一遍画 Rebased/VS Code 风格增删底色、3px 左侧竖条、空行占位与行号。
  double longest_line = 0;
  for (int i = first; i < end; ++i) {
    const Row& r = wrap_ ? rows_[static_cast<size_t>(wrapped_[static_cast<size_t>(i)].row)]
                         : rows_[static_cast<size_t>(i)];
    const bool draw_num = !wrap_ || wrapped_[static_cast<size_t>(i)].head;
    const double y = top + (i - first) * lh_ - frac_y;
    const Rect left{left_pane.x, y, left_pane.w, lh_};
    const Rect right{right_pane.x, y, right_pane.w, lh_};
    if (r.kind == Kind::Del || r.kind == Kind::Change) {
      p.fill(left, del_bg);
      p.fill({left_pane.x, y, 3.0, lh_}, del_bar);
    } else if (r.kind == Kind::Add) {
      p.fill(left, empty_bg);
    }
    if (r.kind == Kind::Add || r.kind == Kind::Change) {
      p.fill(right, add_bg);
      p.fill({right_pane.x, y, 3.0, lh_}, add_bar);
    } else if (r.kind == Kind::Del) {
      p.fill(right, empty_bg);
    }
    if (draw_num) {
      const double base = y + pad_top + asc_;
      if (r.a >= 0) {
        const std::string num = std::to_string(r.a + 1);
        const Color nc = (r.kind == Kind::Del || r.kind == Kind::Change) ? del_bar.with_alpha(0.85)
                                                                         : t.text_tertiary;
        p.text(left_pane.x + gutter_w - 14.0 - p.text_width(num), base, num, nc);
        if (r.kind == Kind::Del || r.kind == Kind::Change)
          p.text(left_pane.x + gutter_w - 11.0, base, "-", del_bar);
        if (!wrap_ && !r.text_a.empty()) longest_line = std::max(longest_line, p.text_width(r.text_a));
      }
      if (r.b >= 0) {
        const std::string num = std::to_string(r.b + 1);
        const Color nc = (r.kind == Kind::Add || r.kind == Kind::Change) ? add_bar.with_alpha(0.85)
                                                                         : t.text_tertiary;
        p.text(right_pane.x + gutter_w - 14.0 - p.text_width(num), base, num, nc);
        if (r.kind == Kind::Add || r.kind == Kind::Change)
          p.text(right_pane.x + gutter_w - 11.0, base, "+", add_bar);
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

  // 左栏代码（严格裁剪在左栏代码区内 + 字符级内联差异高亮）
  const Rect left_code{left_pane.x + gutter_w + 1, top,
                       std::max(0.0, left_pane.w - gutter_w - 2), body_h};
  if (left_code.w > 0) {
    p.save();
    p.clip(left_code);
    for (int i = first; i < end; ++i) {
      const double y = top + (i - first) * lh_ - frac_y;
      const Row* rp = nullptr;
      size_t off = 0;
      size_t len = 0;
      if (wrap_) {
        const VisualRow& vr = wrapped_[static_cast<size_t>(i)];
        rp = &rows_[static_cast<size_t>(vr.row)];
        off = vr.a_off;
        len = vr.a_len;
      } else {
        rp = &rows_[static_cast<size_t>(i)];
        off = 0;
        len = rp->text_a.size();
      }
      if (rp->a < 0 || len == 0) continue;
      const double origin_x = left_pane.x + gutter_w + code_pad - scroll_x_;
      if (rp->kind == Kind::Change && rp->diff_a_len > 0) {
        const size_t s0 = std::max(off, rp->diff_a_off);
        const size_t s1 = std::min(off + len, rp->diff_a_off + rp->diff_a_len);
        if (s0 < s1) {
          const double dx0 = origin_x + slice_advance(rp->text_a, off, s0, adv_, adv_wide_);
          const double dx1 = origin_x + slice_advance(rp->text_a, off, s1, adv_, adv_wide_);
          if (dx1 > dx0) p.fill(Rect{dx0, y, dx1 - dx0, lh_}, del_word);
        }
      }
      draw_highlighted_line_slice(p, t, origin_x, left_code.x, left_code.right(),
                                  y + pad_top + asc_, rp->text_a, rp->spans_a, off, len, adv_,
                                  adv_wide_);
    }
    p.restore();
  }

  // 右栏代码（严格裁剪在右栏代码区内 + 字符级内联差异高亮）
  const Rect right_code{right_pane.x + gutter_w + 1, top,
                        std::max(0.0, right_pane.w - gutter_w - 10), body_h};
  if (right_code.w > 0) {
    p.save();
    p.clip(right_code);
    for (int i = first; i < end; ++i) {
      const double y = top + (i - first) * lh_ - frac_y;
      const Row* rp = nullptr;
      size_t off = 0;
      size_t len = 0;
      if (wrap_) {
        const VisualRow& vr = wrapped_[static_cast<size_t>(i)];
        rp = &rows_[static_cast<size_t>(vr.row)];
        off = vr.b_off;
        len = vr.b_len;
      } else {
        rp = &rows_[static_cast<size_t>(i)];
        off = 0;
        len = rp->text_b.size();
      }
      if (rp->b < 0 || len == 0) continue;
      const double origin_x = right_pane.x + gutter_w + code_pad - scroll_x_;
      if (rp->kind == Kind::Change && rp->diff_b_len > 0) {
        const size_t s0 = std::max(off, rp->diff_b_off);
        const size_t s1 = std::min(off + len, rp->diff_b_off + rp->diff_b_len);
        if (s0 < s1) {
          const double dx0 = origin_x + slice_advance(rp->text_b, off, s0, adv_, adv_wide_);
          const double dx1 = origin_x + slice_advance(rp->text_b, off, s1, adv_, adv_wide_);
          if (dx1 > dx0) p.fill(Rect{dx0, y, dx1 - dx0, lh_}, add_word);
        }
      }
      draw_highlighted_line_slice(p, t, origin_x, right_code.x, right_code.right(),
                                  y + pad_top + asc_, rp->text_b, rp->spans_b, off, len, adv_,
                                  adv_wide_);
    }
    p.restore();
  }

  // Hunk 级快捷按钮（挂在右栏每个修改块首行的右上角，支持单块暂存/撤回/放弃）
  if (hunk_actions_) {
    UiFontScope ui_font(p);
    for (int i = first; i < end; ++i) {
      const Row& r = wrap_ ? rows_[static_cast<size_t>(wrapped_[static_cast<size_t>(i)].row)]
                           : rows_[static_cast<size_t>(i)];
      const bool head =
          (!wrap_ || wrapped_[static_cast<size_t>(i)].head) && r.hunk_head && r.hunk_idx >= 0;
      if (!head) continue;
      // 鼠标进入过 DiffView 后只显示所在 hunk 的按钮（移出区域即全部隐藏），
      // 避免常驻盖住右侧代码；从未移动鼠标时全显以兼容无鼠标绘制/测试。
      if (hover_ever_ && (!hover_known_ || r.hunk_idx != hover_hunk_row_)) continue;
      const double y = top + (i - first) * lh_ - frac_y;
      const double bh = std::max(16.0, lh_ - 2.0);
      const double by = y + (lh_ - bh) / 2.0;
      const double base = y + pad_top + asc_;
      double hx = right_pane.right() - 12.0;
      if (!hunk_actions_->staged) {
        const double dw = p.text_width("↺") + 10.0;
        hx -= dw;
        Rect db{hx, by, dw, bh};
        const int di = static_cast<int>(hunk_hits_.size());
        hunk_hits_.push_back({db, r.hunk_idx, 2});
        p.fill_rounded(db, 3.0, hot_hunk_btn_ == di ? del_bg : t.panel);
        p.frame_rounded(db, 3.0, t.border, 1.0);
        p.text(db.x + 5.0, base, "↺", del_bar);
        hx -= 4.0;
      }
      const char* hl = hunk_actions_->staged ? "− 撤回块" : "+ 暂存块";
      const double hw = p.text_width(hl) + 10.0;
      hx -= hw;
      Rect hb{hx, by, hw, bh};
      const int hi = static_cast<int>(hunk_hits_.size());
      hunk_hits_.push_back({hb, r.hunk_idx, 1});
      p.fill_rounded(hb, 3.0, t.accent.with_alpha(hot_hunk_btn_ == hi ? 0.28 : 0.16));
      p.frame_rounded(hb, 3.0, t.accent.with_alpha(0.55), 1.0);
      p.text(hb.x + 5.0, base, hl, t.accent);
    }
  }

  // 右侧垂直滚动条 + Hunk 概览色条（让长文件一眼看清所有增删分布位置）
  if (count > vis && body_h > 24) {
    p.fill(Rect{area_.right() - 8, top, 6, body_h}, t.text_tertiary.with_alpha(0.06));
    const int step = std::max(1, count / 160);
    for (int r = 0; r < count; r += step) {
      const Row& rr = wrap_ ? rows_[static_cast<size_t>(wrapped_[static_cast<size_t>(r)].row)]
                            : rows_[static_cast<size_t>(r)];
      if (rr.kind == Kind::Same) continue;
      const double my = top + body_h * static_cast<double>(r) / static_cast<double>(count);
      const Color mc = rr.kind == Kind::Add ? add_bar : del_bar;
      p.fill(Rect{area_.right() - 7, my, 4, 2.0}, mc.with_alpha(0.75));
    }
    const double thumb_h = std::max(
        24.0, body_h * static_cast<double>(vis) / static_cast<double>(count));
    const double thumb_y = top + (body_h - thumb_h) * vscroll_.ratio(count, vis);
    p.fill(Rect{area_.right() - 7, thumb_y, 4, thumb_h}, t.text_tertiary.with_alpha(0.42));
  }

  p.restore();
}

}  // namespace ui
