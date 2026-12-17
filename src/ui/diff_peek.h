#pragma once

#include <functional>
#include <string>
#include <vector>

#include "core/git_model.h"
#include "core/highlight.h"
#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/scroll_model.h"
#include "ui/theme.h"

namespace ui {

/// 行号槽 Git diff 标记点击后弹出的内联 Hunk Diff 预览卡片：
/// 展示当前修改块的增删上下文（真语法高亮），支持上下块切换、一键还原当前块（可撤销）或打开完整对比。
class DiffPeek {
 public:
  struct Actions {
    std::function<void(const core::GitDiffHunk&)> on_revert_hunk;
    std::function<void()> on_open_full_diff;
  };

  void open(std::string title, core::Lang lang, std::vector<core::GitDiffHunk> hunks,
            int hunk_index, double anchor_y, Actions actions);
  void close();
  bool active() const { return active_; }
  bool hit(double x, double y) const;

  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void place(const Rect& editor_area) { area_ = editor_area; }

  void draw(Painter& p, const Theme& t);
  bool key(const KeyEvent& ev);
  bool scroll(double rows);
  bool mouse_down(double x, double y);
  bool mouse_move(double x, double y);

 private:
  struct DiffLine {
    char kind = ' ';  // '+', '-', ' '
    int old_line = 0;
    int new_line = 0;
    std::string text;
  };

  void rebuild_lines();
  Rect box() const;

  bool active_ = false;
  std::string title_;
  core::Lang lang_ = core::Lang::Plain;
  std::vector<core::GitDiffHunk> hunks_;
  int hunk_index_ = 0;
  double anchor_y_ = 0.0;
  Actions actions_;

  std::vector<DiffLine> lines_;
  ScrollModel scroll_;
  Rect area_;

  Rect prev_box_;
  Rect next_box_;
  Rect revert_box_;
  Rect full_box_;
  Rect close_box_;
  int hot_btn_ = -1;  // 0 prev, 1 next, 2 revert, 3 full, 4 close

  double adv_ = 8.0;
  double adv_wide_ = 15.0;
  double lh_ = 20.0;
  double asc_ = 15.0;
};

}  // namespace ui
