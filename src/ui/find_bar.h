#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/theme.h"

namespace ui {

class Clipboard;

/// 查找/替换浮层：贴在编辑区右上角，只认 Painter 和 KeyEvent。
/// 自己不碰文档——每次状态变化返回一个动作，由 Workspace 去执行。
enum class FindAction {
  Nothing,
  Query,
  Next,
  Prev,
  ReplaceOne,
  ReplaceAll,
  ToggleInSelection,
  Close
};

class FindBar {
 public:
  void open(bool replace, std::string_view seed);
  void close();
  bool active() const { return active_; }
  bool replace_mode() const { return replace_mode_; }
  const std::string& query() const { return query_; }
  const std::string& replacement() const { return replacement_; }
  bool case_sensitive() const { return case_sensitive_; }
  bool whole_word() const { return whole_word_; }
  bool regex() const { return regex_; }
  /// 替换时保留命中文本的大小写形态（全大写/全小写/首字母大写）。
  bool preserve_case() const { return preserve_case_; }
  bool in_selection() const { return in_selection_; }
  void set_in_selection(bool on) { in_selection_ = on; }
  bool has_focus_query() const { return focus_ == 0; }
  void set_clipboard(Clipboard* clipboard) { clipboard_ = clipboard; }

  /// 结果计数显示用；index 从 1 开始，0 表示没有当前项。
  void set_status(int index, int total, bool truncated = false);

  void place(Rect area);  // 贴在 area 的右上角
  void set_metrics(double advance, double advance_wide, double line_height = 20.0,
                   double ascent = 14.0);
  void draw(Painter& p, const Theme& t);
  bool caret_view_rect(double& x, double& y, double& h) const;

  FindAction key(const KeyEvent& ev);
  FindAction text(std::string_view s);
  FindAction mouse_down(double x, double y, bool shift = false);
  void mouse_move(double x, double y);
  void mouse_up();
  bool hit(double x, double y) const;
  bool hit_input(double x, double y) const {
    auto in = [&](const Rect& r) {
      return r.w > 0 && x >= r.x && x <= r.right() && y >= r.y && y <= r.bottom();
    };
    return active_ && (in(field_a_) || (replace_mode_ && in(field_b_)));
  }

  /// 把当前查询压进历史（执行查找时调用），↑/↓ 可翻回来。
  void remember();
  /// 直方输入框内容（Esc 关闭后不清空，方便再按 Ctrl+F 继续找）。
  void set_query(std::string q) {
    query_ = std::move(q);
    cursors_[0] = query_.size();
    anchors_[0] = cursors_[0];
  }

 private:
  std::string& focused() { return focus_ == 0 ? query_ : replacement_; }
  size_t& focused_cursor() { return cursors_[focus_ == 0 ? 0 : 1]; }
  size_t& focused_anchor() { return anchors_[focus_ == 0 ? 0 : 1]; }
  bool editable() const { return focus_ == 0 || replace_mode_; }
  bool has_selection() const;
  void selection_range(size_t& begin, size_t& end) const;
  std::string selected_text() const;
  void replace_selection(std::string_view text);
  void move_cursor(size_t pos, bool selecting);
  double measure(std::string_view text) const;
  size_t offset_at(size_t field, double x) const;
  double row_h() const;
  double bar_w() const;
  void layout();

  bool active_ = false;
  bool dragging_ = false;
  int hot_ = 0;  // 悬停按钮提示：1 上一个 2 下一个 3 大小写 4 全词 5 正则 6 选区内 7 关闭 8 保留大小写 9 替换 10 全部替换 11 展开/收起替换
  bool replace_mode_ = false;
  bool case_sensitive_ = false;
  bool whole_word_ = false;
  bool regex_ = false;
  bool preserve_case_ = false;
  bool in_selection_ = false;
  bool fresh_ = false;  // 刚打开：输入框内容处于「全选」状态，第一次键入整体替换
  int focus_ = 0;
  int index_ = 0;
  int total_ = 0;
  bool truncated_ = false;
  Clipboard* clipboard_ = nullptr;

  std::string query_;
  std::string replacement_;
  size_t cursors_[2] = {0, 0};
  size_t anchors_[2] = {0, 0};
  double input_scroll_[2] = {0, 0};
  double adv_ = 8;
  double adv_wide_ = 16;
  double lh_ = 20;
  double asc_ = 14;
  std::vector<std::string> history_;
  int hist_ = -1;  // -1 表示不在翻历史

  Rect area_;  // place() 记住可用区域：展开/收起替换行后按同一区域重排
  Rect box_;
  Rect field_a_;
  Rect field_b_;
  Rect prev_;
  Rect next_;
  Rect case_;
  Rect word_;
  Rect regex_btn_;
  Rect sel_btn_;
  Rect toggle_;
  Rect preserve_;
  Rect repl_one_;
  Rect repl_all_;
  Rect close_;
};

}  // namespace ui
