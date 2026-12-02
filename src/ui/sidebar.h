#pragma once

#include <functional>
#include <map>
#include <string>
#include <vector>

#include "core/fs_tree.h"
#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/theme.h"

namespace ui {

/// 左侧资源管理器：目录树 + 滚动。点击文件时把路径交给 Workspace 去开标签。
class Sidebar {
 public:
  void set_root(const std::string& path);
  /// 多根工作区：paths 里每个目录在树上各占一节；只有一项时等同于 set_root。
  void set_roots(const std::vector<std::string>& paths);
  const std::vector<std::string>& roots() const { return roots_; }
  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void resize(Rect area);
  void draw(Painter& p, const Theme& t, const std::string& active_path);
  /// 返回 true 表示事件被侧边栏吃掉；点到文件时把路径写进 out。
  /// ctrl/shift 是有修饰键的点击：只改多选，不展开目录、不打开文件。
  bool mouse_down(double x, double y, std::string& out, bool ctrl = false, bool shift = false);
  void mouse_move(double x, double y);
  void scroll(double rows);
  /// 键盘导航（焦点在侧边栏时）：↑↓ 换行、←→ 折叠/展开、Enter 打开。
  /// 打开文件时把路径写进 out 并返回 true；返回 false 表示这个键侧边栏不认。
  bool key(const KeyEvent& ev, std::string& out);
  /// 键盘输入字母时跳到下一个以该字母开头的条目。
  void jump_to_letter(std::string_view s);
  void set_focused(bool f) { focused_ = f; }
  /// 资源管理器顶部的“打开的编辑器”列表（文件路径）。空表示不显示这一块。
  void set_open_editors(std::vector<std::string> paths);
  /// 点“打开的编辑器”里的第 i 项时回调，由 Workspace 切到对应标签。
  void set_open_handler(std::function<void(int)> h) { open_handler_ = std::move(h); }
  /// 头部右侧的四个小按钮：新建文件 / 新建文件夹 / 刷新 / 全部折叠。
  void set_actions(std::function<void()> new_file, std::function<void()> new_folder,
                   std::function<void()> refresh, std::function<void()> collapse_all);
  /// 收起所有展开的目录。
  void collapse_all();
  bool focused() const { return focused_; }
  /// 从编辑器切到侧边栏时调用：确保有一行被选中。
  void focus_row();
  /// 展开各级父目录并选中该路径（“在文件树中定位”）；路径不在树里返回 false。
  bool reveal(const std::string& path);
  /// 焦点行的路径与是否目录；没有焦点行返回 false。
  bool focused_target(std::string& out, bool& is_dir) const;
  /// 右键命中：给出路径与是否目录；点空白处返回 false。
  bool hit(double x, double y, std::string& out, bool& is_dir);
  /// 新建/删除/重命名后重读目录，保留已展开状态。
  void reload();
  /// 展开状态：导出当前所有展开的目录，或按路径列表恢复。
  std::vector<std::string> expanded_paths() const;
  void set_expanded(const std::vector<std::string>& paths);
  /// 取走一次“展开状态变了”的标记（用于持久化）。
  bool take_expanded_changed() {
    const bool was = expanded_changed_;
    expanded_changed_ = false;
    return was;
  }
  /// 底部“时间线”区块：当前文件的快照与提交记录。
  struct TimelineItem {
    std::string label;   // 行里显示的标题
    std::string detail;  // 次要信息（悬停不外显，保留给后续用）
    std::string key;     // 点击时回传给回调
  };
  void set_timeline(std::vector<TimelineItem> items);
  void set_timeline_handler(std::function<void(const std::string&)> h) { on_timeline_ = std::move(h); }
  /// 每个文件的 git 状态：'M' 改 / 'A' 增 / 'D' 删 / 'U' 未跟踪。
  void set_marks(std::map<std::string, char> marks) { marks_ = std::move(marks); }
  /// 按名字过滤（空串清除）：只显示命中的文件及其祖先目录。
  void set_filter(std::string f);
  const std::string& filter() const { return filter_; }
  /// 多选：所有被选中的路径（含目录），至少有一个元素时表示有选区。
  const std::vector<std::string>& selection() const { return selected_; }
  bool is_selected(const std::string& path) const;
  void clear_selection();
  bool visible() const { return visible_; }
  void set_visible(bool v) { visible_ = v; }
  double width() const { return visible_ ? width_ : 0; }
  /// 拖拽左边界可改宽度，这里存当前值。
  void set_width(double w) { width_ = w < kMinWidth ? kMinWidth : (w > kMaxWidth ? kMaxWidth : w); }

  static constexpr double kWidth = 240;
  static constexpr double kMinWidth = 160;
  static constexpr double kMaxWidth = 480;
  static constexpr double kHeaderH = 34;
  static constexpr double kTimelineHeaderH = 22;
  static constexpr int kTimelineRows = 4;

 private:
  std::map<std::string, char> marks_;
  std::function<void()> act_new_file_, act_new_folder_, act_refresh_, act_collapse_;
  Rect action_boxes_[4];
  int hot_action_ = -1;
  std::vector<std::string> want_expanded_;
  bool expanded_changed_ = false;
  struct Row {
    core::FsNode* node = nullptr;
    int depth = 0;
  };

  void rebuild();
  int row_at(double y) const;
  /// 时间线区块占的高度；没条目时为 0（不占地方）。
  double timeline_h() const;
  /// 文件树可用的底边（时间线从这往下画）。
  double list_bottom() const { return area_.y + area_.h - timeline_h(); }
  int timeline_row_at(double y) const;
  void clamp_timeline();
  double row_h() const { return lh_ + 7; }
  double open_block_h() const;   // 顶部“打开的编辑器”占的高度
  double tree_top() const;       // 文件树第一行的 y
  int open_row_at(double y) const;
  void clamp_scroll();
  void select_only(int row);
  void toggle_row(int row);
  void select_range(int row);

  core::FsNode root_;
  std::vector<std::string> roots_;
  std::vector<Row> rows_;
  bool dirty_ = true;
  std::string filter_;

  Rect area_;
  double width_ = kWidth;
  bool visible_ = true;
  int scroll_ = 0;
  int hot_row_ = -1;
  std::vector<std::string> open_editors_;
  std::function<void(int)> open_handler_;
  bool open_collapsed_ = false;
  int hot_open_ = -1;
  static constexpr double kOpenHeaderH = 22;
  bool focused_ = false;     // 键盘焦点是不是在文件树上
  int focused_row_ = -1;     // 焦点行
  std::vector<std::string> selected_;  // 多选（Ctrl/Shift 点出来的）
  int anchor_row_ = -1;                // Shift 连选的一端

  std::vector<TimelineItem> timeline_;
  std::function<void(const std::string&)> on_timeline_;
  bool timeline_open_ = true;
  int timeline_scroll_ = 0;
  int hot_timeline_ = -1;

  double adv_ = 8;
  double adv_wide_ = 16;
  double lh_ = 20;
  double asc_ = 14;
};

}  // namespace ui
