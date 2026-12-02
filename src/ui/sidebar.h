#pragma once

#include <string>
#include <vector>

#include "core/fs_tree.h"
#include "ui/painter.h"
#include "ui/theme.h"

namespace ui {

/// 左侧资源管理器：目录树 + 滚动。点击文件时把路径交给 Workspace 去开标签。
class Sidebar {
 public:
  void set_root(const std::string& path);
  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void resize(Rect area);
  void draw(Painter& p, const Theme& t, const std::string& active_path);
  /// 返回 true 表示事件被侧边栏吃掉；点到文件时把路径写进 out。
  bool mouse_down(double x, double y, std::string& out);
  void mouse_move(double x, double y);
  void scroll(double rows);
  /// 右键命中：给出路径与是否目录；点空白处返回 false。
  bool hit(double x, double y, std::string& out, bool& is_dir);
  /// 新建/删除/重命名后重读目录，保留已展开状态。
  void reload();
  bool visible() const { return visible_; }
  void set_visible(bool v) { visible_ = v; }
  double width() const { return visible_ ? kWidth : 0; }

  static constexpr double kWidth = 240;
  static constexpr double kHeaderH = 34;

 private:
  struct Row {
    core::FsNode* node = nullptr;
    int depth = 0;
  };

  void rebuild();
  int row_at(double y) const;
  double row_h() const { return lh_ + 7; }
  void clamp_scroll();

  core::FsNode root_;
  std::vector<Row> rows_;
  bool dirty_ = true;

  Rect area_;
  bool visible_ = true;
  int scroll_ = 0;
  int hot_row_ = -1;

  double adv_ = 8;
  double adv_wide_ = 16;
  double lh_ = 20;
  double asc_ = 14;
};

}  // namespace ui
