#include "ui/search_view.h"

#include <algorithm>

#include "core/text.h"
#include "ui/clipboard.h"

namespace ui {
namespace {

/// 按像素宽度从尾部截断，避免把 UTF-8 字符切成半个。
std::string elide(Painter& p, std::string text, double avail) {
  if (p.text_width(text) <= avail) return text;
  while (!text.empty() && p.text_width(text + "...") > avail)
    text.erase(core::prev_codepoint(text, text.size()));
  return text + "...";
}

}  // namespace

void SearchView::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

double SearchView::measure(std::string_view text) const {
  double width = 0;
  for (size_t i = 0; i < text.size();) {
    width += core::utf8_wide(text, i) ? adv_wide_ : adv_;
    i += std::max<size_t>(1, core::utf8_len(static_cast<unsigned char>(text[i])));
  }
  return width;
}

void SearchView::selection_range(size_t& begin, size_t& end) const {
  begin = std::min(cursor_, anchor_);
  end = std::max(cursor_, anchor_);
}

void SearchView::replace_selection(std::string_view text) {
  size_t begin = 0;
  size_t end = 0;
  selection_range(begin, end);
  query_.replace(begin, end - begin, text);
  cursor_ = begin + text.size();
  anchor_ = cursor_;
  scroll_ = 0;
  selected_ = -1;
}

void SearchView::move_cursor(size_t pos, bool selecting) {
  cursor_ = std::min(pos, query_.size());
  if (!selecting) anchor_ = cursor_;
}

void SearchView::text(std::string_view s) {
  if (!focus_ || s.empty()) return;
  replace_selection(s);
}

bool SearchView::key(const KeyEvent& ev) {
  if (!focus_) return false;
  if (ev.alt) {
    if (ev.ctrl) return false;
    const char code = ev.code >= 'A' && ev.code <= 'Z' ? ev.code - 'A' + 'a' : ev.code;
    if (code == 'c' || code == 'w' || code == 'r' || code == 'p') {
      if (code == 'c')
        options_.case_sensitive = !options_.case_sensitive;
      else if (code == 'w')
        options_.whole_word = !options_.whole_word;
      else if (code == 'p')
        options_.preserve_case = !options_.preserve_case;
      else
        options_.regex = !options_.regex;
      options_changed_ = true;
      return true;
    }
    return false;
  }
  if (ev.ctrl) {
    const char code = ev.code >= 'A' && ev.code <= 'Z' ? ev.code - 'A' + 'a' : ev.code;
    if (code == 'a') {
      anchor_ = 0;
      cursor_ = query_.size();
      return true;
    }
    if (code == 'c' || code == 'x') {
      if (clipboard_ && has_selection()) {
        size_t begin = 0;
        size_t end = 0;
        selection_range(begin, end);
        clipboard_->set(std::string_view(query_).substr(begin, end - begin));
        if (code == 'x') replace_selection("");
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
        if (!clean.empty()) replace_selection(clean);
      }
      return true;
    }
    return false;
  }
  switch (ev.key) {
    case Key::Up:
    case Key::Down:
    case Key::PageUp:
    case Key::PageDown: {
      // 搜索框仍有输入焦点时也不能把方向键漏给后台编辑器。
      if (hits_.empty()) return true;
      const int last = static_cast<int>(hits_.size()) - 1;
      const int step = (ev.key == Key::PageUp || ev.key == Key::PageDown) ? visible_results() : 1;
      const int direction = (ev.key == Key::Up || ev.key == Key::PageUp) ? -1 : 1;
      if (selected_ < 0)
        selected_ = direction < 0 ? last : 0;
      else
        selected_ = std::clamp(selected_ + direction * step, 0, last);
      ensure_selected_visible();
      return true;
    }
    case Key::Left:
    case Key::Right:
    case Key::Home:
    case Key::End: {
      if (has_selection() && !ev.shift) {
        size_t begin = 0;
        size_t end = 0;
        selection_range(begin, end);
        if (ev.key == Key::Home)
          move_cursor(0, false);
        else if (ev.key == Key::End)
          move_cursor(query_.size(), false);
        else
          move_cursor(ev.key == Key::Left ? begin : end, false);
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
        scroll_ = 0;
        selected_ = -1;
      } else if (ev.key == Key::Delete && cursor_ < query_.size()) {
        query_.erase(cursor_, core::next_codepoint(query_, cursor_) - cursor_);
        scroll_ = 0;
        selected_ = -1;
      }
      return true;
    default: return false;
  }
}

void SearchView::backspace() {
  KeyEvent ev;
  ev.key = Key::Backspace;
  key(ev);
}

bool SearchView::caret_view_rect(double& x, double& y, double& h) const {
  if (!visible_ || !focus_) return false;
  const Rect box = input_rect();
  const double caret = measure(std::string_view(query_).substr(0, cursor_));
  const double view_w = std::max(1.0, box.w - 18);
  double scroll = input_scroll_;
  if (caret < scroll) scroll = caret;
  if (caret > scroll + view_w - 2) scroll = caret - view_w + 2;
  scroll = std::clamp(scroll, 0.0, std::max(0.0, measure(query_) - view_w + 2));
  x = box.x + 9 - scroll + caret + 1;
  y = box.y + 6;
  h = box.h - 12;
  return true;
}

void SearchView::set_results(std::vector<Hit> hits, std::string note, bool truncated,
                             std::string error) {
  hits_ = std::move(hits);
  note_ = std::move(note);
  error_ = std::move(error);
  searching_ = false;
  truncated_ = truncated;
  scroll_ = 0;
  selected_ = -1;
  hot_ = -1;
}

void SearchView::set_searching(std::string note) {
  hits_.clear();
  note_ = std::move(note);
  error_.clear();
  searching_ = true;
  truncated_ = false;
  scroll_ = 0;
  selected_ = -1;
  hot_ = -1;
}

void SearchView::clear_results() {
  hits_.clear();
  note_.clear();
  error_.clear();
  searching_ = false;
  truncated_ = false;
  scroll_ = 0;
  selected_ = -1;
}

Rect SearchView::input_rect() const {
  return Rect{area_.x + 12, area_.y + header_h() + 10, std::max(40.0, area_.w - 24), input_h()};
}

Rect SearchView::option_rect(int index) const {
  const double y = input_rect().bottom() + 8;
  return Rect{area_.right() - 12 - 28 - (3 - index) * 34, y, 28, 22};
}

void SearchView::toggle_preserve_case() {
  options_.preserve_case = !options_.preserve_case;
  options_changed_ = true;
}

int SearchView::visible_results() const {
  const double list_top = option_rect(0).bottom() + 10;
  const double body = area_.bottom() - (list_top + lh_ + 6);
  return std::max(1, static_cast<int>(body / row_h()));
}

void SearchView::ensure_selected_visible() {
  if (selected_ < 0) return;
  if (selected_ < scroll_) scroll_ = selected_;
  if (selected_ >= scroll_ + visible_results())
    scroll_ = selected_ - visible_results() + 1;
}

void SearchView::draw(Painter& p, const Theme& t) {
  if (!visible_) return;
  UiFontScope ui_font(p);
  p.save();
  p.clip(area_);
  p.fill(Rect{area_.x, area_.y, area_.w, area_.h}, t.sidebar);
  p.fill(Rect{area_.right() - 1, area_.y, 1, area_.h}, t.border);

  const double hh = header_h();
  const double lh = p.line_height();
  const double asc = p.ascent();
  p.text(area_.x + 12, area_.y + (hh - lh) / 2 + asc, "搜索", t.text_primary);
  p.fill(Rect{area_.x, area_.y + hh - 1, area_.w, 1}, t.hairline);

  const Rect box = input_rect();
  p.fill_rounded(box, 6, t.elevated);
  p.frame_rounded(box, 6, focus_ ? t.accent : t.border, 1);
  const double base = box.y + (box.h - lh) / 2 + asc;
  if (query_.empty()) {
    p.save();
    p.clip({box.x + 2, box.y + 1, std::max(1.0, box.w - 4), box.h - 2});
    p.text(box.x + 11, base, "输入关键字后回车", t.text_tertiary);
    if (focus_) p.fill({box.x + 10, box.y + 6, 1, box.h - 12}, t.accent);
    p.restore();
  } else {
    UiFontScope mono(p, false);
    const std::string_view text = query_;
    const double caret = p.text_width(text.substr(0, cursor_));
    const double view_w = std::max(1.0, box.w - 18);
    if (focus_) {
      if (caret < input_scroll_) input_scroll_ = caret;
      if (caret > input_scroll_ + view_w - 2) input_scroll_ = caret - view_w + 2;
    }
    input_scroll_ =
        std::clamp(input_scroll_, 0.0, std::max(0.0, p.text_width(query_) - view_w + 2));
    const double text_x = box.x + 9 - input_scroll_;
    p.save();
    p.clip({box.x + 2, box.y + 1, std::max(1.0, box.w - 4), box.h - 2});
    if (focus_ && has_selection()) {
      size_t begin = 0;
      size_t end = 0;
      selection_range(begin, end);
      const double selection_x = text_x + p.text_width(text.substr(0, begin));
      p.fill({selection_x, box.y + 4, p.text_width(text.substr(begin, end - begin)), box.h - 8},
             t.selection);
    }
    p.text(text_x, base, query_, t.text_primary);
    if (focus_) p.fill({text_x + caret + 1, box.y + 6, 1, box.h - 12}, t.accent);
    p.restore();
  }

  const double opt_base = option_rect(0).y + (22 - lh) / 2 + asc;
  p.text(area_.x + 12, opt_base, "选项", t.text_tertiary);
  const auto option_button = [&](int index, std::string_view label, bool enabled) {
    const Rect rect = option_rect(index);
    const Color bg = enabled               ? ui_active_row(t)
                     : hot_option_ == index ? ui_hover(t)
                                            : t.elevated;
    p.fill_rounded(rect, 5, bg);
    p.frame_rounded(rect, 5, enabled ? t.accent : t.border.with_alpha(0.75), 1);
    p.text(rect.x + (rect.w - p.text_width(label)) / 2, opt_base, label,
           enabled ? t.text_primary : t.text_secondary);
  };
  option_button(0, "Aa", !options_.case_sensitive);
  option_button(1, "ab", options_.whole_word);
  option_button(2, ".*", options_.regex);
  option_button(3, "AB", options_.preserve_case);

  const double list_top = option_rect(0).bottom() + 10;
  const double text_avail = std::max(40.0, area_.w - 24);
  if (query_.empty()) {
    p.text(area_.x + 12, list_top + lh, elide(p, "支持子串匹配，最多 200 条", text_avail),
           t.text_tertiary);
    p.text(area_.x + 12, list_top + lh * 2,
           elide(p, "排除规则：search.exclude", text_avail), t.text_tertiary);
    p.text(area_.x + 12, list_top + lh * 3,
           elide(p, "（.vscode/settings.json）", text_avail), t.text_tertiary);
    p.restore();
    return;
  }
  if (hits_.empty()) {
    const std::string msg = !error_.empty() ? "正则错误：" + error_
                            : searching_ ? "正在搜索：" + note_
                            : note_.empty() ? "回车开始搜索" : "没有匹配：" + note_;
    p.text(area_.x + 12, list_top + lh, elide(p, msg, text_avail),
           error_.empty() ? t.text_tertiary : t.syntax_error);
    p.restore();
    return;
  }

  const std::string head = truncated_
                               ? "前 " + std::to_string(hits_.size()) + " 条（已达显示上限）"
                               : std::to_string(hits_.size()) + " 条结果";
  p.text(area_.x + 12, list_top + asc, elide(p, head, area_.w - 24), t.text_secondary);

  const double body = area_.bottom() - (list_top + lh + 6);
  const int rows = std::max(1, static_cast<int>(body / row_h()));
  const int max_scroll = std::max(0, static_cast<int>(hits_.size()) - rows);
  scroll_ = std::clamp(scroll_, 0, max_scroll);

  p.save();
  p.clip(Rect{area_.x, list_top + lh + 6, area_.w, body});
  double y = list_top + lh + 6;
  for (int i = scroll_; i < static_cast<int>(hits_.size()) && y < area_.bottom(); ++i) {
    if (i == selected_)
      p.fill_rounded(Rect{area_.x + 4, y + 1, std::max(0.0, area_.w - 9), row_h() - 2}, 5,
                     ui_active_row(t));
    else if (i == hot_)
      p.fill_rounded(Rect{area_.x + 4, y + 1, std::max(0.0, area_.w - 9), row_h() - 2}, 5,
                     ui_hover(t));
    const Hit& h = hits_[static_cast<size_t>(i)];
    const std::string loc = elide(p, h.rel + ":" + std::to_string(h.line), area_.w - 24);
    p.text(area_.x + 12, y + asc, loc, t.text_primary);
    if (row_h() > lh + 2) {
      UiFontScope mono(p, false);
      const std::string shown = elide(p, h.text, area_.w - 24 - 4);
      const double baseline = y + lh + asc - 2;
      if (h.length == 0 || h.preview_col == std::string::npos ||
          h.preview_col > shown.size() || h.length > shown.size() - h.preview_col) {
        p.text(area_.x + 12, baseline, shown, t.text_secondary);
      } else {
        const std::string_view prefix(shown.data(), h.preview_col);
        const std::string_view match(shown.data() + h.preview_col, h.length);
        const std::string_view suffix(shown.data() + h.preview_col + h.length,
                                      shown.size() - h.preview_col - h.length);
        double x = area_.x + 12;
        p.text(x, baseline, prefix, t.text_secondary);
        x += p.text_width(prefix);
        p.fill({x, y + lh - 1, p.text_width(match), lh + 1}, t.selection);
        p.text(x, baseline, match, t.accent);
        x += p.text_width(match);
        p.text(x, baseline, suffix, t.text_secondary);
      }
    }
    y += row_h();
  }
  p.restore();
  p.restore();
}

size_t SearchView::offset_at(double x) const {
  const Rect box = input_rect();
  const double target = x - (box.x + 9 - input_scroll_);
  double pen = 0;
  size_t pos = 0;
  while (pos < query_.size()) {
    const size_t next = core::next_codepoint(query_, pos);
    const double width = measure(std::string_view(query_).substr(pos, next - pos));
    if (target < pen + width / 2) return pos;
    pen += width;
    pos = next;
  }
  return query_.size();
}

int SearchView::mouse_down(double x, double y, bool shift) {
  if (!visible_) return -1;
  dragging_ = false;
  for (int i = 0; i < 4; ++i) {
    const Rect option = option_rect(i);
    if (x < option.x || x >= option.right() || y < option.y || y >= option.bottom()) continue;
    if (i == 0)
      options_.case_sensitive = !options_.case_sensitive;
    else if (i == 1)
      options_.whole_word = !options_.whole_word;
    else if (i == 2)
      options_.regex = !options_.regex;
    else
      options_.preserve_case = !options_.preserve_case;
    options_changed_ = true;
    set_focus(true);
    return -3;
  }
  const Rect box = input_rect();
  if (x >= box.x && x < box.right() && y >= box.y && y < box.bottom()) {
    set_focus(true);
    move_cursor(offset_at(x), shift);
    dragging_ = true;
    return -2;
  }
  set_focus(false);
  const double top = option_rect(0).bottom() + 16 + lh_;
  if (y < top) return -1;
  const int idx = static_cast<int>((y - top) / row_h()) + scroll_;
  if (idx < 0 || idx >= static_cast<int>(hits_.size())) return -1;
  selected_ = idx;
  return idx;
}

void SearchView::mouse_move(double x, double y) {
  if (!visible_) return;
  if (focus_ && dragging_) move_cursor(offset_at(x), true);
  hot_option_ = -1;
  for (int i = 0; i < 4; ++i) {
    const Rect opt = option_rect(i);
    if (x >= opt.x && x < opt.right() && y >= opt.y && y < opt.bottom()) {
      hot_option_ = i;
      break;
    }
  }
  hot_ = -1;
  const double top = option_rect(0).bottom() + 16 + lh_;
  if (x >= area_.x && x < area_.right() && y >= top && y < area_.bottom()) {
    const int idx = static_cast<int>((y - top) / row_h()) + scroll_;
    if (idx >= 0 && idx < static_cast<int>(hits_.size())) hot_ = idx;
  }
}

void SearchView::mouse_up() { dragging_ = false; }

void SearchView::scroll(double rows) {
  scroll_ = std::max(0, scroll_ - static_cast<int>(rows));
}

}  // namespace ui
