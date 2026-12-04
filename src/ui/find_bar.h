#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/theme.h"

namespace ui {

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
  bool in_selection() const { return in_selection_; }
  void set_in_selection(bool on) { in_selection_ = on; }
  bool has_focus_query() const { return focus_ == 0; }

  /// 结果计数显示用；index 从 1 开始，0 表示没有当前项。
  void set_status(int index, int total);

  void place(Rect area);  // 贴在 area 的右上角
  void draw(Painter& p, const Theme& t);

  FindAction key(const KeyEvent& ev);
  FindAction text(std::string_view s);
  FindAction mouse_down(double x, double y);
  bool hit(double x, double y) const;

  /// 把当前查询压进历史（执行查找时调用），↑/↓ 可翻回来。
  void remember();
  /// 直方输入框内容（Esc 关闭后不清空，方便再按 Ctrl+F 继续找）。
  void set_query(std::string q) { query_ = std::move(q); }

 private:
  std::string& focused() { return focus_ == 0 ? query_ : replacement_; }
  bool editable() const { return focus_ == 0 || replace_mode_; }
  void layout();

  bool active_ = false;
  bool replace_mode_ = false;
  bool case_sensitive_ = false;
  bool whole_word_ = false;
  bool regex_ = false;
  bool in_selection_ = false;
  bool fresh_ = false;  // 刚打开：输入框内容处于「全选」状态，第一次键入整体替换
  int focus_ = 0;
  int index_ = 0;
  int total_ = 0;

  std::string query_;
  std::string replacement_;
  std::vector<std::string> history_;
  int hist_ = -1;  // -1 表示不在翻历史

  Rect box_;
  Rect field_a_;
  Rect field_b_;
  Rect prev_;
  Rect next_;
  Rect case_;
  Rect word_;
  Rect regex_btn_;
  Rect sel_btn_;
  Rect repl_one_;
  Rect repl_all_;
  Rect close_;
};

}  // namespace ui
