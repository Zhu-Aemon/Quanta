#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/theme.h"

namespace ui {

/// 命令面板（Ctrl+Shift+P）和快速打开（Ctrl+P）共用的浮层：
/// 顶部一行输入，下面是过滤后的候选，回车执行、Esc 关闭。
class Picker {
 public:
  struct Item {
    std::string label;   // 主文本
    std::string detail;  // 右侧灰色说明：路径、快捷键
    std::function<void()> run;
  };

  void open(std::string title, std::vector<Item> items);
  /// 空列表时的提示语（例如"输入行号后回车"）。
  void set_prompt(std::string hint) { prompt_ = std::move(hint); }
  /// 设了提交回调后，回车不执行选中项而是把当前查询串交给它（项目搜索用）。
  void set_submit(std::function<void(const std::string&)> submit) { submit_ = std::move(submit); }
  /// 查询串一变就回调：快速打开里用它做 > / @ / # / : 前缀切换。
  void set_on_query(std::function<void(const std::string&)> cb) { on_query_ = std::move(cb); }
  /// 首字符落在这些字符里就算模式前缀：不参与过滤，也不显示在输入框里。
  void set_prefix_chars(std::string chars) { prefix_chars_ = std::move(chars); }
  /// 换一套候选，保留当前查询（前缀切换时用）。
  void set_items(std::vector<Item> items);
  void close();
  bool active() const { return active_; }
  const std::string& title() const { return title_; }

  void set_title(std::string title) { title_ = std::move(title); }
  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void place(const Rect& area) { area_ = area; }
  void draw(Painter& p, const Theme& t);

  /// 返回 true 表示这个键被浮层吃掉了，上层不要再处理。
  bool key(const KeyEvent& ev);
  void text(std::string_view s);
  void mouse_down(double x, double y);
  void mouse_move(double x, double y);

 private:
  void refilter();
  std::string needle() const;
  Rect box() const;
  int row_at(double y) const;

  bool active_ = false;
  std::string title_;
  std::string query_;
  std::vector<Item> items_;      // 全量，open 时给定
  std::vector<size_t> hits_;     // 当前过滤结果，已按得分排序
  int selected_ = 0;
  int first_ = 0;
  std::function<void(const std::string&)> submit_;
  std::function<void(const std::string&)> on_query_;
  std::string prefix_chars_;
  std::string prompt_;

  Rect area_;
  double adv_ = 8;
  double adv_wide_ = 15;
  double lh_ = 20;
  double asc_ = 15;
};

}  // namespace ui
