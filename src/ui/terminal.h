#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/theme.h"

namespace ui {

class Clipboard;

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

  /// 终端内搜索（Ctrl+F）：在回滚缓冲里找关键字并滚动到命中行。
  void open_search();
  void close_search();
  bool search_open() const { return search_open_; }
  void set_clipboard(Clipboard* clipboard) { clipboard_ = clipboard; }
  /// 搜索框打开时吃掉按键：支持光标、选区、剪贴板和正反向查找。
  bool search_key(const KeyEvent& ev);
  void search_text(std::string_view s);
  const std::string& search_query() const { return search_; }

  /// 鼠标选择：按下开始、拖动扩展，松开结束（Ctrl+Shift+C 复制）。
  bool mouse_down(double x, double y, bool shift = false);
  void mouse_move(double x, double y);
  void mouse_up() {
    selecting_ = false;
    search_dragging_ = false;
  }
  bool selecting() const { return selecting_; }
  bool has_selection() const { return sel_row0_ >= 0 && sel_row1_ >= 0; }
  std::string selection_text() const;
  void clear_selection() {
    sel_row0_ = sel_row1_ = -1;
    selecting_ = false;
  }

  void draw(Painter& p, const Theme& t);

  static constexpr double kHeight = 220;
  static constexpr double kHeaderH = 26;
  static constexpr size_t kMaxLineBytes = 256 * 1024;
  static constexpr size_t kMaxBufferBytes = 16 * 1024 * 1024;
  size_t buffered_bytes() const { return buffer_bytes_ + cur_.size(); }
  static constexpr double kPadX = 16;  // 正文左边距
  static constexpr double kPadY = 6;   // 正文上边距

 private:
  void push_line();
  void trim(size_t previous_lines);
  /// CSI 序列：参数已经剥出来，fin 是终结符。
  void apply_csi(const std::string& params, char fin);
  /// SGR（ESC[...m）：只留前景色，足够看清 ls、编译器报错和 git 的着色。
  void sgr(const std::string& params);
  /// 从行首量到第 n 个字节的像素宽度；达到 limit 后可提前停止。
  double text_width(const std::string& s, size_t n, double limit = -1) const;
  /// 按颜色分段画一行；色号 0 用主题正文色。
  void draw_row(Painter& p, const std::string& s, const std::vector<uint8_t>& cs, double y,
                const Theme& t);
  void rebuild_search_hits();
  void jump_to_match(bool previous = false);
  int viewport_bottom() const;
  int viewport_first() const;
  void row_col_at(double x, double y, int& row, size_t& col) const;
  void search_selection(size_t& begin, size_t& end) const;
  void search_move(size_t pos, bool selecting);
  void search_replace_selection(std::string_view text);
  size_t search_offset_at(double x) const;

  std::vector<std::string> lines_;
  size_t buffer_bytes_ = 0;
  /// 和 lines_ 一一对应的前景色（xterm 256 色号，0 表示用主题默认色）
  std::vector<std::vector<uint8_t>> colors_;
  std::string cur_;
  std::vector<uint8_t> cur_colors_;
  std::string pending_;  // 跨 feed() 的未完成 CSI/OSC，避免网络或管道分片截断序列。
  size_t line_dropped_ = 0;
  uint8_t fg_ = 0;
  bool bold_ = false;
  size_t col_ = 0;
  std::string inbox_;
  Rect area_;
  bool visible_ = false;
  bool show_header_ = true;
  double header_h_ = kHeaderH;
  bool running_ = false;
  bool search_open_ = false;
  std::string search_;
  size_t search_cursor_ = 0;
  size_t search_anchor_ = 0;
  double search_scroll_x_ = 0;
  bool search_dragging_ = false;
  Clipboard* clipboard_ = nullptr;
  std::vector<int> search_hits_;
  bool search_hits_dirty_ = true;
  int search_cur_ = -1;   // 第几个命中
  int scroll_back_ = 0;   // 视口往后翻多少行（搜索跳转用）
  int sel_row0_ = -1, sel_row1_ = -1;
  size_t sel_col0_ = 0, sel_col1_ = 0;
  bool selecting_ = false;
  double adv_ = 9;
  double adv_wide_ = 18;
  double lh_ = 20;
  double asc_ = 15;
};

}  // namespace ui
