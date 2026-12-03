#include "ui/terminal.h"

#include <algorithm>

#include <cstddef>

namespace ui {

void Terminal::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void Terminal::push_line() {
  lines_.push_back(cur_);
  cur_.clear();
  col_ = 0;
}

void Terminal::trim() {
  constexpr size_t kMaxLines = 5000;
  if (lines_.size() <= kMaxLines) return;
  lines_.erase(lines_.begin(), lines_.begin() + static_cast<std::ptrdiff_t>(lines_.size() - kMaxLines));
}

void Terminal::clear() {
  lines_.clear();
  cur_.clear();
  col_ = 0;
}

void Terminal::feed(std::string_view bytes) {
  for (size_t i = 0; i < bytes.size(); ++i) {
    const char c = bytes[i];
    if (c == '\033') {
      if (i + 1 < bytes.size() && bytes[i + 1] == '[') {
        size_t j = i + 2;
        long num = 0;
        while (j < bytes.size() && bytes[j] >= '0' && bytes[j] <= '9') {
          num = num * 10 + (bytes[j] - '0');
          ++j;
        }
        if (j < bytes.size()) {
          const char fin = bytes[j];
          if (fin == 'K') {
            // 清掉光标之后的字符
            if (col_ < cur_.size()) cur_.resize(col_);
          } else if (fin == 'J' && num == 2) {
            clear();
          } else if (fin == 'H') {
            col_ = 0;
          }
        }
        i = j;
        continue;
      }
      if (i + 1 < bytes.size() && bytes[i + 1] == ']') {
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
    if (col_ < cur_.size())
      cur_[col_] = c;
    else
      cur_.push_back(c);
    ++col_;
  }
  trim();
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
  const int idx = first + static_cast<int>(std::max(0.0, (y - (area_.y + header_h_)) / lh_));
  row = std::clamp(idx, 0, std::max(0, total - 1));
  col = static_cast<size_t>(std::max(0.0, (x - (area_.x + 14)) / adv_ + 0.5));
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
  const int visible = static_cast<int>((area_.h - header_h_) / lh_);
  const int total = static_cast<int>(lines_.size());
  const int bottom = std::max(0, total - scroll_back_);  // 视口最后一行（不含 cur_）
  const int first = std::max(0, bottom - (visible - 1));
  double y = area_.y + header_h_;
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
        const double x1 = area_.x + 14 + static_cast<double>(a) * adv_;
        const double x2 = area_.x + 14 + static_cast<double>(b) * adv_;
        if (x2 > x1) p.fill(Rect{x1, y, x2 - x1, lh_}, t.selection);
      }
    }
    p.text(area_.x + 14, y + asc_, lines_[static_cast<size_t>(i)], t.text_primary.with_alpha(0.9));
    y += lh_;
  }
  if (scroll_back_ == 0 && y + lh_ <= area_.bottom()) {
    p.text(area_.x + 14, y + asc_, cur_, t.text_primary);
    // 光标
    const double cx = area_.x + 14 + static_cast<double>(col_) * adv_;
    p.fill(Rect{cx, y + 2, std::max(1.0, adv_ * 0.12), lh_ - 4}, t.accent);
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
