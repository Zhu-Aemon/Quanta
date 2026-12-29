#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include "core/vt_terminal.h"
#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/retained.h"
#include "ui/theme.h"

namespace ui {

class Clipboard;

/// 底部终端视图：底层状态机由 core::VtTerminal（libghostty-vt）驱动，
/// 本类只负责网格尺寸、主题调色板同步、3-pass 绘制、选区/鼠标交互和搜索框 UI。
class Terminal {
 public:
  Terminal() = default;
  explicit Terminal(size_t max_scrollback_bytes) : vt_(80, 24, max_scrollback_bytes) {}

  void set_visible(bool v) {
    if (visible_ == v) return;
    visible_ = v;
    ++ui_rev_;
  }
  bool visible() const { return visible_; }
  void set_focused(bool v);
  bool focused() const { return focused_; }
  uint64_t ui_revision() const { return rev_mix(ui_rev_, static_cast<uint64_t>(scroll_offset())); }
  /// 有底部标签栏时代管标题，隐藏自己那一条。
  void set_show_header(bool v) {
    show_header_ = v;
    header_h_ = v ? kHeaderH : 0;
    sync_grid_size();
  }
  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void resize(Rect area);
  const Rect& area() const { return area_; }
  /// 仅绘制/命中该子区域（IPython 数据面板打开时把顶部行裁掉，网格尺寸保持不变，
  /// 避免终端 resize/SIGWINCH 导致换行与历史丢失）。
  void set_clip_rect(const Rect& r) { clip_rect_ = r; }
  const Rect& clip_rect() const { return clip_rect_; }
  /// IPython 面板只随宽度变化通知 PTY 尺寸：数据面板开关改行数时不发 SIGWINCH，
  /// 避免 prompt_toolkit 清屏导致历史输出消失。
  void set_suppress_row_resize(bool v) { suppress_row_resize_ = v; }
  double height() const { return visible_ ? kHeight : 0; }

  /// 解析一段原始输出（含 VT/ANSI/OSC/DCS 控制序列）。
  void feed(std::string_view bytes);
  /// 键盘按键转成要写给 PTY 的 VT 字节序列。
  void key(const KeyEvent& ev);
  /// 普通文字/IME 提交输入。
  void text(std::string_view s);
  /// 粘贴文本（若启用 ?2004h 则自动加 Bracketed Paste 包裹）。
  void send_paste(std::string_view s);
  /// 取走待写回 PTY 的字节（用户输入 + DSR/DA/尺寸/颜色查询自动应答）。
  bool take_input(std::string& out);
  /// 若网格列数或行数变化，返回 true 并给出最新 PTY 尺寸。
  bool take_resize(int& cols, int& rows);
  void clear();
  /// 在当前光标行插入一张内嵌图（如 IPython matplotlib 输出）：自动占位换行，
  /// 并锚定到回滚缓冲的绝对行，随输出滚动/回滚一起移动。
  void add_inline_image(std::string file, std::vector<unsigned char> argb32, int width, int height);
  /// Windows 本地：占位行（含不可见 marker）已由 IPython 侧真实打印，这里只登记图片并绑定 marker；
  /// 不再本地插行，避免和 ConPTY 自己的屏幕/光标状态错位。
  void add_inline_image_preprinted(std::string file, std::vector<unsigned char> argb32, int width,
                                   int height, int rows, std::string marker);
  size_t inline_image_count() const { return inline_images_.size(); }
  bool has_text_marker(std::string_view marker) const {
    return !marker.empty() && vt_.screen_text(false).find(marker) != std::string::npos;
  }
  void set_running(bool v) {
    if (running_ == v) return;
    running_ = v;
    ++ui_rev_;
  }
  bool running() const { return running_; }

  int cols() const { return vt_.cols(); }
  int rows() const { return vt_.rows(); }
  size_t scroll_offset() const {
    size_t total = 0, off = 0, vis = 0;
    vt_.scrollbar(total, off, vis);
    return off;
  }
  bool alt_screen() const { return vt_.alt_screen(); }
  bool mouse_tracking() const { return vt_.mouse_tracking(); }
  /// 终端是否正处于 DEC Mode 2026 同步更新锁定期（带超时兜底）。
  bool render_held() const;
  void invalidate_frame() { has_prev_frame_ = false; }
  const std::string& title() const { return vt_.title(); }
  const std::string& cwd() const { return vt_.cwd(); }
  bool take_clipboard_write(std::string& utf8) { return vt_.take_clipboard_write(utf8); }
  bool take_bell() { return vt_.take_bell(); }
  /// 返回当前光标所在的屏幕像素矩形（供 IME 候选窗定位）。
  Rect cursor_rect() const { return last_cursor_rect_; }
  /// 从指定屏幕坐标提取疑似 file[:line[:col]] 引用（供 Ctrl+点击跳转源码）。
  bool link_at(double x, double y, std::string& path_out, int& line_out, int& col_out) const;
  std::string screen_text(bool include_scrollback = false) const {
    return vt_.screen_text(include_scrollback);
  }
  /// 从终端屏幕最后一条 IPython 提示符（In [n]: 或 ...:）后提取当前输入行文本。
  bool prompt_input(std::string& code) const;

  /// 终端内搜索（Ctrl+F）：在回滚缓冲与当前屏幕里查找关键字并跳转。
  void open_search();
  void close_search();
  bool search_open() const { return search_open_; }
  void set_clipboard(Clipboard* clipboard) { clipboard_ = clipboard; }
  /// 搜索框打开时吃掉按键：支持光标、选区、剪贴板和正反向查找。
  bool search_key(const KeyEvent& ev);
  void search_text(std::string_view s);
  const std::string& search_query() const { return search_; }

  /// 鼠标交互：若终端启用鼠标报告（且未按住 Shift），转发到 PTY；否则执行文本选择。
  bool mouse_down(double x, double y, bool shift = false);
  bool mouse_down_ex(double x, double y, bool shift, bool ctrl, bool alt, int button = 1);
  void mouse_move(double x, double y);
  void mouse_up();
  bool scroll(double x, double y, double delta_lines, bool shift = false);
  bool selecting() const { return selecting_; }
  bool has_selection() const { return vt_.has_selection(); }
  std::string selection_text() const { return vt_.selection_text(); }
  void clear_selection() {
    if (!vt_.has_selection() && !selecting_) return;
    vt_.clear_selection();
    selecting_ = false;
    ++ui_rev_;
  }

  void draw(Painter& p, const Theme& t);
  /// 增量重绘脏行并返回本次实际脏矩形；若无变化返回 false。
  bool draw_incremental(Painter& p, const Theme& t, Rect& damage_out);

  static constexpr double kHeight = 220;
  static constexpr double kHeaderH = 26;
  static constexpr size_t kMaxLineBytes = 256 * 1024;
  static constexpr size_t kMaxBufferBytes = 16 * 1024 * 1024;
  size_t buffered_bytes() const;
  static constexpr double kPadX = 16;  // 正文左边距
  static constexpr double kPadY = 6;   // 正文上边距

 private:
  void sync_grid_size();
  void sync_theme(const Theme& t);
  bool draw_impl(Painter& p, const Theme& t, bool force_all, Rect& damage_out);
  Rect search_box_rect() const;
  double text_width(const std::string& s, size_t n, double limit = -1) const;
  void pixel_to_cell(double x, double y, int& col, int& row, int bias_x = 0) const;
  void search_selection(size_t& begin, size_t& end) const;
  void search_move(size_t pos, bool selecting);
  void search_replace_selection(std::string_view text);
  size_t search_offset_at(double x) const;
  void draw_search_bar(Painter& p, const Theme& t);

  core::VtTerminal vt_{80, 24, kMaxBufferBytes};
  Rect area_;
  Rect last_cursor_rect_;
  bool cursor_vp_valid_ = false;
  int cursor_vp_x_ = -1;
  int cursor_vp_y_ = -1;
  bool visible_ = false;
  bool focused_ = false;
  bool show_header_ = true;
  double header_h_ = kHeaderH;
  bool running_ = false;
  bool pending_resize_ = false;
  int last_resize_cols_ = 80;
  int last_resize_rows_ = 24;
  size_t fed_bytes_ = 0;

  bool theme_synced_ = false;
  struct InlineImage {
    std::string file;
    /// 定位标记：number=true 时是每行标记的前缀（"__QIMG0005_"），
    /// 否则是 Windows 预打印占位行里的完整 marker。
    std::string marker;
    bool numbered = false;
    int rows = 1;  // 占用的终端行数（窗口缩放时图片在块内等比适配）
    int width = 0;
    int height = 0;
    std::vector<unsigned char> pixels;
  };
  std::vector<InlineImage> inline_images_;
  int inline_marker_seq_ = 0;
  std::string inline_ctrl_tail_;
  Rect clip_rect_{};
  bool suppress_row_resize_ = false;
  bool resize_sent_ = false;
  Rect effective_body() const;
  bool has_prev_frame_ = false;
  bool prev_had_scrollbar_ = false;
  Rect prev_area_{};
  std::chrono::steady_clock::time_point hold_started_at_{};
  Color last_panel_{};
  Color last_fg_{};
  Color last_accent_{};

  bool search_open_ = false;
  std::string search_;
  size_t search_cursor_ = 0;
  size_t search_anchor_ = 0;
  double search_scroll_x_ = 0;
  bool search_dragging_ = false;
  Clipboard* clipboard_ = nullptr;

  bool selecting_ = false;
  bool drag_moved_ = false;
  bool mouse_captured_ = false;
  int mouse_button_ = 1;
  double sel_down_x_ = 0;
  double sel_down_y_ = 0;
  int sel_down_col_ = 0;
  int sel_down_row_ = 0;
  int click_count_ = 0;
  std::chrono::steady_clock::time_point last_click_at_{};
  int last_click_col_ = -1;
  int last_click_row_ = -1;

  double adv_ = 9;
  double adv_wide_ = 18;
  double lh_ = 20;
  double asc_ = 15;
  struct TextRun {
    double x = 0;
    double baseline = 0;
    Color fg{};
    bool bold = false;
    bool italic = false;
    uint32_t offset = 0;
    uint32_t len = 0;
  };
  std::vector<TextRun> text_runs_;
  std::string text_pool_;
  std::vector<core::VtSearchHighlight> search_highlights_;
  uint64_t ui_rev_ = 0;
};

}  // namespace ui
