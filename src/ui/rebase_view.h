#pragma once

#include <functional>
#include <string>
#include <vector>

#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/scroll_model.h"
#include "ui/theme.h"

namespace ui {

/// 交互式变基（git rebase -i）编辑器标签页：对标 Rebased 的可视化 pick/reword/squash/fixup/drop 与排序。
class RebaseView {
 public:
  enum class Action { Pick, Reword, Edit, Squash, Fixup, Drop };

  struct Entry {
    std::string hash;
    std::string short_hash;
    std::string author;
    std::string subject;
    Action action = Action::Pick;
  };

  struct Callbacks {
    std::function<void(const std::string& onto_ref, const std::vector<Entry>& entries,
                       bool auto_stash)>
        on_start;
    std::function<void()> on_cancel;
  };

  void set_callbacks(Callbacks cb) { cb_ = std::move(cb); }
  void open(std::string onto_ref, std::string branch, std::vector<Entry> entries);
  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void place(Rect area) { area_ = area; }

  const std::string& title() const { return title_; }
  void draw(Painter& p, const Theme& t);
  bool key(const KeyEvent& ev);
  bool mouse_down(double x, double y);
  void mouse_move(double x, double y);
  bool mouse_move_changed(double x, double y);
  void scroll(double rows);
  double scroll_pos() const { return scroll_.pos; }
  uint64_t content_revision() const { return ui_rev_; }
  uint64_t scroll_revision() const { return scroll_.rev; }
  bool animating() const { return scroll_.animating(); }
  void set_anim_dt_ms(double dt_ms) { scroll_.set_dt_ms(dt_ms); }
  void set_smooth_scroll(bool on) {
    scroll_.smooth_enabled = on;
    if (!on) scroll_.reset(scroll_.pos);
  }

  static const char* action_name(Action a);

 private:
  double header_h() const { return lh_ <= 21.0 ? 44.0 : std::round(lh_ + 24.0); }
  double row_h() const { return lh_ + 10.0; }
  void cycle_action(int idx);
  void move_row(int idx, int delta);

  Callbacks cb_;
  std::string onto_ref_;
  std::string branch_;
  std::string title_ = "交互式变基";
  std::vector<Entry> entries_;
  bool auto_stash_ = true;
  uint64_t ui_rev_ = 0;
  int selected_ = 0;
  int hot_row_ = -1;
  int hot_btn_ = 0;  // 1=start, 2=cancel, 3=autostash
  int hot_row_btn_ = 0;  // 1=action, 2=up, 3=down

  Rect area_;
  Rect list_area_;
  Rect start_btn_;
  Rect cancel_btn_;
  Rect stash_btn_;
  ScrollModel scroll_;

  double adv_ = 8.0;
  double adv_wide_ = 16.0;
  double lh_ = 20.0;
  double asc_ = 15.0;
};

}  // namespace ui
