#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "core/search.h"
#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/retained.h"
#include "ui/scroll_model.h"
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
    if (visible_ != v) ++ui_rev_;
    visible_ = v;
    if (!v) set_focus(false);
  }
  bool focus() const { return focus_; }
  void set_focus(bool v) {
    if (focus_ != v) ++ui_rev_;
    focus_ = v;
    if (!v) dragging_ = false;
  }
  uint64_t revision() const { return rev_mix(ui_rev_, scroll_.rev); }
  bool animating() const { return scroll_.animating(); }
  void set_anim_dt_ms(double dt_ms) { scroll_.set_dt_ms(dt_ms); }
  void set_smooth_scroll(bool on) {
    scroll_.smooth_enabled = on;
    if (!on) scroll_.reset(scroll_.pos);
  }
  void set_clipboard(Clipboard* clipboard) { clipboard_ = clipboard; }

  void text(std::string_view s);
  bool key(const KeyEvent& ev);
  void backspace();
  const std::string& query() const { return query_.text; }
  /// 「包含的文件 / 排除的文件」过滤框：逗号或空格分隔的 VS Code 风格 glob。
  std::vector<std::string> include_globs() const;
  std::vector<std::string> exclude_globs() const;
  const std::string& include_text() const { return files_in_.text; }
  const std::string& exclude_text() const { return files_out_.text; }
  bool caret_view_rect(double& x, double& y, double& h) const;

  void set_results(std::vector<Hit> hits, std::string note, bool truncated = false,
                   std::string error = {});
  void set_searching(std::string note);
  void clear_results();
  const std::string& replacement() const { return replace_.text; }
  bool replace_field_focused() const { return focus_ && field_ == Field::Replace; }
  Rect replace_one_button_rect() const;
  Rect replace_all_button_rect() const;
  /// 选中第 index 条结果（越界时夹到首尾，空列表清空选中）并滚到可见位置。
  void select_hit(int index);

  size_t hit_count() const { return hits_.size(); }
  const Hit& hit(size_t i) const { return hits_[i]; }
  const std::vector<Hit>& hits() const { return hits_; }
  int selected_hit() const { return selected_; }
  bool truncated() const { return truncated_; }
  bool searching() const { return searching_; }
  const std::string& error() const { return error_; }
  /// 当前结果对应的查询串（set_searching/clear_results 后为空）。
  const std::string& result_query() const { return result_query_; }
  const core::SearchOptions& options() const { return options_; }
  /// 侧栏搜索与「在文件中替换」共用同一份替换选项；菜单命令直接切这个开关。
  void toggle_preserve_case();
  bool take_options_changed() {
    const bool changed = options_changed_;
    options_changed_ = false;
    return changed;
  }

  void draw(Painter& p, const Theme& t);
  bool hit_input(double x, double y) const {
    Field f{};
    return visible_ && field_at(x, y, f);
  }
  /// 结果下标；输入框 -2；选项变化 -3；没命中 -1。
  int mouse_down(double x, double y, bool shift = false);
  void mouse_move(double x, double y);
  void mouse_up();
  void scroll(double rows);

  static constexpr double kWidth = 240;
  static constexpr double kHeaderH = 34;
  static constexpr double kInputH = 28;

 private:
  /// 一个可编辑的单行输入框：搜索关键字、包含、排除各一份，编辑逻辑共用。
  struct TextEdit {
    std::string text;
    size_t cursor = 0;
    size_t anchor = 0;
    double scroll = 0;
  };
  /// 焦点在哪个输入框上；键盘、IME 光标定位、点击都按它分发。
  enum class Field { Query, Replace, Include, Exclude };

  double header_h() const { return lh_ <= 21 ? kHeaderH : std::round(lh_ + 16.0); }
  double input_h() const { return lh_ <= 21 ? kInputH : std::round(lh_ + 10.0); }
  double filter_h() const { return lh_ <= 21 ? 24.0 : std::round(lh_ + 8.0); }
  Rect input_rect() const;
  Rect field_rect(Field field) const;
  TextEdit& edit(Field field);
  const TextEdit& edit(Field field) const;
  bool field_at(double x, double y, Field& out) const;
  Rect option_rect(int index) const;
  double row_h() const { return lh_ * 2 + 2; }
  int visible_results() const;
  void ensure_selected_visible();
  double measure(std::string_view text) const;
  size_t offset_at(Field field, double x) const;
  static bool has_selection(const TextEdit& e) { return e.cursor != e.anchor; }
  static void selection_range(const TextEdit& e, size_t& begin, size_t& end);
  void replace_selection(TextEdit& e, std::string_view text);
  static void move_cursor(TextEdit& e, size_t pos, bool selecting);
  bool edit_key(TextEdit& e, const KeyEvent& ev);
  void draw_field(Painter& p, const Theme& t, Field field, const char* placeholder, bool mono);

  std::vector<Hit> hits_;
  std::string note_;
  std::string result_query_;
  std::string error_;
  Rect area_;
  TextEdit query_;
  TextEdit replace_;
  TextEdit files_in_;
  TextEdit files_out_;
  Field field_ = Field::Query;
  bool dragging_ = false;
  Clipboard* clipboard_ = nullptr;
  bool visible_ = false;
  bool focus_ = false;
  bool searching_ = false;
  bool truncated_ = false;
  core::SearchOptions options_;
  bool options_changed_ = false;
  ScrollModel scroll_;
  int selected_ = -1;
  int hot_ = -1;
  int hot_option_ = -1;
  bool hot_replace_one_ = false;
  bool hot_replace_all_ = false;
  uint64_t ui_rev_ = 0;
  double adv_ = 9;
  double adv_wide_ = 18;
  double lh_ = 20;
  double asc_ = 15;
};

}  // namespace ui
