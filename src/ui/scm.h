#pragma once

#include <cmath>
#include <string>
#include <string_view>
#include <vector>

#include "ui/painter.h"
#include "ui/scroll_model.h"
#include "ui/theme.h"

namespace ui {

struct ScmEntry {
  std::string path;  // 相对仓库根
  char x = ' ';      // 暂存区状态
  char y = ' ';      // 工作区状态
  bool staged() const { return x != ' ' && x != '?'; }
};

/// 源代码管理视图：改动文件列表 + 提交入口。
class Scm {
 public:
  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void resize(Rect area) { area_ = area; }
  bool visible() const { return visible_; }
  void set_visible(bool v) { visible_ = v; }

  /// 解析 `git status --porcelain=v1 -b` 的输出。
  void set_status(std::string_view raw);
  void set_message(std::string msg) { message_ = std::move(msg); }
  size_t change_count() const { return entries_.size(); }

  void draw(Painter& p, const Theme& t);
  void mouse_move(double x, double y);
  void scroll(double rows);
  /// 点中标题栏的分支名（用来弹出切换分支的列表）。
  bool branch_hit(double x, double y) const {
    return !branch_.empty() && x >= branch_rect_.x && x < branch_rect_.x + branch_rect_.w &&
           y >= branch_rect_.y && y < branch_rect_.y + branch_rect_.h;
  }
  /// 标题栏右侧按钮：1 拉取、2 推送、3 同步、4 提交、0 没命中。
  int header_hit(double x, double y) const;
  Rect icon_rect(int i) const;
  /// 1=打开文件、2=切换暂存（unstage 给出方向）、3=点了提交按钮、0=没命中。
  int mouse_down(double x, double y, std::string& path, bool& unstage);

  static constexpr double kWidth = 240;
  static constexpr double kHeaderH = 34;
  static constexpr double kFooterH = 22;

 private:
  double header_h() const { return lh_ <= 21 ? kHeaderH : std::round(lh_ + 16.0); }
  double row_h() const { return lh_ + 7; }
  Rect commit_rect() const;

  std::vector<ScmEntry> entries_;
  std::string branch_;
  std::string message_;
  Rect area_;
  Rect branch_rect_{0, 0, 0, 0};
  bool visible_ = false;
  ScrollModel scroll_;
  int hot_ = -1;
  double adv_ = 9;
  double adv_wide_ = 18;
  double lh_ = 20;
  double asc_ = 15;
};

}  // namespace ui
