#pragma once

#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "core/fs_tree.h"
#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/retained.h"
#include "ui/scroll_model.h"
#include "ui/theme.h"

namespace core {
struct DirEntry;
struct FileStat;
class Vfs;
}

namespace ui {

/// 左侧资源管理器：目录树 + 滚动。点击文件时把路径交给 Workspace 去开标签。
class Sidebar {
 public:
  void set_vfs(core::Vfs* vfs) { vfs_ = vfs; }
  /// 开启后在远端 VFS 下展开未加载目录改为入队，交由工作区后台线程拉取，零主线程阻塞。
  void set_async_remote(bool on) { async_remote_ = on; }
  void set_root(const std::string& path);
  /// 多根工作区：paths 里每个目录在树上各占一节；只有一项时等同于 set_root。
  void set_roots(const std::vector<std::string>& paths);
  const std::vector<std::string>& roots() const { return roots_; }
  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void resize(Rect area);
  /// emphasized_path：当前构建工程的 CMakeLists.txt 等，在文件树里用加粗主色显示。
  void draw(Painter& p, const Theme& t, const std::string& active_path,
            const std::string& emphasized_path = {});
  /// 返回 true 表示事件被侧边栏吃掉；双击文件时把路径写进 out。
  /// ctrl/shift 是有修饰键的点击：只改多选，不展开目录、不打开文件。
  /// dbl 为真才算打开——单击只选中，和 VS Code 一致。
  bool mouse_down(double x, double y, std::string& out, bool ctrl = false, bool shift = false,
                  bool dbl = false);
  void mouse_move(double x, double y);
  /// 拖动右侧滚动条时松手用。
  void mouse_up() { scroll_drag_ = false; }
  void scroll(double rows);
  bool animating() const { return scroll_.animating() || timeline_scroll_.animating(); }
  void set_anim_dt_ms(double dt_ms) {
    scroll_.set_dt_ms(dt_ms);
    timeline_scroll_.set_dt_ms(dt_ms);
  }
  void set_smooth_scroll(bool on) {
    scroll_.smooth_enabled = on;
    timeline_scroll_.smooth_enabled = on;
    if (!on) {
      scroll_.reset(scroll_.pos);
      timeline_scroll_.reset(timeline_scroll_.pos);
    }
  }
  /// 键盘导航（焦点在侧边栏时）：↑↓ 换行、←→ 折叠/展开、Enter 打开。
  /// 打开文件时把路径写进 out 并返回 true；返回 false 表示这个键侧边栏不认。
  bool key(const KeyEvent& ev, std::string& out);
  /// 键盘输入时跳到下一个匹配前缀的条目；ASCII 忽略大小写，UTF-8 完整比较。
  void jump_to_letter(std::string_view s);
  void set_focused(bool f) {
    if (focused_ == f) return;
    focused_ = f;
    ++ui_rev_;
  }
  /// 头部右侧的四个小按钮：新建文件 / 新建文件夹 / 刷新 / 全部折叠。
  void set_actions(std::function<void()> new_file, std::function<void()> new_folder,
                   std::function<void()> refresh, std::function<void()> collapse_all);
  void set_empty_actions(std::function<void()> open_folder, std::function<void()> open_remote);
  /// 收起所有展开的目录。
  void collapse_all();
  bool focused() const { return focused_; }
  /// 从编辑器切到侧边栏时调用：确保有一行被选中。
  void focus_row();
  /// 展开各级父目录并选中该路径（“在文件树中定位”）；路径不在树里返回 false。
  bool reveal(const std::string& path);
  /// 焦点行的路径与是否目录；没有焦点行返回 false。
  bool focused_target(std::string& out, bool& is_dir);
  /// 右键命中：给出路径与是否目录；点空白处返回 false。
  bool hit(double x, double y, std::string& out, bool& is_dir);
  /// 新建/删除/重命名后重读目录，保留已展开状态。
  void reload();
  /// 低频检查已加载目录；磁盘内容变化时刷新并返回 true。
  bool sync_disk();
  /// 收集当前已加载的所有目录路径，供后台远端探测线程一次性批量抓取。
  std::vector<std::string> loaded_dir_paths() const;
  /// 用后台批量探测得到的目录内容直接更新文件树（零主线程 RPC）。
  bool apply_remote_dirs(const std::map<std::string, std::vector<core::DirEntry>>& dirs,
                         const std::map<std::string, core::FileStat>& stats);
  /// 用后台预取得到的根目录与展开目录快照初始化文件树（连接 SSH 直开项目零主线程 RPC）。
  void apply_preloaded_tree(const std::string& root_path,
                            const std::map<std::string, std::vector<core::DirEntry>>& dirs,
                            const std::vector<std::string>& expanded);
  /// 取走待异步加载的子目录队列（展开时未加载的远端目录）。
  std::vector<std::string> take_pending_dir_loads();
  /// 将后台拉回的单目录内容填入节点并结束加载态。
  bool apply_remote_dir(const std::string& dir_path, const std::vector<core::DirEntry>& entries);
  void clear_loading_dirs();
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
  /// 每个文件的 git 状态：'M' 改 / 'A' 增 / 'D' 删 / 'U' 未跟踪（同步聚合到祖先目录）。
  void set_marks(std::map<std::string, char> marks);
  /// 按名字过滤（空串清除）：只显示命中的文件及其祖先目录。
  void set_filter(std::string f);
  const std::string& filter() const { return filter_; }
  /// 多选：所有被选中的路径（含目录），至少有一个元素时表示有选区。
  const std::vector<std::string>& selection() const { return selected_; }
  bool is_selected(const std::string& path) const;
  void clear_selection();
  bool visible() const { return visible_; }
  void set_visible(bool v) {
    if (visible_ == v) return;
    visible_ = v;
    ++ui_rev_;
  }
  uint64_t revision() const {
    return rev_mix(rev_mix(ui_rev_, scroll_.rev), timeline_scroll_.rev);
  }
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
  std::map<std::string, char> file_marks_;
  std::map<std::string, char> dir_marks_;
  std::function<void()> act_new_file_, act_new_folder_, act_refresh_, act_collapse_;
  std::function<void()> act_open_folder_, act_open_remote_;
  Rect action_boxes_[4];
  Rect empty_open_box_, empty_remote_box_;
  int hot_action_ = -1;
  int hot_empty_ = -1;
  std::vector<std::string> want_expanded_;
  bool expanded_changed_ = false;
  struct Row {
    core::FsNode* node = nullptr;
    int depth = 0;
  };

  void rebuild();
  std::map<std::string, std::string> directory_snapshot() const;
  core::Vfs& vfs_ref() const;
  int row_at(double y) const;
  /// 时间线区块占的高度；没条目时为 0（不占地方）。
  double timeline_h() const;
  /// 文件树可用的底边（时间线从这往下画）。
  double list_bottom() const { return area_.y + area_.h - timeline_h(); }
  /// 文件树第一行的 y：标题栏下沿。
  double header_h() const { return lh_ <= 21 ? kHeaderH : std::round(lh_ + 16.0); }
  double tree_top() const { return area_.y + header_h(); }
  int timeline_row_at(double y) const;
  void clamp_timeline();
  double row_h() const { return lh_ <= 21 ? lh_ + 7 : lh_ + 10; }
  void clamp_scroll();
  /// 拖动滚动条时把 y 换算成首个可见行。
  void scroll_to_y(double y);
  void select_only(int row);
  void toggle_row(int row);
  void select_range(int row);

  core::Vfs* vfs_ = nullptr;
  core::FsNode root_;
  std::vector<std::string> roots_;
  std::map<std::string, std::string> disk_dirs_;
  std::vector<Row> rows_;
  bool dirty_ = true;
  bool async_remote_ = false;
  std::string filter_;
  std::vector<std::string> pending_dir_loads_;
  std::set<std::string> loading_dirs_;

  Rect area_;
  double width_ = kWidth;
  bool visible_ = true;
  ScrollModel scroll_;
  bool scroll_drag_ = false;  // 正在拖右侧滚动条
  int hot_row_ = -1;
  bool focused_ = false;     // 键盘焦点是不是在文件树上
  int focused_row_ = -1;     // 焦点行
  std::vector<std::string> selected_;  // 多选（Ctrl/Shift 点出来的）
  int anchor_row_ = -1;                // Shift 连选的一端

  std::vector<TimelineItem> timeline_;
  std::function<void(const std::string&)> on_timeline_;
  bool timeline_open_ = true;
  ScrollModel timeline_scroll_;
  int hot_timeline_ = -1;
  uint64_t ui_rev_ = 0;

  double adv_ = 8;
  double adv_wide_ = 16;
  double lh_ = 20;
  double asc_ = 14;
};

}  // namespace ui
