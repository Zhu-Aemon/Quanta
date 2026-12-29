#pragma once

#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "core/git_model.h"
#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/retained.h"
#include "ui/scroll_model.h"
#include "ui/theme.h"

namespace ui {

struct ScmEntry {
  std::string path;  // 相对仓库根
  std::string old_path;
  char x = ' ';      // 暂存区状态
  char y = ' ';      // 工作区状态
  bool staged() const { return !conflicted() && x != ' ' && x != '?'; }
  bool unstaged() const { return !conflicted() && !untracked() && y != ' '; }
  bool untracked() const { return x == '?' && y == '?'; }
  bool conflicted() const {
    return x == 'U' || y == 'U' || (x == 'A' && y == 'A') || (x == 'D' && y == 'D');
  }
};

/// 仓库里正在进行的 git 操作：决定 SCM 顶部操作条的标题，以及「继续/中止」跑哪条命令。
enum class ScmOp { Idle, Merge, Rebase, Am, CherryPick, Revert };

/// 源代码管理视图：对标 Rebased / JetBrains Commit 工具窗（内联提交框 + 冲突/暂存/更改分组 + Diff/回滚）。
class Scm {
 public:
  struct Actions {
    std::function<void()> on_open_log;
    std::function<void()> on_pull;
    std::function<void()> on_push;
    std::function<void()> on_fetch;
    std::function<void()> on_stash;
    std::function<void()> on_refresh;
    std::function<void()> on_branches;
    std::function<void(const std::string& msg, bool amend, bool push)> on_commit;
    std::function<void(const std::string& path, bool staged, bool untracked, bool conflicted)>
        on_open_diff;
    std::function<void(const std::string& path)> on_open_file;
    std::function<void(const std::string& path, bool unstage)> on_toggle_stage;
    std::function<void(bool stage_all)> on_stage_all;
    std::function<void(const std::string& path, bool untracked)> on_discard;
    std::function<void()> on_discard_all;
    std::function<void(bool continue_op)> on_conflict_op;  // true=continue, false=abort
    std::function<void(double x, double y, const ScmEntry& entry, bool in_staged_section)>
        on_context_menu;
  };

  void set_actions(Actions actions) { actions_ = std::move(actions); }
  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void resize(Rect area) { area_ = area; }
  bool visible() const { return visible_; }
  void set_visible(bool v);
  uint64_t revision() const { return rev_mix(ui_rev_, scroll_.rev); }

  /// 解析 `git status --porcelain=v1 -b` 输出，并传入当前进行到哪一步操作（merge/rebase/cherry-pick/revert）。
  void set_status(std::string_view raw, ScmOp op = ScmOp::Idle);
  /// 乐观更新单文件或全部文件的暂存状态，让复选框点击在同一帧内生效，随后由后台 git status 对账。
  bool optimistic_toggle_stage(const std::string& path, bool unstage);
  bool optimistic_stage_all(bool stage_all);
  void set_message(std::string msg) {
    if (message_ == msg) return;
    message_ = std::move(msg);
    ++ui_rev_;
  }
  void clear_commit_input() {
    if (commit_msg_.empty() && commit_cursor_ == 0 && !select_all_ && !amend_) return;
    commit_msg_.clear();
    commit_cursor_ = 0;
    select_all_ = false;
    amend_ = false;
    ++ui_rev_;
  }
  void set_log_active(bool on) {
    if (log_active_ == on) return;
    log_active_ = on;
    ++ui_rev_;
  }
  void set_git_busy(int id) {
    if (git_busy_id_ == id) return;
    git_busy_id_ = id;
    ++ui_rev_;
  }

  size_t change_count() const { return status_.files.size(); }
  const core::GitStatus& status() const { return status_; }
  const std::string& branch() const { return status_.branch; }
  bool commit_focused() const { return commit_focus_; }
  void clear_focus() {
    if (!commit_focus_ && !select_all_) return;
    commit_focus_ = false;
    select_all_ = false;
    ++ui_rev_;
  }
  std::string hover_tip(Rect& anchor_out) const;
  bool caret_view_rect(double& x, double& y, double& h) const;
  bool copy_commit_text(std::string& out) const;
  bool cut_commit_text(std::string& out);
  void select_all_commit() {
    if (!commit_msg_.empty()) select_all_ = true;
  }

  void draw(Painter& p, const Theme& t);
  void mouse_move(double x, double y);
  void scroll(double rows);
  bool animating() const { return scroll_.animating(); }
  void set_anim_dt_ms(double dt_ms) { scroll_.set_dt_ms(dt_ms); }
  void set_smooth_scroll(bool on) {
    scroll_.smooth_enabled = on;
    if (!on) scroll_.reset(scroll_.pos);
  }
  bool key(const KeyEvent& ev);
  bool text(const std::string& utf8);
  bool mouse_down(double x, double y);
  bool right_click(double x, double y);

  bool hit_input(double x, double y) const {
    return commit_input_rc_.w > 0 && x >= commit_input_rc_.x && x <= commit_input_rc_.right() &&
           y >= commit_input_rc_.y && y <= commit_input_rc_.bottom();
  }
  /// 兼容旧测试与调用点的辅助判定。
  bool branch_hit(double x, double y) const {
    return !status_.branch.empty() && x >= branch_rect_.x && x < branch_rect_.right() &&
           y >= branch_rect_.y && y < branch_rect_.bottom();
  }
  int header_hit(double x, double y) const;
  int mouse_down(double x, double y, std::string& path, bool& unstage);

  static constexpr double kWidth = 240;
  static constexpr double kHeaderH = 34;
  static constexpr double kFooterH = 22;

 private:
  enum class RowKind { SectionHeader, FileItem };
  struct DisplayRow {
    RowKind kind = RowKind::FileItem;
    int section = 0;  // 0=conflict, 1=staged, 2=changes
    int file_idx = -1;
    std::string title;
    int count = 0;
  };
  struct HeaderBtn {
    Rect box;
    int id = 0;
    const char* glyph = "";
  };

  void rebuild_rows();
  bool op_active() const { return op_ != ScmOp::Idle; }
  const char* op_title() const;
  double header_h() const { return lh_ <= 21 ? kHeaderH : std::round(lh_ + 16.0); }
  double row_h() const { return lh_ + 8.0; }
  double branch_bar_h() const { return status_.branch.empty() ? 0.0 : std::max(24.0, lh_ + 4.0); }
  double commit_area_h() const {
    const double box_h = std::max(lh_ * 2.0 + 12.0, 52.0);
    const double meta_h = std::max(20.0, lh_);
    const double act_h = std::max(26.0, lh_ + 6.0);
    const double br_h = branch_bar_h() > 0.0 ? branch_bar_h() + 6.0 : 0.0;
    return 8.0 + box_h + 6.0 + meta_h + 6.0 + act_h + 8.0 + br_h;
  }
  Rect list_rect() const;

  Actions actions_;
  core::GitStatus status_;
  ScmOp op_ = ScmOp::Idle;
  bool log_active_ = false;
  std::string message_;
  Rect area_;
  Rect branch_rect_{0, 0, 0, 0};
  std::vector<HeaderBtn> header_btns_;

  // 内联提交面板
  std::string commit_msg_;
  size_t commit_cursor_ = 0;
  bool commit_focus_ = false;
  bool select_all_ = false;
  bool amend_ = false;
  Rect commit_input_rc_;
  Rect commit_btn_rc_;
  Rect commit_push_rc_;
  Rect amend_rc_;
  Rect empty_log_rc_;
  Rect op_continue_rc_;
  Rect op_abort_rc_;

  // 分组折叠与列表
  bool fold_conflict_ = false;
  bool fold_staged_ = false;
  bool fold_changes_ = false;
  std::vector<DisplayRow> rows_;
  ScrollModel scroll_;
  int hot_row_ = -1;
  int hot_row_btn_ = 0;  // 1=stage/unstage, 2=discard, 3=open_file
  int hot_header_btn_ = 0;
  int git_busy_id_ = 0;
  bool hot_branch_ = false;
  bool hot_commit_box_ = false;
  bool hot_empty_log_ = false;
  int hot_commit_act_ = 0;  // 1=commit, 2=commit+push, 3=amend, 4=continue, 5=abort
  bool visible_ = false;
  uint64_t ui_rev_ = 0;

  double adv_ = 9;
  double adv_wide_ = 18;
  double lh_ = 20;
  double asc_ = 15;
};

}  // namespace ui
