#include "ui/terminal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>

#include "core/text.h"
#include "ui/clipboard.h"

namespace ui {

namespace {

Color rgb_to_color(core::VtRgb c, double alpha = 1.0) {
  return Color{c.r / 255.0, c.g / 255.0, c.b / 255.0, alpha};
}

core::VtRgb color_to_rgb(Color c) {
  auto ch = [](double v) -> uint8_t {
    return static_cast<uint8_t>(std::clamp(std::lround(v * 255.0), 0L, 255L));
  };
  return core::VtRgb{ch(c.r), ch(c.g), ch(c.b)};
}

bool same_color(Color a, Color b) {
  return std::abs(a.r - b.r) < 1e-4 && std::abs(a.g - b.g) < 1e-4 &&
         std::abs(a.b - b.b) < 1e-4 && std::abs(a.a - b.a) < 1e-4;
}

double channel_lum(int v) {
  static const std::array<double, 256> kLut = [] {
    std::array<double, 256> t{};
    for (int i = 0; i < 256; ++i) {
      const double c = i / 255.0;
      t[static_cast<size_t>(i)] =
          c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
    }
    return t;
  }();
  return kLut[static_cast<size_t>(std::clamp(v, 0, 255))];
}

double relative_luminance(Color c) {
  return 0.2126 * channel_lum(static_cast<int>(std::lround(c.r * 255.0))) +
         0.7152 * channel_lum(static_cast<int>(std::lround(c.g * 255.0))) +
         0.0722 * channel_lum(static_cast<int>(std::lround(c.b * 255.0)));
}

double contrast_ratio(double l1, double l2) {
  const double hi = std::max(l1, l2);
  const double lo = std::min(l1, l2);
  return (hi + 0.05) / (lo + 0.05);
}

// 终端前景最小对比度保护（类似 VS Code minimumContrastRatio）：
// 防止 btop 等应用写死亮色 24-bit RGB 前景时，在浅色主题背景上对比度过低看不清。
Color ensure_contrast(Color fg, Color bg, double min_ratio) {
  if (same_color(fg, bg)) return fg;
  const double l_bg = relative_luminance(bg);
  const double l_fg = relative_luminance(fg);
  if (contrast_ratio(l_fg, l_bg) >= min_ratio) return fg;
  if (l_bg > 0.18) {
    // 浅色背景：保持色相比例压暗前景直到达到目标对比度
    double lo = 0.0;
    double hi = 1.0;
    for (int it = 0; it < 10; ++it) {
      const double mid = (lo + hi) * 0.5;
      const Color cand{fg.r * mid, fg.g * mid, fg.b * mid, fg.a};
      if (contrast_ratio(relative_luminance(cand), l_bg) >= min_ratio)
        lo = mid;
      else
        hi = mid;
    }
    return Color{fg.r * lo, fg.g * lo, fg.b * lo, fg.a};
  }
  // 深色背景：向亮白混合提亮前景直到达到目标对比度
  double lo = 0.0;
  double hi = 1.0;
  for (int it = 0; it < 10; ++it) {
    const double mid = (lo + hi) * 0.5;
    const Color cand{fg.r + (1.0 - fg.r) * mid, fg.g + (1.0 - fg.g) * mid,
                     fg.b + (1.0 - fg.b) * mid, fg.a};
    if (contrast_ratio(relative_luminance(cand), l_bg) >= min_ratio)
      hi = mid;
    else
      lo = mid;
  }
  return Color{fg.r + (1.0 - fg.r) * hi, fg.g + (1.0 - fg.g) * hi, fg.b + (1.0 - fg.b) * hi,
               fg.a};
}

bool rect_contains(Rect r, double x, double y) {
  return x >= r.x && x < r.right() && y >= r.y && y < r.bottom();
}

bool same_rect(Rect a, Rect b) {
  return std::abs(a.x - b.x) < 0.5 && std::abs(a.y - b.y) < 0.5 &&
         std::abs(a.w - b.w) < 0.5 && std::abs(a.h - b.h) < 0.5;
}

core::VtKeyCode map_key_code(const KeyEvent& ev, char& ascii_out) {
  ascii_out = 0;
  switch (ev.key) {
    case Key::Enter: return core::VtKeyCode::Enter;
    case Key::Tab: return core::VtKeyCode::Tab;
    case Key::Backspace: return core::VtKeyCode::Backspace;
    case Key::Escape: return core::VtKeyCode::Escape;
    case Key::Delete: return core::VtKeyCode::Delete;
    case Key::Home: return core::VtKeyCode::Home;
    case Key::End: return core::VtKeyCode::End;
    case Key::PageUp: return core::VtKeyCode::PageUp;
    case Key::PageDown: return core::VtKeyCode::PageDown;
    case Key::Left: return core::VtKeyCode::Left;
    case Key::Right: return core::VtKeyCode::Right;
    case Key::Up: return core::VtKeyCode::Up;
    case Key::Down: return core::VtKeyCode::Down;
    case Key::F1: return core::VtKeyCode::F1;
    case Key::F2: return core::VtKeyCode::F2;
    case Key::F3: return core::VtKeyCode::F3;
    case Key::F5: return core::VtKeyCode::F5;
    case Key::F6: return core::VtKeyCode::F6;
    case Key::F8: return core::VtKeyCode::F8;
    case Key::F9: return core::VtKeyCode::F9;
    case Key::F10: return core::VtKeyCode::F10;
    case Key::F11: return core::VtKeyCode::F11;
    case Key::F12: return core::VtKeyCode::F12;
    default:
      if (ev.code >= 32 && ev.code < 127) {
        ascii_out = static_cast<char>(ev.code);
        return core::VtKeyCode::Char;
      }
      return core::VtKeyCode::Unidentified;
  }
}

bool is_mergeable_text_cell(const core::VtCell& c, std::string_view pool) {
  if (c.width != 1 || c.wide_tail || c.utf8_len == 0) return false;
  const unsigned char b0 = static_cast<unsigned char>(pool[c.utf8_offset]);
  if (b0 < 0x80) return true;
  const char32_t cp = core::codepoint_at(pool.substr(c.utf8_offset, c.utf8_len), 0);
  // 盲文点阵、方块/阴影块（0x2580..0x259F）、Powerline 分隔符走像素对齐几何绘制，
  // Emoji 与私有区图标各自独立定位，其余单宽字符（如 ─│┌┐）合并批绘。
  if (cp >= 0x2580 && cp <= 0x259F) return false;
  if (cp >= 0x2800 && cp <= 0x28FF) return false;
  if (core::icon_codepoint(cp)) return false;
  if (cp >= 0x1F000 && cp <= 0x1FAFF) return false;
  return true;
}

bool is_graphic_cell_cp(char32_t cp) {
  return (cp >= 0x2580 && cp <= 0x259F) || (cp >= 0xE0B0 && cp <= 0xE0D7);
}

void draw_block_element(Painter& p, double rx0, double ry0, double rx1, double ry1, char32_t cp,
                        Color fg) {
  const double rw = std::max(0.0, rx1 - rx0);
  const double rh = std::max(0.0, ry1 - ry0);
  if (rw <= 0 || rh <= 0) return;
  if (cp == 0x2580) {  // ▀
    p.fill(Rect{rx0, ry0, rw, std::round(rh * 0.5)}, fg);
  } else if (cp >= 0x2581 && cp <= 0x2588) {  // ▁▂▃▄▅▆▇█
    const int k = static_cast<int>(cp - 0x2580);
    const double top = std::round(ry0 + rh * (8 - k) / 8.0);
    p.fill(Rect{rx0, top, rw, std::max(1.0, ry1 - top)}, fg);
  } else if (cp >= 0x2589 && cp <= 0x258F) {  // ▉▊▋▌▍▎▏
    const int k = static_cast<int>(0x2590 - cp);
    const double right = std::round(rx0 + rw * k / 8.0);
    p.fill(Rect{rx0, ry0, std::max(1.0, right - rx0), rh}, fg);
  } else if (cp == 0x2590) {  // ▐
    const double left = std::round(rx0 + rw * 0.5);
    p.fill(Rect{left, ry0, std::max(1.0, rx1 - left), rh}, fg);
  } else if (cp == 0x2591 || cp == 0x2592 || cp == 0x2593) {  // ░▒▓
    const double alpha = cp == 0x2591 ? 0.25 : cp == 0x2592 ? 0.50 : 0.75;
    p.fill(Rect{rx0, ry0, rw, rh}, fg.with_alpha(fg.a * alpha));
  } else if (cp == 0x2594) {  // ▔
    p.fill(Rect{rx0, ry0, rw, std::max(1.0, std::round(rh / 8.0))}, fg);
  } else if (cp == 0x2595) {  // ▕
    const double w1 = std::max(1.0, std::round(rw / 8.0));
    p.fill(Rect{rx1 - w1, ry0, w1, rh}, fg);
  } else {
    // 2x2 象限块 U+2596..U+259F: bit0=TL, bit1=TR, bit2=BL, bit3=BR
    static constexpr uint8_t kQuadMasks[10] = {
        0x4, 0x8, 0x1, 0xD, 0x9, 0x7, 0xB, 0x2, 0x6, 0xE,
    };
    const uint8_t m = kQuadMasks[cp - 0x2596];
    const double mx = std::round(rx0 + rw * 0.5);
    const double my = std::round(ry0 + rh * 0.5);
    if (m & 0x1) p.fill(Rect{rx0, ry0, mx - rx0, my - ry0}, fg);
    if (m & 0x2) p.fill(Rect{mx, ry0, rx1 - mx, my - ry0}, fg);
    if (m & 0x4) p.fill(Rect{rx0, my, mx - rx0, ry1 - my}, fg);
    if (m & 0x8) p.fill(Rect{mx, my, rx1 - mx, ry1 - my}, fg);
  }
}

}  // namespace

void Terminal::set_focused(bool v) {
  if (focused_ == v) return;
  focused_ = v;
  has_prev_frame_ = false;
  ++ui_rev_;
  vt_.send_focus(v);
}

void Terminal::set_metrics(double advance, double advance_wide, double line_height,
                           double ascent) {
  adv_ = std::max(4.0, advance);
  adv_wide_ = std::max(adv_ * 1.5, advance_wide);
  lh_ = std::max(8.0, line_height);
  asc_ = ascent;
  has_prev_frame_ = false;
  sync_grid_size();
}

void Terminal::resize(Rect area) {
  if (!same_rect(area_, area)) has_prev_frame_ = false;
  area_ = area;
  sync_grid_size();
}

void Terminal::sync_grid_size() {
  if (area_.w <= 0 || area_.h <= 0 || adv_ <= 0 || lh_ <= 0) return;
  const double inner_w = std::max(0.0, area_.w - kPadX * 2);
  const double inner_h = std::max(0.0, area_.h - header_h_ - kPadY * 2);
  const int cols = std::max(2, static_cast<int>(std::floor(inner_w / adv_)));
  const int rows = std::max(1, static_cast<int>(std::floor(inner_h / lh_)));
  const uint32_t cw = static_cast<uint32_t>(std::max(1L, std::lround(adv_)));
  const uint32_t ch = static_cast<uint32_t>(std::max(1L, std::lround(lh_)));
  const bool changed = (cols != vt_.cols() || rows != vt_.rows());
  vt_.resize(cols, rows, cw, ch);
  if (changed) {
    const bool cols_changed = cols != last_resize_cols_;
    last_resize_cols_ = cols;
    last_resize_rows_ = rows;
    if (!resize_sent_ || !suppress_row_resize_ || cols_changed) {
      pending_resize_ = true;
      resize_sent_ = true;
    }
  }
}

void Terminal::sync_theme(const Theme& t) {
  if (theme_synced_ && same_color(t.panel, last_panel_) &&
      same_color(t.text_primary, last_fg_) && same_color(t.accent, last_accent_)) {
    return;
  }
  theme_synced_ = true;
  last_panel_ = t.panel;
  last_fg_ = t.text_primary;
  last_accent_ = t.accent;

  core::VtPalette pal;
  pal.light_theme = (t.panel.r + t.panel.g + t.panel.b) > 1.5;
  pal.bg = color_to_rgb(t.panel);
  pal.fg = color_to_rgb(t.text_primary);
  pal.cursor = color_to_rgb(t.accent);
  pal.has_cursor = true;

  if (pal.light_theme) {
    pal.ansi[0] = {31, 35, 40};
    pal.ansi[1] = {0xCD, 0x31, 0x31};
    pal.ansi[2] = {0x00, 0x80, 0x00};
    pal.ansi[3] = {0x94, 0x68, 0x00};
    pal.ansi[4] = {0x04, 0x51, 0xA5};
    pal.ansi[5] = {0xBC, 0x05, 0xBC};
    pal.ansi[6] = {0x05, 0x98, 0xBC};
    pal.ansi[7] = {0x57, 0x60, 0x6A};
    pal.ansi[8] = {0x66, 0x66, 0x66};
    pal.ansi[9] = {0xCD, 0x31, 0x31};
    pal.ansi[10] = {0x00, 0x8A, 0x00};
    pal.ansi[11] = {0x8A, 0x67, 0x00};
    pal.ansi[12] = {0x04, 0x51, 0xA5};
    pal.ansi[13] = {0xA6, 0x05, 0xA6};
    pal.ansi[14] = {0x05, 0x7A, 0x99};
    pal.ansi[15] = {0x24, 0x29, 0x2F};
  } else {
    pal.ansi[0] = {0x2B, 0x30, 0x3B};
    pal.ansi[1] = {0xF7, 0x76, 0x8E};
    pal.ansi[2] = {0x9E, 0xCE, 0x6A};
    pal.ansi[3] = {0xE0, 0xAF, 0x68};
    pal.ansi[4] = {0x7A, 0xA2, 0xF7};
    pal.ansi[5] = {0xBB, 0x9A, 0xF7};
    pal.ansi[6] = {0x7D, 0xCF, 0xFF};
    pal.ansi[7] = {0xC0, 0xCA, 0xF5};
    pal.ansi[8] = {0x6B, 0x73, 0x85};
    pal.ansi[9] = {0xFF, 0x7A, 0x93};
    pal.ansi[10] = {0xB9, 0xF2, 0x7C};
    pal.ansi[11] = {0xFF, 0x9E, 0x64};
    pal.ansi[12] = {0x7D, 0xA6, 0xFF};
    pal.ansi[13] = {0xD2, 0xAD, 0xFF};
    pal.ansi[14] = {0x0D, 0xB9, 0xD7};
    pal.ansi[15] = {0xEC, 0xF0, 0xFF};
  }
  vt_.set_palette(pal);
}

void Terminal::feed(std::string_view bytes) {
  if (bytes.empty()) return;
  fed_bytes_ = std::min(kMaxBufferBytes, fed_bytes_ + bytes.size());
  if (!inline_images_.empty()) {
    // 屏幕/滚动缓冲区被清空（IPython 的 clear、Ctrl+L 等）时内嵌图也要一并清掉；
    // 保留 8 字节尾巴处理控制序列跨 chunk 的情况。
    std::string scan = inline_ctrl_tail_;
    scan.append(bytes.data(), bytes.size());
    if (scan.find("\x1b[2J") != std::string::npos ||
        scan.find("\x1b[3J") != std::string::npos) {
      inline_images_.clear();
      has_prev_frame_ = false;
      ++ui_rev_;
    }
    inline_ctrl_tail_ = scan.size() > 8 ? scan.substr(scan.size() - 8) : scan;
  } else {
    inline_ctrl_tail_.clear();
  }
  const bool was_held = vt_.render_hold();
  vt_.feed(bytes);
  const bool now_held = vt_.render_hold();
  if (!was_held && now_held) {
    hold_started_at_ = std::chrono::steady_clock::now();
  } else if (!now_held) {
    hold_started_at_ = {};
  }
}

bool Terminal::render_held() const {
  if (!vt_.render_hold()) return false;
  if (hold_started_at_.time_since_epoch().count() != 0 &&
      std::chrono::steady_clock::now() - hold_started_at_ > std::chrono::milliseconds(100)) {
    return false;
  }
  return true;
}

void Terminal::key(const KeyEvent& ev) {
  if (ev.shift && !ev.ctrl && !ev.alt && !vt_.alt_screen() && !vt_.mouse_tracking()) {
    if (ev.key == Key::PageUp) {
      vt_.scroll_viewport(-std::max(1, vt_.rows() - 2));
      return;
    }
    if (ev.key == Key::PageDown) {
      vt_.scroll_viewport(std::max(1, vt_.rows() - 2));
      return;
    }
  }
  if (vt_.has_selection()) vt_.clear_selection();
  if (vt_.viewport_active()) vt_.scroll_to_bottom();

  core::VtKeyInput ki{};
  ki.action = core::VtKeyAction::Press;
  ki.key = map_key_code(ev, ki.ascii);
  ki.ctrl = ev.ctrl;
  ki.alt = ev.alt;
  ki.shift = ev.shift;
  vt_.send_key(ki);
}

void Terminal::text(std::string_view s) {
  if (s.empty()) return;
  if (vt_.has_selection()) vt_.clear_selection();
  if (vt_.viewport_active()) vt_.scroll_to_bottom();
  vt_.send_text(s);
}

void Terminal::send_paste(std::string_view s) {
  if (s.empty()) return;
  if (vt_.has_selection()) vt_.clear_selection();
  if (vt_.viewport_active()) vt_.scroll_to_bottom();
  vt_.send_paste(s);
}

bool Terminal::take_input(std::string& out) { return vt_.take_pty_writes(out); }

bool Terminal::take_resize(int& cols, int& rows) {
  if (!pending_resize_) return false;
  pending_resize_ = false;
  cols = last_resize_cols_;
  rows = last_resize_rows_;
  return true;
}

void Terminal::clear() {
  fed_bytes_ = 0;
  has_prev_frame_ = false;
  hold_started_at_ = {};
  inline_images_.clear();
  inline_ctrl_tail_.clear();
  vt_.reset();
  ++ui_rev_;
}

void Terminal::add_inline_image(std::string file, std::vector<unsigned char> argb32, int width,
                                int height) {
  if (!visible_ || area_.w <= 0 || width <= 0 || height <= 0 || argb32.empty()) return;
  const double inner_w = std::max(1.0, area_.w - kPadX * 2);
  const double img_h = inner_w * static_cast<double>(height) / static_cast<double>(width);
  const double inner_h = std::max(0.0, area_.h - header_h_ - kPadY * 2);
  const int visible_rows =
      std::max(2, static_cast<int>(std::floor(inner_h / std::max(1.0, lh_))));
  // 图片在块内按当前宽度/高度实时等比适配，占位块多留 1 行余量，
  // 面板变宽时图还能长一点；至少留 2 行给提示符，超出时可随终端滚动查看。
  const int max_rows = std::max(2, visible_rows - 2);
  int rows = std::max(2, static_cast<int>(std::ceil(img_h / std::max(1.0, lh_)))) + 1;
  if (rows > max_rows) rows = max_rows;
  int cx = 0, cy = 0;
  if (!vt_.cursor_position(cx, cy)) cy = std::max(0, vt_.rows() - 1);
  if (cx > 0) {
    // 当前行已有提示符/输出：先换一行再锚定图，否则内嵌图会盖住 In [2]: 让用户以为卡死。
    feed("\r\n");
  }
  // 每行都放一个不可见 SGR 8 编号标记：任何一行滚进/滚出视口时都能换算图片顶部行号，
  // 窗口缩放或部分滚动时图片都能正确跟随、局部显示，不会整块消失或拉伸变形。
  char prefix_buf[32] = {0};
  std::snprintf(prefix_buf, sizeof(prefix_buf), "__QIMG%04d_", ++inline_marker_seq_);
  const std::string prefix = prefix_buf;
  std::string mark_lines;
  mark_lines.reserve(static_cast<size_t>(rows) * 30);
  for (int i = 0; i < rows; ++i) {
    char tok[48] = {0};
    std::snprintf(tok, sizeof(tok), "\x1b[8m%s%02d__\x1b[0m\r\n", prefix.c_str(), i);
    mark_lines += tok;
  }
  feed(mark_lines);
  InlineImage image;
  image.file = std::move(file);
  image.marker = prefix;
  image.numbered = true;
  image.rows = rows;
  image.width = width;
  image.height = height;
  image.pixels = std::move(argb32);
  inline_images_.push_back(std::move(image));
  has_prev_frame_ = false;
  ++ui_rev_;
}

void Terminal::add_inline_image_preprinted(std::string file, std::vector<unsigned char> argb32,
                                            int width, int height, int rows, std::string marker) {
  if (!visible_ || area_.w <= 0 || width <= 0 || height <= 0 || argb32.empty() || rows <= 0 ||
      marker.empty())
    return;
  InlineImage image;
  image.file = std::move(file);
  image.marker = std::move(marker);
  image.rows = rows;
  image.width = width;
  image.height = height;
  image.pixels = std::move(argb32);
  inline_images_.push_back(std::move(image));
  has_prev_frame_ = false;
  ++ui_rev_;
}

size_t Terminal::buffered_bytes() const { return fed_bytes_; }

void Terminal::open_search() {
  search_open_ = true;
  search_cursor_ = search_.size();
  search_anchor_ = 0;
  search_dragging_ = false;
  ++ui_rev_;
}

void Terminal::close_search() {
  search_open_ = false;
  search_.clear();
  search_cursor_ = 0;
  search_anchor_ = 0;
  search_scroll_x_ = 0;
  search_dragging_ = false;
  vt_.set_search({});
  ++ui_rev_;
}

void Terminal::search_selection(size_t& begin, size_t& end) const {
  begin = std::min(search_anchor_, search_cursor_);
  end = std::max(search_anchor_, search_cursor_);
}

void Terminal::search_move(size_t pos, bool selecting) {
  search_cursor_ = pos;
  if (!selecting) search_anchor_ = pos;
}

void Terminal::search_replace_selection(std::string_view text) {
  size_t begin = 0, end = 0;
  search_selection(begin, end);
  search_.replace(begin, end - begin, text);
  search_cursor_ = begin + text.size();
  search_anchor_ = search_cursor_;
  vt_.set_search(search_);
  if (!search_.empty()) vt_.search_next(false);
}

void Terminal::search_text(std::string_view s) {
  std::string sanitized;
  sanitized.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\r' || s[i] == '\n') {
      if (s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n') ++i;
      sanitized.push_back(' ');
    } else {
      sanitized.push_back(s[i]);
    }
  }
  search_replace_selection(sanitized);
  ++ui_rev_;
}

bool Terminal::search_key(const KeyEvent& ev) {
  if (!search_open_) return false;
  ++ui_rev_;
  size_t begin = 0, end = 0;
  search_selection(begin, end);
  const bool has_sel = begin < end;
  if (ev.key == Key::Escape) {
    close_search();
    return true;
  }
  if (ev.key == Key::Enter) {
    vt_.search_next(ev.shift);
    return true;
  }
  if (ev.ctrl && ev.code == 'a') {
    search_anchor_ = 0;
    search_cursor_ = search_.size();
    return true;
  }
  if (ev.ctrl && (ev.code == 'c' || ev.code == 'x')) {
    if (has_sel && clipboard_) clipboard_->set(search_.substr(begin, end - begin));
    if (ev.code == 'x' && has_sel) search_replace_selection({});
    return true;
  }
  if (ev.ctrl && ev.code == 'v') {
    if (clipboard_) search_text(clipboard_->get());
    return true;
  }
  if (ev.key == Key::Left) {
    if (has_sel && !ev.shift)
      search_move(begin, false);
    else
      search_move(core::prev_codepoint(search_, search_cursor_), ev.shift);
    return true;
  }
  if (ev.key == Key::Right) {
    if (has_sel && !ev.shift)
      search_move(end, false);
    else
      search_move(core::next_codepoint(search_, search_cursor_), ev.shift);
    return true;
  }
  if (ev.key == Key::Home) {
    search_move(0, ev.shift);
    return true;
  }
  if (ev.key == Key::End) {
    search_move(search_.size(), ev.shift);
    return true;
  }
  if (ev.key == Key::Backspace) {
    if (has_sel) {
      search_replace_selection({});
    } else if (search_cursor_ > 0) {
      const size_t prev = core::prev_codepoint(search_, search_cursor_);
      search_.erase(prev, search_cursor_ - prev);
      search_cursor_ = prev;
      search_anchor_ = prev;
      vt_.set_search(search_);
      if (!search_.empty()) vt_.search_next(false);
    }
    return true;
  }
  if (ev.key == Key::Delete) {
    if (has_sel) {
      search_replace_selection({});
    } else if (search_cursor_ < search_.size()) {
      const size_t next = core::next_codepoint(search_, search_cursor_);
      search_.erase(search_cursor_, next - search_cursor_);
      vt_.set_search(search_);
      if (!search_.empty()) vt_.search_next(false);
    }
    return true;
  }
  return false;
}

double Terminal::text_width(const std::string& s, size_t n, double limit) const {
  double width = 0;
  for (size_t i = 0; i < n && i < s.size();) {
    width += core::utf8_wide(s, i) ? adv_wide_ : adv_;
    if (limit >= 0 && width >= limit) return width;
    i += core::utf8_len(static_cast<unsigned char>(s[i]));
  }
  return width;
}

Rect Terminal::search_box_rect() const {
  const double sw = 240;
  const double sh = lh_ + 10;
  const double sx = area_.right() - sw - 12;
  const double sy = area_.y + 8;
  return Rect{sx, sy, sw, sh};
}

size_t Terminal::search_offset_at(double x) const {
  const Rect box = search_box_rect();
  const double target = std::max(0.0, x - (box.x + 10) + search_scroll_x_);
  double width = 0;
  size_t pos = 0;
  while (pos < search_.size()) {
    const double cw = core::utf8_wide(search_, pos) ? adv_wide_ : adv_;
    if (width + cw * 0.5 >= target) return pos;
    width += cw;
    pos += core::utf8_len(static_cast<unsigned char>(search_[pos]));
  }
  return search_.size();
}

void Terminal::pixel_to_cell(double x, double y, int& col, int& row, int bias_x) const {
  const double x0 = area_.x + kPadX;
  const double y0 = area_.y + header_h_ + kPadY;
  double dx = x - x0;
  if (bias_x < 0) dx -= 0.5;
  const int max_col = std::max(0, vt_.cols() - 1);
  const int max_row = std::max(0, vt_.rows() - 1);
  col = std::clamp(static_cast<int>(std::floor(dx / adv_)), 0, max_col);
  row = std::clamp(static_cast<int>(std::floor((y - y0) / lh_)), 0, max_row);
}

bool Terminal::mouse_down(double x, double y, bool shift) {
  return mouse_down_ex(x, y, shift, false, false, 1);
}

bool Terminal::mouse_down_ex(double x, double y, bool shift, bool ctrl, bool alt, int button) {
  if (!visible_ || !rect_contains(area_, x, y)) return false;
  if (search_open_) {
    const Rect box = search_box_rect();
    if (rect_contains(box, x, y)) {
      const size_t pos = search_offset_at(x);
      search_move(pos, shift);
      search_dragging_ = true;
      return true;
    }
  }

  if (!shift && vt_.mouse_tracking()) {
    core::VtMouseInput mi{};
    mi.action = core::VtMouseAction::Press;
    mi.button = button == 2   ? core::VtMouseButton::Right
                : button == 3 ? core::VtMouseButton::Middle
                              : core::VtMouseButton::Left;
    mi.x_px = static_cast<float>(x - area_.x);
    mi.y_px = static_cast<float>(y - area_.y - header_h_);
    mi.pad_left_px = static_cast<float>(kPadX);
    mi.pad_top_px = static_cast<float>(kPadY);
    mi.screen_w_px = static_cast<uint32_t>(std::max(1.0, area_.w - kPadX * 2));
    mi.screen_h_px = static_cast<uint32_t>(std::max(1.0, area_.h - header_h_ - kPadY * 2));
    mi.ctrl = ctrl;
    mi.alt = alt;
    mi.shift = shift;
    mi.any_pressed = true;
    if (vt_.send_mouse(mi)) {
      mouse_captured_ = true;
      mouse_button_ = button;
      return true;
    }
  }

  int col = 0, row = 0;
  pixel_to_cell(x, y, col, row, 0);
  if (shift && vt_.has_selection()) {
    vt_.extend_selection(col, row);
    selecting_ = true;
    drag_moved_ = true;
    return true;
  }

  const auto now = std::chrono::steady_clock::now();
  const auto elapsed =
      std::chrono::duration_cast<std::chrono::milliseconds>(now - last_click_at_).count();
  if (elapsed <= 400 && col == last_click_col_ && row == last_click_row_) {
    click_count_ = (click_count_ % 3) + 1;
  } else {
    click_count_ = 1;
  }
  last_click_at_ = now;
  last_click_col_ = col;
  last_click_row_ = row;

  selecting_ = true;
  drag_moved_ = false;
  sel_down_x_ = x;
  sel_down_y_ = y;
  sel_down_col_ = col;
  sel_down_row_ = row;

  if (click_count_ == 2) {
    vt_.select_word_at(col, row);
    drag_moved_ = true;
  } else if (click_count_ == 3) {
    vt_.select_line_at(col, row);
    drag_moved_ = true;
  } else {
    vt_.clear_selection();
  }
  ++ui_rev_;
  return true;
}

void Terminal::mouse_move(double x, double y) {
  if (search_dragging_) {
    search_cursor_ = search_offset_at(x);
    ++ui_rev_;
    return;
  }
  if (mouse_captured_) {
    core::VtMouseInput mi{};
    mi.action = core::VtMouseAction::Motion;
    mi.button = mouse_button_ == 2   ? core::VtMouseButton::Right
                : mouse_button_ == 3 ? core::VtMouseButton::Middle
                                     : core::VtMouseButton::Left;
    mi.x_px = static_cast<float>(x - area_.x);
    mi.y_px = static_cast<float>(y - area_.y - header_h_);
    mi.pad_left_px = static_cast<float>(kPadX);
    mi.pad_top_px = static_cast<float>(kPadY);
    mi.screen_w_px = static_cast<uint32_t>(std::max(1.0, area_.w - kPadX * 2));
    mi.screen_h_px = static_cast<uint32_t>(std::max(1.0, area_.h - header_h_ - kPadY * 2));
    mi.any_pressed = true;
    vt_.send_mouse(mi);
    return;
  }
  if (!selecting_) return;
  if (!drag_moved_) {
    if (std::abs(x - sel_down_x_) < 1.5 && std::abs(y - sel_down_y_) < lh_ * 0.5) return;
    drag_moved_ = true;
    vt_.start_selection(sel_down_col_, sel_down_row_);
  }
  int col = 0, row = 0;
  // 向右拖拽到达字符右边界时（x 刚好踩在下一格左缘）只算到前一个字符，避免多选一格。
  const int bias = x > sel_down_x_ ? -1 : 0;
  pixel_to_cell(x, y, col, row, bias);
  vt_.extend_selection(col, row);
  ++ui_rev_;
}

void Terminal::mouse_up() {
  const bool had_sel_or_drag = selecting_ || mouse_captured_ || search_dragging_;
  if (mouse_captured_) {
    core::VtMouseInput mi{};
    mi.action = core::VtMouseAction::Release;
    mi.button = mouse_button_ == 2   ? core::VtMouseButton::Right
                : mouse_button_ == 3 ? core::VtMouseButton::Middle
                                     : core::VtMouseButton::Left;
    mi.x_px = 0;
    mi.y_px = 0;
    mi.pad_left_px = static_cast<float>(kPadX);
    mi.pad_top_px = static_cast<float>(kPadY);
    mi.screen_w_px = static_cast<uint32_t>(std::max(1.0, area_.w - kPadX * 2));
    mi.screen_h_px = static_cast<uint32_t>(std::max(1.0, area_.h - header_h_ - kPadY * 2));
    mi.any_pressed = false;
    vt_.send_mouse(mi);
    mouse_captured_ = false;
  }
  if (selecting_ && !drag_moved_) vt_.clear_selection();
  selecting_ = false;
  search_dragging_ = false;
  if (had_sel_or_drag) ++ui_rev_;
}

bool Terminal::scroll(double x, double y, double delta_lines, bool shift) {
  if (!visible_ || !rect_contains(area_, x, y) || delta_lines == 0) return false;
  ++ui_rev_;
  if (!shift && vt_.mouse_tracking()) {
    core::VtMouseInput mi{};
    mi.action = core::VtMouseAction::Press;
    mi.button = delta_lines < 0 ? core::VtMouseButton::WheelUp : core::VtMouseButton::WheelDown;
    mi.x_px = static_cast<float>(x - area_.x);
    mi.y_px = static_cast<float>(y - area_.y - header_h_);
    mi.pad_left_px = static_cast<float>(kPadX);
    mi.pad_top_px = static_cast<float>(kPadY);
    mi.screen_w_px = static_cast<uint32_t>(std::max(1.0, area_.w - kPadX * 2));
    mi.screen_h_px = static_cast<uint32_t>(std::max(1.0, area_.h - header_h_ - kPadY * 2));
    const int steps = std::max(1, static_cast<int>(std::lround(std::abs(delta_lines))));
    bool sent = false;
    for (int i = 0; i < steps; ++i) sent = vt_.send_mouse(mi) || sent;
    if (sent) return true;
  }
  int delta = static_cast<int>(std::lround(delta_lines));
  if (delta == 0) delta = delta_lines < 0 ? -1 : 1;
  vt_.scroll_viewport(delta);
  return true;
}

bool Terminal::prompt_input(std::string& code) const {
  code.clear();
  if (vt_.alt_screen()) return false;
  const std::string screen = vt_.screen_text(false);
  if (screen.empty()) return false;
  std::vector<std::string> lines;
  size_t pos = 0;
  while (pos <= screen.size()) {
    size_t eol = screen.find('\n', pos);
    if (eol == std::string::npos) eol = screen.size();
    lines.push_back(screen.substr(pos, eol - pos));
    if (eol == screen.size()) break;
    pos = eol + 1;
  }
  int start_row = static_cast<int>(lines.size()) - 1;
  if (cursor_vp_valid_ && cursor_vp_y_ >= 0 && cursor_vp_y_ < static_cast<int>(lines.size()))
    start_row = cursor_vp_y_;
  for (int row = start_row; row >= 0; --row) {
    std::string line = lines[static_cast<size_t>(row)];
    // 当前输入行只取到光标所在列，去掉 prompt_toolkit 的历史建议灰字（AutoSuggestFromHistory），
    // 否则补全请求会带上整条建议文本、返回空结果导致弹不出候选。
    if (row == start_row && cursor_vp_valid_ && cursor_vp_y_ == row && cursor_vp_x_ >= 0) {
      int cells = 0;
      size_t cut = 0;
      while (cut < line.size()) {
        const size_t n = core::utf8_len(static_cast<unsigned char>(line[cut]));
        if (n == 0) break;
        const int w = core::utf8_wide(line, cut) ? 2 : 1;
        if (cells + w > cursor_vp_x_) break;
        cells += w;
        cut += n;
      }
      line.resize(cut);
    }
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    const size_t in = line.rfind("In [");
    if (in != std::string::npos) {
      const size_t close = line.find("]:", in);
      if (close != std::string::npos) {
        size_t begin = close + 2;
        if (begin < line.size() && line[begin] == ' ') ++begin;
        code = line.substr(std::min(begin, line.size()));
        return true;
      }
    }
    const size_t cont = line.find("...:");
    if (cont != std::string::npos &&
        line.find_first_not_of(" \t") == cont) {
      size_t begin = cont + 4;
      if (begin < line.size() && line[begin] == ' ') ++begin;
      code = line.substr(std::min(begin, line.size()));
      return true;
    }
  }
  return false;
}

bool Terminal::link_at(double x, double y, std::string& path_out, int& line_out,
                       int& col_out) const {
  path_out.clear();
  line_out = 1;
  col_out = 1;
  if (!visible_ || !rect_contains(area_, x, y)) return false;
  int target_col = 0;
  int target_row = 0;
  pixel_to_cell(x, y, target_col, target_row, 0);

  const std::string screen = vt_.screen_text(false);
  size_t line_start = 0;
  int cur_row = 0;
  while (cur_row < target_row && line_start < screen.size()) {
    const size_t nl = screen.find('\n', line_start);
    if (nl == std::string::npos) return false;
    line_start = nl + 1;
    ++cur_row;
  }
  const size_t line_end = screen.find('\n', line_start);
  const std::string_view row_text =
      std::string_view(screen).substr(line_start, line_end == std::string::npos ? screen.size() - line_start
                                                                                : line_end - line_start);
  if (row_text.empty()) return false;

  // 按显示列定位到对应 UTF-8 字节位置
  int vis_col = 0;
  size_t byte_at = row_text.size();
  for (size_t i = 0; i < row_text.size();) {
    const int cw = core::utf8_wide(row_text, i) ? 2 : 1;
    if (vis_col + cw > target_col) {
      byte_at = i;
      break;
    }
    vis_col += cw;
    i += core::utf8_len(static_cast<unsigned char>(row_text[i]));
  }
  if (byte_at >= row_text.size()) return false;

  auto is_delim = [](char c) {
    return c == ' ' || c == '\t' || c == '"' || c == '\'' || c == '`' || c == '<' ||
           c == '>' || c == '(' || c == ')' || c == '[' || c == ']' || c == ',' || c == ';';
  };
  if (is_delim(row_text[byte_at])) return false;
  size_t tok_l = byte_at;
  while (tok_l > 0 && !is_delim(row_text[tok_l - 1])) --tok_l;
  size_t tok_r = byte_at;
  while (tok_r < row_text.size() && !is_delim(row_text[tok_r])) ++tok_r;
  std::string_view tok = row_text.substr(tok_l, tok_r - tok_l);
  while (!tok.empty() && tok.back() == ':') tok.remove_suffix(1);
  if (tok.empty()) return false;

  auto parse_uint = [](std::string_view sv, int& val) -> bool {
    if (sv.empty()) return false;
    int v = 0;
    for (char ch : sv) {
      if (ch < '0' || ch > '9') return false;
      if (v > 100000000) return false;
      v = v * 10 + (ch - '0');
    }
    val = v;
    return v > 0;
  };

  auto split_colon_num = [&](std::string_view& base, int& num) -> bool {
    const size_t colon = base.rfind(':');
    if (colon == std::string_view::npos || colon <= 1) return false;
    int parsed = 0;
    if (!parse_uint(base.substr(colon + 1), parsed)) return false;
    base = base.substr(0, colon);
    num = parsed;
    return true;
  };

  int first_num = 0;
  int second_num = 0;
  if (split_colon_num(tok, first_num)) {
    if (split_colon_num(tok, second_num)) {
      line_out = second_num;
      col_out = first_num;
    } else {
      line_out = first_num;
    }
  }
  path_out.assign(tok);
  return !path_out.empty();
}

void Terminal::draw(Painter& p, const Theme& t) {
  Rect unused;
  draw_impl(p, t, true, unused);
}

Rect Terminal::effective_body() const {
  const Rect base{area_.x, area_.y + header_h_, area_.w, std::max(0.0, area_.h - header_h_)};
  if (clip_rect_.empty()) return base;
  const double x0 = std::max(base.x, clip_rect_.x);
  const double y0 = std::max(base.y, clip_rect_.y);
  const double x1 = std::min(base.right(), clip_rect_.right());
  const double y1 = std::min(base.bottom(), clip_rect_.bottom());
  return {x0, y0, std::max(0.0, x1 - x0), std::max(0.0, y1 - y0)};
}

bool Terminal::draw_incremental(Painter& p, const Theme& t, Rect& damage_out) {
  damage_out = Rect{};
  if (!visible_) return false;
  size_t sb_total = 0, sb_off = 0, sb_len = 0;
  vt_.scrollbar(sb_total, sb_off, sb_len);
  const bool has_sb = sb_total > sb_len && sb_len > 0 && sb_off + sb_len < sb_total;
  const bool theme_changed = !theme_synced_ || !same_color(t.panel, last_panel_) ||
                             !same_color(t.text_primary, last_fg_) ||
                             !same_color(t.accent, last_accent_);
  const bool need_full = !has_prev_frame_ || show_header_ || search_open_ || has_sb ||
                         prev_had_scrollbar_ || theme_changed || !same_rect(prev_area_, area_) ||
                         !inline_images_.empty();
  return draw_impl(p, t, need_full, damage_out);
}

bool Terminal::draw_impl(Painter& p, const Theme& t, bool force_all, Rect& damage_out) {
  damage_out = Rect{};
  if (!visible_) return false;
  sync_theme(t);
  sync_grid_size();

  const double x0 = area_.x + kPadX;
  const double y0 = area_.y + header_h_ + kPadY;
  const Rect body_clip = effective_body();

  if (force_all) {
    if (clip_rect_.empty()) p.fill(Rect{area_.x, area_.y, area_.w, 1}, t.border);
    if (show_header_) {
      p.fill(Rect{area_.x, area_.y + 1, area_.w, header_h_ - 1}, t.sidebar);
      p.fill(Rect{area_.x, area_.y + header_h_ - 1, area_.w, 1}, t.border);
      p.text(area_.x + 12, area_.y + (header_h_ - lh_) / 2 + asc_,
             running_ ? "终端" : "终端（已退出）", t.text_primary);
    }
    if (!body_clip.empty()) p.fill(body_clip, t.panel);
  }

  p.save();
  p.clip(body_clip);

  if (search_open_ && !search_.empty()) {
    vt_.viewport_search_matches(search_highlights_);
  } else {
    search_highlights_.clear();
  }

  core::VtCursor cur{};
  core::VtRgb def_bg_rgb{};
  core::VtRgb def_fg_rgb{};

  text_runs_.clear();
  text_pool_.clear();
  if (text_runs_.capacity() < 128) text_runs_.reserve(128);
  if (text_pool_.capacity() < 2048) text_pool_.reserve(2048);

  bool has_last_contrast = false;
  Color last_in_fg{};
  Color last_in_bg{};
  bool last_in_faint = false;
  Color last_out_fg{};
  bool cur_row_redrawn = false;
  const double clip_top = area_.y + header_h_;
  const double clip_bot = area_.bottom();
  auto unite_damage = [&](Rect r) {
    if (r.empty()) return;
    if (damage_out.empty()) {
      damage_out = r;
    } else {
      const double nx0 = std::min(damage_out.x, r.x);
      const double ny0 = std::min(damage_out.y, r.y);
      const double nx1 = std::max(damage_out.right(), r.right());
      const double ny1 = std::max(damage_out.bottom(), r.bottom());
      damage_out = Rect{nx0, ny0, nx1 - nx0, ny1 - ny0};
    }
  };

  constexpr int kNoRow = -1000000;
  std::vector<int> inline_vp_rows(inline_images_.size(), kNoRow);
  if (!inline_images_.empty()) {
    // 用逐行视口文本定位不可见图的 marker 行（不能合并软换行，否则行号与视口错位）。
    // 编号标记允许任意一行可见时换算出图片顶部行号（可为负，由 body_clip 裁掉超出部分）。
    const std::string screen = vt_.viewport_rows_text();
    size_t s = 0;
    int line_no = 0;
    while (s < screen.size() && line_no < static_cast<int>(vt_.rows())) {
      const size_t nl = screen.find('\n', s);
      const size_t e = nl == std::string::npos ? screen.size() : nl;
      const std::string_view line(screen.data() + s, e - s);
      for (size_t ii = 0; ii < inline_images_.size(); ++ii) {
        const InlineImage& image = inline_images_[ii];
        const size_t pos = line.find(image.marker);
        if (pos == std::string_view::npos) continue;
        if (!image.numbered) {
          inline_vp_rows[ii] = line_no;
          continue;
        }
        size_t q = pos + image.marker.size();
        int row_index = 0;
        bool digits = false;
        while (q < line.size() && line[q] >= '0' && line[q] <= '9') {
          row_index = row_index * 10 + (line[q] - '0');
          digits = true;
          ++q;
        }
        if (!digits) continue;
        const int top = line_no - row_index;
        if (inline_vp_rows[ii] == kNoRow || top > inline_vp_rows[ii])
          inline_vp_rows[ii] = top;
      }
      if (nl == std::string::npos) break;
      s = nl + 1;
      ++line_no;
    }
  }
  const bool rendered =
      vt_.render_frame(force_all, cur, def_bg_rgb, def_fg_rgb, [&](const core::VtRowView& row) {
        const double ry = y0 + row.viewport_y * lh_;
        if (ry + lh_ < clip_top || ry > clip_bot) return;
        // 相邻行/列共享同一个四舍五入整数边界，避免浮点行高在白底主题上透出 1px 亚像素横线。
        const double ry0 = std::round(ry);
        const double ry1 = std::round(y0 + (row.viewport_y + 1) * lh_);
        const double rh = std::max(1.0, ry1 - ry0);
        if (cur.viewport_valid && row.viewport_y == static_cast<int>(cur.y)) {
          cur_row_redrawn = true;
        }
        const double dy0 = std::max(clip_top, ry0);
        const double dy1 = std::min(clip_bot, ry1);
        if (dy1 > dy0) unite_damage(Rect{area_.x, dy0, area_.w, dy1 - dy0});

        const Color def_bg = t.panel;
        const Color def_fg = t.text_primary;

        // Pass 1：连同默认背景与左右边距一次填完每行像素，消除全屏清底 + 二次覆盖的重复写像素。
        if (x0 > area_.x) {
          p.fill(Rect{area_.x, ry0, x0 - area_.x, rh}, def_bg);
        }
        bool run_open = false;
        uint16_t run_col = 0;
        uint16_t run_len = 0;
        Color run_bg{};
        auto flush_bg = [&] {
          if (!run_open) return;
          const double rx0 = std::round(x0 + run_col * adv_);
          const double rx1 = std::round(x0 + (run_col + run_len) * adv_);
          p.fill(Rect{rx0, ry0, std::max(0.0, rx1 - rx0), rh}, run_bg);
          run_open = false;
        };

        uint16_t end_col = 0;
        for (size_t i = 0; i < row.cell_count; ++i) {
          const core::VtCell& c = row.cells[i];
          end_col = static_cast<uint16_t>(c.col + 1);
          Color bg = def_bg;
          if (c.selected) {
            bg = t.selection;
          } else if (c.inverse) {
            bg = c.has_fg ? rgb_to_color(c.fg) : def_fg;
          } else if (c.has_bg) {
            bg = rgb_to_color(c.bg);
          }
          if (run_open && run_col + run_len == c.col && same_color(run_bg, bg)) {
            ++run_len;
          } else {
            flush_bg();
            run_open = true;
            run_col = c.col;
            run_len = 1;
            run_bg = bg;
          }
        }
        flush_bg();
        const double right_start = std::round(x0 + end_col * adv_);
        if (area_.right() > right_start) {
          p.fill(Rect{right_start, ry0, area_.right() - right_start, rh}, def_bg);
        }

        // Pass 1.5：搜索高亮层。
        for (const core::VtSearchHighlight& h : search_highlights_) {
          if (h.viewport_y != row.viewport_y) continue;
          Color hc = h.selected ? t.accent : t.selection;
          hc.a = h.selected ? 0.36 : 0.25;
          const double hx0 = std::round(x0 + h.start_x * adv_);
          const double hx1 = std::round(x0 + (h.end_x + 1) * adv_);
          p.fill(Rect{hx0, ry0, std::max(0.0, hx1 - hx0), rh}, hc);
        }

        // Pass 2 预收集：连续单宽字符（含 ─│┌┐ 制表符）合并批绘，宽字符/Emoji/盲文按格精确放置。
        bool tr_open = false;
        uint16_t tr_col = 0;
        uint16_t tr_next_col = 0;
        Color tr_fg{};
        bool tr_bold = false;
        bool tr_italic = false;
        uint32_t tr_off = 0;
        uint32_t tr_len = 0;
        auto flush_tr = [&] {
          if (!tr_open) return;
          text_runs_.push_back(TextRun{x0 + tr_col * adv_, ry + asc_, tr_fg, tr_bold, tr_italic,
                                       tr_off, tr_len});
          tr_open = false;
        };

        for (size_t i = 0; i < row.cell_count; ++i) {
          const core::VtCell& c = row.cells[i];
          if (c.wide_tail || c.invisible) {
            flush_tr();
            continue;
          }

          Color cell_bg = def_bg;
          if (c.selected) {
            cell_bg = t.selection;
          } else if (c.inverse) {
            cell_bg = c.has_fg ? rgb_to_color(c.fg) : def_fg;
          } else if (c.has_bg) {
            cell_bg = rgb_to_color(c.bg);
          }

          Color raw_fg = def_fg;
          if (c.inverse) {
            raw_fg = c.has_bg ? rgb_to_color(c.fg == c.bg ? c.fg : c.bg) : def_bg;
          } else if (c.has_fg) {
            raw_fg = rgb_to_color(c.fg);
          }
          const std::string_view cell_utf8 =
              c.utf8_len > 0 ? row.utf8_pool.substr(c.utf8_offset, c.utf8_len)
                             : std::string_view{};
          const char32_t first_cp =
              cell_utf8.empty() ? 0 : core::codepoint_at(cell_utf8, 0);
          Color fg = raw_fg;
          if (is_graphic_cell_cp(first_cp)) {
            // Powerline 分隔符与方块/阴影的前景色往往直接充当相邻色块的底色过渡，不能做对比度改色。
            if (c.faint) fg.a *= 0.62;
          } else if (has_last_contrast && last_in_faint == c.faint &&
                     same_color(last_in_fg, raw_fg) && same_color(last_in_bg, cell_bg)) {
            fg = last_out_fg;
          } else {
            last_in_fg = raw_fg;
            last_in_bg = cell_bg;
            last_in_faint = c.faint;
            fg = ensure_contrast(raw_fg, cell_bg, c.faint ? 3.0 : 4.5);
            if (c.faint) fg.a *= 0.62;
            last_out_fg = fg;
            has_last_contrast = true;
          }

          const double cell_w = std::max<uint8_t>(1, c.width) * adv_;
          const double cx = x0 + c.col * adv_;
          if (c.underline != 0) {
            const Color uc = c.has_underline_color ? rgb_to_color(c.underline_color) : fg;
            p.fill(Rect{cx, ry + asc_ + 2, cell_w, 1.0}, uc);
            if (c.underline == 2) p.fill(Rect{cx, ry + asc_ + 4, cell_w, 1.0}, uc);
          }
          if (c.strikethrough) p.fill(Rect{cx, ry + lh_ * 0.52, cell_w, 1.0}, fg);
          if (c.overline) p.fill(Rect{cx, ry + 1, cell_w, 1.0}, fg);

          if (c.utf8_len == 0) {
            flush_tr();
            continue;
          }
          if (is_mergeable_text_cell(c, row.utf8_pool)) {
            if (tr_open && tr_next_col == c.col && same_color(tr_fg, fg) && tr_bold == c.bold &&
                tr_italic == c.italic) {
              text_pool_.append(cell_utf8);
              tr_len += static_cast<uint32_t>(cell_utf8.size());
              ++tr_next_col;
            } else {
              flush_tr();
              tr_open = true;
              tr_col = c.col;
              tr_next_col = static_cast<uint16_t>(c.col + 1);
              tr_fg = fg;
              tr_bold = c.bold;
              tr_italic = c.italic;
              tr_off = static_cast<uint32_t>(text_pool_.size());
              text_pool_.append(cell_utf8);
              tr_len = static_cast<uint32_t>(cell_utf8.size());
            }
          } else {
            flush_tr();
            const char32_t cp = first_cp;
            const double rx0 = std::round(cx);
            const double rx1 = std::round(x0 + (c.col + std::max<uint8_t>(1, c.width)) * adv_);
            if (cp >= 0x2580 && cp <= 0x259F) {
              draw_block_element(p, rx0, ry0, rx1, ry1, cp, fg);
              continue;
            }
            if (cp >= 0xE0B0 && cp <= 0xE0BF) {
              p.fill_powerline(Rect{rx0, ry0, std::max(0.0, rx1 - rx0), rh}, cp, fg);
              continue;
            }
            // 盲文点阵（U+2800..U+28FF）由几何子像素矩形直接绘制：btop 等监控图表
            // 无论宿主有没有特定符号字体都能像素级对齐，绝不出现豆腐块。
            if (cp >= 0x2800 && cp <= 0x28FF) {
              const uint8_t mask = static_cast<uint8_t>(cp - 0x2800);
              if (mask != 0) {
                const double dw = std::max(1.5, std::floor(adv_ * 0.24 * 2.0) * 0.5);
                const double dh =
                    std::max(1.5, std::min(dw * 1.15, std::floor(lh_ * 0.13 * 2.0) * 0.5));
                const double gap_x = std::max(1.5, adv_ * 0.20);
                const double x0c = cx + (adv_ - (2.0 * dw + gap_x)) * 0.5;
                const double x1c = x0c + dw + gap_x;
                const double gap_y = std::max(1.5, (lh_ * 0.80 - 4.0 * dh) / 3.0);
                const double y0r = ry + (lh_ - (4.0 * dh + 3.0 * gap_y)) * 0.5;
                const double dy = dh + gap_y;
                auto dot = [&](double dx, double dy_pos) {
                  // 2px 级盲文点用纯轴对齐矩形，避免每帧上千次 cairo_arc 贝塞尔细分拖高 CPU。
                  p.fill(Rect{dx, dy_pos, dw, dh}, fg);
                };
                if (mask & 0x01) dot(x0c, y0r);
                if (mask & 0x02) dot(x0c, y0r + dy);
                if (mask & 0x04) dot(x0c, y0r + dy * 2);
                if (mask & 0x40) dot(x0c, y0r + dy * 3);
                if (mask & 0x08) dot(x1c, y0r);
                if (mask & 0x10) dot(x1c, y0r + dy);
                if (mask & 0x20) dot(x1c, y0r + dy * 2);
                if (mask & 0x80) dot(x1c, y0r + dy * 3);
              }
              continue;
            }
            const uint32_t off = static_cast<uint32_t>(text_pool_.size());
            text_pool_.append(cell_utf8);
            text_runs_.push_back(TextRun{cx, ry + asc_, fg, c.bold, c.italic, off,
                                         static_cast<uint32_t>(cell_utf8.size())});
          }
        }
        flush_tr();
      });

  // 批量发射文本运行：同样式同一字体批次，避免每格切换 scaled font。
  if (!text_runs_.empty()) {
    p.begin_text_batch();
    for (const TextRun& r : text_runs_) {
      const std::string_view sv(text_pool_.data() + r.offset, r.len);
      if (r.bold || r.italic) {
        p.text_styled(r.x, r.baseline, sv, r.fg, r.bold, r.italic);
      } else {
        p.text(r.x, r.baseline, sv, r.fg);
      }
    }
    p.end_text_batch();
  }

  // Pass 3：绘制终端光标并更新 IME 定位矩形（增量帧仅当光标行刚重绘过才补绘，防半透明叠加）。
  if (cur.viewport_valid) {
    cursor_vp_valid_ = true;
    cursor_vp_x_ = static_cast<int>(cur.x);
    cursor_vp_y_ = static_cast<int>(cur.y);
    const double cx = x0 + cur.x * adv_;
    const double cy = y0 + cur.y * lh_;
    const double cw = adv_;
    last_cursor_rect_ = Rect{cx, cy, cw, lh_};
    if (cur.visible && (force_all || cur_row_redrawn)) {
      Color cc = cur.has_color ? rgb_to_color(cur.color) : t.accent;
      if (!focused_ || cur.style == 3) {
        p.frame(Rect{cx + 0.5, cy + 0.5, cw - 1, lh_ - 1}, cc, 1.0);
      } else if (cur.style == 0) {
        p.fill(Rect{cx, cy + 1, 2.0, std::max(4.0, lh_ - 2)}, cc);
      } else if (cur.style == 2) {
        p.fill(Rect{cx, cy + lh_ - 2.5, cw, 2.0}, cc);
      } else {
        Color fill_c = cc;
        fill_c.a = 0.38;
        p.fill(Rect{cx, cy, cw, lh_}, fill_c);
        p.frame(Rect{cx + 0.5, cy + 0.5, cw - 1, lh_ - 1}, cc, 1.0);
      }
    }
  } else {
    cursor_vp_valid_ = false;
    cursor_vp_x_ = -1;
    cursor_vp_y_ = -1;
    last_cursor_rect_ = Rect{x0, y0, adv_, lh_};
  }

  size_t sb_total = 0, sb_off = 0, sb_len = 0;
  vt_.scrollbar(sb_total, sb_off, sb_len);
  if (!inline_images_.empty()) {
    const Rect clip = body_clip;
    p.save();
    p.clip(clip);
    for (size_t ii = 0; ii < inline_images_.size(); ++ii) {
      const InlineImage& image = inline_images_[ii];
      // 顶部行 = 图片占位块在视口里的行号（来自任一可见行标记）；可部分/全部在视口外。
      const int top_row = inline_vp_rows[ii];
      if (top_row == kNoRow) continue;
      if (top_row >= static_cast<int>(vt_.rows()) || top_row + image.rows <= 0) continue;
      const double block_y = y0 + top_row * lh_;
      const double block_h = image.rows * lh_;
      const double vis_top = std::max(block_y, clip.y);
      const double vis_bottom = std::min(block_y + block_h, clip.bottom());
      if (vis_bottom <= vis_top) continue;
      const double vis_h = vis_bottom - vis_top;
      const double avail_w = std::max(1.0, area_.w - kPadX * 2.0);
      // 始终等比适配：宽度随控制台/面板变化自适应；窗口变矮时按当前可见区域缩放，
      // 保证整张图完整可见，不再拉伸变形或截断消失。
      const double scale = std::min(avail_w / std::max(1, image.width),
                                    vis_h / std::max(1, image.height));
      const double full_w = image.width * scale;
      const double full_h = image.height * scale;
      const double dst_x = area_.x + (area_.w - full_w) * 0.5;
      const double dst_y = vis_top + (vis_h - full_h) * 0.5;
      const Rect dst{dst_x, dst_y, full_w, full_h};
      p.fill(Rect{area_.x, block_y, area_.w, block_h}, t.panel);
      p.image(dst, image.pixels.data(), image.width, image.height);
    }
    p.restore();
  }
  // 回滚滚动条指示（仅当处于历史回滚位置或存在较多历史行时显示）。
  const bool has_sb = sb_total > sb_len && sb_len > 0 && sb_off + sb_len < sb_total;
  if (has_sb && !body_clip.empty()) {
    const double track_h = std::max(10.0, body_clip.h - 8);
    const double thumb_h =
        std::clamp(track_h * (static_cast<double>(sb_len) / sb_total), 18.0, track_h);
    const double frac = static_cast<double>(sb_off) / std::max<size_t>(1, sb_total - sb_len);
    const double thumb_y = body_clip.y + 4 + (track_h - thumb_h) * frac;
    Color tc = t.text_secondary;
    tc.a = 0.45;
    p.fill_rounded(Rect{area_.right() - 6, thumb_y, 3.5, thumb_h}, 1.75, tc);
  }
  prev_had_scrollbar_ = has_sb;

  p.restore();
  if (search_open_) draw_search_bar(p, t);

  if (force_all) damage_out = body_clip.empty() ? area_ : body_clip;
  has_prev_frame_ = true;
  prev_area_ = area_;
  return force_all || rendered;
}

void Terminal::draw_search_bar(Painter& p, const Theme& t) {
  const Rect box = search_box_rect();
  const double sx = box.x;
  const double sy = box.y;
  const double sw = box.w;
  const double sh = box.h;
  draw_soft_shadow(p, box, 6);
  p.fill_rounded(box, 6, t.elevated);
  p.frame_rounded(box, 6, t.accent, 1.0);

  size_t sel_idx = 0, total = 0;
  vt_.search_counts(sel_idx, total);
  std::string count;
  if (search_.empty()) {
    count = "查找";
  } else if (total == 0) {
    count = "无匹配";
  } else {
    count = std::to_string(sel_idx) + "/" + std::to_string(total);
  }
  const double reserved = search_.empty() ? 0 : std::max(48.0, text_width(count, count.size()) + 8);
  const double text_x = sx + 10;
  const double text_w = std::max(0.0, sw - 20 - reserved);
  const double cursor_x = text_width(search_, search_cursor_);
  if (text_w > 4) {
    if (cursor_x - search_scroll_x_ > text_w - 4) search_scroll_x_ = cursor_x - text_w + 4;
    if (cursor_x < search_scroll_x_) search_scroll_x_ = cursor_x;
  }
  search_scroll_x_ = std::max(0.0, search_scroll_x_);

  p.save();
  p.clip(Rect{text_x - 2, sy + 2, text_w, sh - 4});
  size_t sel_begin = 0, sel_end = 0;
  search_selection(sel_begin, sel_end);
  if (sel_begin < sel_end) {
    const double x0 = text_x + text_width(search_, sel_begin) - search_scroll_x_;
    const double x1 = text_x + text_width(search_, sel_end) - search_scroll_x_;
    p.fill(Rect{x0, sy + 3, std::max(2.0, x1 - x0), sh - 6}, t.selection);
  }
  p.text(text_x - search_scroll_x_, sy + (sh - lh_) / 2 + asc_, search_, t.text_primary);
  p.fill(Rect{text_x + cursor_x - search_scroll_x_, sy + 4, 1.5, sh - 8}, t.accent);
  p.restore();
  if (!search_.empty()) {
    p.text(box.right() - reserved, sy + (sh - lh_) / 2 + asc_, count, t.text_secondary);
  }
}

}  // namespace ui
