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
  int first = std::max(0, total - (visible - 1));
  double y = area_.y + header_h_;
  for (int i = first; i < total && i < first + visible; ++i) {
    p.text(area_.x + 14, y + asc_, lines_[static_cast<size_t>(i)], t.text_primary.with_alpha(0.9));
    y += lh_;
  }
  if (y + lh_ <= area_.bottom()) {
    p.text(area_.x + 14, y + asc_, cur_, t.text_primary);
    // 光标
    const double cx = area_.x + 14 + static_cast<double>(col_) * adv_;
    p.fill(Rect{cx, y + 2, std::max(1.0, adv_ * 0.12), lh_ - 4}, t.accent);
  }
  p.restore();
}

}  // namespace ui
