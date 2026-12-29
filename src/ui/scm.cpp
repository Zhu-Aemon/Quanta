#include "ui/scm.h"

#include <algorithm>
#include <cctype>

#include "core/text.h"
#include "ui/file_icons.h"

namespace ui {
namespace {

bool pt_in(const Rect& r, double x, double y) {
  return !r.empty() && x >= r.x && x < r.right() && y >= r.y && y < r.bottom();
}

std::string ellipsize_right(const Painter& p, const std::string& s, double avail) {
  if (avail <= 8.0 || p.text_width(s) <= avail) return s;
  const double ell = p.text_width("...");
  size_t end = s.size();
  while (end > 0 && p.text_width(std::string_view(s).substr(0, end)) + ell > avail) {
    end = core::utf8_prev(s, end);
  }
  return s.substr(0, end) + "...";
}

}  // namespace

void Scm::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void Scm::set_visible(bool v) {
  if (visible_ != v) ++ui_rev_;
  visible_ = v;
  if (!v) {
    commit_focus_ = false;
    select_all_ = false;
  }
}

void Scm::set_status(std::string_view raw, ScmOp op) {
  core::GitStatus next = core::parse_git_status(raw);
  if (next == status_ && op == op_) return;
  status_ = std::move(next);
  op_ = op;
  rebuild_rows();
  scroll_.clamp(static_cast<int>(rows_.size()), std::max(1.0, list_rect().h / row_h()));
  hot_row_ = -1;
  ++ui_rev_;
}

const char* Scm::op_title() const {
  switch (op_) {
    case ScmOp::Merge: return "合并中";
    case ScmOp::Rebase: return "变基中";
    case ScmOp::Am: return "打补丁中";
    case ScmOp::CherryPick: return "拣选中";
    case ScmOp::Revert: return "回退中";
    case ScmOp::Idle: break;
  }
  return "";
}

bool Scm::optimistic_toggle_stage(const std::string& path, bool unstage) {
  bool changed = false;
  for (core::GitStatusFile& f : status_.files) {
    if (f.path != path || f.conflicted()) continue;
    if (!unstage) {
      if (f.x == '?' && f.y == '?') {
        f.x = 'A';
        f.y = ' ';
        changed = true;
      } else if (f.y != ' ') {
        if (f.x == ' ') f.x = f.y;
        f.y = ' ';
        changed = true;
      }
    } else {
      if (f.x == 'A' && f.y == ' ') {
        f.x = '?';
        f.y = '?';
        changed = true;
      } else if (f.x != ' ') {
        if (f.y == ' ') f.y = f.x;
        f.x = ' ';
        changed = true;
      }
    }
    break;
  }
  if (!changed) return false;
  status_.staged_count = 0;
  status_.unstaged_count = 0;
  status_.conflicted_count = 0;
  status_.untracked_count = 0;
  for (const core::GitStatusFile& f : status_.files) {
    if (f.conflicted()) {
      ++status_.conflicted_count;
    } else {
      if (f.staged()) ++status_.staged_count;
      if (f.unstaged()) ++status_.unstaged_count;
      if (f.untracked()) ++status_.untracked_count;
    }
  }
  rebuild_rows();
  scroll_.clamp(static_cast<int>(rows_.size()), std::max(1.0, list_rect().h / row_h()));
  hot_row_ = -1;
  return true;
}

bool Scm::optimistic_stage_all(bool stage_all) {
  bool changed = false;
  for (core::GitStatusFile& f : status_.files) {
    if (f.conflicted()) continue;
    if (stage_all) {
      if (f.x == '?' && f.y == '?') {
        f.x = 'A';
        f.y = ' ';
        changed = true;
      } else if (f.y != ' ') {
        if (f.x == ' ') f.x = f.y;
        f.y = ' ';
        changed = true;
      }
    } else {
      if (f.x == 'A' && f.y == ' ') {
        f.x = '?';
        f.y = '?';
        changed = true;
      } else if (f.x != ' ') {
        if (f.y == ' ') f.y = f.x;
        f.x = ' ';
        changed = true;
      }
    }
  }
  if (!changed) return false;
  status_.staged_count = 0;
  status_.unstaged_count = 0;
  status_.conflicted_count = 0;
  status_.untracked_count = 0;
  for (const core::GitStatusFile& f : status_.files) {
    if (f.conflicted()) {
      ++status_.conflicted_count;
    } else {
      if (f.staged()) ++status_.staged_count;
      if (f.unstaged()) ++status_.unstaged_count;
      if (f.untracked()) ++status_.untracked_count;
    }
  }
  rebuild_rows();
  scroll_.clamp(static_cast<int>(rows_.size()), std::max(1.0, list_rect().h / row_h()));
  hot_row_ = -1;
  return true;
}

void Scm::rebuild_rows() {
  ++ui_rev_;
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
  if (!changes.empty()) {
    rows_.push_back({RowKind::SectionHeader, 2, -1, "更改", static_cast<int>(changes.size())});
    if (!fold_changes_) {
      for (int idx : changes) rows_.push_back({RowKind::FileItem, 2, idx, "", 0});
    }
  }
}

Rect Scm::list_rect() const {
  const double hh = header_h();
  const double ch = commit_area_h();
  const double op_h = op_active() ? lh_ + 14.0 : 0.0;
  const double top = area_.y + hh + ch + op_h;
  const double h = std::max(0.0, area_.bottom() - kFooterH - top);
  return Rect{area_.x, top, area_.w, h};
}

bool Scm::caret_view_rect(double& x, double& y, double& h) const {
  if (!visible_ || !commit_focus_ || commit_input_rc_.empty()) return false;
  x = commit_input_rc_.x + 9.0;
  y = commit_input_rc_.y + 6.0;
  h = lh_;
  return true;
}

bool Scm::copy_commit_text(std::string& out) const {
  if (!visible_ || !commit_focus_ || commit_msg_.empty()) return false;
  out = commit_msg_;
  return true;
}

bool Scm::cut_commit_text(std::string& out) {
  if (!visible_ || !commit_focus_ || commit_msg_.empty()) return false;
  out = commit_msg_;
  commit_msg_.clear();
  commit_cursor_ = 0;
  select_all_ = false;
  return true;
}

int Scm::header_hit(double x, double y) const {
  if (!visible_) return 0;
  for (const HeaderBtn& b : header_btns_) {
    if (pt_in(b.box, x, y)) return b.id;
  }
  return 0;
}

std::string Scm::hover_tip(Rect& anchor_out) const {
  if (!visible_) return "";
  if (hot_header_btn_ != 0) {
    for (const HeaderBtn& b : header_btns_) {
      if (b.id != hot_header_btn_) continue;
      anchor_out = b.box;
      if (b.id == 1) return "拉取 (git pull)";
      if (b.id == 2) return "推送 (git push)";
      if (b.id == 4) return "打开 Git 日志";
      if (b.id == 6) return "刷新 Git 状态";
    }
  }
  if (hot_commit_act_ == 2 && !commit_push_rc_.empty()) {
    anchor_out = commit_push_rc_;
    return "提交并推送 (git push)";
  }
  return "";
}

void Scm::mouse_move(double x, double y) {
  if (!visible_) return;
  const int prev_row = hot_row_;
  const int prev_rbtn = hot_row_btn_;
  const int prev_hbtn = hot_header_btn_;
  const bool prev_branch = hot_branch_;
  const bool prev_cbox = hot_commit_box_;
  const bool prev_elog = hot_empty_log_;
  const int prev_cact = hot_commit_act_;
  hot_row_ = -1;
  hot_row_btn_ = 0;
  hot_header_btn_ = 0;
  hot_branch_ = false;
  hot_commit_box_ = false;
  hot_empty_log_ = false;
  hot_commit_act_ = 0;
  if (pt_in(area_, x, y)) {
    if (pt_in(branch_rect_, x, y)) hot_branch_ = true;
    for (const HeaderBtn& b : header_btns_) {
      if (pt_in(b.box, x, y)) hot_header_btn_ = b.id;
    }
    if (pt_in(commit_input_rc_, x, y)) hot_commit_box_ = true;
    if (pt_in(empty_log_rc_, x, y)) hot_empty_log_ = true;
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
  if (hot_row_ != prev_row || hot_row_btn_ != prev_rbtn || hot_header_btn_ != prev_hbtn ||
      hot_branch_ != prev_branch || hot_commit_box_ != prev_cbox ||
      hot_empty_log_ != prev_elog || hot_commit_act_ != prev_cact) {
    ++ui_rev_;
  }
}

void Scm::scroll(double rows) {
  const double rh = row_h();
  const double vis_rows = std::max(1.0, list_rect().h / rh);
  scroll_.wheel_by_rows(rows, lh_, rh, static_cast<int>(rows_.size()), vis_rows);
}

bool Scm::key(const KeyEvent& ev) {
  if (!visible_ || !commit_focus_) return false;
  if (ev.key == Key::Escape) {
    commit_focus_ = false;
    select_all_ = false;
    return true;
  }
  if ((ev.ctrl || ev.super) && ev.key == Key::Enter) {
    if (!commit_msg_.empty() && actions_.on_commit) {
      actions_.on_commit(commit_msg_, amend_, ev.shift);
    }
    return true;
  }
  if (ev.key == Key::Backspace) {
    if (select_all_) {
      commit_msg_.clear();
      commit_cursor_ = 0;
      select_all_ = false;
      return true;
    }
    if (ev.ctrl || ev.alt) {
      size_t p = commit_cursor_;
      while (p > 0 && std::isspace(static_cast<unsigned char>(commit_msg_[p - 1]))) --p;
      while (p > 0 && !std::isspace(static_cast<unsigned char>(commit_msg_[p - 1]))) --p;
      commit_msg_.erase(p, commit_cursor_ - p);
      commit_cursor_ = p;
      return true;
    }
    if (commit_cursor_ > 0) {
      const size_t prev = core::utf8_prev(commit_msg_, commit_cursor_);
      commit_msg_.erase(prev, commit_cursor_ - prev);
      commit_cursor_ = prev;
    }
    return true;
  }
  if (ev.key == Key::Delete) {
    if (select_all_) {
      commit_msg_.clear();
      commit_cursor_ = 0;
      select_all_ = false;
      return true;
    }
    if (commit_cursor_ < commit_msg_.size()) {
      const size_t next = core::utf8_next(commit_msg_, commit_cursor_);
      commit_msg_.erase(commit_cursor_, next - commit_cursor_);
    }
    return true;
  }
  if (ev.key == Key::Left) {
    select_all_ = false;
    if (commit_cursor_ > 0) commit_cursor_ = core::utf8_prev(commit_msg_, commit_cursor_);
    return true;
  }
  if (ev.key == Key::Right) {
    select_all_ = false;
    if (commit_cursor_ < commit_msg_.size())
      commit_cursor_ = core::utf8_next(commit_msg_, commit_cursor_);
    return true;
  }
  if (ev.key == Key::Up || ev.key == Key::Down) {
    select_all_ = false;
    size_t line_beg = commit_msg_.rfind('\n', commit_cursor_ == 0 ? 0 : commit_cursor_ - 1);
    line_beg = (line_beg == std::string::npos || commit_cursor_ == 0) ? 0 : line_beg + 1;
    const size_t col = commit_cursor_ - line_beg;
    if (ev.key == Key::Up) {
      if (line_beg == 0) {
        commit_cursor_ = 0;
      } else {
        const size_t prev_end = line_beg - 1;
        size_t prev_beg = prev_end == 0 ? 0 : commit_msg_.rfind('\n', prev_end - 1);
        prev_beg = (prev_beg == std::string::npos || prev_end == 0) ? 0 : prev_beg + 1;
        commit_cursor_ = std::min(prev_end, prev_beg + col);
      }
    } else {
      const size_t nl = commit_msg_.find('\n', commit_cursor_);
      if (nl == std::string::npos) {
        commit_cursor_ = commit_msg_.size();
      } else {
        const size_t next_beg = nl + 1;
        size_t next_end = commit_msg_.find('\n', next_beg);
        if (next_end == std::string::npos) next_end = commit_msg_.size();
        commit_cursor_ = std::min(next_end, next_beg + col);
      }
    }
    return true;
  }
  if (ev.key == Key::Home) {
    select_all_ = false;
    size_t line_beg = commit_cursor_ == 0 ? 0 : commit_msg_.rfind('\n', commit_cursor_ - 1);
    commit_cursor_ = (line_beg == std::string::npos || commit_cursor_ == 0) ? 0 : line_beg + 1;
    return true;
  }
  if (ev.key == Key::End) {
    select_all_ = false;
    size_t nl = commit_msg_.find('\n', commit_cursor_);
    commit_cursor_ = nl == std::string::npos ? commit_msg_.size() : nl;
    return true;
  }
  if (ev.key == Key::Enter) {
    if (select_all_) {
      commit_msg_.clear();
      commit_cursor_ = 0;
      select_all_ = false;
    }
    commit_msg_.insert(commit_cursor_, "\n");
    commit_cursor_ += 1;
    return true;
  }
  return false;
}

bool Scm::text(const std::string& utf8) {
  if (!visible_ || !commit_focus_ || utf8.empty()) return false;
  if (select_all_) {
    commit_msg_.clear();
    commit_cursor_ = 0;
    select_all_ = false;
  }
  commit_msg_.insert(commit_cursor_, utf8);
  commit_cursor_ += utf8.size();
  ++ui_rev_;
  return true;
}

bool Scm::mouse_down(double x, double y) {
  if (!visible_ || !pt_in(area_, x, y)) {
    if (commit_focus_ || select_all_) ++ui_rev_;
    commit_focus_ = false;
    select_all_ = false;
    return false;
  }
  ++ui_rev_;
  if (branch_hit(x, y)) {
    commit_focus_ = false;
    select_all_ = false;
    if (actions_.on_branches) actions_.on_branches();
    return true;
  }
  const int hh = header_hit(x, y);
  if (hh != 0) {
    commit_focus_ = false;
    select_all_ = false;
    if (hh == 1 && actions_.on_pull) actions_.on_pull();
    else if (hh == 2 && actions_.on_push) actions_.on_push();
    else if (hh == 4 && actions_.on_open_log) actions_.on_open_log();
    else if (hh == 5 && actions_.on_stash) actions_.on_stash();
    else if (hh == 6 && actions_.on_refresh) actions_.on_refresh();
    return true;
  }
  if (pt_in(commit_input_rc_, x, y)) {
    commit_focus_ = true;
    select_all_ = false;
    commit_cursor_ = commit_msg_.size();
    return true;
  }
  commit_focus_ = false;
  select_all_ = false;
  if (pt_in(empty_log_rc_, x, y)) {
    if (actions_.on_open_log) actions_.on_open_log();
    return true;
  }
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

  // 1) 顶部栏：标题 + 右侧无边框幽灵动作图标（↻ / ↓ / ↑ / 日志）
  header_btns_.clear();
  const double bh = std::max(22.0, hh - 10.0);
  const double by = area_.y + (hh - bh) / 2.0;
  double rx = area_.right() - 8.0;
  struct Spec {
    int id;
    const char* label;
  };
  static constexpr Spec kSpecs[] = {
      {6, "↻"},
      {2, "↑"},
      {1, "↓"},
      {4, "日志"},
  };
  for (const Spec& sp : kSpecs) {
    const double bw = sp.id == 4 ? std::max(34.0, p.text_width(sp.label) + 12.0)
                                 : std::max(22.0, bh);
    rx -= bw;
    Rect rc{rx, by, bw, bh};
    header_btns_.push_back(HeaderBtn{rc, sp.id, sp.label});
    const bool hot = hot_header_btn_ == sp.id;
    const bool active_log = sp.id == 4 && log_active_;
    const bool busy = sp.id == git_busy_id_ && git_busy_id_ != 0;
    if (active_log || busy) {
      p.fill_rounded(rc, 5.0, t.accent.with_alpha(hot ? 0.22 : 0.14));
    } else if (hot) {
      p.fill_rounded(rc, 5.0, ui_hover(t));
    }
    const Color fg = (active_log || busy) ? t.accent
                                          : (hot ? t.text_primary : t.text_secondary);
    p.text(rc.x + (rc.w - p.text_width(sp.label)) / 2.0, hb, sp.label, fg);
    rx -= 3.0;
  }

  const double title_x = area_.x + 12.0;
  const double title_right = rx - 4.0;
  p.save();
  p.clip(Rect{title_x, area_.y, std::max(0.0, title_right - title_x), hh});
  p.text(title_x, hb, "源代码管理", t.text_secondary);
  p.restore();

  // 2) 内联提交面板：消息输入框 + Amend 复选与暂存计数 + 主操作按钮 + 独立分支条
  const double cy0 = area_.y + hh;
  const double ch = commit_area_h();
  const double pad = 10.0;
  const double cw = std::max(40.0, area_.w - pad * 2.0);
  const double box_h = std::max(lh_ * 2.0 + 12.0, 52.0);
  commit_input_rc_ = Rect{area_.x + pad, cy0 + 8.0, cw, box_h};
  p.fill_rounded(commit_input_rc_, 6.0, t.window);
  p.frame_rounded(commit_input_rc_, 6.0,
                  commit_focus_ ? t.accent : (hot_commit_box_ ? t.text_tertiary : t.border),
                  commit_focus_ ? 1.5 : 1.0);

  p.save();
  p.clip(Rect{commit_input_rc_.x + 6.0, commit_input_rc_.y + 4.0,
              std::max(0.0, commit_input_rc_.w - 12.0),
              std::max(0.0, commit_input_rc_.h - 8.0)});
  if (commit_msg_.empty()) {
    p.text(commit_input_rc_.x + 9.0, commit_input_rc_.y + 6.0 + asc_,
           "提交消息 (Ctrl+Enter)", t.text_tertiary);
    if (commit_focus_) {
      p.fill(Rect{commit_input_rc_.x + 9.0, commit_input_rc_.y + 6.0, 1.5, lh_}, t.accent);
    }
  } else {
    size_t pos = 0;
    double ty = commit_input_rc_.y + 6.0;
    while (pos <= commit_msg_.size() && ty < commit_input_rc_.bottom() - 2.0) {
      size_t nl = commit_msg_.find('\n', pos);
      if (nl == std::string::npos) nl = commit_msg_.size();
      const std::string line = commit_msg_.substr(pos, nl - pos);
      if (select_all_ && !line.empty()) {
        p.fill(Rect{commit_input_rc_.x + 9.0, ty, p.text_width(line), lh_}, t.selection);
      }
      p.text(commit_input_rc_.x + 9.0, ty + asc_, line, t.text_primary);
      if (commit_focus_ && !select_all_ && commit_cursor_ >= pos && commit_cursor_ <= nl) {
        const double cx =
            commit_input_rc_.x + 9.0 +
            p.text_width(std::string_view(commit_msg_).substr(pos, commit_cursor_ - pos));
        p.fill(Rect{cx, ty, 1.5, lh_}, t.accent);
      }
      if (nl == commit_msg_.size()) break;
      pos = nl + 1;
      ty += lh_;
    }
  }
  p.restore();

  const double meta_y = commit_input_rc_.bottom() + 6.0;
  const double meta_h = std::max(20.0, lh_);
  const double cbs_a = 12.0;
  const double amend_w = cbs_a + 6.0 + p.text_width("Amend") + 8.0;
  amend_rc_ = Rect{area_.x + pad, meta_y, amend_w, meta_h};
  if (hot_commit_act_ == 3) p.fill_rounded(amend_rc_, 4.0, ui_hover(t));
  const Rect acb{amend_rc_.x + 2.0, amend_rc_.y + (meta_h - cbs_a) / 2.0, cbs_a, cbs_a};
  if (amend_) {
    p.fill_rounded(acb, 3.0, t.accent);
    p.text(acb.x + 2.0, amend_rc_.y + (meta_h - lh_) / 2.0 + asc_, "✓", t.window);
  } else {
    p.frame_rounded(acb, 3.0, hot_commit_act_ == 3 ? t.text_secondary : t.text_tertiary, 1.0);
  }
  p.text(acb.right() + 6.0, amend_rc_.y + (meta_h - lh_) / 2.0 + asc_, "Amend",
         amend_ ? t.accent : (hot_commit_act_ == 3 ? t.text_primary : t.text_secondary));

  {
    UiCompactScope compact(p);
    const std::string staged_tag =
        status_.staged_count > 0 ? ("已暂存 " + std::to_string(status_.staged_count)) : "未暂存";
    const double sw = p.text_width(staged_tag);
    p.text(area_.right() - pad - sw,
           meta_y + (meta_h - p.compact_line_height()) / 2.0 + p.compact_ascent(), staged_tag,
           status_.staged_count > 0 ? t.accent : t.text_tertiary);
  }

  const double btn_y = meta_y + meta_h + 6.0;
  const double act_h = std::max(26.0, lh_ + 6.0);
  const double push_w = std::max(32.0, act_h + 4.0);
  const double cmt_w = std::max(60.0, cw - push_w - 6.0);
  commit_btn_rc_ = Rect{area_.x + pad, btn_y, cmt_w, act_h};
  commit_push_rc_ = Rect{commit_btn_rc_.right() + 6.0, btn_y, push_w, act_h};
  const bool ready = !commit_msg_.empty() || amend_;
  const char* commit_lbl = amend_ ? "修补提交" : "提交";
  if (ready) {
    p.fill_rounded(commit_btn_rc_, 6.0,
                   hot_commit_act_ == 1 ? t.accent.with_alpha(0.88) : t.accent);
    p.text(commit_btn_rc_.x + (commit_btn_rc_.w - p.text_width(commit_lbl)) / 2.0,
           commit_btn_rc_.y + (act_h - lh_) / 2.0 + asc_, commit_lbl, t.window);
  } else {
    p.fill_rounded(commit_btn_rc_, 6.0, hot_commit_act_ == 1 ? ui_hover(t) : t.panel);
    p.frame_rounded(commit_btn_rc_, 6.0, t.hairline, 1.0);
    p.text(commit_btn_rc_.x + (commit_btn_rc_.w - p.text_width(commit_lbl)) / 2.0,
           commit_btn_rc_.y + (act_h - lh_) / 2.0 + asc_, commit_lbl,
           hot_commit_act_ == 1 ? t.text_primary : t.text_secondary);
  }

  p.fill_rounded(commit_push_rc_, 6.0,
                 hot_commit_act_ == 2 ? t.accent.with_alpha(0.16) : t.panel);
  p.frame_rounded(commit_push_rc_, 6.0,
                  hot_commit_act_ == 2 ? t.accent.with_alpha(0.55) : t.hairline, 1.0);
  p.text(commit_push_rc_.x + (commit_push_rc_.w - p.text_width("↑")) / 2.0,
         commit_push_rc_.y + (act_h - lh_) / 2.0 + asc_, "↑",
         hot_commit_act_ == 2 ? t.accent : t.text_secondary);

  if (!status_.branch.empty()) {
    const double br_h = branch_bar_h();
    const double br_y = btn_y + act_h + 6.0;
    branch_rect_ = Rect{area_.x + pad, br_y, cw, br_h};
    if (hot_branch_) p.fill_rounded(branch_rect_, 5.0, ui_hover(t));
    p.save();
    p.clip(branch_rect_);
    const double br_base = br_y + (br_h - lh_) / 2.0 + asc_;
    const double icon_w = std::max(14.0, p.icon_width("\uf69d", asc_));
    std::string br_text = status_.branch;
    if (status_.ahead > 0) br_text += " ↑" + std::to_string(status_.ahead);
    if (status_.behind > 0) br_text += " ↓" + std::to_string(status_.behind);
    p.text(branch_rect_.x + 6.0, br_base, "\uf69d", t.accent);
    const double tag_w = hot_branch_ ? p.text_width("切换 ▾") + 10.0 : p.text_width("▾") + 8.0;
    const double br_avail = std::max(24.0, branch_rect_.w - 14.0 - icon_w - tag_w);
    p.text(branch_rect_.x + 6.0 + icon_w + 5.0, br_base, ellipsize_right(p, br_text, br_avail),
           hot_branch_ ? t.text_primary : t.text_secondary);
    if (hot_branch_) {
      const double tw = p.text_width("切换 ▾");
      p.text(branch_rect_.right() - 6.0 - tw, br_base, "切换 ▾", t.text_tertiary);
    } else {
      const double tw = p.text_width("▾");
      p.text(branch_rect_.right() - 6.0 - tw, br_base, "▾", t.text_tertiary);
    }
    p.restore();
  } else {
    branch_rect_ = Rect{0, 0, 0, 0};
  }
  p.fill(Rect{area_.x, cy0 + ch - 1, area_.w, 1}, t.hairline);

  // 3) 若正在 merge / rebase，显示继续 / 中止操作条
  if (op_active()) {
    const double oy = cy0 + ch;
    const double oh = lh_ + 14.0;
    p.fill(Rect{area_.x, oy, area_.w, oh}, t.syntax_error.with_alpha(0.10));
    const double aw = p.text_width("中止") + 14.0;
    const double cw2 = p.text_width("继续") + 14.0;
    op_abort_rc_ = Rect{area_.right() - 8.0 - aw, oy + 4.0, aw, oh - 8.0};
    op_continue_rc_ = Rect{op_abort_rc_.x - 6.0 - cw2, oy + 4.0, cw2, oh - 8.0};
    // 标题夹到按钮左侧为止：侧栏拖窄到最小宽度时不能压到「继续」按钮下面。
    const double title_x = area_.x + 10.0;
    const double title_w = std::max(0.0, op_continue_rc_.x - 6.0 - title_x);
    p.save();
    p.clip(Rect{title_x, oy, title_w, oh});
    p.text(title_x, oy + (oh - lh_) / 2.0 + asc_, op_title(), t.syntax_error);
    p.restore();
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

  // 4) 分组文件列表（冲突 / 暂存的更改 / 更改）或干净状态空视图
  const Rect lr = list_rect();
  empty_log_rc_ = Rect{0, 0, 0, 0};
  const double rh = row_h();
  const double vis_rows = std::max(1.0, lr.h / rh);
  const int n_rows = static_cast<int>(rows_.size());
  scroll_.clamp(n_rows, vis_rows);

  p.save();
  p.clip(lr);
  if (n_rows == 0 && lr.h > 40.0) {
    const double mid_y = lr.y + std::max(16.0, (lr.h - lh_ * 4.0) * 0.38);
    const double iw = std::max(18.0, p.icon_width("\uf69d", asc_ + 4.0));
    p.icon(lr.x + (lr.w - iw) / 2.0, mid_y + asc_, "\uf69d", asc_ + 4.0,
           t.text_tertiary.with_alpha(0.55));
    const char* clean_t = status_.branch.empty() ? "当前目录未初始化 Git" : "工作区干净";
    p.text(lr.x + (lr.w - p.text_width(clean_t)) / 2.0, mid_y + lh_ * 1.4 + asc_, clean_t,
           t.text_secondary);
    if (!status_.branch.empty()) {
      const char* sub_t = "暂无未提交的更改";
      {
        UiCompactScope compact(p);
        p.text(lr.x + (lr.w - p.text_width(sub_t)) / 2.0,
               mid_y + lh_ * 2.4 + p.compact_ascent(), sub_t, t.text_tertiary);
      }
      const double bw = std::min(lr.w - 36.0, p.text_width("查看提交图谱") + 22.0);
      const double bh2 = std::max(24.0, lh_ + 4.0);
      empty_log_rc_ = Rect{lr.x + (lr.w - bw) / 2.0, mid_y + lh_ * 3.6, bw, bh2};
      p.fill_rounded(empty_log_rc_, 5.0, hot_empty_log_ ? ui_hover(t) : t.panel);
      p.frame_rounded(empty_log_rc_, 5.0, t.hairline, 1.0);
      p.text(empty_log_rc_.x + (empty_log_rc_.w - p.text_width("查看提交图谱")) / 2.0,
             empty_log_rc_.y + (bh2 - lh_) / 2.0 + asc_, "查看提交图谱",
             hot_empty_log_ ? t.text_primary : t.text_secondary);
    }
  } else {
    scroll_.step_frame();
    const int first = scroll_.draw_first_row(n_rows);
    const int end = scroll_.draw_end_row(n_rows, vis_rows);
    const double frac_y = scroll_.draw_frac_y(rh, p.pixel_scale());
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
        p.text(area_.x + 22.0, base, row.title, hdr_col);
        {
          UiCompactScope compact(p);
          const std::string cnt_s = std::to_string(row.count);
          const double cw2 = std::max(18.0, p.text_width(cnt_s) + 10.0);
          const double ch2 = p.compact_line_height() + 2.0;
          const double tx = area_.x + 22.0 + p.text_width(row.title) + 6.0;
          const Rect pill{tx, y + (rh - ch2) / 2.0, cw2, ch2};
          p.fill_rounded(pill, ch2 * 0.5, t.panel);
          p.text(pill.x + (pill.w - p.text_width(cnt_s)) / 2.0,
                 pill.y + (ch2 - p.compact_line_height()) / 2.0 + p.compact_ascent(), cnt_s,
                 t.text_tertiary);
        }
        if (i == hot_row_) {
          if (row.section == 1 && row.count > 0) {
            p.text(area_.right() - 24.0, base, "−",
                   hot_row_btn_ == 1 ? t.text_primary : t.text_secondary);
          } else if (row.section == 2 && row.count > 0) {
            p.text(area_.right() - 46.0, base, "↺",
                   hot_row_btn_ == 2 ? t.syntax_error : t.text_tertiary);
            p.text(area_.right() - 24.0, base, "+",
                   hot_row_btn_ == 1 ? t.text_primary : t.text_secondary);
          }
        }
        continue;
      }

      const core::GitStatusFile& f = status_.files[static_cast<size_t>(row.file_idx)];
      const bool staged = row.section == 1;
      const double cbs = 12.0;
      const Rect cb_rc{area_.x + 10.0, y + (rh - cbs) / 2.0, cbs, cbs};
      if (row.section == 0) {
        p.fill_rounded(cb_rc, 3.0, t.syntax_error.with_alpha(0.25));
        p.frame_rounded(cb_rc, 3.0, t.syntax_error, 1.0);
        p.text(cb_rc.x + 3.0, base, "!", t.syntax_error);
      } else if (staged) {
        p.fill_rounded(cb_rc, 3.0, t.accent);
        p.text(cb_rc.x + 2.0, base, "✓", t.window);
      } else {
        p.frame_rounded(cb_rc, 3.0, t.text_tertiary, 1.0);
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

      const size_t slash = f.path.find_last_of('/');
      const std::string fname = slash == std::string::npos ? f.path : f.path.substr(slash + 1);
      const std::string dir = slash == std::string::npos ? std::string() : f.path.substr(0, slash);
      const IconStyle fi = icon_for(fname);
      const double icon_x = area_.x + 28.0;
      p.text(icon_x, base, fi.glyph, Color::hex(fi.color));
      const double icon_w = std::max(14.0, std::ceil(p.icon_width(fi.glyph, asc_)));
      const double name_x = icon_x + icon_w + 5.0;
      const double avail = std::max(20.0, area_.right() - right_pad - name_x);
      const std::string shown_name = ellipsize_right(p, fname, avail);
      p.text(name_x, base, shown_name, t.text_primary.with_alpha(0.92));
      const double nw = p.text_width(shown_name);
      if (!dir.empty() && avail - nw > 20.0) {
        UiCompactScope compact(p);
        const std::string shown_dir = ellipsize_right(p, dir, avail - nw - 6.0);
        p.text(name_x + nw + 6.0, y + (rh - p.compact_line_height()) / 2.0 + p.compact_ascent(),
               shown_dir, t.text_tertiary);
      }
    }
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
