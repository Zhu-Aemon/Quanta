#include "ui/terminal.h"

#include <algorithm>
#include <cstddef>
#include <cstdlib>

#include "core/text.h"
#include "ui/clipboard.h"

namespace ui {

namespace {

// xterm 256 色：0-15 是标准 ANSI 调色板，16-231 是 6×6×6 立方，232-255 是灰阶
// 深色主题这 16 色抄 termdock（Konsole Breeze Dark 取色），在深底上够亮；
// 浅色主题上这套会糊成一片（白字压白底、亮绿亮黄几乎看不见），换成配套的浅底色板。
Color term_color(uint8_t idx, const Theme& t) {
  static const uint32_t kBaseDark[16] = {
      0x232e39, 0xe06c75, 0x9ed072, 0xe5c07b, 0x7aa2f7, 0xc49cea, 0x62c5c0, 0xc8cfdb,
      0x4a505c, 0xf08a92, 0xb2e38a, 0xf2d393, 0x9abaff, 0xd7b4f5, 0x84dcd6, 0xf4f7fb};
  static const uint32_t kBaseLight[16] = {
      0x000000, 0xcd3131, 0x00bc00, 0x949800, 0x0451a5, 0xbc05bc, 0x0598bc, 0x555555,
      0x666666, 0xcd3131, 0x14ce14, 0xb5ba00, 0x0451a5, 0xbc05bc, 0x0598bc, 0xa5a5a5};
  const bool light_bg = 0.299 * t.panel.r + 0.587 * t.panel.g + 0.114 * t.panel.b > 0.5;
  const uint32_t* kBase = light_bg ? kBaseLight : kBaseDark;
  if (idx < 16) return Color::hex(kBase[idx]);
  if (idx < 232) {
    const int v = idx - 16;
    const int r = v / 36, g = (v / 6) % 6, b = v % 6;
    const auto step = [](int n) { return n == 0 ? 0 : 55 + n * 40; };
    const unsigned rgb = static_cast<unsigned>((step(r) << 16) | (step(g) << 8) | step(b));
    return Color::hex(rgb);
  }
  const int gray = 8 + (idx - 232) * 10;
  return Color::hex(static_cast<unsigned>((gray << 16) | (gray << 8) | gray));
}

size_t byte_at_display_column(std::string_view line, size_t target) {
  size_t column = 0;
  size_t pos = 0;
  while (pos < line.size()) {
    const size_t next = std::min(line.size(), pos + core::utf8_len(
        static_cast<unsigned char>(line[pos])));
    const size_t width = core::utf8_wide(line, pos) ? 2 : 1;
    if (column + width > target) return pos;
    column += width;
    pos = next;
    if (column == target) return pos;
  }
  return line.size();
}

size_t display_at_byte(std::string_view line, size_t bytes) {
  size_t width = 0;
  const size_t end = std::min(bytes, line.size());
  for (size_t pos = 0; pos < end; pos += core::utf8_len(static_cast<unsigned char>(line[pos])))
    width += core::utf8_wide(line, pos) ? 2 : 1;
  return width;
}

}  // namespace

void Terminal::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void Terminal::push_line() {
  if (line_dropped_ > 0) {
    const std::string marker = " ... [" + std::to_string(line_dropped_) + " bytes omitted]";
    cur_ += marker;
    cur_colors_.insert(cur_colors_.end(), marker.size(), 0);
  }
  buffer_bytes_ += cur_.size();
  lines_.push_back(cur_);
  colors_.push_back(cur_colors_);
  cur_.clear();
  cur_colors_.clear();
  line_dropped_ = 0;
  col_ = 0;
}

void Terminal::trim(size_t previous_lines) {
  constexpr size_t kMaxLines = 5000;
  const size_t added = lines_.size() - previous_lines;
  size_t drop = 0;
  size_t dropped_bytes = 0;
  while (drop < lines_.size() &&
         (lines_.size() - drop > kMaxLines || buffer_bytes_ - dropped_bytes > kMaxBufferBytes)) {
    dropped_bytes += lines_[drop].size();
    ++drop;
  }
  if (drop == 0) return;
  buffer_bytes_ -= dropped_bytes;
  lines_.erase(lines_.begin(), lines_.begin() + static_cast<std::ptrdiff_t>(drop));
  if (colors_.size() >= drop)
    colors_.erase(colors_.begin(), colors_.begin() + static_cast<std::ptrdiff_t>(drop));

  if (scroll_back_ > 0) {
    const size_t viewed_begin = previous_lines - static_cast<size_t>(scroll_back_);
    if (drop >= viewed_begin) {
      scroll_back_ = 0;  // 回看到的旧内容已整体裁掉，回到最新输出。
    } else {
      // 旧行在目标之前，不影响目标后面的行数；新增行才需要增加回退量。
      const size_t oldest = lines_.size() - 1;
      scroll_back_ = static_cast<int>(
          std::min(oldest, static_cast<size_t>(scroll_back_) + added));
    }
  }
  if (sel_row0_ >= 0 || sel_row1_ >= 0) {
    const int removed = static_cast<int>(drop);
    if (sel_row0_ < removed || sel_row1_ < removed) {
      clear_selection();
    } else {
      sel_row0_ -= removed;
      sel_row1_ -= removed;
    }
  }
}

void Terminal::clear() {
  lines_.clear();
  colors_.clear();
  buffer_bytes_ = 0;
  cur_.clear();
  cur_colors_.clear();
  pending_.clear();
  line_dropped_ = 0;
  col_ = 0;
  search_cur_ = -1;
  search_hits_dirty_ = true;
  scroll_back_ = 0;
  clear_selection();
}

void Terminal::feed(std::string_view bytes) {
  search_hits_dirty_ = true;
  const size_t previous_lines = lines_.size();
  std::string joined;
  if (!pending_.empty()) {
    joined.reserve(pending_.size() + bytes.size());
    joined = pending_;
    joined += bytes;
    pending_.clear();
  }
  const std::string_view data = joined.empty() ? bytes : joined;
  for (size_t i = 0; i < data.size(); ++i) {
    const char c = data[i];
    if (c == '\033') {
      if (i + 1 >= data.size()) {
        pending_.assign(data.substr(i));
        break;
      }
      if (data[i + 1] == '[') {
        // CSI：一直扫到终结符；分包末尾没有终结符时留给下一次 feed。
        size_t j = i + 2;
        std::string params;
        while (j < data.size() && !(static_cast<unsigned char>(data[j]) >= 0x40 &&
                                    static_cast<unsigned char>(data[j]) <= 0x7e)) {
          params.push_back(data[j]);
          ++j;
        }
        if (j >= data.size()) {
          pending_.assign(data.substr(i));
          break;
        }
        apply_csi(params, data[j]);
        i = j;
        continue;
      }
      if (data[i + 1] == ']') {
        // OSC：标题、超链接一类，整段忽略到 BEL 或 ST。
        size_t j = i + 2;
        while (j < data.size() && data[j] != '\007' && data[j] != '\033') ++j;
        if (j >= data.size() || (data[j] == '\033' && j + 1 >= data.size())) {
          pending_.assign(data.substr(i));
          break;
        }
        if (data[j] == '\007')
          i = j;
        else if (data[j + 1] == '\\')
          i = j + 1;
        else
          i = j - 1;  // OSC 后的新 ESC 序列仍需正常解析。
        continue;
      }
      ++i;
      continue;
    }
    if (c == '\r') {
      col_ = 0;
      continue;
    }
    if (c == '\n') {
      push_line();
      continue;
    }
    if (c == '\b') {
      const size_t column = display_at_byte(cur_, col_);
      col_ = column > 0 ? byte_at_display_column(cur_, column - 1) : 0;
      continue;
    }
    if (c == '\007') continue;
    const uint8_t color = fg_;
    if (col_ < cur_.size()) {
      // 从中间重写时把后半行截掉：ConPTY 的提示符有时不带 \r，光标停在行首，
      // 逐字替换会把提示符尾巴留在屏幕上（"echo hita\\samples>"）。
      cur_.resize(col_);
      if (col_ < cur_colors_.size()) cur_colors_.resize(col_);
      line_dropped_ = 0;
    }
    const size_t char_bytes = std::max<size_t>(1, core::utf8_len(c));
    if (line_dropped_ > 0 || cur_.size() + char_bytes > kMaxLineBytes) {
      ++line_dropped_;  // 整行已达上限；多字节字符也不会只保留一半。
      continue;
    }
    cur_.push_back(c);
    cur_colors_.push_back(color);
    ++col_;
  }
  // 恶意或损坏输出不能靠永不终结的控制序列无限占内存。
  if (pending_.size() > 4096) pending_.clear();
  trim(previous_lines);
}

void Terminal::apply_csi(const std::string& params, char fin) {
  if (fin == 'm') {
    sgr(params);
    return;
  }
  // 其余序列里我们真正在意的只有清屏、清行、归位
  const bool private_seq = !params.empty() && (params[0] == '?' || params[0] == '>');
  const long num = private_seq || params.empty() ? 0 : std::strtol(params.c_str(), nullptr, 10);
  if (fin == 'K') {
    line_dropped_ = 0;
    if (num == 2) {
      cur_.clear();
      cur_colors_.clear();
      col_ = 0;
    } else if (num == 1) {
      size_t end = std::min(col_, cur_.size());
      if (end < cur_.size()) end = core::next_codepoint(cur_, end);
      const size_t cells = display_at_byte(cur_, end);
      cur_.replace(0, end, cells, ' ');
      cur_colors_.erase(cur_colors_.begin(),
                        cur_colors_.begin() + std::min(end, cur_colors_.size()));
      cur_colors_.insert(cur_colors_.begin(), cells, 0);
    } else if (col_ < cur_.size()) {
      cur_.resize(col_);
      if (col_ < cur_colors_.size()) cur_colors_.resize(col_);
    }
  } else if (fin == 'J') {
    if (num == 2 || num == 3) clear();
  } else if (fin == 'G') {
    // CHA/CUP 的列是显示单元，不是 UTF-8 字节数。
    col_ = num > 0 ? byte_at_display_column(cur_, static_cast<size_t>(num - 1)) : 0;
  } else if (fin == 'H' || fin == 'f') {
    // CUP：参数是 "行;列"，这里只关心列；行由 push_line 维护。
    const size_t semi = params.find(';');
    const long column = semi == std::string::npos ? 1 : std::strtol(params.c_str() + semi + 1, nullptr, 10);
    col_ = column > 0 ? byte_at_display_column(cur_, static_cast<size_t>(column - 1)) : 0;
  }
}

void Terminal::sgr(const std::string& params) {
  std::vector<int> args;
  size_t start = 0;
  while (true) {
    const size_t semi = params.find(';', start);
    const std::string piece =
        params.substr(start, semi == std::string::npos ? std::string::npos : semi - start);
    args.push_back(piece.empty() ? 0 : std::atoi(piece.c_str()));
    if (semi == std::string::npos) break;
    start = semi + 1;
  }
  for (size_t k = 0; k < args.size(); ++k) {
    const int n = args[k];
    if (n == 0) {
      fg_ = 0;
      bold_ = false;
    } else if (n == 1) {
      bold_ = true;
    } else if (n == 22) {
      bold_ = false;
    } else if (n >= 30 && n <= 37) {
      fg_ = static_cast<uint8_t>(n - 30);
    } else if (n == 39) {
      fg_ = 0;
    } else if (n >= 90 && n <= 97) {
      fg_ = static_cast<uint8_t>(n - 90 + 8);
    } else if (n == 38 || n == 48) {
      // 38;5;n（256 色）和 38;2;r;g;b（真彩）：真彩按 6×6×6 立方就近取
      if (k + 2 < args.size() && args[k + 1] == 5) {
        if (n == 38) fg_ = static_cast<uint8_t>(std::clamp(args[k + 2], 0, 255));
        k += 2;
      } else if (k + 4 < args.size() && args[k + 1] == 2) {
        if (n == 38) {
          const int r = std::clamp(args[k + 2], 0, 255) * 5 / 255;
          const int g = std::clamp(args[k + 3], 0, 255) * 5 / 255;
          const int b = std::clamp(args[k + 4], 0, 255) * 5 / 255;
          fg_ = static_cast<uint8_t>(16 + 36 * r + 6 * g + b);
        }
        k += 4;
      }
    }
  }
}

void Terminal::draw_row(Painter& p, const std::string& s, const std::vector<uint8_t>& cs,
                        double y, const Theme& t) {
  if (s.empty()) return;
  const bool has_color = cs.size() == s.size();
  const Color def = t.text_primary;
  const double right = area_.right();
  double x = area_.x + kPadX;
  size_t i = 0;
  while (i < s.size() && x < right) {
    const uint8_t c = has_color ? cs[i] : 0;
    size_t j = i;
    double w = 0;
    while (j < s.size() && (has_color ? cs[j] : 0) == c) {
      const unsigned char lead = static_cast<unsigned char>(s[j]);
      w += core::utf8_wide(s, j) ? adv_wide_ : adv_;
      j += std::max<size_t>(1, core::utf8_len(lead));
      if (x + w >= right) break;  // 屏幕外后缀不再测量，也不创建绘制字符串。
    }
    p.text(x, y + asc_, std::string_view(s).substr(i, j - i), c == 0 ? def : term_color(c, t));
    x += w;
    i = j;
  }
}

double Terminal::text_width(const std::string& s, size_t n, double limit) const {
  n = std::min(n, s.size());
  double w = 0;
  for (size_t i = 0; i < n;) {
    const unsigned char lead = static_cast<unsigned char>(s[i]);
    const size_t len = std::max<size_t>(1, core::utf8_len(lead));
    w += core::utf8_wide(s, i) ? adv_wide_ : adv_;
    i += len;
    if (limit >= 0 && w >= limit) break;
  }
  return w;
}

bool Terminal::take_input(std::string& out) {
  if (inbox_.empty()) return false;
  out = std::move(inbox_);
  inbox_.clear();
  return true;
}

void Terminal::key(const KeyEvent& ev) {
  if (ev.ctrl && ev.code != 0) {
    const char c = ev.code;
    if (c >= 'a' && c <= 'z') {
      inbox_.push_back(static_cast<char>(c - 'a' + 1));
      return;
    }
    if (c == '[') { inbox_ += "\033"; return; }
  }
  switch (ev.key) {
    case Key::Enter: inbox_ += "\r"; return;
    case Key::Backspace: inbox_.push_back(0x7f); return;
    case Key::Tab: inbox_ += "\t"; return;
    case Key::Escape: inbox_ += "\033"; return;
    case Key::Delete: inbox_ += "\033[3~"; return;
    case Key::Up: inbox_ += "\033[A"; return;
    case Key::Down: inbox_ += "\033[B"; return;
    case Key::Right: inbox_ += "\033[C"; return;
    case Key::Left: inbox_ += "\033[D"; return;
    case Key::Home: inbox_ += "\033[H"; return;
    case Key::End: inbox_ += "\033[F"; return;
    case Key::PageUp: inbox_ += "\033[5~"; return;
    case Key::PageDown: inbox_ += "\033[6~"; return;
    default: return;
  }
}

void Terminal::open_search() {
  search_open_ = true;
  search_.clear();
  search_cursor_ = search_anchor_ = 0;
  search_scroll_x_ = 0;
  search_dragging_ = false;
  search_hits_.clear();
  search_hits_dirty_ = true;
  search_cur_ = -1;
  scroll_back_ = 0;
}

void Terminal::close_search() {
  search_open_ = false;
  search_.clear();
  search_cursor_ = search_anchor_ = 0;
  search_scroll_x_ = 0;
  search_dragging_ = false;
  search_hits_.clear();
  search_hits_dirty_ = true;
  search_cur_ = -1;
  scroll_back_ = 0;
}

void Terminal::search_selection(size_t& begin, size_t& end) const {
  begin = std::min(search_cursor_, search_anchor_);
  end = std::max(search_cursor_, search_anchor_);
}

void Terminal::search_move(size_t pos, bool selecting) {
  search_cursor_ = std::min(pos, search_.size());
  if (!selecting) search_anchor_ = search_cursor_;
}

void Terminal::search_replace_selection(std::string_view text) {
  size_t begin = 0;
  size_t end = 0;
  search_selection(begin, end);
  std::string clean;
  clean.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\r' || text[i] == '\n') {
      if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') ++i;
      clean.push_back(' ');
    } else {
      clean.push_back(text[i]);
    }
  }
  search_.replace(begin, end - begin, clean);
  search_cursor_ = search_anchor_ = begin + clean.size();
  search_hits_dirty_ = true;
  search_cur_ = -1;
}

void Terminal::search_text(std::string_view s) {
  search_replace_selection(s);
}

void Terminal::rebuild_search_hits() {
  if (!search_hits_dirty_) return;
  search_hits_dirty_ = false;
  search_hits_.clear();
  if (search_.empty()) return;
  for (size_t i = 0; i < lines_.size(); ++i)
    if (lines_[i].find(search_) != std::string::npos)
      search_hits_.push_back(static_cast<int>(i));
  if (search_cur_ >= static_cast<int>(search_hits_.size())) search_cur_ = -1;
}

void Terminal::jump_to_match(bool previous) {
  // 空串在每行都能命中，但不能因此把视口跳到缓冲区开头。
  rebuild_search_hits();
  if (search_hits_.empty()) {
    search_cur_ = -1;
    scroll_back_ = 0;
    return;
  }
  const int count = static_cast<int>(search_hits_.size());
  if (previous)
    search_cur_ = search_cur_ < 0 ? count - 1 : (search_cur_ + count - 1) % count;
  else
    search_cur_ = (search_cur_ + 1) % count;
  const int total = static_cast<int>(lines_.size());
  scroll_back_ = std::max(0, total - 1 - search_hits_[static_cast<size_t>(search_cur_)]);
}

bool Terminal::search_key(const KeyEvent& ev) {
  if (!search_open_) return false;
  if (ev.key == Key::Escape) {
    close_search();
    return true;
  }
  if (ev.key == Key::Enter) {
    jump_to_match(ev.shift);
    return true;
  }
  size_t begin = 0;
  size_t end = 0;
  search_selection(begin, end);
  const bool selected = begin < end;
  if (ev.ctrl && ev.code != 0) {
    const char c = ev.code;
    if (c == 'a') {
      search_anchor_ = 0;
      search_cursor_ = search_.size();
    } else if (c == 'c') {
      if (selected && clipboard_) clipboard_->set(search_.substr(begin, end - begin));
    } else if (c == 'x') {
      if (selected && clipboard_) clipboard_->set(search_.substr(begin, end - begin));
      if (selected) search_replace_selection({});
    } else if (c == 'v') {
      if (clipboard_) search_replace_selection(clipboard_->get());
    }
    return true;
  }
  switch (ev.key) {
    case Key::Left:
      search_move(selected && !ev.shift ? begin : core::prev_codepoint(search_, search_cursor_),
                  ev.shift);
      return true;
    case Key::Right:
      search_move(selected && !ev.shift ? end : core::next_codepoint(search_, search_cursor_),
                  ev.shift);
      return true;
    case Key::Home:
      search_move(0, ev.shift);
      return true;
    case Key::End:
      search_move(search_.size(), ev.shift);
      return true;
    case Key::Backspace:
      if (selected) {
        search_replace_selection({});
      } else if (search_cursor_ > 0) {
        search_anchor_ = core::prev_codepoint(search_, search_cursor_);
        search_replace_selection({});
      }
      jump_to_match();
      return true;
    case Key::Delete:
      if (selected) {
        search_replace_selection({});
      } else if (search_cursor_ < search_.size()) {
        search_anchor_ = core::next_codepoint(search_, search_cursor_);
        search_replace_selection({});
      }
      jump_to_match();
      return true;
    default:
      return true;  // 搜索框吞掉其余按键，别漏给 shell
  }
}

int Terminal::viewport_bottom() const {
  return std::max(0, static_cast<int>(lines_.size()) - scroll_back_);
}

int Terminal::viewport_first() const {
  const int visible = std::max(1, static_cast<int>((area_.h - header_h_) / lh_));
  return std::max(0, viewport_bottom() - (visible - 1));
}

void Terminal::row_col_at(double x, double y, int& row, size_t& col) const {
  const int total = static_cast<int>(lines_.size());
  const int first = viewport_first();
  const int idx = first + static_cast<int>(std::max(0.0, (y - (area_.y + header_h_ + kPadY)) / lh_));
  row = std::clamp(idx, 0, std::max(0, total - 1));
  col = 0;
  if (row >= total) return;
  const std::string& line = lines_[static_cast<size_t>(row)];
  const double offset = x - (area_.x + kPadX);
  double left = 0;
  for (size_t i = 0; i < line.size();) {
    const size_t next = core::next_codepoint(line, i);
    const double width = core::utf8_wide(line, i) ? adv_wide_ : adv_;
    if (offset < left + width / 2) {
      col = i;
      return;
    }
    left += width;
    i = next;
    col = i;
  }
}

size_t Terminal::search_offset_at(double x) const {
  const double bx = area_.right() - 240 - 12 + 10;
  const double offset = x - bx + search_scroll_x_;
  if (offset <= 0) return 0;
  double left = 0;
  for (size_t i = 0; i < search_.size();) {
    const size_t next = core::next_codepoint(search_, i);
    const double width = core::utf8_wide(search_, i) ? adv_wide_ : adv_;
    if (offset < left + width / 2) return i;
    left += width;
    i = next;
  }
  return search_.size();
}

bool Terminal::mouse_down(double x, double y, bool shift) {
  if (!visible_) return false;
  const Rect search_box{area_.right() - 240 - 12, area_.y + 8, 240, lh_ + 10};
  if (search_open_ && x >= search_box.x && x < search_box.right() && y >= search_box.y &&
      y < search_box.bottom()) {
    const size_t pos = search_offset_at(x);
    if (!shift) search_anchor_ = pos;
    search_cursor_ = pos;
    search_dragging_ = true;
    clear_selection();
    return true;
  }
  if (y < area_.y + header_h_) return false;
  row_col_at(x, y, sel_row0_, sel_col0_);
  sel_row1_ = sel_row0_;
  sel_col1_ = sel_col0_;
  selecting_ = true;
  return true;
}

void Terminal::mouse_move(double x, double y) {
  if (search_dragging_) {
    search_cursor_ = search_offset_at(x);
    return;
  }
  if (!selecting_) return;
  row_col_at(x, y, sel_row1_, sel_col1_);
}

std::string Terminal::selection_text() const {
  if (!has_selection()) return {};
  int r0 = sel_row0_, r1 = sel_row1_;
  size_t c0 = sel_col0_, c1 = sel_col1_;
  if (r0 > r1 || (r0 == r1 && c0 > c1)) {
    std::swap(r0, r1);
    std::swap(c0, c1);
  }
  std::string out;
  for (int r = r0; r <= r1 && r < static_cast<int>(lines_.size()); ++r) {
    const std::string& line = lines_[static_cast<size_t>(r)];
    const size_t a = std::min(c0, line.size());
    const size_t b = std::min(c1, line.size());
    if (a < b) out += line.substr(a, b - a);
    if (r < r1) out += '\n';
  }
  return out;
}

void Terminal::draw(Painter& p, const Theme& t) {
  if (!visible_) return;
  p.fill(area_, t.panel);
  p.fill(Rect{area_.x, area_.y, area_.w, 1}, t.hairline);

  if (header_h_ > 0) {
    const double hb = area_.y + (header_h_ - lh_) / 2 + asc_;
    p.text(area_.x + 14, hb, "终端", t.text_secondary);
    const std::string status = running_ ? "运行中" : "已退出";
    p.text(area_.right() - 18 - p.text_width(status), hb, status,
           running_ ? t.accent : t.text_tertiary);
  }

  rebuild_search_hits();
  p.save();
  p.clip(Rect{area_.x, area_.y + header_h_, area_.w, std::max(0.0, area_.h - header_h_)});
  const int visible = static_cast<int>((area_.h - header_h_ - kPadY) / lh_);
  const int total = static_cast<int>(lines_.size());
  const int bottom = std::max(0, total - scroll_back_);  // 视口最后一行（不含 cur_）
  const int first = std::max(0, bottom - (visible - 1));
  double y = area_.y + header_h_ + kPadY;
  for (int i = first; i < bottom && i < first + visible; ++i) {
    if (std::binary_search(search_hits_.begin(), search_hits_.end(), i)) {
      p.fill(Rect{area_.x, y, area_.w, lh_}, t.accent.with_alpha(0.18));
    }
    if (has_selection()) {
      int r0 = std::min(sel_row0_, sel_row1_), r1 = std::max(sel_row0_, sel_row1_);
      // 反着选时起止列也要跟着换
      size_t c0 = sel_col0_, c1 = sel_col1_;
      if (sel_row0_ > sel_row1_ || (sel_row0_ == sel_row1_ && sel_col0_ > sel_col1_)) std::swap(c0, c1);
      if (i >= r0 && i <= r1) {
        const std::string& ln = lines_[static_cast<size_t>(i)];
        const size_t a = (i == r0) ? std::min(c0, ln.size()) : 0;
        const size_t b = (i == r1) ? std::min(c1, ln.size()) : ln.size();
        const double x1 = area_.x + kPadX + text_width(ln, a, area_.w);
        const double x2 = area_.x + kPadX + text_width(ln, b, area_.w);
        if (x2 > x1) p.fill(Rect{x1, y, x2 - x1, lh_}, t.selection);
      }
    }
    const size_t idx = static_cast<size_t>(i);
    static const std::vector<uint8_t> kNoColor;
    draw_row(p, lines_[idx], idx < colors_.size() ? colors_[idx] : kNoColor, y, t);
    y += lh_;
  }
  if (scroll_back_ == 0 && y + lh_ <= area_.bottom()) {
    const double available = std::max(0.0, area_.w - kPadX);
    const double width = text_width(cur_, col_, available);
    if (width < available) {
      const double cx = area_.x + kPadX + width;
      // 光标先画底，字符压在它上面，中文和制表符都不会把光标挤歪
      p.fill(Rect{cx, y + 1, std::max(2.0, adv_ * 0.55), lh_ - 2}, t.accent.with_alpha(0.55));
    }
    draw_row(p, cur_, cur_colors_, y, t);
  }
  p.restore();

  // 搜索框：浮在终端右上角
  if (search_open_) {
    const double sw = 240;
    const double sh = lh_ + 10;
    const Rect box{area_.right() - sw - 12, area_.y + 8, sw, sh};
    p.fill(box, t.elevated);
    p.frame(box, t.accent, 1);
    const double bx = box.x + 10;
    const double by = box.y + (box.h - lh_) / 2 + asc_;
    const size_t hits = search_hits_.size();
    const std::string count = hits > 0 ? std::to_string(search_cur_ + 1) + "/" + std::to_string(hits)
                                       : "无匹配";
    const double reserved = search_.empty() ? 0 : std::max(48.0, text_width(count, count.size()) + 8);
    const double available = std::max(0.0, box.w - 20 - reserved);
    const double caret_offset = text_width(search_, search_cursor_);
    if (available > 4) {
      if (caret_offset - search_scroll_x_ > available - 4)
        search_scroll_x_ = caret_offset - available + 4;
      if (caret_offset < search_scroll_x_) search_scroll_x_ = caret_offset;
    }
    search_scroll_x_ = std::max(0.0, search_scroll_x_);
    p.save();
    p.clip(Rect{bx - 2, box.y + 2, available, box.h - 4});
    size_t begin = 0;
    size_t end = 0;
    search_selection(begin, end);
    if (begin < end) {
      const double x0 = bx - search_scroll_x_ + text_width(search_, begin);
      const double x1 = bx - search_scroll_x_ + text_width(search_, end);
      p.fill(Rect{x0, box.y + 3, x1 - x0, box.h - 6}, t.selection);
    }
    p.text(bx - search_scroll_x_, by, search_.empty() ? "搜索…" : search_,
           search_.empty() ? t.text_tertiary : t.text_primary);
    const double caret = bx + caret_offset - search_scroll_x_;
    p.fill(Rect{caret, box.y + 4, 1.5, box.h - 8}, t.accent);
    p.restore();
    if (!search_.empty())
      p.text(box.right() - 10 - p.text_width(count), by, count,
             hits > 0 ? t.text_secondary : t.text_tertiary);
  }
}

}  // namespace ui
