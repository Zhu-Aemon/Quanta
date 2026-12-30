#include "ui/problems.h"

#include <algorithm>
#include <cctype>

#include "core/text.h"
#include "ui/clipboard.h"

namespace ui {

namespace {
std::string lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

/// 逐码点累计实际像素宽度，既不切断 UTF-8，也避免反复测量整段长诊断。
std::string elide(const Painter& p, std::string_view text, double available) {
  if (available <= 0) return {};
  if (p.text_width(text) <= available) return std::string(text);
  constexpr std::string_view kEllipsis = "...";
  const double ellipsis_width = p.text_width(kEllipsis);
  if (ellipsis_width > available) return {};
  double width = ellipsis_width;
  size_t end = 0;
  while (end < text.size()) {
    const size_t next = std::min(text.size(), end + core::utf8_len(
        static_cast<unsigned char>(text[end])));
    const double next_width = width + p.text_width(text.substr(end, next - end));
    if (next_width > available) break;
    width = next_width;
    end = next;
  }
  return std::string(text.substr(0, end)) + std::string(kEllipsis);
}
}  // namespace

void Problems::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  (void)ascent;
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
}

void Problems::resize(Rect area) { area_ = area; }

void Problems::set_rows(std::vector<Row> rows) {
  // 工作区每帧会重取诊断；内容没变时保留滚动和悬停状态。
  if (rows_ == rows) return;
  rows_ = std::move(rows);
  rebuild_shown();
}

void Problems::clear() {
  rows_.clear();
  rebuild_shown();
}

void Problems::rebuild_shown() {
  ++ui_rev_;
  shown_.clear();
  const std::string q = lower(filter_);
  for (size_t i = 0; i < rows_.size(); ++i) {
    if (q.empty()) {
      shown_.push_back(static_cast<int>(i));
      continue;
    }
    const Row& r = rows_[i];
    if (lower(r.name + " " + r.path + " " + r.message).find(q) != std::string::npos)
      shown_.push_back(static_cast<int>(i));
  }
  scroll_.pos = 0;
  hot_row_ = -1;
  selected_row_ = -1;
}

const Problems::Row& Problems::row_for(int i) const {
  static const Row empty;
  if (shown_.empty()) return empty;
  const int clamped = std::clamp(i, 0, static_cast<int>(shown_.size()) - 1);
  return rows_[static_cast<size_t>(shown_[static_cast<size_t>(clamped)])];
}

int Problems::next_problem(const std::vector<Row>& rows, const std::string& path,
                           int row, int col, int direction) {
  const auto compare = [&](const Row& candidate) {
    if (candidate.path != path) return candidate.path < path ? -1 : 1;
    if (candidate.row != row) return candidate.row < row ? -1 : 1;
    if (candidate.col != col) return candidate.col < col ? -1 : 1;
    return 0;
  };
  int fallback = -1;
  if (direction < 0) {
    for (int i = static_cast<int>(rows.size()); i-- > 0;) {
      const Row& candidate = rows[static_cast<size_t>(i)];
      if (candidate.severity > 2) continue;
      if (fallback < 0) fallback = i;
      if (!path.empty() && compare(candidate) < 0) return i;
    }
  } else {
    for (size_t i = 0; i < rows.size(); ++i) {
      const Row& candidate = rows[i];
      if (candidate.severity > 2) continue;
      if (fallback < 0) fallback = static_cast<int>(i);
      if (!path.empty() && compare(candidate) > 0) return static_cast<int>(i);
    }
  }
  return fallback;
}

double Problems::measure(std::string_view text) const {
  double width = 0;
  for (size_t i = 0; i < text.size();) {
    width += core::utf8_wide(text, i) ? adv_wide_ : adv_;
    i += std::max<size_t>(1, core::utf8_len(static_cast<unsigned char>(text[i])));
  }
  return width;
}

Rect Problems::filter_rect() const {
  const double w = std::min(220.0, std::max(120.0, area_.w * 0.3));
  const double h = std::max(16.0, (header_h_ > 0 ? header_h_ : filter_h_) - 6);
  return Rect{area_.right() - w - 12, area_.y + 3, w, h};
}

bool Problems::caret_view_rect(double& x, double& y, double& h) const {
  if (!visible_ || !filter_focus_) return false;
  const Rect fr = filter_rect();
  const double caret = measure(std::string_view(filter_).substr(0, filter_cursor_));
  const double view_w = std::max(1.0, fr.w - 16);
  double scroll = filter_scroll_;
  if (caret < scroll) scroll = caret;
  if (caret > scroll + view_w - 2) scroll = caret - view_w + 2;
  scroll = std::clamp(scroll, 0.0, std::max(0.0, measure(filter_) - view_w + 2));
  x = fr.x + 8 - scroll + caret + 1;
  y = fr.y + 4;
  h = fr.h - 8;
  return true;
}

void Problems::draw_filter(Painter& p, const Theme& t) {
  const Rect fr = filter_rect();
  p.fill(fr, t.window);
  p.frame(fr, filter_focus_ ? t.accent : t.hairline, 1);
  const bool empty = filter_.empty();
  const double caret = p.text_width(std::string_view(filter_).substr(0, filter_cursor_));
  const double view_w = std::max(1.0, fr.w - 16);
  if (filter_focus_) {
    if (caret < filter_scroll_) filter_scroll_ = caret;
    if (caret > filter_scroll_ + view_w - 2) filter_scroll_ = caret - view_w + 2;
  }
  filter_scroll_ =
      std::clamp(filter_scroll_, 0.0, std::max(0.0, p.text_width(filter_) - view_w + 2));
  const double text_x = fr.x + 8 - filter_scroll_;
  p.save();
  p.clip({fr.x + 1, fr.y + 1, std::max(1.0, fr.w - 2), fr.h - 2});
  if (filter_focus_ && filter_has_selection()) {
    size_t begin = 0;
    size_t end = 0;
    filter_selection(begin, end);
    const double sx = text_x + p.text_width(std::string_view(filter_).substr(0, begin));
    const double sw = p.text_width(std::string_view(filter_).substr(begin, end - begin));
    p.fill({sx, fr.y + 4, sw, fr.h - 8}, t.selection);
  }
  p.text(text_x, fr.y + (fr.h - lh_) / 2 + p.ascent(), empty ? "筛选…" : filter_,
         empty ? t.text_tertiary : t.text_primary);
  if (filter_focus_)
    p.fill(Rect{text_x + caret + 1, fr.y + 4, 1, fr.h - 8}, t.accent);
  p.restore();
}

void Problems::filter_selection(size_t& begin, size_t& end) const {
  begin = std::min(filter_cursor_, filter_anchor_);
  end = std::max(filter_cursor_, filter_anchor_);
}

void Problems::filter_replace_selection(std::string_view text) {
  size_t begin = 0;
  size_t end = 0;
  filter_selection(begin, end);
  filter_.replace(begin, end - begin, text);
  filter_cursor_ = begin + text.size();
  filter_anchor_ = filter_cursor_;
}

void Problems::filter_move_cursor(size_t pos, bool selecting) {
  filter_cursor_ = std::min(pos, filter_.size());
  if (!selecting) filter_anchor_ = filter_cursor_;
}

void Problems::filter_text(std::string_view s) {
  if (s.empty()) return;
  filter_replace_selection(s);
  rebuild_shown();
}

bool Problems::filter_key(const KeyEvent& ev) {
  if (!filter_focus_ || ev.alt) return false;
  if (ev.ctrl) {
    const char code = ev.code >= 'A' && ev.code <= 'Z' ? ev.code - 'A' + 'a' : ev.code;
    if (code == 'a') {
      filter_anchor_ = 0;
      filter_cursor_ = filter_.size();
      return true;
    }
    if (code == 'c' || code == 'x') {
      if (clipboard_ && filter_has_selection()) {
        size_t begin = 0;
        size_t end = 0;
        filter_selection(begin, end);
        clipboard_->set(std::string_view(filter_).substr(begin, end - begin));
        if (code == 'x') {
          filter_replace_selection("");
          rebuild_shown();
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
          filter_replace_selection(clean);
          rebuild_shown();
        }
      }
      return true;
    }
    return false;
  }
  switch (ev.key) {
    case Key::Left:
    case Key::Right:
    case Key::Home:
    case Key::End: {
      if (filter_has_selection() && !ev.shift) {
        size_t begin = 0;
        size_t end = 0;
        filter_selection(begin, end);
        if (ev.key == Key::Home)
          filter_move_cursor(0, false);
        else if (ev.key == Key::End)
          filter_move_cursor(filter_.size(), false);
        else
          filter_move_cursor(ev.key == Key::Left ? begin : end, false);
        return true;
      }
      size_t target = filter_cursor_;
      if (ev.key == Key::Home)
        target = 0;
      else if (ev.key == Key::End)
        target = filter_.size();
      else if (ev.key == Key::Left)
        target = core::prev_codepoint(filter_, target);
      else
        target = core::next_codepoint(filter_, target);
      filter_move_cursor(target, ev.shift);
      return true;
    }
    case Key::Backspace:
    case Key::Delete:
      if (filter_has_selection()) {
        filter_replace_selection("");
      } else if (ev.key == Key::Backspace && filter_cursor_ > 0) {
        const size_t begin = core::prev_codepoint(filter_, filter_cursor_);
        filter_.erase(begin, filter_cursor_ - begin);
        filter_cursor_ = begin;
        filter_anchor_ = begin;
      } else if (ev.key == Key::Delete && filter_cursor_ < filter_.size()) {
        const size_t next = core::next_codepoint(filter_, filter_cursor_);
        filter_.erase(filter_cursor_, next - filter_cursor_);
      } else {
        return true;
      }
      rebuild_shown();
      return true;
    default: return false;
  }
}

void Problems::filter_backspace() {
  KeyEvent ev;
  ev.key = Key::Backspace;
  filter_key(ev);
}

void Problems::filter_clear() {
  filter_.clear();
  filter_cursor_ = 0;
  filter_anchor_ = 0;
  filter_dragging_ = false;
  filter_scroll_ = 0;
  rebuild_shown();
}

size_t Problems::filter_offset_at(double x) const {
  const Rect fr = filter_rect();
  const double target = x - (fr.x + 8 - filter_scroll_);
  double pen = 0;
  size_t pos = 0;
  while (pos < filter_.size()) {
    const size_t next = core::next_codepoint(filter_, pos);
    const double width = measure(std::string_view(filter_).substr(pos, next - pos));
    if (target < pen + width / 2) return pos;
    pen += width;
    pos = next;
  }
  return filter_.size();
}

void Problems::filter_mouse_down(double x, bool shift) {
  filter_move_cursor(filter_offset_at(x), shift);
  filter_dragging_ = true;
}

void Problems::filter_mouse_move(double x) {
  if (filter_focus_ && filter_dragging_) filter_move_cursor(filter_offset_at(x), true);
}

void Problems::filter_mouse_up() { filter_dragging_ = false; }

int Problems::row_at(double y) const {
  const double top = list_top();
  if (y < top || y >= area_.bottom()) return -1;
  return scroll_.hit_row(y - top, lh_, static_cast<int>(shown_.size()));
}

void Problems::clear_focus() {
  if (filter_focus_ || filter_dragging_ || list_focus_) ++ui_rev_;
  filter_focus_ = false;
  filter_dragging_ = false;
  list_focus_ = false;
}

int Problems::visible_rows() const {
  return std::max(1, static_cast<int>((area_.h - header_h_ - filter_h_) / lh_));
}

void Problems::ensure_selected_visible() {
  if (selected_row_ < 0) return;
  scroll_.ensure_visible(selected_row_, static_cast<int>(shown_.size()), visible_rows());
}

bool Problems::list_key(const KeyEvent& ev, int& open_row) {
  open_row = -1;
  if (!visible_ || !list_focus_ || ev.ctrl || ev.alt) return false;
  if (ev.key == Key::Escape) {
    clear_focus();
    return true;
  }
  const int last = static_cast<int>(shown_.size()) - 1;
  switch (ev.key) {
    case Key::Up:
      if (last >= 0) selected_row_ = selected_row_ < 0 ? last : std::max(0, selected_row_ - 1);
      break;
    case Key::Down:
      if (last >= 0) selected_row_ = selected_row_ < 0 ? 0 : std::min(last, selected_row_ + 1);
      break;
    case Key::PageUp:
      if (last >= 0)
        selected_row_ = std::max(0, (selected_row_ < 0 ? 0 : selected_row_) - visible_rows());
      break;
    case Key::PageDown:
      if (last >= 0)
        selected_row_ = std::min(last, (selected_row_ < 0 ? 0 : selected_row_) + visible_rows());
      break;
    case Key::Home:
      if (last >= 0) selected_row_ = 0;
      break;
    case Key::End:
      if (last >= 0) selected_row_ = last;
      break;
    case Key::Enter:
      if (selected_row_ >= 0 && selected_row_ <= last) open_row = selected_row_;
      break;
    default: return false;
  }
  ensure_selected_visible();
  ++ui_rev_;
  return true;
}

void Problems::mouse_move(double x, double y) {
  if (filter_dragging_) {
    filter_mouse_move(x);
    ++ui_rev_;
    return;
  }
  (void)x;
  const int next = visible_ ? row_at(y) : -1;
  if (next != hot_row_) {
    hot_row_ = next;
    ++ui_rev_;
  }
}

void Problems::scroll(double rows) {
  if (!visible_) return;
  const double vis_rows = std::max(1.0, (area_.h - header_h_ - filter_h_) / lh_);
  scroll_.wheel_by_rows(rows, lh_, lh_, static_cast<int>(shown_.size()), vis_rows);
}

int Problems::mouse_down(double x, double y) {
  if (!visible_ || x < area_.x || x >= area_.right() || y < area_.y || y >= area_.bottom())
    return -1;
  filter_focus_ = false;
  filter_dragging_ = false;
  list_focus_ = true;
  const int row = row_at(y);
  if (row >= 0) selected_row_ = row;
  return row;
}

void Problems::draw(Painter& p, const Theme& t) {
  if (!visible_) return;
  UiFontScope ui_font(p);
  p.fill(area_, t.panel);
  if (header_h_ > 0) {
    p.fill(Rect{area_.x, area_.y, area_.w, header_h_}, t.elevated);
    p.fill(Rect{area_.x, area_.y + header_h_ - 1, area_.w, 1}, t.hairline);
    std::string title = "问题";
    if (!rows_.empty()) title += " " + std::to_string(shown_.size());
    p.text(area_.x + 14, area_.y + (header_h_ - lh_) / 2 + p.ascent(), title, t.text_primary);
    draw_filter(p, t);
  } else if (filter_h_ > 0) {
    p.fill(Rect{area_.x, area_.y, area_.w, filter_h_}, t.elevated);
    p.fill(Rect{area_.x, area_.y + filter_h_ - 1, area_.w, 1}, t.hairline);
    draw_filter(p, t);
  }

  p.save();
  p.clip({area_.x, list_top(), std::max(0.0, area_.w),
          std::max(0.0, area_.bottom() - list_top())});
  if (rows_.empty() || shown_.empty()) {
    p.text(area_.x + 14, list_top() + lh_ / 2 + p.ascent(),
           filter_.empty() ? "没有发现问题" : "没有匹配的问题", t.text_tertiary);
    p.restore();
    return;
  }

  const double vis_rows = std::max(1.0, (area_.h - header_h_ - filter_h_) / lh_);
  const int n_shown = static_cast<int>(shown_.size());
  scroll_.clamp(n_shown, vis_rows);
  scroll_.step_frame();
  const int first = scroll_.first_row(n_shown);
  const int end = scroll_.end_row(n_shown, vis_rows);
  const double frac_y = scroll_.frac_y(lh_);
  for (int i = first; i < end; ++i) {
    const Row& row = rows_[static_cast<size_t>(shown_[static_cast<size_t>(i)])];
    const double y = list_top() + (i - first) * lh_ - frac_y;
    if (list_focus_ && i == selected_row_)
      p.fill(Rect{area_.x, y, area_.w, lh_}, t.selection);
    else if (i == hot_row_)
      p.fill(Rect{area_.x, y, area_.w, lh_}, t.hover);
    const Color bullet = row.severity <= 1 ? t.syntax_error : t.syntax_type;
    p.fill(Rect{area_.x + 14, y + lh_ / 2 - 3, 6, 6}, bullet);
    const std::string where =
        row.name + ":" + std::to_string(row.row + 1) + ":" + std::to_string(row.col + 1);
    const double text_x = area_.x + 26;
    const double available = std::max(0.0, area_.right() - 12 - text_x);
    const double where_width = std::min(p.text_width(where), available * 0.45);
    const std::string shown_where = elide(p, where, where_width);
    p.text(text_x, y + p.ascent(), shown_where, t.text_secondary);
    const double message_x = text_x + p.text_width(shown_where) + 14;
    const double message_width = std::max(0.0, area_.right() - 12 - message_x);
    p.text(message_x, y + p.ascent(), elide(p, row.message, message_width),
           t.text_primary.with_alpha(0.85));
  }
  p.restore();
}

}  // namespace ui
