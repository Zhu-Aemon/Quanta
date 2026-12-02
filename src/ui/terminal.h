#pragma once

#include <string>
#include <vector>

#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/theme.h"

namespace ui {

/// 底部终端：只管显示与输入缓冲，真正的 shell 进程由平台层驱动。
class Terminal {
 public:
  void set_visible(bool v) { visible_ = v; }
  bool visible() const { return visible_; }
  /// 有底部标签栏时代管标题，隐藏自己那一条。
  void set_show_header(bool v) {
    show_header_ = v;
    header_h_ = v ? kHeaderH : 0;
  }
  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void resize(Rect area) { area_ = area; }
  const Rect& area() const { return area_; }
  double height() const { return visible_ ? kHeight : 0; }

  /// 解析一段原始输出（含 ANSI 控制序列）。
  void feed(std::string_view bytes);
  /// 键盘按键转成要写给进程的字节。
  void key(const KeyEvent& ev);
  /// 普通文字输入。
  void text(std::string_view s) { inbox_ += std::string(s); }
  /// 取走待写出的字节。
  bool take_input(std::string& out);
  void clear();
  void set_running(bool v) { running_ = v; }
  bool running() const { return running_; }

  void draw(Painter& p, const Theme& t);

  static constexpr double kHeight = 220;
  static constexpr double kHeaderH = 26;

 private:
  void push_line();
  void trim();

  std::vector<std::string> lines_;
  std::string cur_;
  size_t col_ = 0;
  std::string inbox_;
  Rect area_;
  bool visible_ = false;
  bool show_header_ = true;
  double header_h_ = kHeaderH;
  bool running_ = false;
  double adv_ = 9;
  double adv_wide_ = 18;
  double lh_ = 20;
  double asc_ = 15;
};

}  // namespace ui
