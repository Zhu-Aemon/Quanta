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

/// 过滤框里用逗号或空白分隔多条 glob：`*.cpp, *.h src/`.
std::vector<std::string> split_patterns(const std::string& text) {
  std::vector<std::string> out;
  std::string current;
  for (const char c : text) {
    if (c == ',' || c == ' ' || c == '\t') {
      if (!current.empty()) out.push_back(std::move(current));
      current.clear();
    } else {
      current.push_back(c);
    }
  }
  if (!current.empty()) out.push_back(std::move(current));
  return out;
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

SearchView::TextEdit& SearchView::edit(Field field) {
  switch (field) {
    case Field::Include: return files_in_;
    case Field::Exclude: return files_out_;
    case Field::Replace: return replace_;
    case Field::Query: break;
  }
  return query_;
}

const SearchView::TextEdit& SearchView::edit(Field field) const {
  switch (field) {
    case Field::Include: return files_in_;
    case Field::Exclude: return files_out_;
    case Field::Replace: return replace_;
    case Field::Query: break;
  }
  return query_;
}

void SearchView::selection_range(const TextEdit& e, size_t& begin, size_t& end) {
  begin = std::min(e.cursor, e.anchor);
  end = std::max(e.cursor, e.anchor);
}

void SearchView::replace_selection(TextEdit& e, std::string_view text) {
  size_t begin = 0;
  size_t end = 0;
  selection_range(e, begin, end);
  e.text.replace(begin, end - begin, text);
  e.cursor = begin + text.size();
  e.anchor = e.cursor;
  e.scroll = 0;
  scroll_.reset(0);
  selected_ = -1;
}

void SearchView::move_cursor(TextEdit& e, size_t pos, bool selecting) {
  e.cursor = std::min(pos, e.text.size());
  if (!selecting) e.anchor = e.cursor;
}

void SearchView::text(std::string_view s) {
  if (!focus_ || s.empty()) return;
  replace_selection(edit(field_), s);
  // 只有过滤条件变化需要重搜；替换内容改了不用重新搜索。
  if (field_ == Field::Include || field_ == Field::Exclude) options_changed_ = true;
  ++ui_rev_;
}

std::vector<std::string> SearchView::include_globs() const {
  return split_patterns(files_in_.text);
}

std::vector<std::string> SearchView::exclude_globs() const {
  return split_patterns(files_out_.text);
}

/// 编辑键：方向键、Home/End、退格、Delete 对任意输入框都适用。
bool SearchView::edit_key(TextEdit& e, const KeyEvent& ev) {
  switch (ev.key) {
    case Key::Left:
    case Key::Right:
    case Key::Home:
    case Key::End: {
      if (has_selection(e) && !ev.shift) {
        size_t begin = 0;
        size_t end = 0;
        selection_range(e, begin, end);
        if (ev.key == Key::Home)
          move_cursor(e, 0, false);
        else if (ev.key == Key::End)
          move_cursor(e, e.text.size(), false);
        else
          move_cursor(e, ev.key == Key::Left ? begin : end, false);
        return true;
      }
      size_t target = e.cursor;
      if (ev.key == Key::Home)
        target = 0;
      else if (ev.key == Key::End)
        target = e.text.size();
      else if (ev.key == Key::Left)
        target = core::prev_codepoint(e.text, target);
      else
        target = core::next_codepoint(e.text, target);
      move_cursor(e, target, ev.shift);
      return true;
    }
    case Key::Backspace:
    case Key::Delete:
      if (has_selection(e)) {
        replace_selection(e, "");
      } else if (ev.key == Key::Backspace && e.cursor > 0) {
        const size_t begin = core::prev_codepoint(e.text, e.cursor);
        e.text.erase(begin, e.cursor - begin);
        e.cursor = begin;
        e.anchor = begin;
        e.scroll = 0;
        scroll_.reset(0);
        selected_ = -1;
      } else if (ev.key == Key::Delete && e.cursor < e.text.size()) {
        e.text.erase(e.cursor, core::next_codepoint(e.text, e.cursor) - e.cursor);
        e.scroll = 0;
        scroll_.reset(0);
        selected_ = -1;
      }
      return true;
    default: return false;
  }
}

bool SearchView::key(const KeyEvent& ev) {
  if (!focus_) return false;
  ++ui_rev_;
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
    TextEdit& e = edit(field_);
    if (code == 'a') {
      e.anchor = 0;
      e.cursor = e.text.size();
      return true;
    }
    if (code == 'c' || code == 'x') {
      if (clipboard_ && has_selection(e)) {
        size_t begin = 0;
        size_t end = 0;
        selection_range(e, begin, end);
        clipboard_->set(std::string_view(e.text).substr(begin, end - begin));
        if (code == 'x') {
          replace_selection(e, "");
          if (field_ == Field::Include || field_ == Field::Exclude) options_changed_ = true;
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
          replace_selection(e, clean);
          if (field_ == Field::Include || field_ == Field::Exclude) options_changed_ = true;
        }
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
    default: {
      TextEdit& e = edit(field_);
      const std::string before = e.text;
      if (!edit_key(e, ev)) return false;
      if ((field_ == Field::Include || field_ == Field::Exclude) && e.text != before)
        options_changed_ = true;
      return true;
    }
  }
}

void SearchView::backspace() {
  KeyEvent ev;
  ev.key = Key::Backspace;
  key(ev);
}

bool SearchView::caret_view_rect(double& x, double& y, double& h) const {
  if (!visible_ || !focus_) return false;
  const TextEdit& e = edit(field_);
  const Rect box = field_rect(field_);
  const double caret = measure(std::string_view(e.text).substr(0, e.cursor));
  const double view_w = std::max(1.0, box.w - 18);
  double scroll = e.scroll;
  if (caret < scroll) scroll = caret;
  if (caret > scroll + view_w - 2) scroll = caret - view_w + 2;
  scroll = std::clamp(scroll, 0.0, std::max(0.0, measure(e.text) - view_w + 2));
  x = box.x + 9 - scroll + caret + 1;
  y = box.y + 6;
  h = box.h - 12;
  return true;
}

void SearchView::set_results(std::vector<Hit> hits, std::string note, bool truncated,
                             std::string error) {
  hits_ = std::move(hits);
  note_ = std::move(note);
  result_query_ = note_;
  error_ = std::move(error);
  searching_ = false;
  truncated_ = truncated;
  scroll_.reset(0);
  selected_ = -1;
  hot_ = -1;
  ++ui_rev_;
}

void SearchView::set_searching(std::string note) {
  hits_.clear();
  note_ = std::move(note);
  result_query_.clear();
  error_.clear();
  searching_ = true;
  truncated_ = false;
  scroll_.reset(0);
  selected_ = -1;
  hot_ = -1;
  ++ui_rev_;
}

void SearchView::clear_results() {
  hits_.clear();
  note_.clear();
  result_query_.clear();
  error_.clear();
  searching_ = false;
  truncated_ = false;
  scroll_.reset(0);
  selected_ = -1;
  ++ui_rev_;
}

Rect SearchView::field_rect(Field field) const {
  const Rect query{area_.x + 12, area_.y + header_h() + 10, std::max(40.0, area_.w - 24),
                   input_h()};
  if (field == Field::Query) return query;
  const Rect one_btn = replace_one_button_rect();
  const double buttons_w = query.right() - one_btn.x;
  const Rect replace{query.x, query.bottom() + 6,
                     std::max(40.0, query.w - buttons_w - 6), input_h()};
  if (field == Field::Replace) return replace;
  const Rect include{query.x, query.bottom() + 6 + input_h() + 6, query.w, filter_h()};
  if (field == Field::Include) return include;
  return Rect{query.x, include.bottom() + 4, query.w, filter_h()};
}

Rect SearchView::replace_one_button_rect() const {
  const Rect query{area_.x + 12, area_.y + header_h() + 10, std::max(40.0, area_.w - 24),
                   input_h()};
  const Rect all_btn = replace_all_button_rect();
  return Rect{all_btn.x - 4.0 - 46.0, query.bottom() + 6, 46.0, input_h()};
}

Rect SearchView::replace_all_button_rect() const {
  const Rect query{area_.x + 12, area_.y + header_h() + 10, std::max(40.0, area_.w - 24),
                   input_h()};
  return Rect{query.right() - 76.0, query.bottom() + 6, 76.0, input_h()};
}

Rect SearchView::input_rect() const { return field_rect(Field::Query); }

bool SearchView::field_at(double x, double y, Field& out) const {
  for (const Field field : {Field::Query, Field::Replace, Field::Include, Field::Exclude}) {
    const Rect box = field_rect(field);
    if (x < box.x || x >= box.right() || y < box.y || y >= box.bottom()) continue;
    out = field;
    return true;
  }
  return false;
}

Rect SearchView::option_rect(int index) const {
  const double y = field_rect(Field::Exclude).bottom() + 8;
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
  const double body = area_.bottom() - (option_rect(0).bottom() + 10 + lh_ + 6);
  scroll_.ensure_visible(selected_, static_cast<int>(hits_.size()),
                         std::max(1.0, body / row_h()));
}

void SearchView::draw_field(Painter& p, const Theme& t, Field field, const char* placeholder,
                            bool mono) {
  const Rect box = field_rect(field);
  const bool focused = focus_ && field_ == field;
  TextEdit& e = edit(field);
  p.fill_rounded(box, 6, t.elevated);
  p.frame_rounded(box, 6, focused ? t.accent : t.border, 1);
  const double lh = p.line_height();
  const double asc = p.ascent();
  const double base = box.y + (box.h - lh) / 2 + asc;
  p.save();
  p.clip({box.x + 2, box.y + 1, std::max(1.0, box.w - 4), box.h - 2});
  if (e.text.empty()) {
    p.text(box.x + 11, base, placeholder, t.text_tertiary);
    if (focused) p.fill({box.x + 10, box.y + 6, 1, box.h - 12}, t.accent);
    p.restore();
    return;
  }
  UiFontScope font(p, !mono);
  const std::string_view text = e.text;
  const double caret = p.text_width(text.substr(0, e.cursor));
  const double view_w = std::max(1.0, box.w - 18);
  if (focused) {
    if (caret < e.scroll) e.scroll = caret;
    if (caret > e.scroll + view_w - 2) e.scroll = caret - view_w + 2;
  }
  e.scroll = std::clamp(e.scroll, 0.0, std::max(0.0, p.text_width(e.text) - view_w + 2));
  const double text_x = box.x + 9 - e.scroll;
  if (focused && has_selection(e)) {
    size_t begin = 0;
    size_t end = 0;
    selection_range(e, begin, end);
    const double selection_x = text_x + p.text_width(text.substr(0, begin));
    p.fill({selection_x, box.y + 4, p.text_width(text.substr(begin, end - begin)), box.h - 8},
           t.selection);
  }
  p.text(text_x, base, e.text, t.text_primary);
  if (focused) p.fill({text_x + caret + 1, box.y + 6, 1, box.h - 12}, t.accent);
  p.restore();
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

  draw_field(p, t, Field::Query, "输入关键字后回车", false);
  draw_field(p, t, Field::Replace, "替换为…（留空等于删除）", true);
  {
    const bool enabled = !query_.text.empty();
    const auto draw_btn = [&](const Rect& rect, std::string_view label, bool hot) {
      p.fill_rounded(rect, 6, enabled ? ui_active_row(t) : hot ? ui_hover(t) : t.elevated);
      p.frame_rounded(rect, 6, enabled ? t.accent : t.border.with_alpha(0.75), 1);
      const double lw = p.text_width(label);
      p.text(rect.x + std::max(2.0, (rect.w - lw) / 2), rect.y + (rect.h - lh) / 2 + asc, label,
             enabled ? t.text_primary : t.text_secondary);
    };
    draw_btn(replace_one_button_rect(), "替换", hot_replace_one_);
    draw_btn(replace_all_button_rect(), "全部替换", hot_replace_all_);
  }
  draw_field(p, t, Field::Include, "包含：*.cpp, src/", true);
  draw_field(p, t, Field::Exclude, "排除：build, *.min.js", true);

  const Rect option = option_rect(0);
  const double opt_base = option.y + (22 - lh) / 2 + asc;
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
  // 亮着 = 该选项生效，和 VS Code 一致：Aa 亮着才区分大小写。
  option_button(0, "Aa", options_.case_sensitive);
  option_button(1, "ab", options_.whole_word);
  option_button(2, ".*", options_.regex);
  option_button(3, "AB", options_.preserve_case);

  const double list_top = option_rect(0).bottom() + 10;
  const double text_avail = std::max(40.0, area_.w - 24);
  if (query_.text.empty()) {
    p.text(area_.x + 12, list_top + lh, elide(p, "上面两行是文件过滤：包含 / 排除", text_avail),
           t.text_tertiary);
    p.text(area_.x + 12, list_top + lh * 2,
           elide(p, "逗号分隔，支持 * ? ** 和 ! 反选", text_avail), t.text_tertiary);
    p.text(area_.x + 12, list_top + lh * 3,
           elide(p, "排除还会叠加 search.exclude", text_avail), t.text_tertiary);
  } else if (hits_.empty()) {
    const std::string msg = !error_.empty() ? "正则错误：" + error_
                            : searching_ ? "正在搜索：" + note_
                            : note_.empty() ? "回车开始搜索" : "没有匹配：" + note_;
    p.text(area_.x + 12, list_top + lh, elide(p, msg, text_avail),
           error_.empty() ? t.text_tertiary : t.syntax_error);
  } else {
    const std::string head = truncated_
                                 ? "前 " + std::to_string(hits_.size()) + " 条（已达显示上限）"
                                 : std::to_string(hits_.size()) + " 条结果";
    p.text(area_.x + 12, list_top + asc, elide(p, head, area_.w - 24), t.text_secondary);

    const double body = std::max(0.0, area_.bottom() - (list_top + lh + 6));
    const double vis_rows = std::max(1.0, body / row_h());
    const int n_hits = static_cast<int>(hits_.size());
    scroll_.clamp(n_hits, vis_rows);

    p.save();
    p.clip(Rect{area_.x, list_top + lh + 6, area_.w, body});
    scroll_.step_frame();
    const int first = scroll_.draw_first_row(n_hits);
    const int end = scroll_.draw_end_row(n_hits, vis_rows);
    double y = list_top + lh + 6 - scroll_.draw_frac_y(row_h(), p.pixel_scale());
    for (int i = first; i < end; ++i) {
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
          const std::string_view m(shown.data() + h.preview_col, h.length);
          const std::string_view suffix(shown.data() + h.preview_col + h.length,
                                        shown.size() - h.preview_col - h.length);
          double x = area_.x + 12;
          p.text(x, baseline, prefix, t.text_secondary);
          x += p.text_width(prefix);
          p.fill({x, y + lh - 1, p.text_width(m), lh + 1}, t.selection);
          p.text(x, baseline, m, t.accent);
          x += p.text_width(m);
          p.text(x, baseline, suffix, t.text_secondary);
        }
      }
      y += row_h();
    }
    p.restore();
  }

  // 悬停提示：按钮上只有 Aa / ab / .* / AB，不写清楚没人知道是什么。
  if (hot_option_ >= 0 && hot_option_ < 4) {
    std::string tip;
    switch (hot_option_) {
      case 0:
        tip = std::string("区分大小写：") +
              (options_.case_sensitive ? "开（必须大小写一致）" : "关（忽略大小写）") + "（Alt+C）";
        break;
      case 1:
        tip = std::string("全词匹配：") + (options_.whole_word ? "开（只匹配完整单词）" : "关") +
              "（Alt+W）";
        break;
      case 2:
        tip = std::string("正则表达式：") + (options_.regex ? "开" : "关") + "（Alt+R）";
        break;
      default:
        tip = std::string("替换时保留大小写：") + (options_.preserve_case ? "开" : "关") +
              "（Alt+P）";
        break;
    }
    const Rect opt = option_rect(hot_option_);
    const double tip_w = p.text_width(tip) + 16;
    const double tip_h = lh + 10;
    const double tip_x = std::clamp(opt.x + opt.w / 2 - tip_w / 2, area_.x + 4,
                                    std::max(area_.x + 4, area_.right() - 4 - tip_w));
    const Rect box{tip_x, opt.bottom() + 6, tip_w, tip_h};
    p.fill_rounded(box, 5, t.elevated);
    p.frame_rounded(box, 5, t.border, 1);
    p.text(box.x + 8, box.y + (tip_h - lh) / 2 + asc, tip, t.text_primary);
  }
  p.restore();
}

size_t SearchView::offset_at(Field field, double x) const {
  const TextEdit& e = edit(field);
  const Rect box = field_rect(field);
  const double target = x - (box.x + 9 - e.scroll);
  double pen = 0;
  size_t pos = 0;
  while (pos < e.text.size()) {
    const size_t next = core::next_codepoint(e.text, pos);
    const double width = measure(std::string_view(e.text).substr(pos, next - pos));
    if (target < pen + width / 2) return pos;
    pen += width;
    pos = next;
  }
  return e.text.size();
}

int SearchView::mouse_down(double x, double y, bool shift) {
  if (!visible_) return -1;
  ++ui_rev_;
  dragging_ = false;
  {
    const Rect all_btn = replace_all_button_rect();
    if (x >= all_btn.x && x < all_btn.right() && y >= all_btn.y && y < all_btn.bottom()) {
      set_focus(true);
      return -4;
    }
    const Rect one_btn = replace_one_button_rect();
    if (x >= one_btn.x && x < one_btn.right() && y >= one_btn.y && y < one_btn.bottom()) {
      set_focus(true);
      return -5;
    }
  }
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
  Field field = Field::Query;
  if (field_at(x, y, field)) {
    field_ = field;
    set_focus(true);
    move_cursor(edit(field_), offset_at(field_, x), shift);
    dragging_ = true;
    return -2;
  }
  set_focus(false);
  const double top = option_rect(0).bottom() + 16 + lh_;
  if (y < top) return -1;
  const int idx = scroll_.hit_row(y - top, row_h(), static_cast<int>(hits_.size()));
  if (idx < 0) return -1;
  selected_ = idx;
  return idx;
}

void SearchView::mouse_move(double x, double y) {
  if (!visible_) return;
  const int prev_opt = hot_option_;
  const int prev_hot = hot_;
  const bool prev_replace_one = hot_replace_one_;
  const bool prev_replace_all = hot_replace_all_;
  if (focus_ && dragging_) {
    move_cursor(edit(field_), offset_at(field_, x), true);
    ++ui_rev_;
  }
  const auto in_rect = [&](const Rect& r) {
    return x >= r.x && x < r.right() && y >= r.y && y < r.bottom();
  };
  hot_replace_one_ = in_rect(replace_one_button_rect());
  hot_replace_all_ = in_rect(replace_all_button_rect());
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
    hot_ = scroll_.hit_row(y - top, row_h(), static_cast<int>(hits_.size()));
  }
  if (hot_option_ != prev_opt || hot_ != prev_hot || hot_replace_one_ != prev_replace_one ||
      hot_replace_all_ != prev_replace_all)
    ++ui_rev_;
}

void SearchView::mouse_up() { dragging_ = false; }

void SearchView::select_hit(int index) {
  if (hits_.empty()) {
    selected_ = -1;
    ++ui_rev_;
    return;
  }
  selected_ = std::clamp(index, 0, static_cast<int>(hits_.size()) - 1);
  ensure_selected_visible();
  ++ui_rev_;
}

void SearchView::scroll(double rows) {
  const double body = area_.bottom() - (option_rect(0).bottom() + 16 + lh_);
  scroll_.wheel_by_rows(rows, lh_, row_h(), static_cast<int>(hits_.size()),
                        std::max(1.0, body / row_h()));
}

}  // namespace ui
