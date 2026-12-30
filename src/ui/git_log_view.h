#pragma once

#include <functional>
#include <set>
#include <string>
#include <vector>

#include "core/git_model.h"
#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/retained.h"
#include "ui/scroll_model.h"
#include "ui/theme.h"

namespace ui {

/// 主编辑区 Git 提交图谱与详情标签页（对标 Rebased / JetBrains Git Log）。
class GitLogView {
 public:
  struct Actions {
    std::function<void()> on_refresh;
    std::function<void()> on_fetch;
    std::function<void()> on_pull;
    std::function<void()> on_push;
    std::function<void()> on_branches;
    std::function<void()> on_stashes;
    std::function<void(const std::string& filter_branch)> on_toggle_branch_filter;
    std::function<void(const core::GitCommit& commit)> on_select_commit;
    std::function<void(const core::GitCommit& commit, const core::GitCommitFile& file)>
        on_open_file_diff;
    std::function<void()> on_compare_versions;
    std::function<void(const std::string& base_ref, const std::string& target_ref,
                       const core::GitCommitFile& file)>
        on_open_compare_file;
    std::function<void(const core::GitCommit& commit)> on_compare_commit;
    std::function<void(double x, double y, const core::GitCommit& commit)> on_commit_context;
    std::function<void(const core::GitCommit& commit, int action_id)> on_detail_action;
    std::function<void(const std::string& msg)> on_copy;
  };

  void set_actions(Actions actions) { actions_ = std::move(actions); }
  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void place(Rect area) { area_ = area; }

  void set_commits(std::vector<core::GitCommit> commits, bool all_branches,
                   const std::string& current_branch);
  void set_selected_files(const std::string& hash, std::vector<core::GitCommitFile> files);
  void set_compare(std::string base_ref, std::string base_label, std::string target_ref,
                   std::string target_label, std::vector<core::GitCommitFile> files);
  void clear_compare() {
    if (!compare_mode_) return;
    compare_mode_ = false;
    ++ui_rev_;
  }
  bool compare_mode() const { return compare_mode_; }
  const std::vector<core::GitCommit>& commits() const { return all_commits_; }
  void set_loading(bool loading) {
    if (loading_ == loading) return;
    loading_ = loading;
    ++ui_rev_;
  }
  void select_hash(const std::string& hash);

  const core::GitCommit* selected_commit() const;
  const std::string& filter_query() const { return query_; }
  bool filter_focused() const { return search_focus_; }
  void clear_focus() {
    if (!search_focus_) return;
    search_focus_ = false;
    ++ui_rev_;
  }
  bool caret_view_rect(double& x, double& y, double& h) const;

  void draw(Painter& p, const Theme& t);
  bool key(const KeyEvent& ev);
  bool text(const std::string& utf8);
  bool mouse_down(double x, double y, bool double_click = false);
  bool right_click(double x, double y);
  void mouse_move(double x, double y);
  bool mouse_move_changed(double x, double y);
  void mouse_up();
  void scroll(double rows);
  double scroll_pos() const { return list_scroll_.pos; }
  uint64_t content_revision() const { return ui_rev_; }
  uint64_t scroll_revision() const {
    return rev_mix(rev_mix(list_scroll_.rev, files_scroll_.rev), cmp_scroll_.rev);
  }
  bool animating() const {
    return list_scroll_.animating() || files_scroll_.animating() || cmp_scroll_.animating();
  }
  void set_anim_dt_ms(double dt_ms) {
    list_scroll_.set_dt_ms(dt_ms);
    files_scroll_.set_dt_ms(dt_ms);
    cmp_scroll_.set_dt_ms(dt_ms);
  }
  void set_smooth_scroll(bool on) {
    list_scroll_.smooth_enabled = on;
    files_scroll_.smooth_enabled = on;
    cmp_scroll_.smooth_enabled = on;
    if (!on) {
      list_scroll_.reset(list_scroll_.pos);
      files_scroll_.reset(files_scroll_.pos);
      cmp_scroll_.reset(cmp_scroll_.pos);
    }
  }

 private:
  double toolbar_h() const;
  double row_h() const { return lh_ + 8.0; }
  double detail_row_h() const { return lh_ + 6.0; }
  void rebuild_filter(bool keep_selection);
  void notify_selected();

  Actions actions_;
  std::vector<core::GitCommit> all_commits_;
  std::vector<int> filtered_;  // all_commits_ 索引
  std::string selected_hash_;
  int selected_filtered_ = -1;
  std::string detail_hash_;
  std::vector<core::GitCommitFile> detail_files_;
  struct DetailTreeRow {
    bool is_dir = false;
    bool indented = false;
    std::string label;
    int file_idx = -1;
    std::string dir;
    bool collapsed = false;
  };
  std::vector<DetailTreeRow> detail_tree_;
  std::set<std::string> collapsed_dirs_;
  void rebuild_detail_tree();
  void rebuild_compare_tree();
  bool compare_mode_ = false;
  std::string cmp_base_ref_;
  std::string cmp_base_label_;
  std::string cmp_target_ref_;
  std::string cmp_target_label_;
  std::vector<core::GitCommitFile> cmp_files_;
  std::vector<DetailTreeRow> cmp_tree_;
  std::set<std::string> cmp_collapsed_;
  ScrollModel cmp_scroll_;
  Rect cmp_files_area_;
  Rect cmp_back_btn_;
  int hot_cmp_file_ = -1;
  Rect cmp_fold_all_btn_;
  Rect cmp_expand_all_btn_;
  Rect detail_fold_all_btn_;
  Rect detail_expand_all_btn_;
  bool cmp_scroll_drag_ = false;
  bool detail_scroll_drag_ = false;
  double cmp_scroll_grab_ = 0.0;
  double detail_scroll_grab_ = 0.0;
  void set_compare_all_collapsed(bool collapsed);
  void set_detail_all_collapsed(bool collapsed);
  bool scrollbar_geom(const Rect& area, const ScrollModel& scroll, int total, double row_h,
                      double& tx, double& ty, double& th, double& thumb_h,
                      double& thumb_y) const;
  bool scrollbar_hit(const Rect& area, const ScrollModel& scroll, int total, double row_h,
                     double x, double y) const;
  bool scrollbar_grab_at(const Rect& area, const ScrollModel& scroll, int total, double row_h,
                         double y, double& grab) const;
  void scrollbar_drag_to(const Rect& area, ScrollModel& scroll, int total, double row_h,
                         double y, double grab) const;
  void draw_list_scrollbar(Painter& p, const Theme& t, const Rect& area,
                           const ScrollModel& scroll, int total, double row_h) const;

  bool all_branches_ = true;
  std::string current_branch_;
  bool loading_ = false;
  uint64_t ui_rev_ = 0;

  // 顶部过滤输入与按钮命中框
  std::string query_;
  size_t query_cursor_ = 0;
  bool search_focus_ = false;
  Rect search_box_;
  Rect branch_btn_;
  struct ToolbarBtn {
    Rect box;
    std::string label;
    int id = 0;
  };
  std::vector<ToolbarBtn> toolbar_btns_;
  std::vector<ToolbarBtn> detail_btns_;

  Rect area_;
  Rect list_area_;
  Rect detail_area_;
  Rect files_area_;
  ScrollModel list_scroll_;
  ScrollModel files_scroll_;
  int hot_row_ = -1;
  int hot_file_ = -1;
  int hot_btn_ = -1;
  double last_x_ = -1;
  double last_y_ = -1;

  double adv_ = 8.0;
  double adv_wide_ = 16.0;
  double lh_ = 20.0;
  double asc_ = 15.0;
};

}  // namespace ui
