#pragma once

#include <cmath>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "core/search.h"
#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/theme.h"

namespace ui {

class Clipboard;

/// 侧栏内嵌的项目搜索视图：输入框 + 结果列表，点结果直接跳转。
class SearchView {
 public:
  using Hit = core::SearchHit;

  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void resize(Rect area) { area_ = area; }
  bool visible() const { return visible_; }
  void set_visible(bool v) {
    visible_ = v;
    if (!v) set_focus(false);
  }
  bool focus() const { return focus_; }
  void set_focus(bool v) {
    focus_ = v;
    if (!v) dragging_ = false;
  }
  void set_clipboard(Clipboard* clipboard) { clipboard_ = clipboard; }

  void text(std::string_view s);
  bool key(const KeyEvent& ev);
  void backspace();
  const std::string& query() const { return query_; }
  bool caret_view_rect(double& x, double& y, double& h) const;

  void set_results(std::vector<Hit> hits, std::string note, bool truncated = false,
                   std::string error = {});
  void set_searching(std::string note);
  void clear_results();

  size_t hit_count() const { return hits_.size(); }
  const Hit& hit(size_t i) const { return hits_[i]; }
  int selected_hit() const { return selected_; }
  bool truncated() const { return truncated_; }
  const core::SearchOptions& options() const { return options_; }
  /// 侧栏搜索与「在文件中替换」共用同一份替换选项；菜单命令直接切这个开关。
  void toggle_preserve_case();
  bool take_options_changed() {
    const bool changed = options_changed_;
    options_changed_ = false;
    return changed;
  }

  void draw(Painter& p, const Theme& t);
  /// 结果下标；输入框 -2；选项变化 -3；没命中 -1。
  int mouse_down(double x, double y, bool shift = false);
  void mouse_move(double x, double y);
  void mouse_up();
  void scroll(double rows);

  static constexpr double kWidth = 240;
  static constexpr double kHeaderH = 34;
  static constexpr double kInputH = 28;

 private:
  double header_h() const { return lh_ <= 21 ? kHeaderH : std::round(lh_ + 16.0); }
  double input_h() const { return lh_ <= 21 ? kInputH : std::round(lh_ + 10.0); }
  Rect input_rect() const;
  Rect option_rect(int index) const;
  double row_h() const { return lh_ * 2 + 2; }
  int visible_results() const;
  void ensure_selected_visible();
  double measure(std::string_view text) const;
  size_t offset_at(double x) const;
  bool has_selection() const { return cursor_ != anchor_; }
  void selection_range(size_t& begin, size_t& end) const;
  void replace_selection(std::string_view text);
  void move_cursor(size_t pos, bool selecting);

  std::vector<Hit> hits_;
  std::string query_;
  std::string note_;
  std::string error_;
  Rect area_;
  size_t cursor_ = 0;
  size_t anchor_ = 0;
  double input_scroll_ = 0;
  bool dragging_ = false;
  Clipboard* clipboard_ = nullptr;
  bool visible_ = false;
  bool focus_ = false;
  bool searching_ = false;
  bool truncated_ = false;
  core::SearchOptions options_;
  bool options_changed_ = false;
  int scroll_ = 0;
  int selected_ = -1;
  int hot_ = -1;
  int hot_option_ = -1;
  double adv_ = 9;
  double adv_wide_ = 18;
  double lh_ = 20;
  double asc_ = 15;
};

}  // namespace ui
