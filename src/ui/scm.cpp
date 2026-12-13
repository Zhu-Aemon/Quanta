#include "ui/scm.h"

#include <algorithm>

#include "core/text.h"

namespace ui {
namespace {

bool pt_in(const Rect& r, double x, double y) {
  return !r.empty() && x >= r.x && x < r.right() && y >= r.y && y < r.bottom();
}

std::string ellipsize_left(const Painter& p, const std::string& s, double avail) {
  if (avail <= 8.0 || p.text_width(s) <= avail) return s;
  const double ell = p.text_width("...");
  size_t cut = 0;
  while (cut < s.size() && p.text_width(std::string_view(s).substr(cut)) + ell > avail) {
    cut = core::utf8_next(s, cut);
  }
  return "..." + s.substr(cut);
}

}  // namespace

void Scm::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void Scm::set_visible(bool v) {
  visible_ = v;
  if (!v) commit_focus_ = false;
}

void Scm::set_status(std::string_view raw, bool in_merge, bool in_rebase) {
  status_ = core::parse_git_status(raw);
  in_merge_ = in_merge;
  in_rebase_ = in_rebase;
  rebuild_rows();
  scroll_.clamp(static_cast<int>(rows_.size()), std::max(1.0, list_rect().h / row_h()));
  hot_row_ = -1;
}

void Scm::rebuild_rows() {
  rows_.clear();
  std::vector<int> conflicts;
  std::vector<int> staged;
  std::vector<int> changes;
  for (size_t i = 0; i < status_.files.size(); ++i) {
    const auto& f = status_.files[i];
    if (f.conflicted()) {
      conflicts.push_back(static_cast<int>(i));
      continue;
    }
    if (f.staged()) staged.push_back(static_cast<int>(i));
    if (f.unstaged() || f.untracked()) changes.push_back(static_cast<int>(i));
  }
  if (!conflicts.empty()) {
    rows_.push_back({RowKind::SectionHeader, 0, -1, "合并冲突", static_cast<int>(conflicts.size())});
    if (!fold_conflict_) {
      for (int idx : conflicts) rows_.push_back({RowKind::FileItem, 0, idx, "", 0});
    }
  }
  if (!staged.empty()) {
    rows_.push_back({RowKind::SectionHeader, 1, -1, "暂存的更改", static_cast<int>(staged.size())});
    if (!fold_staged_) {
      for (int idx : staged) rows_.push_back({RowKind::FileItem, 1, idx, "", 0});
    }
  }
  rows_.push_back({RowKind::SectionHeader, 2, -1, "更改", static_cast<int>(changes.size())});
  if (!fold_changes_) {
    for (int idx : changes) rows_.push_back({RowKind::FileItem, 2, idx, "", 0});
  }
}

Rect Scm::list_rect() const {
  const double hh = header_h();
  const double ch = commit_area_h();
  const double op_h = (in_merge_ || in_rebase_) ? lh_ + 14.0 : 0.0;
  const double top = area_.y + hh + ch + op_h;
  const double h = std::max(0.0, area_.bottom() - kFooterH - top);
  return Rect{area_.x, top, area_.w, h};
}

bool Scm::caret_view_rect(double& x, double& y, double& h) const {
  if (!visible_ || !commit_focus_ || commit_input_rc_.empty()) return false;
  x = commit_input_rc_.x + 8.0;
  y = commit_input_rc_.y + 6.0;
  h = lh_;
  return true;
}

int Scm::header_hit(double x, double y) const {
  if (!visible_) return 0;
  for (const HeaderBtn& b : header_btns_) {
    if (pt_in(b.box, x, y)) return b.id;
  }
  return 0;
}

void Scm::mouse_move(double x, double y) {
  if (!visible_) return;
  hot_row_ = -1;
  hot_row_btn_ = 0;
  hot_header_btn_ = 0;
  hot_branch_ = false;
  hot_commit_box_ = false;
  hot_commit_act_ = 0;
  if (!pt_in(area_, x, y)) return;

  if (pt_in(branch_rect_, x, y)) hot_branch_ = true;
  for (const HeaderBtn& b : header_btns_) {
    if (pt_in(b.box, x, y)) hot_header_btn_ = b.id;
  }
  if (pt_in(commit_input_rc_, x, y)) hot_commit_box_ = true;
  if (pt_in(commit_btn_rc_, x, y)) hot_commit_act_ = 1;
  else if (pt_in(commit_push_rc_, x, y)) hot_commit_act_ = 2;
  else if (pt_in(amend_rc_, x, y)) hot_commit_act_ = 3;
  else if (pt_in(op_continue_rc_, x, y)) hot_commit_act_ = 4;
  else if (pt_in(op_abort_rc_, x, y)) hot_commit_act_ = 5;

  const Rect lr = list_rect();
  if (pt_in(lr, x, y)) {
    hot_row_ = scroll_.hit_row(y - lr.y, row_h(), static_cast<int>(rows_.size()));
    if (hot_row_ >= 0 && hot_row_ < static_cast<int>(rows_.size())) {
      const DisplayRow& row = rows_[static_cast<size_t>(hot_row_)];
      if (row.kind == RowKind::FileItem) {
        if (x >= area_.right() - 44.0 && x < area_.right() - 24.0) hot_row_btn_ = 1;
        else if (x >= area_.right() - 64.0 && x < area_.right() - 44.0) hot_row_btn_ = 2;
      } else {
        if (x >= area_.right() - 30.0 && x < area_.right() - 8.0) hot_row_btn_ = 1;
        else if (row.section == 2 && x >= area_.right() - 52.0 && x < area_.right() - 30.0)
          hot_row_btn_ = 2;
      }
    }
  }
}

void Scm::scroll(double rows) {
  const double vis_rows = std::max(1.0, list_rect().h / row_h());
  scroll_.scroll_by(rows, static_cast<int>(rows_.size()), vis_rows);
}

bool Scm::key(const KeyEvent& ev) {
  if (!visible_ || !commit_focus_) return false;
  if (ev.key == Key::Escape) {
    commit_focus_ = false;
    return true;
  }
  if ((ev.ctrl || ev.super) && ev.key == Key::Enter) {
    if (!commit_msg_.empty() && actions_.on_commit) {
      actions_.on_commit(commit_msg_, amend_, ev.shift);
    }
    return true;
  }
  if (ev.key == Key::Backspace) {
    if (commit_cursor_ > 0) {
      const size_t prev = core::utf8_prev(commit_msg_, commit_cursor_);
      commit_msg_.erase(prev, commit_cursor_ - prev);
      commit_cursor_ = prev;
    }
    return true;
  }
  if (ev.key == Key::Delete) {
    if (commit_cursor_ < commit_msg_.size()) {
      const size_t next = core::utf8_next(commit_msg_, commit_cursor_);
      commit_msg_.erase(commit_cursor_, next - commit_cursor_);
    }
    return true;
  }
  if (ev.key == Key::Left) {
    if (commit_cursor_ > 0) commit_cursor_ = core::utf8_prev(commit_msg_, commit_cursor_);
    return true;
  }
  if (ev.key == Key::Right) {
    if (commit_cursor_ < commit_msg_.size())
      commit_cursor_ = core::utf8_next(commit_msg_, commit_cursor_);
    return true;
  }
  if (ev.key == Key::Home) {
    commit_cursor_ = 0;
    return true;
  }
  if (ev.key == Key::End) {
    commit_cursor_ = commit_msg_.size();
    return true;
  }
  if (ev.key == Key::Enter) {
    commit_msg_.insert(commit_cursor_, "\n");
    commit_cursor_ += 1;
    return true;
  }
  return false;
}

bool Scm::text(const std::string& utf8) {
  if (!visible_ || !commit_focus_ || utf8.empty()) return false;
  commit_msg_.insert(commit_cursor_, utf8);
  commit_cursor_ += utf8.size();
  return true;
}

bool Scm::mouse_down(double x, double y) {
  if (!visible_ || !pt_in(area_, x, y)) {
    commit_focus_ = false;
    return false;
  }
  if (branch_hit(x, y)) {
    commit_focus_ = false;
    if (actions_.on_branches) actions_.on_branches();
    return true;
  }
  const int hh = header_hit(x, y);
  if (hh != 0) {
    commit_focus_ = false;
    if (hh == 1 && actions_.on_pull) actions_.on_pull();
    else if (hh == 2 && actions_.on_push) actions_.on_push();
    else if (hh == 4 && actions_.on_open_log) actions_.on_open_log();
    else if (hh == 5 && actions_.on_stash) actions_.on_stash();
    else if (hh == 6 && actions_.on_refresh) actions_.on_refresh();
    return true;
  }
  if (pt_in(commit_input_rc_, x, y)) {
    commit_focus_ = true;
    commit_cursor_ = commit_msg_.size();
    return true;
  }
  commit_focus_ = false;
  if (pt_in(commit_btn_rc_, x, y)) {
    if (actions_.on_commit) actions_.on_commit(commit_msg_, amend_, false);
    return true;
  }
  if (pt_in(commit_push_rc_, x, y)) {
    if (actions_.on_commit) actions_.on_commit(commit_msg_, amend_, true);
    return true;
  }
  if (pt_in(amend_rc_, x, y)) {
    amend_ = !amend_;
    return true;
  }
  if (pt_in(op_continue_rc_, x, y)) {
    if (actions_.on_conflict_op) actions_.on_conflict_op(true);
    return true;
  }
  if (pt_in(op_abort_rc_, x, y)) {
    if (actions_.on_conflict_op) actions_.on_conflict_op(false);
    return true;
  }

  const Rect lr = list_rect();
  if (!pt_in(lr, x, y)) return true;
  const int idx = scroll_.hit_row(y - lr.y, row_h(), static_cast<int>(rows_.size()));
  if (idx < 0 || idx >= static_cast<int>(rows_.size())) return true;
  const DisplayRow& row = rows_[static_cast<size_t>(idx)];
  if (row.kind == RowKind::SectionHeader) {
    if (row.section == 1 && x >= area_.right() - 32.0) {
      if (actions_.on_stage_all) actions_.on_stage_all(false);
      return true;
    }
    if (row.section == 2 && x >= area_.right() - 32.0) {
      if (actions_.on_stage_all) actions_.on_stage_all(true);
      return true;
    }
    if (row.section == 2 && x >= area_.right() - 54.0 && x < area_.right() - 32.0) {
      if (actions_.on_discard_all) actions_.on_discard_all();
      return true;
    }
    if (row.section == 0) fold_conflict_ = !fold_conflict_;
    else if (row.section == 1) fold_staged_ = !fold_staged_;
    else fold_changes_ = !fold_changes_;
    rebuild_rows();
    return true;
  }

  const core::GitStatusFile& f = status_.files[static_cast<size_t>(row.file_idx)];
  const bool in_staged = row.section == 1;
  // 左侧复选框区域（前 28px）直接暂存/取消暂存
  if (x < area_.x + 28.0 && row.section != 0) {
    if (actions_.on_toggle_stage) actions_.on_toggle_stage(f.path, in_staged);
    return true;
  }
  // 右侧悬停动作按钮
  if (x >= area_.right() - 44.0 && x < area_.right() - 24.0) {
    if (row.section == 0) {
      if (actions_.on_toggle_stage) actions_.on_toggle_stage(f.path, false);
    } else if (actions_.on_toggle_stage) {
      actions_.on_toggle_stage(f.path, in_staged);
    }
    return true;
  }
  if (x >= area_.right() - 64.0 && x < area_.right() - 44.0 && row.section == 2) {
    if (actions_.on_discard) actions_.on_discard(f.path, f.untracked());
    return true;
  }
  // 点击文件名主区域：打开 Diff（或冲突文件打开编辑器）
  if (actions_.on_open_diff) {
    actions_.on_open_diff(f.path, in_staged, f.untracked(), f.conflicted());
  }
  return true;
}

bool Scm::right_click(double x, double y) {
  if (!visible_) return false;
  const Rect lr = list_rect();
  if (!pt_in(lr, x, y)) return false;
  const int idx = scroll_.hit_row(y - lr.y, row_h(), static_cast<int>(rows_.size()));
  if (idx < 0 || idx >= static_cast<int>(rows_.size())) return false;
  const DisplayRow& row = rows_[static_cast<size_t>(idx)];
  if (row.kind != RowKind::FileItem || row.file_idx < 0) return false;
  const core::GitStatusFile& f = status_.files[static_cast<size_t>(row.file_idx)];
  ScmEntry e{f.path, f.old_path, f.x, f.y};
  if (actions_.on_context_menu) actions_.on_context_menu(x, y, e, row.section == 1);
  return true;
}

int Scm::mouse_down(double x, double y, std::string& path, bool& unstage) {
  if (!visible_) return 0;
  const Rect lr = list_rect();
  if (!pt_in(lr, x, y)) return 0;
  const int idx = scroll_.hit_row(y - lr.y, row_h(), static_cast<int>(rows_.size()));
  if (idx < 0 || idx >= static_cast<int>(rows_.size())) return 0;
  const DisplayRow& row = rows_[static_cast<size_t>(idx)];
  if (row.kind != RowKind::FileItem || row.file_idx < 0) return 0;
  const core::GitStatusFile& f = status_.files[static_cast<size_t>(row.file_idx)];
  path = f.path;
  unstage = row.section == 1;
  return x > area_.right() - 42 ? 2 : 1;
}

void Scm::draw(Painter& p, const Theme& t) {
  if (!visible_) return;
  UiFontScope ui_font(p);
  p.save();
  p.clip(area_);
  const double hh = header_h();
  p.fill(area_, t.sidebar);
  p.fill(Rect{area_.x, area_.y + hh - 1, area_.w, 1}, t.hairline);
  p.fill(Rect{area_.right() - 1, area_.y, 1, area_.h}, t.border);
  const double hb = area_.y + (hh - lh_) / 2 + asc_;

  // 1) 顶部栏：分支选择 + 右侧「日志 / ↓ / ↑ / ↻」
  header_btns_.clear();
  const double bh = std::max(22.0, hh - 12.0);
  const double by = area_.y + (hh - bh) / 2.0;
  double rx = area_.right() - 8.0;
  struct Spec {
    int id;
    const char* label;
    bool accent;
  };
  static constexpr Spec kSpecs[] = {
      {6, "↻", false},
      {2, "↑", false},
      {1, "↓", false},
      {4, "日志", true},
  };
  for (const Spec& sp : kSpecs) {
    const double bw = std::max(22.0, p.text_width(sp.label) + 12.0);
    rx -= bw;
    Rect rc{rx, by, bw, bh};
    header_btns_.push_back(HeaderBtn{rc, sp.id, sp.label});
    const bool hot = hot_header_btn_ == sp.id;
    p.fill_rounded(rc, 4.0,
                   sp.accent ? t.accent.with_alpha(hot ? 0.26 : 0.16)
                             : (hot ? ui_hover(t) : t.panel));
    p.frame_rounded(rc, 4.0, sp.accent ? t.accent.with_alpha(0.55) : t.hairline, 1.0);
    p.text(rc.x + (rc.w - p.text_width(sp.label)) / 2.0, hb, sp.label,
           sp.accent ? t.accent : (hot ? t.text_primary : t.text_secondary));
    rx -= 4.0;
  }

  const double title_x = area_.x + 10.0;
  const double title_right = rx - 4.0;
  p.save();
  p.clip(Rect{title_x, area_.y, std::max(0.0, title_right - title_x), hh});
  if (status_.branch.empty()) {
    p.text(title_x, hb, "源代码管理", t.text_secondary);
    branch_rect_ = Rect{0, 0, 0, 0};
  } else {
    const double icon_w = std::max(14.0, p.icon_width("\uf69d", asc_));
    std::string br_text = status_.branch;
    if (status_.ahead > 0) br_text += " ↑" + std::to_string(status_.ahead);
    if (status_.behind > 0) br_text += " ↓" + std::to_string(status_.behind);
    const Rect bbg{area_.x + 6.0, by, std::max(0.0, title_right - (area_.x + 6.0)), bh};
    if (hot_branch_) p.fill_rounded(bbg, 4.0, ui_hover(t));
    p.text(title_x, hb, "\uf69d", t.accent);
    p.text(title_x + icon_w + 5.0, hb, br_text, hot_branch_ ? t.text_primary : t.text_secondary);
    branch_rect_ = bbg;
  }
  p.restore();

  // 2) 内联提交面板（输入消息 + Amend + 提交 / 提交并推送）
  const double cy0 = area_.y + hh;
  const double ch = commit_area_h();
  const double pad = 10.0;
  const double cw = std::max(40.0, area_.w - pad * 2.0);
  const double box_h = std::max(lh_ + 12.0, ch - lh_ - 20.0);
  commit_input_rc_ = Rect{area_.x + pad, cy0 + 8.0, cw, box_h};
  p.fill_rounded(commit_input_rc_, 5.0, t.window);
  p.frame_rounded(commit_input_rc_, 5.0,
                  commit_focus_ ? t.accent : (hot_commit_box_ ? t.text_tertiary : t.border), 1.0);

  p.save();
  p.clip(Rect{commit_input_rc_.x + 6.0, commit_input_rc_.y + 4.0,
              std::max(0.0, commit_input_rc_.w - 12.0),
              std::max(0.0, commit_input_rc_.h - 8.0)});
  if (commit_msg_.empty()) {
    p.text(commit_input_rc_.x + 8.0, commit_input_rc_.y + 6.0 + asc_,
           "提交消息 (Ctrl+Enter)", t.text_tertiary);
  } else {
    size_t pos = 0;
    double ty = commit_input_rc_.y + 6.0;
    while (pos <= commit_msg_.size() && ty < commit_input_rc_.bottom() - 2.0) {
      size_t nl = commit_msg_.find('\n', pos);
      if (nl == std::string::npos) nl = commit_msg_.size();
      const std::string line = commit_msg_.substr(pos, nl - pos);
      p.text(commit_input_rc_.x + 8.0, ty + asc_, line, t.text_primary);
      if (commit_focus_ && commit_cursor_ >= pos && commit_cursor_ <= nl) {
        const double cx =
            commit_input_rc_.x + 8.0 +
            p.text_width(std::string_view(commit_msg_).substr(pos, commit_cursor_ - pos));
        p.fill(Rect{cx, ty, 1.5, lh_}, t.accent);
      }
      if (nl == commit_msg_.size()) break;
      pos = nl + 1;
      ty += lh_;
    }
  }
  p.restore();

  const double btn_y = commit_input_rc_.bottom() + 6.0;
  const double act_h = std::max(22.0, lh_ + 2.0);
  const double amend_w = p.text_width("Amend") + 16.0;
  amend_rc_ = Rect{area_.x + pad, btn_y, amend_w, act_h};
  const Color amend_bg = amend_ ? t.accent.with_alpha(0.20)
                                : (hot_commit_act_ == 3 ? ui_hover(t) : t.panel);
  p.fill_rounded(amend_rc_, 4.0, amend_bg);
  p.frame_rounded(amend_rc_, 4.0, amend_ ? t.accent : t.hairline, 1.0);
  p.text(amend_rc_.x + 8.0, amend_rc_.y + (act_h - lh_) / 2.0 + asc_, "Amend",
         amend_ ? t.accent : t.text_secondary);

  const double push_w = std::max(44.0, p.text_width("并推") + 12.0);
  const double cmt_w = std::max(46.0, area_.right() - pad - amend_rc_.right() - 6.0 - push_w - 4.0);
  commit_btn_rc_ = Rect{amend_rc_.right() + 6.0, btn_y, cmt_w, act_h};
  commit_push_rc_ = Rect{commit_btn_rc_.right() + 4.0, btn_y, push_w, act_h};
  p.fill_rounded(commit_btn_rc_, 4.0,
                 t.accent.with_alpha(hot_commit_act_ == 1 ? 0.30 : 0.20));
  p.frame_rounded(commit_btn_rc_, 4.0, t.accent.with_alpha(0.6), 1.0);
  p.text(commit_btn_rc_.x + (commit_btn_rc_.w - p.text_width("提交")) / 2.0,
         commit_btn_rc_.y + (act_h - lh_) / 2.0 + asc_, "提交", t.accent);

  p.fill_rounded(commit_push_rc_, 4.0, hot_commit_act_ == 2 ? ui_hover(t) : t.panel);
  p.frame_rounded(commit_push_rc_, 4.0, t.hairline, 1.0);
  p.text(commit_push_rc_.x + (commit_push_rc_.w - p.text_width("并推")) / 2.0,
         commit_push_rc_.y + (act_h - lh_) / 2.0 + asc_, "并推", t.text_secondary);
  p.fill(Rect{area_.x, cy0 + ch - 1, area_.w, 1}, t.hairline);

  // 3) 若正在 merge / rebase，显示继续 / 中止操作条
  if (in_merge_ || in_rebase_) {
    const double oy = cy0 + ch;
    const double oh = lh_ + 14.0;
    p.fill(Rect{area_.x, oy, area_.w, oh}, t.syntax_error.with_alpha(0.10));
    const char* title = in_rebase_ ? "变基中" : "合并中";
    p.text(area_.x + 10.0, oy + (oh - lh_) / 2.0 + asc_, title, t.syntax_error);
    const double aw = p.text_width("中止") + 14.0;
    const double cw2 = p.text_width("继续") + 14.0;
    op_abort_rc_ = Rect{area_.right() - 8.0 - aw, oy + 4.0, aw, oh - 8.0};
    op_continue_rc_ = Rect{op_abort_rc_.x - 6.0 - cw2, oy + 4.0, cw2, oh - 8.0};
    p.fill_rounded(op_continue_rc_, 4.0, t.accent.with_alpha(hot_commit_act_ == 4 ? 0.30 : 0.18));
    p.text(op_continue_rc_.x + 7.0, op_continue_rc_.y + (op_continue_rc_.h - lh_) / 2.0 + asc_,
           "继续", t.accent);
    p.fill_rounded(op_abort_rc_, 4.0,
                   t.syntax_error.with_alpha(hot_commit_act_ == 5 ? 0.30 : 0.16));
    p.text(op_abort_rc_.x + 7.0, op_abort_rc_.y + (op_abort_rc_.h - lh_) / 2.0 + asc_, "中止",
           t.syntax_error);
    p.fill(Rect{area_.x, oy + oh - 1, area_.w, 1}, t.hairline);
  } else {
    op_continue_rc_ = Rect{0, 0, 0, 0};
    op_abort_rc_ = Rect{0, 0, 0, 0};
  }

  // 4) 分组文件列表（冲突 / 暂存的更改 / 更改）
  const Rect lr = list_rect();
  const double rh = row_h();
  const double vis_rows = std::max(1.0, lr.h / rh);
  const int n_rows = static_cast<int>(rows_.size());
  scroll_.clamp(n_rows, vis_rows);

  p.save();
  p.clip(lr);
  const int first = scroll_.first_row(n_rows);
  const int end = scroll_.end_row(n_rows, vis_rows);
  const double frac_y = scroll_.frac_y(rh);
  for (int i = first; i < end; ++i) {
    const DisplayRow& row = rows_[static_cast<size_t>(i)];
    const double y = lr.y + (i - first) * rh - frac_y;
    if (i == hot_row_) p.fill(Rect{area_.x, y, area_.w, rh}, ui_hover(t));
    const double base = y + (rh - lh_) / 2.0 + asc_;

    if (row.kind == RowKind::SectionHeader) {
      const bool folded = (row.section == 0 && fold_conflict_) ||
                          (row.section == 1 && fold_staged_) ||
                          (row.section == 2 && fold_changes_);
      const char* chev = folded ? "▸" : "▾";
      const Color hdr_col = row.section == 0 ? t.syntax_error : t.text_secondary;
      p.text(area_.x + 8.0, base, chev, hdr_col);
      p.text(area_.x + 22.0, base, row.title + " (" + std::to_string(row.count) + ")", hdr_col);
      if (row.section == 1 && row.count > 0) {
        p.text(area_.right() - 24.0, base, "−",
               (i == hot_row_ && hot_row_btn_ == 1) ? t.text_primary : t.text_secondary);
      } else if (row.section == 2 && row.count > 0) {
        p.text(area_.right() - 46.0, base, "↺",
               (i == hot_row_ && hot_row_btn_ == 2) ? t.syntax_error : t.text_tertiary);
        p.text(area_.right() - 24.0, base, "+",
               (i == hot_row_ && hot_row_btn_ == 1) ? t.text_primary : t.text_secondary);
      }
      continue;
    }

    const core::GitStatusFile& f = status_.files[static_cast<size_t>(row.file_idx)];
    const bool staged = row.section == 1;
    // 复选框
    const double cbs = 12.0;
    const Rect cb_rc{area_.x + 10.0, y + (rh - cbs) / 2.0, cbs, cbs};
    if (row.section == 0) {
      p.fill_rounded(cb_rc, 2.5, t.syntax_error.with_alpha(0.25));
      p.frame_rounded(cb_rc, 2.5, t.syntax_error, 1.0);
      p.text(cb_rc.x + 3.0, base, "!", t.syntax_error);
    } else if (staged) {
      p.fill_rounded(cb_rc, 2.5, t.accent);
      p.text(cb_rc.x + 2.0, base, "✓", t.window);
    } else {
      p.frame_rounded(cb_rc, 2.5, t.text_tertiary, 1.0);
    }

    const char st = row.section == 0 ? '!' : (staged ? f.x : (f.untracked() ? 'U' : f.y));
    const Color sc = row.section == 0 ? t.syntax_error
                     : st == 'D'      ? t.syntax_error
                     : st == 'U'      ? t.syntax_comment
                     : st == 'A'      ? t.syntax_string
                                      : t.syntax_type;
    p.text(area_.right() - 20.0, base, std::string(1, st), sc);

    double right_pad = 30.0;
    if (i == hot_row_) {
      if (row.section == 2) {
        p.text(area_.right() - 60.0, base, "↺",
               hot_row_btn_ == 2 ? t.syntax_error : t.text_secondary);
        p.text(area_.right() - 40.0, base, "+",
               hot_row_btn_ == 1 ? t.accent : t.text_secondary);
        right_pad = 68.0;
      } else if (row.section == 1) {
        p.text(area_.right() - 40.0, base, "−",
               hot_row_btn_ == 1 ? t.accent : t.text_secondary);
        right_pad = 48.0;
      } else {
        p.text(area_.right() - 40.0, base, "✓",
               hot_row_btn_ == 1 ? t.accent : t.text_secondary);
        right_pad = 48.0;
      }
    }

    const double name_x = area_.x + 28.0;
    const double avail = std::max(20.0, area_.right() - right_pad - name_x);
    const std::string shown = ellipsize_left(p, f.path, avail);
    const size_t slash = shown.find_last_of('/');
    double x = name_x;
    if (slash != std::string::npos) {
      const std::string_view dir = std::string_view(shown).substr(0, slash + 1);
      p.text(x, base, dir, t.text_tertiary);
      x += p.text_width(dir);
    }
    const std::string name = slash == std::string::npos ? shown : shown.substr(slash + 1);
    p.text(x, base, name, t.text_primary.with_alpha(0.92));
  }
  p.restore();

  // 5) 底部：改动统计或最近操作结果
  const double fb = area_.bottom() - kFooterH + (kFooterH - lh_) / 2.0 + asc_;
  p.fill(Rect{area_.x, area_.bottom() - kFooterH, area_.w, kFooterH}, t.sidebar);
  p.fill(Rect{area_.x, area_.bottom() - kFooterH, area_.w, 1}, t.hairline);
  std::string summary;
  if (!message_.empty()) {
    summary = message_;
  } else {
    summary = "暂存 " + std::to_string(status_.staged_count) + " · 更改 " +
              std::to_string(status_.unstaged_count + status_.untracked_count);
    if (status_.conflicted_count > 0)
      summary += " · 冲突 " + std::to_string(status_.conflicted_count);
  }
  p.save();
  p.clip(Rect{area_.x, area_.bottom() - kFooterH, area_.w - 4.0, kFooterH});
  p.text(area_.x + 12.0, fb, summary, t.text_tertiary);
  p.restore();
  p.restore();
}

}  // namespace ui
