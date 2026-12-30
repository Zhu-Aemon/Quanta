#include "ui/rebase_view.h"

#include <algorithm>
#include <cmath>

namespace ui {
namespace {

bool inside_box(const Rect& r, double x, double y) {
  return !r.empty() && x >= r.x && x < r.right() && y >= r.y && y < r.bottom();
}

}  // namespace

const char* RebaseView::action_name(Action a) {
  switch (a) {
    case Action::Pick: return "pick";
    case Action::Reword: return "reword";
    case Action::Edit: return "edit";
    case Action::Squash: return "squash";
    case Action::Fixup: return "fixup";
    case Action::Drop: return "drop";
  }
  return "pick";
}

void RebaseView::set_metrics(double advance, double advance_wide, double line_height,
                             double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void RebaseView::open(std::string onto_ref, std::string branch, std::vector<Entry> entries) {
  onto_ref_ = std::move(onto_ref);
  branch_ = std::move(branch);
  entries_ = std::move(entries);
  title_ = "交互式变基 · " + (branch_.empty() ? "HEAD" : branch_);
  selected_ = entries_.empty() ? -1 : 0;
  scroll_.reset(0);
  ++scroll_.rev;
  hot_row_ = -1;
  ++ui_rev_;
}

void RebaseView::cycle_action(int idx) {
  if (idx < 0 || idx >= static_cast<int>(entries_.size())) return;
  Entry& e = entries_[static_cast<size_t>(idx)];
  e.action = static_cast<Action>((static_cast<int>(e.action) + 1) % 6);
  ++ui_rev_;
}

void RebaseView::move_row(int idx, int delta) {
  const int next = idx + delta;
  if (idx < 0 || next < 0 || idx >= static_cast<int>(entries_.size()) ||
      next >= static_cast<int>(entries_.size())) {
    return;
  }
  std::swap(entries_[static_cast<size_t>(idx)], entries_[static_cast<size_t>(next)]);
  selected_ = next;
  const double vis = std::max(1.0, list_area_.h / row_h());
  scroll_.ensure_visible(selected_, static_cast<int>(entries_.size()), vis);
  ++ui_rev_;
}

void RebaseView::draw(Painter& p, const Theme& t) {
  if (area_.empty()) return;
  UiFontScope ui_font(p);
  p.save();
  p.clip(area_);
  p.fill(area_, t.window);

  const double hh = header_h();
  p.fill(Rect{area_.x, area_.y, area_.w, hh}, t.sidebar);
  p.fill(Rect{area_.x, area_.y + hh - 1, area_.w, 1}, t.hairline);

  const double bh = std::max(24.0, hh - 16.0);
  const double by = area_.y + (hh - bh) / 2.0;
  double rx = area_.right() - 14.0;

  const double cancel_w = p.text_width("取消") + 18.0;
  rx -= cancel_w;
  cancel_btn_ = Rect{rx, by, cancel_w, bh};
  p.fill_rounded(cancel_btn_, 5.0, hot_btn_ == 2 ? ui_hover(t) : t.panel);
  p.frame_rounded(cancel_btn_, 5.0, t.border, 1.0);
  p.text(cancel_btn_.x + 9.0, cancel_btn_.y + (bh - lh_) / 2.0 + asc_, "取消", t.text_secondary);
  rx -= 8.0;

  const double start_w = p.text_width("开始变基 (Ctrl+Enter)") + 20.0;
  rx -= start_w;
  start_btn_ = Rect{rx, by, start_w, bh};
  p.fill_rounded(start_btn_, 5.0, t.accent.with_alpha(hot_btn_ == 1 ? 0.30 : 0.20));
  p.frame_rounded(start_btn_, 5.0, t.accent.with_alpha(0.65), 1.0);
  p.text(start_btn_.x + 10.0, start_btn_.y + (bh - lh_) / 2.0 + asc_,
         "开始变基 (Ctrl+Enter)", t.accent);
  rx -= 8.0;

  const double stash_w = p.text_width("AutoStash") + 20.0;
  rx -= stash_w;
  stash_btn_ = Rect{rx, by, stash_w, bh};
  p.fill_rounded(stash_btn_, 5.0,
                 auto_stash_ ? t.accent.with_alpha(0.16)
                             : (hot_btn_ == 3 ? ui_hover(t) : t.panel));
  p.frame_rounded(stash_btn_, 5.0, auto_stash_ ? t.accent : t.border, 1.0);
  p.text(stash_btn_.x + 10.0, stash_btn_.y + (bh - lh_) / 2.0 + asc_, "AutoStash",
         auto_stash_ ? t.accent : t.text_secondary);

  p.save();
  p.clip(Rect{area_.x + 16.0, area_.y, std::max(0.0, stash_btn_.x - area_.x - 24.0), hh});
  p.text(area_.x + 16.0, area_.y + (hh - lh_) / 2.0 + asc_,
         "交互式变基 · " + branch_ + " onto " + onto_ref_ +
             "  (点击动作切换 pick/squash/fixup/drop · Alt+↑/↓ 排序)",
         t.text_primary);
  p.restore();

  list_area_ = Rect{area_.x, area_.y + hh, area_.w, std::max(0.0, area_.h - hh)};
  p.save();
  p.clip(list_area_);
  const double rh = row_h();
  const double vis = std::max(1.0, list_area_.h / rh);
  const int n = static_cast<int>(entries_.size());
  scroll_.clamp(n, vis);
  scroll_.step_frame();
  const int first = scroll_.draw_first_row(n);
  const int end = scroll_.draw_end_row(n, vis);
  const double frac = scroll_.draw_frac_y(rh, p.pixel_scale());
  for (int i = first; i < end; ++i) {
    const Entry& e = entries_[static_cast<size_t>(i)];
    const double y = list_area_.y + (i - first) * rh - frac;
    const Rect rrc{list_area_.x, y, list_area_.w, rh};
    if (i == selected_) p.fill(rrc, ui_active_row(t));
    else if (i == hot_row_) p.fill(rrc, ui_hover(t));

    const Color ac = e.action == Action::Pick     ? t.accent
                     : e.action == Action::Drop   ? t.syntax_error
                     : e.action == Action::Squash ? t.syntax_type
                     : e.action == Action::Fixup  ? t.syntax_function
                     : e.action == Action::Reword ? t.syntax_string
                                                  : t.syntax_preproc;
    const double ph = std::max(20.0, rh - 10.0);
    const Rect pill{list_area_.x + 16.0, y + (rh - ph) / 2.0, 68.0, ph};
    p.fill_rounded(pill, 4.0, ac.with_alpha(0.18));
    p.frame_rounded(pill, 4.0, ac.with_alpha(0.6), 1.0);
    const char* aname = action_name(e.action);
    const double base = y + (rh - lh_) / 2.0 + asc_;
    p.text(pill.x + (pill.w - p.text_width(aname)) / 2.0, base, aname, ac);

    const Rect up_rc{pill.right() + 8.0, pill.y, 24.0, ph};
    const Rect dn_rc{up_rc.right() + 4.0, pill.y, 24.0, ph};
    p.fill_rounded(up_rc, 4.0, (i == hot_row_ && hot_row_btn_ == 2) ? ui_hover(t) : t.panel);
    p.fill_rounded(dn_rc, 4.0, (i == hot_row_ && hot_row_btn_ == 3) ? ui_hover(t) : t.panel);
    p.text(up_rc.x + 7.0, base, "↑", i > 0 ? t.text_secondary : t.text_tertiary);
    p.text(dn_rc.x + 7.0, base, "↓", i + 1 < n ? t.text_secondary : t.text_tertiary);

    const double tx = dn_rc.right() + 14.0;
    p.text(tx, base, e.short_hash, t.text_tertiary);
    const double sx = tx + p.text_width(e.short_hash) + 12.0;
    const Color subj_col = e.action == Action::Drop ? t.text_tertiary : t.text_primary;
    p.text(sx, base, e.subject, subj_col);
  }
  p.restore();
  p.restore();
}

bool RebaseView::key(const KeyEvent& ev) {
  const int n = static_cast<int>(entries_.size());
  if ((ev.ctrl || ev.super) && ev.key == Key::Enter) {
    if (cb_.on_start) cb_.on_start(onto_ref_, entries_, auto_stash_);
    return true;
  }
  if (ev.key == Key::Escape) {
    if (cb_.on_cancel) cb_.on_cancel();
    return true;
  }
  if (n == 0) return false;
  if (ev.alt && ev.key == Key::Up) {
    move_row(selected_, -1);
    return true;
  }
  if (ev.alt && ev.key == Key::Down) {
    move_row(selected_, 1);
    return true;
  }
  if (ev.key == Key::Down) {
    selected_ = std::min(n - 1, std::max(0, selected_ + 1));
    scroll_.ensure_visible(selected_, n, std::max(1.0, list_area_.h / row_h()));
    ++ui_rev_;
    return true;
  }
  if (ev.key == Key::Up) {
    selected_ = std::max(0, selected_ - 1);
    scroll_.ensure_visible(selected_, n, std::max(1.0, list_area_.h / row_h()));
    ++ui_rev_;
    return true;
  }
  if (selected_ >= 0 && selected_ < n) {
    Entry& e = entries_[static_cast<size_t>(selected_)];
    if (ev.code == 'p' || ev.code == 'P') { e.action = Action::Pick; ++ui_rev_; return true; }
    if (ev.code == 'r' || ev.code == 'R') { e.action = Action::Reword; ++ui_rev_; return true; }
    if (ev.code == 'e' || ev.code == 'E') { e.action = Action::Edit; ++ui_rev_; return true; }
    if (ev.code == 's' || ev.code == 'S') { e.action = Action::Squash; ++ui_rev_; return true; }
    if (ev.code == 'f' || ev.code == 'F') { e.action = Action::Fixup; ++ui_rev_; return true; }
    if (ev.code == 'd' || ev.code == 'D') { e.action = Action::Drop; ++ui_rev_; return true; }
    if (ev.code == ' ') { cycle_action(selected_); return true; }
  }
  return false;
}

bool RebaseView::mouse_down(double x, double y) {
  if (!inside_box(area_, x, y)) return false;
  ++ui_rev_;
  if (inside_box(start_btn_, x, y)) {
    if (cb_.on_start) cb_.on_start(onto_ref_, entries_, auto_stash_);
    return true;
  }
  if (inside_box(cancel_btn_, x, y)) {
    if (cb_.on_cancel) cb_.on_cancel();
    return true;
  }
  if (inside_box(stash_btn_, x, y)) {
    auto_stash_ = !auto_stash_;
    return true;
  }
  if (inside_box(list_area_, x, y)) {
    const int idx = scroll_.hit_row(y - list_area_.y, row_h(), static_cast<int>(entries_.size()));
    if (idx >= 0) {
      selected_ = idx;
      if (x >= list_area_.x + 16.0 && x < list_area_.x + 84.0) {
        cycle_action(idx);
      } else if (x >= list_area_.x + 92.0 && x < list_area_.x + 116.0) {
        move_row(idx, -1);
      } else if (x >= list_area_.x + 120.0 && x < list_area_.x + 144.0) {
        move_row(idx, 1);
      }
      return true;
    }
  }
  return true;
}

void RebaseView::mouse_move(double x, double y) {
  (void)mouse_move_changed(x, y);
}

bool RebaseView::mouse_move_changed(double x, double y) {
  const int prev_row = hot_row_;
  const int prev_btn = hot_btn_;
  const int prev_rbtn = hot_row_btn_;
  hot_row_ = -1;
  hot_btn_ = 0;
  hot_row_btn_ = 0;
  if (!inside_box(area_, x, y)) {
    return hot_row_ != prev_row || hot_btn_ != prev_btn || hot_row_btn_ != prev_rbtn;
  }
  if (inside_box(start_btn_, x, y)) hot_btn_ = 1;
  else if (inside_box(cancel_btn_, x, y)) hot_btn_ = 2;
  else if (inside_box(stash_btn_, x, y)) hot_btn_ = 3;
  if (inside_box(list_area_, x, y)) {
    hot_row_ = scroll_.hit_row(y - list_area_.y, row_h(), static_cast<int>(entries_.size()));
    if (hot_row_ >= 0) {
      if (x >= list_area_.x + 16.0 && x < list_area_.x + 84.0) hot_row_btn_ = 1;
      else if (x >= list_area_.x + 92.0 && x < list_area_.x + 116.0) hot_row_btn_ = 2;
      else if (x >= list_area_.x + 120.0 && x < list_area_.x + 144.0) hot_row_btn_ = 3;
    }
  }
  const bool changed = hot_row_ != prev_row || hot_btn_ != prev_btn || hot_row_btn_ != prev_rbtn;
  if (changed) ++ui_rev_;
  return changed;
}

void RebaseView::scroll(double rows) {
  const double rh = row_h();
  const double vis = std::max(1.0, list_area_.h / rh);
  scroll_.wheel_by_rows(rows, lh_, rh, static_cast<int>(entries_.size()), vis);
}

}  // namespace ui
