#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace core {

struct VtRgb {
  uint8_t r = 0;
  uint8_t g = 0;
  uint8_t b = 0;
  constexpr bool operator==(const VtRgb& o) const { return r == o.r && g == o.g && b == o.b; }
};

struct VtPalette {
  VtRgb fg{220, 224, 232};
  VtRgb bg{24, 27, 34};
  VtRgb cursor{96, 165, 250};
  bool has_cursor = false;
  VtRgb ansi[16]{};
  bool light_theme = false;
};

enum class VtKeyAction { Press, Repeat, Release };

enum class VtKeyCode {
  Unidentified = 0,
  Char,
  Enter,
  Tab,
  Backspace,
  Escape,
  Insert,
  Delete,
  Home,
  End,
  PageUp,
  PageDown,
  Left,
  Right,
  Up,
  Down,
  F1,
  F2,
  F3,
  F4,
  F5,
  F6,
  F7,
  F8,
  F9,
  F10,
  F11,
  F12,
};

struct VtKeyInput {
  VtKeyAction action = VtKeyAction::Press;
  VtKeyCode key = VtKeyCode::Unidentified;
  char ascii = 0;  // 仅当 key == Char 或带修饰键字符时有效
  bool ctrl = false;
  bool alt = false;
  bool shift = false;
  bool super = false;
  std::string_view utf8;
};

enum class VtMouseAction { Press, Release, Motion };
enum class VtMouseButton { NoButton = 0, Left = 1, Right = 2, Middle = 3, WheelUp = 4, WheelDown = 5 };

struct VtMouseInput {
  VtMouseAction action = VtMouseAction::Press;
  VtMouseButton button = VtMouseButton::NoButton;
  float x_px = 0;
  float y_px = 0;
  float pad_left_px = 0;
  float pad_top_px = 0;
  uint32_t screen_w_px = 0;
  uint32_t screen_h_px = 0;
  bool ctrl = false;
  bool alt = false;
  bool shift = false;
  bool any_pressed = false;
};

struct VtCursor {
  bool viewport_valid = false;
  uint16_t x = 0;
  uint16_t y = 0;
  bool wide_tail = false;
  bool visible = true;
  bool blinking = false;
  uint8_t style = 1;  // 0=bar, 1=block, 2=underline, 3=hollow
  VtRgb color{};
  bool has_color = false;
};

struct VtCell {
  uint16_t col = 0;
  uint8_t width = 1;  // 1 或 2（宽字符）
  bool wide_tail = false;
  bool bold = false;
  bool italic = false;
  bool faint = false;
  bool inverse = false;
  bool invisible = false;
  bool strikethrough = false;
  bool overline = false;
  uint8_t underline = 0;  // 0=none, 1=single, 2=double, 3=curly, 4=dotted, 5=dashed
  bool selected = false;
  bool has_fg = false;
  bool has_bg = false;
  bool has_underline_color = false;
  VtRgb fg{};
  VtRgb bg{};
  VtRgb underline_color{};
  uint32_t utf8_offset = 0;
  uint16_t utf8_len = 0;
};

struct VtRowView {
  int viewport_y = 0;
  bool dirty = true;
  bool has_selection = false;
  uint16_t sel_start = 0;
  uint16_t sel_end = 0;
  const VtCell* cells = nullptr;
  size_t cell_count = 0;
  std::string_view utf8_pool;
};

struct VtSearchHighlight {
  int viewport_y = 0;
  uint16_t start_x = 0;
  uint16_t end_x = 0;
  bool selected = false;
};

/// 对 libghostty-vt 的纯 C++20 封装：pImpl 彻底隐藏 <ghostty/vt.h>，
/// 让 ui/ 与上层头文件零 C ABI 污染，也严守 core/ 不碰 OS/UI 的分层铁律。
class VtTerminal {
 public:
  explicit VtTerminal(int cols = 100, int rows = 30,
                      size_t max_scrollback_bytes = 16 * 1024 * 1024);
  ~VtTerminal();

  VtTerminal(const VtTerminal&) = delete;
  VtTerminal& operator=(const VtTerminal&) = delete;
  VtTerminal(VtTerminal&&) noexcept;
  VtTerminal& operator=(VtTerminal&&) noexcept;

  void resize(int cols, int rows, uint32_t cell_w_px, uint32_t cell_h_px);
  void set_palette(const VtPalette& palette);
  void reset();

  void feed(std::string_view bytes);
  void send_key(const VtKeyInput& ev);
  void send_text(std::string_view utf8);
  void send_paste(std::string_view utf8);
  bool send_mouse(const VtMouseInput& ev);
  void send_focus(bool focused);

  /// 取走所有待写回 PTY 的字节（键盘输入、粘贴、以及 DSR/DA/尺寸/主题查询应答）。
  bool take_pty_writes(std::string& out);

  void scroll_viewport(int delta_rows);
  void scroll_to_bottom();
  void scroll_to_row(size_t row);
  void scrollbar(size_t& total_rows, size_t& offset_rows, size_t& visible_rows) const;
  /// 当前光标在视口内的网格坐标（不触发整帧渲染）。
  bool cursor_position(int& x, int& y) const;
  bool viewport_active() const;
  bool alt_screen() const;
  bool mouse_tracking() const;
  bool render_hold() const;

  void start_selection(int viewport_col, int viewport_row, bool rectangle = false);
  void extend_selection(int viewport_col, int viewport_row, bool rectangle = false);
  void select_word_at(int viewport_col, int viewport_row);
  void select_line_at(int viewport_col, int viewport_row);
  void clear_selection();
  bool has_selection() const;
  std::string selection_text() const;

  void set_search(std::string_view query);
  bool search_next(bool previous = false);
  void search_counts(size_t& selected_one_based, size_t& total) const;
  void viewport_search_matches(std::vector<VtSearchHighlight>& out) const;

  int cols() const;
  int rows() const;
  const std::string& title() const;
  const std::string& cwd() const;
  bool take_clipboard_write(std::string& utf8);
  bool take_bell();

  /// 无头读取整屏/历史文本（测试与无障碍检查用）。
  std::string screen_text(bool include_scrollback = false) const;
  /// 逐视口行读取文本（不合并软换行）：每个视口行恰好对应输出的一行，
  /// 供终端内嵌图按视口行号定位占位标记。
  std::string viewport_rows_text() const;

  /// force_all=false 时仅回调脏行（含光标移出/移入行）；返回本次是否有画面变化。
  bool render_frame(bool force_all, VtCursor& cursor_out, VtRgb& def_bg_out, VtRgb& def_fg_out,
                    const std::function<void(const VtRowView&)>& visit_row);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace core
