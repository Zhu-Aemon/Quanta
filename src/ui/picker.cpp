#include "ui/picker.h"

#include <algorithm>
#include <cctype>
#include <cmath>

#include "core/text.h"
#include "ui/clipboard.h"

namespace ui {

namespace {

constexpr int kDefaultMaxRows = 12;

int lower(int c) { return std::tolower(c); }

/// 子序列匹配：needle 的字符按顺序出现在 hay 里即命中，连续和词首加分。
bool fuzzy(const std::string& hay, const std::string& needle, long& score) {
  score = 0;
  if (needle.empty()) return true;
  size_t h = 0;
  size_t prev = std::string::npos;
  for (const char nc : needle) {
    const int c = lower(static_cast<unsigned char>(nc));
    size_t found = std::string::npos;
    for (size_t i = h; i < hay.size(); ++i) {
      if (lower(static_cast<unsigned char>(hay[i])) == c) {
        found = i;
        break;
      }
    }
    if (found == std::string::npos) return false;
    score += 1;
    if (prev != std::string::npos && found == prev + 1) score += 6;
    if (found == 0) {
      score += 6;
    } else {
      const char b = hay[found - 1];
      if (b == '/' || b == '\\' || b == '_' || b == '-' || b == ' ' || b == '.') score += 4;
    }
    prev = found;
    h = found + 1;
  }
  score -= static_cast<long>(hay.size() / 10);  // 越短越靠前
  return true;
}

}  // namespace

void Picker::open(std::string title, std::vector<Item> items) {
  active_ = true;
  submit_ = nullptr;  // 上一次的提交模式和提示都不带进来
  allow_empty_submit_ = false;
  on_query_ = nullptr;
  prefix_chars_.clear();
  prompt_.clear();
  title_ = std::move(title);
  items_ = std::move(items);
  query_.clear();
  cursor_ = 0;
  anchor_ = 0;
  dragging_ = false;
  input_scroll_ = 0;
  selected_ = 0;
  scroll_.pos = 0;
  ++scroll_.rev;
  hot_ = -1;
  last_mouse_x_ = -1.0;
  last_mouse_y_ = -1.0;
  refilter();
}

void Picker::close() {
  active_ = false;
  dragging_ = false;
  hot_ = -1;
  last_mouse_x_ = -1.0;
  last_mouse_y_ = -1.0;
  query_.clear();
  cursor_ = 0;
  anchor_ = 0;
  hits_.clear();
  items_.clear();
}

void Picker::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

double Picker::row_h() const {
  return lh_ <= 21.0 ? 30.0 : std::round(lh_ + 13.0);
}

double Picker::input_h() const {
  return std::max(46.0, std::round(lh_ + 24.0));
}

double Picker::box_w() const {
  return lh_ <= 21.0 ? 720.0 : std::round(lh_ * 31.0);
}

int Picker::max_rows() const {
  if (area_.h <= 0) return kDefaultMaxRows;
  const double avail = std::max(row_h(), area_.h - input_h() - 96.0);
  return std::clamp(static_cast<int>(avail / row_h()), 4, kDefaultMaxRows);
}

double Picker::measure(std::string_view text) const {
  double width = 0;
  for (size_t i = 0; i < text.size();) {
    const unsigned char lead = static_cast<unsigned char>(text[i]);
    width += core::utf8_wide(text, i) ? adv_wide_ : adv_;
    i += std::max<size_t>(1, core::utf8_len(lead));
  }
  return width;
}

bool Picker::caret_view_rect(double& x, double& y, double& h) const {
  if (!active_) return false;
  const Rect b = box();
  const double qx = b.x + 18 + measure(title_) + 12;
  const std::string shown = needle();
  const size_t prefix = query_.size() - shown.size();
  const size_t pos = cursor_ <= prefix ? 0 : std::min(cursor_ - prefix, shown.size());
  const double caret = measure(std::string_view(shown).substr(0, pos));
  const double view_w = std::max(1.0, b.w - (qx - b.x) - 22);
  double scroll = input_scroll_;
  if (caret < scroll) scroll = caret;
  if (caret > scroll + view_w - 2) scroll = caret - view_w + 2;
  scroll = std::clamp(scroll, 0.0, std::max(0.0, measure(shown) - view_w + 2));
  x = qx - scroll + caret + 1;
  y = b.y + 11;
  h = input_h() - 22;
  return true;
}

void Picker::selection_range(size_t& begin, size_t& end) const {
  begin = std::min(cursor_, anchor_);
  end = std::max(cursor_, anchor_);
}

std::string Picker::selected_text() const {
  size_t begin = 0;
  size_t end = 0;
  selection_range(begin, end);
  return query_.substr(begin, end - begin);
}

void Picker::replace_selection(std::string_view text) {
  size_t begin = 0;
  size_t end = 0;
  selection_range(begin, end);
  query_.replace(begin, end - begin, text);
  cursor_ = begin + text.size();
  anchor_ = cursor_;
}

void Picker::move_cursor(size_t pos, bool selecting) {
  cursor_ = std::min(pos, query_.size());
  if (!selecting) anchor_ = cursor_;
}

std::string Picker::needle() const {
  if (!query_.empty() && query_.front() != 0 &&
      prefix_chars_.find(query_.front()) != std::string::npos)
    return query_.substr(1);
  return query_;
}

void Picker::set_items(std::vector<Item> items) {
  items_ = std::move(items);
  refilter();
}

void Picker::query_changed() {
  refilter();
  if (on_query_) on_query_(query_);
}

void Picker::refilter() {
  std::vector<std::pair<long, size_t>> scored;
  scored.reserve(items_.size());
  const std::string q = needle();
  for (size_t i = 0; i < items_.size(); ++i) {
    long score = 0;
    if (fuzzy(items_[i].label, q, score)) {
      scored.emplace_back(score, i);
    } else if (!items_[i].detail.empty() && fuzzy(items_[i].detail, q, score)) {
      scored.emplace_back(score - 3, i);  // 只在说明里命中的排后面
    }
  }
  std::stable_sort(scored.begin(), scored.end(),
                   [](const auto& a, const auto& b) { return a.first > b.first; });
  hits_.clear();
  hits_.reserve(scored.size());
  for (const auto& s : scored) hits_.push_back(s.second);
  selected_ = 0;
  scroll_.pos = 0;
  ++scroll_.rev;
  hot_ = -1;
}

Rect Picker::box() const {
  const double rh = row_h();
  const double ih = input_h();
  const double bw = box_w();
  const int rows = std::min<int>(max_rows(), static_cast<int>(hits_.size()));
  const double height = ih + 8 + std::max(1, rows) * rh + 8;
  const double width = area_.w > 28 ? std::min(bw, area_.w - 24) : bw;
  double x = area_.x + (area_.w - width) / 2;
  if (x < area_.x + 12) x = area_.x + 12;
  return Rect{x, area_.y + 44, width, height};
}

int Picker::row_at(double y) const {
  const Rect b = box();
  const double rh = row_h();
  const double top = b.y + input_h() + 8;
  const int visible = std::min<int>(max_rows(), static_cast<int>(hits_.size()));
  if (y < top || y >= top + visible * rh) return -1;
  return scroll_.hit_row(y - top, rh, static_cast<int>(hits_.size()));
}

int Picker::row_at(double x, double y) const {
  const Rect b = box();
  if (x < b.x || x > b.right()) return -1;
  return row_at(y);
}

void Picker::draw(Painter& p, const Theme& t) {
  if (!active_) return;
  UiFontScope ui_font(p);
  const Rect b = box();
  const double rh = row_h();
  const double ih = input_h();
  const int mr = max_rows();
  draw_soft_shadow(p, b, 10);
  p.fill_rounded(b, 10, t.elevated);
  p.frame_rounded(b, 10, t.border, 1);

  // 内嵌微凹搜索框，增强面板的现代纵深层次与可输入聚焦感
  const Rect input_pill{b.x + 10, b.y + 7, b.w - 20, ih - 14};
  p.fill_rounded(input_pill, 7, t.window);
  p.frame_rounded(input_pill, 7, t.border, 1);

  // 输入行：左侧是模式名，右侧是输入的查询串和竖线光标
  const double in_y = b.y + (ih - lh_) / 2 + asc_;
  double x = b.x + 18;
  p.text(x, in_y, title_, t.accent);
  x += p.text_width(title_) + 12;
  const double qx = x;
  p.save();
  const Rect clip{qx, b.y + 8, std::max(1.0, b.w - (qx - b.x) - 20), ih - 16};
  p.clip(clip);
  const std::string shown = needle();
  const size_t prefix = query_.size() - shown.size();
  const auto shown_pos = [&](size_t pos) {
    return pos <= prefix ? 0 : std::min(pos - prefix, shown.size());
  };
  const std::string_view text = shown;
  const double caret = p.text_width(text.substr(0, shown_pos(cursor_)));
  const double view_w = std::max(1.0, clip.w - 2);
  if (caret < input_scroll_) input_scroll_ = caret;
  if (caret > input_scroll_ + view_w - 2) input_scroll_ = caret - view_w + 2;
  input_scroll_ =
      std::clamp(input_scroll_, 0.0, std::max(0.0, p.text_width(shown) - view_w + 2));
  const double text_x = qx - input_scroll_;
  if (has_selection()) {
    size_t begin = 0;
    size_t end = 0;
    selection_range(begin, end);
    begin = shown_pos(begin);
    end = shown_pos(end);
    const double sx = text_x + p.text_width(text.substr(0, begin));
    p.fill(Rect{sx, b.y + 11, p.text_width(text.substr(begin, end - begin)), ih - 22},
           t.selection);
  }
  p.text(text_x, in_y, shown, t.text_primary);
  p.fill(Rect{text_x + caret + 1, b.y + 12, 1.5, ih - 24}, t.accent);
  p.restore();
  p.fill(Rect{b.x + 1, b.y + ih, b.w - 2, 1}, t.hairline);

  const int total = static_cast<int>(hits_.size());
  const int visible = std::min<int>(mr, total);
  if (hits_.empty()) {
    p.text(b.x + 18, b.y + ih + 8 + (rh - lh_) / 2 + asc_,
           items_.empty() ? (prompt_.empty() ? "输入关键字后回车" : prompt_) : "没有匹配项",
           t.text_tertiary);
    return;
  }
  scroll_.clamp(total, static_cast<double>(visible));
  const bool need_scroll = total > visible;
  const double scroll_pad = need_scroll ? 12.0 : 0.0;
  const double top = b.y + ih + 8;
  const double list_h = visible * rh;
  if (need_scroll) {
    const double track_x = b.right() - 8;
    const double track_y = top + 2;
    const double track_h = std::max(1.0, list_h - 4);
    const double thumb_h =
        std::max(18.0, track_h * static_cast<double>(visible) / static_cast<double>(total));
    const double frac = scroll_.ratio(total, static_cast<double>(visible));
    p.fill_rounded(Rect{track_x, track_y, 3, track_h}, 1.5, t.text_tertiary.with_alpha(0.12));
    p.fill_rounded(Rect{track_x, track_y + (track_h - thumb_h) * frac, 3, thumb_h}, 1.5,
                   t.text_tertiary.with_alpha(0.45));
  }
  const int first = scroll_.first_row(total);
  const int end = scroll_.end_row(total, static_cast<double>(visible));
  const double frac_y = scroll_.frac_y(rh);
  p.save();
  p.clip(Rect{b.x + 1, top, b.w - 2 - scroll_pad, list_h});
  for (int abs_row = first; abs_row < end; ++abs_row) {
    const size_t index = hits_[static_cast<size_t>(abs_row)];
    const double ry = top + (abs_row - first) * rh - frac_y;
    if (abs_row == hot_ && abs_row != selected_) {
      p.fill_rounded(Rect{b.x + 8, ry + 1, b.w - 16 - scroll_pad, rh - 2}, 6, ui_hover(t));
    }
    if (abs_row == selected_) {
      p.fill_rounded(Rect{b.x + 8, ry + 1, b.w - 16 - scroll_pad, rh - 2}, 6,
                     ui_active_row(t));
    }
    const Item& item = items_[index];
    const double baseline = ry + (rh - lh_) / 2 + asc_;
    double label_w = b.w - 36 - scroll_pad;
    if (!item.detail.empty()) {
      const double dw = p.text_width(item.detail);
      label_w = std::max(20.0, label_w - dw - 24);
      p.text(b.x + b.w - 18 - scroll_pad - dw, baseline, item.detail,
             (abs_row == selected_) ? t.text_primary : t.text_tertiary);
    }
    p.save();
    p.clip(Rect{b.x + 16, ry, label_w, rh});
    p.text(b.x + 18, baseline, item.label, t.text_primary);
    p.restore();
  }
  p.restore();
}

bool Picker::key(const KeyEvent& ev) {
  if (!active_) return false;
  if (ev.ctrl && !ev.alt) {
    const char code = ev.code >= 'A' && ev.code <= 'Z' ? ev.code - 'A' + 'a' : ev.code;
    if (code == 'a') {
      anchor_ = 0;
      cursor_ = query_.size();
      return true;
    }
    if (code == 'c' || code == 'x') {
      if (clipboard_ && has_selection()) {
        clipboard_->set(selected_text());
        if (code == 'x') {
          replace_selection("");
          query_changed();
        }
      }
      return true;
    }
    if (code == 'v') {
      if (clipboard_) {
        const std::string pasted = clipboard_->get();
        std::string clean;
        clean.reserve(pasted.size());
        for (size_t i = 0; i < pasted.size(); ++i) {
          if (pasted[i] == '\r' || pasted[i] == '\n') {
            if (pasted[i] == '\r' && i + 1 < pasted.size() && pasted[i + 1] == '\n') ++i;
            clean.push_back(' ');
          } else {
            clean.push_back(pasted[i]);
          }
        }
        if (!clean.empty()) {
          replace_selection(clean);
          query_changed();
        }
      }
      return true;
    }
  }
  switch (ev.key) {
    case Key::Escape:
      close();
      return true;
    case Key::Enter: {
      if (submit_) {
        auto submit = submit_;
        const std::string q = query_;
        close();  // 提交型面板先收起，回调里要重开也没问题
        if ((!q.empty() || allow_empty_submit_) && submit) submit(q);
        return true;
      }
      std::function<void()> run;
      if (!hits_.empty() && selected_ >= 0 && selected_ < static_cast<int>(hits_.size()))
        run = items_[hits_[static_cast<size_t>(selected_)]].run;
      close();
      if (run) run();
      return true;
    }
    case Key::Up:
      hot_ = -1;
      if (selected_ > 0) --selected_;
      scroll_.ensure_visible(
          selected_, static_cast<int>(hits_.size()),
          static_cast<double>(std::min<int>(max_rows(), static_cast<int>(hits_.size()))));
      return true;
    case Key::Down:
      hot_ = -1;
      if (selected_ + 1 < static_cast<int>(hits_.size())) ++selected_;
      scroll_.ensure_visible(
          selected_, static_cast<int>(hits_.size()),
          static_cast<double>(std::min<int>(max_rows(), static_cast<int>(hits_.size()))));
      return true;
    case Key::PageUp:
      hot_ = -1;
      selected_ = std::max(0, selected_ - max_rows());
      scroll_.ensure_visible(
          selected_, static_cast<int>(hits_.size()),
          static_cast<double>(std::min<int>(max_rows(), static_cast<int>(hits_.size()))));
      return true;
    case Key::PageDown:
      hot_ = -1;
      if (!hits_.empty()) {
        const int mr = max_rows();
        selected_ = std::min<int>(static_cast<int>(hits_.size()) - 1, selected_ + mr);
        const double vis = static_cast<double>(std::min<int>(mr, static_cast<int>(hits_.size())));
        scroll_.ensure_visible(selected_, static_cast<int>(hits_.size()), vis);
      }
      return true;
    case Key::Left:
    case Key::Right:
    case Key::Home:
    case Key::End: {
      if (has_selection() && !ev.shift) {
        size_t begin = 0;
        size_t end = 0;
        selection_range(begin, end);
        if (ev.key == Key::Home)
          cursor_ = 0;
        else if (ev.key == Key::End)
          cursor_ = query_.size();
        else
          cursor_ = ev.key == Key::Left ? begin : end;
        anchor_ = cursor_;
        return true;
      }
      size_t target = cursor_;
      if (ev.key == Key::Home)
        target = 0;
      else if (ev.key == Key::End)
        target = query_.size();
      else if (ev.key == Key::Left)
        target = core::prev_codepoint(query_, target);
      else
        target = core::next_codepoint(query_, target);
      move_cursor(target, ev.shift);
      return true;
    }
    case Key::Backspace:
    case Key::Delete:
      if (has_selection()) {
        replace_selection("");
      } else if (ev.key == Key::Backspace && cursor_ > 0) {
        const size_t begin = core::prev_codepoint(query_, cursor_);
        query_.erase(begin, cursor_ - begin);
        cursor_ = begin;
        anchor_ = begin;
      } else if (ev.key == Key::Delete && cursor_ < query_.size()) {
        query_.erase(cursor_, core::next_codepoint(query_, cursor_) - cursor_);
      } else {
        return true;
      }
      query_changed();
      return true;
    default:
      return false;
  }
}

void Picker::scroll(double rows) {
  if (!active_ || hits_.empty() || rows == 0) return;
  hot_ = -1;
  last_mouse_x_ = -1.0;
  last_mouse_y_ = -1.0;
  const int total = static_cast<int>(hits_.size());
  const int visible = std::min<int>(max_rows(), total);
  scroll_.scroll_by(rows, total, static_cast<double>(visible));
}

void Picker::text(std::string_view s) {
  if (!active_ || s.empty()) return;
  replace_selection(s);
  query_changed();
}

size_t Picker::offset_at(double x) const {
  const Rect b = box();
  const double qx = b.x + 18 + measure(title_) + 12;
  const std::string shown = needle();
  const size_t prefix = query_.size() - shown.size();
  const double target = x - (qx - input_scroll_);
  double pen = 0;
  size_t pos = 0;
  while (pos < shown.size()) {
    const size_t next = core::next_codepoint(shown, pos);
    const double width = measure(std::string_view(shown).substr(pos, next - pos));
    if (target < pen + width / 2) return prefix + pos;
    pen += width;
    pos = next;
  }
  return query_.size();
}

bool Picker::mouse_move(double x, double y) {
  if (!active_) return false;
  if (dragging_) {
    move_cursor(offset_at(x), true);
    return true;  // 输入框拖选不能同时改变下面的候选项。
  }
  const Rect b = box();
  if (x < b.x || x > b.right() || y < b.y || y > b.bottom()) {
    if (hot_ != -1) {
      hot_ = -1;
      return true;
    }
    return false;
  }
  // 滚轮刚清空位置后，过滤掉 2px 内的鼠标微颤，且悬停只改 hot_ 不抢夺滚轮/键盘焦点 selected_。
  if (last_mouse_x_ >= 0.0 &&
      std::hypot(x - last_mouse_x_, y - last_mouse_y_) < 2.0) {
    return false;
  }
  last_mouse_x_ = x;
  last_mouse_y_ = y;
  const int row = row_at(x, y);
  if (row == hot_) return false;
  hot_ = row;
  return true;
}

bool Picker::hit_input(double x, double y) const {
  if (!active_) return false;
  const Rect b = box();
  const double qx = b.x + 18 + measure(title_) + 12;
  return x >= qx && x <= b.right() && y >= b.y && y <= b.y + input_h();
}

void Picker::mouse_down(double x, double y, bool shift) {
  if (!active_) return;
  const Rect b = box();
  if (x < b.x || x > b.x + b.w || y < b.y || y > b.y + b.h) {
    close();
    return;
  }
  dragging_ = false;
  const double qx = b.x + 18 + measure(title_) + 12;
  if (x >= qx && x <= b.right() && y >= b.y && y <= b.y + input_h()) {
    move_cursor(offset_at(x), shift);
    dragging_ = true;
    return;
  }
  const int row = row_at(x, y);
  if (row < 0) return;
  selected_ = row;
  std::function<void()> run = items_[hits_[static_cast<size_t>(row)]].run;
  close();
  if (run) run();
}

void Picker::mouse_up() { dragging_ = false; }

}  // namespace ui
