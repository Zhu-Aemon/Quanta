#include "ui/terminal.h"

#include <algorithm>
#include <cstddef>
#include <cstdlib>

#include "core/text.h"

namespace ui {

namespace {

// xterm 256 色：0-15 是标准 ANSI 调色板，16-231 是 6×6×6 立方，232-255 是灰阶
Color term_color(uint8_t idx) {
  static const uint32_t kBase[16] = {
      0x1e1e1e, 0xcd3131, 0x0dbc79, 0xe5e510, 0x2472c8, 0xbc3fbc, 0x11a8cd, 0xe5e5e5,
      0x666666, 0xf14c4c, 0x23d18b, 0xf5f543, 0x3b8eea, 0xd670d6, 0x29b8db, 0xffffff};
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

}  // namespace

void Terminal::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void Terminal::push_line() {
  lines_.push_back(cur_);
  colors_.push_back(cur_colors_);
  cur_.clear();
  cur_colors_.clear();
  col_ = 0;
}

void Terminal::trim() {
  constexpr size_t kMaxLines = 5000;
  if (lines_.size() <= kMaxLines) return;
  const size_t drop = lines_.size() - kMaxLines;
  lines_.erase(lines_.begin(), lines_.begin() + static_cast<std::ptrdiff_t>(drop));
  if (colors_.size() >= drop)
    colors_.erase(colors_.begin(), colors_.begin() + static_cast<std::ptrdiff_t>(drop));
}

void Terminal::clear() {
  lines_.clear();
  colors_.clear();
  cur_.clear();
  cur_colors_.clear();
  col_ = 0;
}

void Terminal::feed(std::string_view bytes) {
  for (size_t i = 0; i < bytes.size(); ++i) {
    const char c = bytes[i];
    if (c == '\033') {
      if (i + 1 < bytes.size() && bytes[i + 1] == '[') {
        // CSI：一直扫到 0x40-0x7e 的终结符，中间允许 '?' ';' ':' 这类参数
        size_t j = i + 2;
        std::string params;
        while (j < bytes.size() && !(static_cast<unsigned char>(bytes[j]) >= 0x40 &&
                                     static_cast<unsigned char>(bytes[j]) <= 0x7e)) {
          params.push_back(bytes[j]);
          ++j;
        }
        if (j < bytes.size()) {
          apply_csi(params, bytes[j]);
          i = j;
        } else {
          i = bytes.size();
        }
        continue;
      }
      if (i + 1 < bytes.size() && bytes[i + 1] == ']') {
        // OSC：标题、超链接一类，整段忽略到 BEL 或 ST
        size_t j = i + 2;
        while (j < bytes.size() && bytes[j] != '\007' && bytes[j] != '\033') ++j;
        if (j < bytes.size() && bytes[j] == '\033') ++j;
        i = j;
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
      if (col_ > 0) --col_;
      continue;
    }
    if (c == '\007') continue;
    const uint8_t color = fg_;
    if (col_ < cur_.size()) {
      // 从中间重写时把后半行截掉：ConPTY 的提示符有时不带 \r，光标停在行首，
      // 逐字替换会把提示符尾巴留在屏幕上（"echo hita\\samples>"）。
      cur_.resize(col_);
      if (col_ < cur_colors_.size()) cur_colors_.resize(col_);
    }
    cur_.push_back(c);
    cur_colors_.push_back(color);
    ++col_;
  }
  trim();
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
    if (col_ < cur_.size()) {
      cur_.resize(col_);
      if (col_ < cur_colors_.size()) cur_colors_.resize(col_);
    }
  } else if (fin == 'J') {
    if (num == 2 || num == 3) clear();
  } else if (fin == 'G') {
    // CHA：把光标移到当前行的第 num 列（ConPTY 画提示符时会用）。
    col_ = num > 0 ? static_cast<size_t>(num - 1) : 0;
  } else if (fin == 'H' || fin == 'f') {
    // CUP：参数是 "行;列"，这里只关心列；行由 push_line 维护。
    const size_t semi = params.find(';');
    const long column = semi == std::string::npos ? 1 : std::strtol(params.c_str() + semi + 1, nullptr, 10);
    col_ = column > 0 ? static_cast<size_t>(column - 1) : 0;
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
  double x = area_.x + kPadX;
  size_t i = 0;
  while (i < s.size()) {
    const uint8_t c = has_color ? cs[i] : 0;
    size_t j = i;
    double w = 0;
    while (j < s.size() && (has_color ? cs[j] : 0) == c) {
      const unsigned char lead = static_cast<unsigned char>(s[j]);
      w += core::utf8_wide(s, j) ? adv_wide_ : adv_;
      j += std::max<size_t>(1, core::utf8_len(lead));
    }
    p.text(x, y + asc_, std::string_view(s).substr(i, j - i), c == 0 ? def : term_color(c));
    x += w;
    i = j;
  }
}

double Terminal::text_width(const std::string& s, size_t n) const {
  n = std::min(n, s.size());
  double w = 0;
  for (size_t i = 0; i < n;) {
    const unsigned char lead = static_cast<unsigned char>(s[i]);
    const size_t len = std::max<size_t>(1, core::utf8_len(lead));
    w += core::utf8_wide(s, i) ? adv_wide_ : adv_;
    i += len;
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
  search_cur_ = -1;
  scroll_back_ = 0;
}

void Terminal::close_search() {
  search_open_ = false;
  search_.clear();
  search_cur_ = -1;
  scroll_back_ = 0;
}

void Terminal::search_text(std::string_view s) { search_ += std::string(s); }

void Terminal::jump_to_match() {
  std::vector<int> hits;
  for (size_t i = 0; i < lines_.size(); ++i) {
    if (lines_[i].find(search_) != std::string::npos) hits.push_back(static_cast<int>(i));
  }
  if (hits.empty()) {
    search_cur_ = -1;
    scroll_back_ = 0;
    return;
  }
  search_cur_ = (search_cur_ + 1) % static_cast<int>(hits.size());
  const int total = static_cast<int>(lines_.size());
  scroll_back_ = std::max(0, total - 1 - hits[static_cast<size_t>(search_cur_)]);
}

bool Terminal::search_key(const KeyEvent& ev) {
  if (!search_open_) return false;
  if (ev.key == Key::Escape) {
    close_search();
    return true;
  }
  if (ev.key == Key::Enter) {
    jump_to_match();
    return true;
  }
  if (ev.key == Key::Backspace) {
    if (!search_.empty()) search_.pop_back();
    search_cur_ = -1;
    jump_to_match();
    return true;
  }
  return true;  // 搜索框吞掉其余按键，别漏给 shell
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
  col = static_cast<size_t>(std::max(0.0, (x - (area_.x + kPadX)) / adv_ + 0.5));
  if (row < total) col = std::min(col, lines_[static_cast<size_t>(row)].size());
}

bool Terminal::mouse_down(double x, double y) {
  if (!visible_ || y < area_.y + header_h_) return false;
  row_col_at(x, y, sel_row0_, sel_col0_);
  sel_row1_ = sel_row0_;
  sel_col1_ = sel_col0_;
  selecting_ = true;
  return true;
}

void Terminal::mouse_move(double x, double y) {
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

  p.save();
  p.clip(Rect{area_.x, area_.y + header_h_, area_.w, std::max(0.0, area_.h - header_h_)});
  const int visible = static_cast<int>((area_.h - header_h_ - kPadY) / lh_);
  const int total = static_cast<int>(lines_.size());
  const int bottom = std::max(0, total - scroll_back_);  // 视口最后一行（不含 cur_）
  const int first = std::max(0, bottom - (visible - 1));
  double y = area_.y + header_h_ + kPadY;
  for (int i = first; i < bottom && i < first + visible; ++i) {
    if (!search_.empty() && lines_[static_cast<size_t>(i)].find(search_) != std::string::npos) {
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
        const double x1 = area_.x + kPadX + text_width(ln, a);
        const double x2 = area_.x + kPadX + text_width(ln, b);
        if (x2 > x1) p.fill(Rect{x1, y, x2 - x1, lh_}, t.selection);
      }
    }
    const size_t idx = static_cast<size_t>(i);
    static const std::vector<uint8_t> kNoColor;
    draw_row(p, lines_[idx], idx < colors_.size() ? colors_[idx] : kNoColor, y, t);
    y += lh_;
  }
  if (scroll_back_ == 0 && y + lh_ <= area_.bottom()) {
    const double cx = area_.x + kPadX + text_width(cur_, col_);
    // 光标先画底，字符压在它上面，中文和制表符都不会把光标挤歪
    p.fill(Rect{cx, y + 1, std::max(2.0, adv_ * 0.55), lh_ - 2}, t.accent.with_alpha(0.55));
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
    p.text(bx, by, search_.empty() ? "搜索…" : search_,
           search_.empty() ? t.text_tertiary : t.text_primary);
    if (!search_.empty()) {
      int hits = 0;
      for (const auto& ln : lines_)
        if (ln.find(search_) != std::string::npos) ++hits;
      const std::string count = hits > 0 ? std::to_string(search_cur_ + 1) + "/" + std::to_string(hits)
                                         : "无匹配";
      p.text(box.right() - 10 - p.text_width(count), by, count,
             hits > 0 ? t.text_secondary : t.text_tertiary);
    }
  }
}

}  // namespace ui
