#pragma once

#include <functional>
#include <string>
#include <vector>

#include "core/highlight.h"
#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/scroll_model.h"
#include "ui/theme.h"

namespace ui {

/// 引用 / 调用位置浮动弹窗（Cmd/Ctrl + 点击函数声明或 Shift+F12 时打开）：
/// 上半部分列出所有调用点（带文件图标、相对路径与行预览），下半部分实时展示选中位置的高亮代码上下文；
/// 单击切换预览，双击或回车直接跳转。
class RefPopup {
 public:
  struct Item {
    std::string path;
    std::string rel_path;
    int line = 0;  // 0-based
    int col = 0;   // 0-based
    std::string preview_line;
    std::vector<std::string> context_lines;
    int context_start_line = 0;  // 0-based
    core::Lang lang = core::Lang::Plain;
  };

  void open(std::string symbol, std::vector<Item> items, std::function<void(const Item&)> on_jump,
            std::function<void(Item&)> on_load_context = nullptr);
  void close();
  bool active() const { return active_; }

  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void place(const Rect& area) { area_ = area; }

  void draw(Painter& p, const Theme& t);
  bool key(const KeyEvent& ev);
  bool scroll(double rows);
  bool mouse_down(double x, double y, bool double_click = false);
  bool mouse_move(double x, double y);

 private:
  double row_h() const;
  Rect box() const;
  Rect list_rect(const Rect& b) const;
  Rect preview_rect(const Rect& b) const;
  void ensure_context(int idx);
  void jump_selected();

  bool active_ = false;
  std::string symbol_;
  std::vector<Item> items_;
  std::function<void(const Item&)> on_jump_;
  std::function<void(Item&)> on_load_context_;

  int selected_ = 0;
  int hot_ = -1;
  bool hot_close_ = false;
  ScrollModel scroll_;
  Rect close_box_;
  Rect area_;

  double adv_ = 8.0;
  double adv_wide_ = 15.0;
  double lh_ = 20.0;
  double asc_ = 15.0;
};

}  // namespace ui
