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

/// 右键菜单：一列可点的条目，点外部或 Esc 关闭。
class ContextMenu {
 public:
  struct Item {
    std::string label;
    std::function<void()> run;
    bool separator = false;
    std::string shortcut = {};
  };

  void open(double x, double y, std::vector<Item> items);
  void close();
  bool active() const { return active_; }
  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void place(Rect area) { area_ = area; }
  void draw(Painter& p, const Theme& t);
  /// 命中条目则执行并关闭，返回 true；点外部只关闭。
  bool mouse_down(double x, double y);
  void mouse_move(double x, double y);
  void scroll(double rows);
  bool hit(double x, double y) const;
  bool key(const KeyEvent& ev);

 private:
  Rect box() const;
  int row_at(double x, double y) const;
  int last_visible(int start) const;
  int max_first() const;
  void ensure_hot_visible();
  double row_h() const { return lh_ <= 21 ? lh_ + 9 : std::round(lh_ + 11); }
  double sep_h() const { return lh_ <= 21 ? 9.0 : std::max(8.0, std::round(lh_ * 0.45)); }
  double item_h(const Item& it) const { return it.separator ? sep_h() : row_h(); }

  std::vector<Item> items_;
  double x_ = 0;
  double y_ = 0;
  int hot_ = -1;
  int first_ = 0;
  bool active_ = false;
  Rect area_;
  double adv_ = 8;
  double adv_wide_ = 16;
  double lh_ = 20;
  double asc_ = 14;
};

class Clipboard;

/// 单行输入浮层：新建文件/文件夹、重命名共用。
class Prompt {
 public:
  struct Choice {
    std::string label;
    std::function<void()> run;
    bool primary = false;
    bool danger = false;
  };
  void open(std::string title, std::string value, std::function<void(const std::string&)> submit);
  /// 远端 SSH passphrase / 主机确认专用浮层：支持掩码显示、空输入回车以及 Esc/点外部取消回调。
  void open_auth(std::string title, bool masked, std::function<void(const std::string&)> submit,
                 std::function<void()> cancel = {});
  /// 居中确认弹窗：消息 + 取消/确认按钮（可带多个操作，primary 为回车默认项）。
  void open_confirm(std::string title, std::string message, std::vector<Choice> choices,
                    int cancel_index = 0);
  void close();
  bool active() const { return active_; }
  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void set_clipboard(Clipboard* clipboard) { clipboard_ = clipboard; }
  void place(Rect area) { area_ = area; }
  void draw(Painter& p, const Theme& t);
  bool key(const KeyEvent& ev);
  void text(std::string_view s);
  bool hit(double x, double y) const;
  bool hit_input(double x, double y) const;
  void mouse_down(double x, double y, bool shift);
  void mouse_move(double x, double y);
  void mouse_up();
  /// 返回光标顶部坐标和高度；调用方把候选框放在 y + h。
  bool caret_view_rect(double& x, double& y, double& h) const;

 private:
  Rect box() const;
  Rect input_box() const;
  Rect ok_btn_box() const;
  Rect cancel_btn_box() const;
  std::vector<Rect> confirm_button_boxes() const;
  std::vector<std::string> confirm_lines() const;
  void run_choice(int index);
  std::string display_text(size_t max_bytes = std::string::npos) const;
  std::string auth_headline() const;
  void submit_and_close();
  void cancel_and_close();
  size_t offset_at(double x) const;
  bool has_selection() const { return anchor_ != cursor_; }
  void selection_range(size_t& begin, size_t& end) const;
  std::string selected_text() const;
  void replace_selection(std::string_view text);
  void move_cursor(size_t pos, bool selecting);

  std::string title_;
  std::string value_;
  std::function<void(const std::string&)> submit_;
  std::function<void()> cancel_;
  Clipboard* clipboard_ = nullptr;
  bool active_ = false;
  bool auth_mode_ = false;
  bool confirm_mode_ = false;
  std::string message_;
  std::vector<Choice> choices_;
  int hot_choice_ = 0;
  int cancel_choice_ = 0;
  bool masked_ = false;
  bool allow_empty_ = false;
  bool dragging_ = false;
  int hot_btn_ = 0;  // 0=无, 1=确认, 2=取消
  size_t cursor_ = 0;
  size_t anchor_ = 0;
  double scroll_x_ = 0;
  Rect area_;
  double adv_ = 8;
  double adv_wide_ = 16;
  double lh_ = 20;
  double asc_ = 14;
};

}  // namespace ui
