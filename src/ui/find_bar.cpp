#include "ui/find_bar.h"

#include <algorithm>
#include <cmath>

#include "core/text.h"
#include "ui/clipboard.h"

namespace ui {

namespace {

constexpr double kBarW = 468;
constexpr double kRowH = 26;
constexpr double kPad = 10;
constexpr double kGap = 6;
constexpr double kBtn = 24;

bool inside(const Rect& r, double x, double y) {
  return x >= r.x && x <= r.right() && y >= r.y && y <= r.bottom();
}

}  // namespace

void FindBar::open(bool replace, std::string_view seed) {
  active_ = true;
  dragging_ = false;
  hot_ = 0;
  replace_mode_ = replace;
  focus_ = 0;
  index_ = 0;
  total_ = 0;
  in_selection_ = false;
  fresh_ = true;  // 和 VS Code 一致：打开后第一次输入覆盖上次的搜索词
  if (!seed.empty()) query_.assign(seed);
  cursors_[0] = query_.size();
  cursors_[1] = replacement_.size();
  anchors_[0] = cursors_[0];
  anchors_[1] = cursors_[1];
  input_scroll_[0] = 0;
  input_scroll_[1] = 0;
}

void FindBar::close() {
  active_ = false;
  dragging_ = false;
  hot_ = 0;
  focus_ = 0;
  total_ = 0;
  index_ = 0;
}

void FindBar::set_status(int index, int total, bool truncated) {
  index_ = index;
  total_ = total;
  truncated_ = truncated;
}

bool FindBar::has_selection() const {
  const size_t i = focus_ == 0 ? 0 : 1;
  return fresh_ || cursors_[i] != anchors_[i];
}

void FindBar::selection_range(size_t& begin, size_t& end) const {
  const size_t i = focus_ == 0 ? 0 : 1;
  if (fresh_) {
    begin = 0;
    end = i == 0 ? query_.size() : replacement_.size();
    return;
  }
  begin = std::min(cursors_[i], anchors_[i]);
  end = std::max(cursors_[i], anchors_[i]);
}

std::string FindBar::selected_text() const {
  size_t begin = 0;
  size_t end = 0;
  selection_range(begin, end);
  const std::string& f = focus_ == 0 ? query_ : replacement_;
  return f.substr(begin, end - begin);
}

void FindBar::replace_selection(std::string_view text) {
  size_t begin = 0;
  size_t end = 0;
  selection_range(begin, end);
  std::string& f = focused();
  f.replace(begin, end - begin, text);
  focused_cursor() = begin + text.size();
  focused_anchor() = focused_cursor();
  fresh_ = false;
}

void FindBar::move_cursor(size_t pos, bool selecting) {
  size_t& cursor = focused_cursor();
  size_t& anchor = focused_anchor();
  if (fresh_) {
    anchor = cursor;
    fresh_ = false;
  }
  cursor = std::min(pos, focused().size());
  if (!selecting) anchor = cursor;
}

void FindBar::set_metrics(double advance, double advance_wide, double line_height,
                          double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

double FindBar::row_h() const {
  return lh_ <= 21.0 ? kRowH : std::round(lh_ + 8.0);
}

double FindBar::bar_w() const {
  return lh_ <= 21.0 ? kBarW : std::round(lh_ * 22.0);
}

double FindBar::measure(std::string_view text) const {
  double width = 0;
  for (size_t i = 0; i < text.size();) {
    const unsigned char lead = static_cast<unsigned char>(text[i]);
    width += core::utf8_wide(text, i) ? adv_wide_ : adv_;
    i += std::max<size_t>(1, core::utf8_len(lead));
  }
  return width;
}

bool FindBar::caret_view_rect(double& x, double& y, double& h) const {
  if (!active_) return false;
  const size_t i = focus_ == 0 ? 0 : 1;
  const Rect& r = i == 0 ? field_a_ : field_b_;
  const std::string& f = i == 0 ? query_ : replacement_;
  const size_t cursor = std::min(cursors_[i], f.size());
  const double caret = measure(std::string_view(f).substr(0, cursor));
  const double view_w = std::max(1.0, r.w - 16);
  double scroll = input_scroll_[i];
  if (caret < scroll) scroll = caret;
  if (caret > scroll + view_w - 2) scroll = caret - view_w + 2;
  scroll = std::clamp(scroll, 0.0, std::max(0.0, measure(f) - view_w + 2));
  x = r.x + 8 - scroll + caret + 1;
  y = r.y + 5;
  h = r.h - 10;
  return true;
}

void FindBar::place(Rect area) {
  area_ = area;
  const double rh = row_h();
  const double bw = bar_w();
  const double h = replace_mode_ ? kPad * 3 + rh * 2 : kPad * 2 + rh;
  box_ = Rect{area.right() - bw - 18, area.y + 8, bw, h};
  layout();
}

void FindBar::layout() {
  const double rh = row_h();
  const double btn = lh_ <= 21.0 ? kBtn : std::round(rh - 2.0);
  const double wide_extra = lh_ <= 21.0 ? 10.0 : std::round(lh_ * 0.5);
  double x = box_.x + kPad;
  const double y = box_.y + kPad;

  // 右侧按钮从右往左排：× ↑ ↓ Aa，替换模式下第二行放「替换」「全部替换」
  close_ = Rect{box_.right() - kPad - btn, y, btn, btn};
  next_ = Rect{close_.x - kGap - btn, y, btn, btn};
  prev_ = Rect{next_.x - kGap - btn, y, btn, btn};
  case_ = Rect{prev_.x - kGap - btn - wide_extra, y, btn + wide_extra, btn};
  word_ = Rect{case_.x - kGap - btn - wide_extra, y, btn + wide_extra, btn};
  regex_btn_ = Rect{word_.x - kGap - btn - wide_extra, y, btn + wide_extra, btn};
  sel_btn_ = Rect{regex_btn_.x - kGap - btn - wide_extra, y, btn + wide_extra, btn};

  // 「替换」开关：Ctrl+F 打开后点它就能展开替换行，不必先知道 Ctrl+H。
  const double toggle_w = std::max(btn + wide_extra, 2.0 * adv_wide_ + 14.0);
  toggle_ = Rect{sel_btn_.x - kGap - toggle_w, y, toggle_w, btn};
  field_a_ = Rect{x, y, std::max(40.0, toggle_.x - kGap - x), rh};
  field_b_ = Rect{0, 0, 0, 0};
  repl_one_ = Rect{0, 0, 0, 0};
  repl_all_ = Rect{0, 0, 0, 0};
  preserve_ = Rect{0, 0, 0, 0};
  if (replace_mode_) {
    const double y2 = y + rh + kGap;
    const double r_all_w = lh_ <= 21.0 ? 96.0 : std::round(lh_ * 4.4);
    const double r_one_w = lh_ <= 21.0 ? 64.0 : std::round(lh_ * 3.0);
    repl_all_ = Rect{box_.right() - kPad - r_all_w, y2, r_all_w, rh};
    repl_one_ = Rect{repl_all_.x - kGap - r_one_w, y2, r_one_w, rh};
    // 保留大小写只在替换时有意义，放第二行最左边，和 VS Code 的 AB 开关一致。
    preserve_ = Rect{x, y2, btn + 12.0, rh};
    field_b_ = Rect{preserve_.right() + kGap, y2,
                    std::max(40.0, repl_one_.x - kGap - (preserve_.right() + kGap)), rh};
  }
}

void FindBar::draw(Painter& p, const Theme& t) {
  if (!active_) return;
  UiFontScope ui_font(p);
  layout();

  draw_soft_shadow(p, box_, 8);
  p.fill_rounded(box_, 8, t.elevated);
  p.frame_rounded(box_, 8, t.border, 1);

  const auto field = [&](const Rect& r, const std::string& s, bool focused,
                         std::string_view hint, size_t index) {
    p.fill_rounded(r, 5, t.panel);
    p.frame_rounded(r, 5, focused ? t.accent : t.border.with_alpha(0.75), 1);
    const double base = r.y + (r.h - p.line_height()) / 2 + p.ascent();
    UiFontScope input_font(p, s.empty());
    const std::string_view text = s;
    const size_t cursor = std::min(cursors_[index], s.size());
    const double caret = p.text_width(text.substr(0, cursor));
    const double view_w = std::max(1.0, r.w - 16);
    double& scroll = input_scroll_[index];
    if (focused) {
      if (caret < scroll) scroll = caret;
      if (caret > scroll + view_w - 2) scroll = caret - view_w + 2;
    }
    scroll = std::clamp(scroll, 0.0, std::max(0.0, p.text_width(s) - view_w + 2));
    const double text_x = r.x + 8 - scroll;
    p.save();
    p.clip({r.x + 1, r.y + 1, std::max(1.0, r.w - 2), r.h - 2});
    if (s.empty()) {
      p.text(text_x, base, hint, t.text_tertiary);
    } else {
      if (focused && has_selection()) {
        size_t begin = 0;
        size_t end = 0;
        selection_range(begin, end);
        const double x = text_x + p.text_width(text.substr(0, begin));
        p.fill({x, r.y + 3, p.text_width(text.substr(begin, end - begin)), r.h - 6},
               t.selection);
      }
      p.text(text_x, base, s, t.text_primary);
    }
    if (focused) p.fill({text_x + caret + 1, r.y + 5, 1.5, r.h - 10}, t.accent);
    p.restore();
  };

  field(field_a_, query_, focus_ == 0, "查找", 0);
  if (replace_mode_) field(field_b_, replacement_, focus_ == 1, "替换为", 1);

  const auto button = [&](const Rect& r, std::string_view label, bool active, int id) {
    const bool hover = hot_ == id;
    p.fill_rounded(r, 5, active ? t.selection : (hover ? ui_hover(t) : t.panel));
    p.frame_rounded(r, 5,
                    active ? t.accent
                           : (hover ? t.accent.with_alpha(0.65) : t.border.with_alpha(0.75)),
                    1);
    const double w = p.text_width(label);
    p.text(r.x + (r.w - w) / 2, r.y + (r.h - p.line_height()) / 2 + p.ascent(), label,
           active || hover ? t.text_primary : t.text_secondary);
  };

  button(prev_, "↑", false, 1);
  button(next_, "↓", false, 2);
  button(case_, "Aa", case_sensitive_, 3);
  button(word_, "ab", whole_word_, 4);
  button(regex_btn_, ".*", regex_, 5);
  button(sel_btn_, "选", in_selection_, 6);
  button(toggle_, replace_mode_ ? "收起" : "替换", replace_mode_, 11);
  button(close_, "×", false, 7);
  if (replace_mode_) {
    button(preserve_, "AB", preserve_case_, 8);
    button(repl_one_, "替换", false, 9);
    button(repl_all_, "全部替换", false, 10);
  }

  // 计数：放在查找框右端外侧空间（找不到就省略，不挤爆布局）
  std::string status;
  if (!query_.empty()) {
    if (total_ == 0)
      status = "无结果";
    else
      status = std::to_string(index_) + "/" + std::to_string(total_) +
               (truncated_ ? "+" : "");
  }
  if (!status.empty()) {
    const double w = p.text_width(status);
    const double x = field_a_.right() - 6 - w;
    if (x > field_a_.x + 40) {
      p.fill({x - 4, field_a_.y + 4, w + 8, field_a_.h - 8}, t.panel);
      p.text(x, field_a_.y + (field_a_.h - p.line_height()) / 2 + p.ascent(), status,
             total_ == 0 ? t.syntax_string : t.text_tertiary);
    }
  }
  // 按钮悬停提示：把 Aa / ab / .* / 选 / AB 的含义和当前状态写明。
  if (hot_ != 0) {
    Rect target{};
    std::string tip;
    switch (hot_) {
      case 1:
        target = prev_;
        tip = "上一个匹配 (Shift+Enter)";
        break;
      case 2:
        target = next_;
        tip = "下一个匹配 (Enter)";
        break;
      case 3:
        target = case_;
        tip = std::string("区分大小写：") +
              (case_sensitive_ ? "开（大小写必须一致）" : "关（忽略大小写）");
        break;
      case 4:
        target = word_;
        tip = std::string("全词匹配：") + (whole_word_ ? "开（只匹配完整单词）" : "关");
        break;
      case 5:
        target = regex_btn_;
        tip = std::string("正则表达式：") + (regex_ ? "开" : "关");
        break;
      case 6:
        target = sel_btn_;
        tip = "仅在选区内查找";
        break;
      case 7:
        target = close_;
        tip = "关闭查找栏 (Esc)";
        break;
      case 8:
        target = preserve_;
        tip = std::string("替换时保留大小写：") + (preserve_case_ ? "开" : "关");
        break;
      case 9:
        target = repl_one_;
        tip = "替换当前匹配";
        break;
      case 10:
        target = repl_all_;
        tip = "全部替换";
        break;
      case 11:
        target = toggle_;
        tip = replace_mode_ ? "收起替换栏 (Ctrl+H)" : "展开替换栏 (Ctrl+H)";
        break;
      default: break;
    }
    if (!tip.empty()) {
      const double tw = p.text_width(tip) + 16.0;
      const double th = p.line_height() + 10.0;
      const double tx = std::clamp(target.x + (target.w - tw) / 2.0, box_.x,
                                   std::max(box_.x, box_.right() - tw));
      const Rect tip_box{tx, target.bottom() + 6.0, tw, th};
      draw_soft_shadow(p, tip_box, 6.0);
      p.fill_rounded(tip_box, 5.0, t.elevated);
      p.frame_rounded(tip_box, 5.0, t.border, 1.0);
      p.text(tip_box.x + 8.0, tip_box.y + (th - p.line_height()) / 2.0 + p.ascent(), tip,
             t.text_primary);
    }
  }
}

void FindBar::remember() {
  if (query_.empty()) return;
  if (!history_.empty() && history_.back() == query_) return;
  history_.erase(std::remove(history_.begin(), history_.end(), query_), history_.end());
  history_.push_back(query_);
  if (history_.size() > 20) history_.erase(history_.begin());
  hist_ = -1;
}

FindAction FindBar::key(const KeyEvent& ev) {
  if (!active_) return FindAction::Nothing;
  if (ev.ctrl && ev.alt && ev.key == Key::Enter) return FindAction::ReplaceAll;
  if (ev.alt && (ev.code == 'r' || ev.code == 'R')) {
    regex_ = !regex_;
    return FindAction::Query;
  }
  if (ev.alt && (ev.code == 'l' || ev.code == 'L')) {
    in_selection_ = !in_selection_;
    return FindAction::ToggleInSelection;
  }
  if (replace_mode_ && ev.alt && (ev.code == 'p' || ev.code == 'P')) {
    preserve_case_ = !preserve_case_;
    return FindAction::Nothing;
  }
  if (ev.ctrl && !ev.alt && editable()) {
    const char code = ev.code >= 'A' && ev.code <= 'Z' ? ev.code - 'A' + 'a' : ev.code;
    if (code == 'a') {
      fresh_ = false;
      focused_anchor() = 0;
      focused_cursor() = focused().size();
      return FindAction::Nothing;
    }
    if ((code == 'c' || code == 'x') && clipboard_ && has_selection()) {
      clipboard_->set(selected_text());
      if (code == 'x') {
        replace_selection("");
        return FindAction::Query;
      }
      return FindAction::Nothing;
    }
    if (code == 'v' && clipboard_) {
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
        return FindAction::Query;
      }
      return FindAction::Nothing;
    }
  }
  switch (ev.key) {
    case Key::Escape:
      close();
      return FindAction::Close;
    case Key::Enter:
    case Key::F3:  // 查找框里按 F3 也能继续找下一个
      return ev.shift ? FindAction::Prev : FindAction::Next;
    case Key::Up:
    case Key::Down: {
      if (!editable() || history_.empty()) return FindAction::Nothing;
      const int last = static_cast<int>(history_.size()) - 1;
      if (ev.key == Key::Up) {
        hist_ = hist_ < 0 ? last : std::max(0, hist_ - 1);
      } else {
        hist_ = hist_ < 0 ? 0 : std::min(last, hist_ + 1);
      }
      query_ = history_[static_cast<size_t>(hist_)];
      cursors_[0] = query_.size();
      anchors_[0] = cursors_[0];
      focus_ = 0;
      fresh_ = false;
      return FindAction::Query;
    }
    case Key::Tab:
      focus_ = (focus_ + 1) % (replace_mode_ ? 2 : 1);
      return FindAction::Nothing;
    case Key::Left:
    case Key::Right:
    case Key::Home:
    case Key::End: {
      if (!editable()) return FindAction::Nothing;
      const std::string& f = focused();
      if (has_selection() && !ev.shift) {
        size_t begin = 0;
        size_t end = 0;
        selection_range(begin, end);
        size_t& cursor = focused_cursor();
        if (ev.key == Key::Home)
          cursor = 0;
        else if (ev.key == Key::End)
          cursor = f.size();
        else
          cursor = ev.key == Key::Left ? begin : end;
        focused_anchor() = cursor;
        fresh_ = false;
        return FindAction::Nothing;
      }
      size_t target = focused_cursor();
      if (ev.key == Key::Home)
        target = 0;
      else if (ev.key == Key::End)
        target = f.size();
      else if (ev.key == Key::Left)
        target = core::prev_codepoint(f, target);
      else
        target = core::next_codepoint(f, target);
      move_cursor(target, ev.shift);
      return FindAction::Nothing;
    }
    case Key::Backspace:
    case Key::Delete: {
      if (!editable()) return FindAction::Nothing;
      if (has_selection()) {
        replace_selection("");
        return FindAction::Query;
      }
      std::string& f = focused();
      size_t& cursor = focused_cursor();
      if (ev.key == Key::Backspace && cursor > 0) {
        const size_t begin = core::prev_codepoint(f, cursor);
        f.erase(begin, cursor - begin);
        cursor = begin;
        focused_anchor() = begin;
      } else if (ev.key == Key::Delete && cursor < f.size()) {
        f.erase(cursor, core::next_codepoint(f, cursor) - cursor);
      } else {
        return FindAction::Nothing;
      }
      return FindAction::Query;
    }
    default:
      break;
  }
  return FindAction::Nothing;
}

FindAction FindBar::text(std::string_view s) {
  if (!active_ || s.empty()) return FindAction::Nothing;
  if (!editable()) return FindAction::Nothing;
  if (focus_ == 1 && !replace_mode_) return FindAction::Nothing;
  replace_selection(s);
  return FindAction::Query;
}

bool FindBar::hit(double x, double y) const { return active_ && inside(box_, x, y); }

size_t FindBar::offset_at(size_t field, double x) const {
  const Rect& r = field == 0 ? field_a_ : field_b_;
  const std::string& text = field == 0 ? query_ : replacement_;
  const double target = x - (r.x + 8 - input_scroll_[field]);
  double pen = 0;
  size_t pos = 0;
  while (pos < text.size()) {
    const size_t next = core::next_codepoint(text, pos);
    const double width = measure(std::string_view(text).substr(pos, next - pos));
    if (target < pen + width / 2) return pos;
    pen += width;
    pos = next;
  }
  return text.size();
}

FindAction FindBar::mouse_down(double x, double y, bool shift) {
  if (!active_) return FindAction::Nothing;
  if (!inside(box_, x, y)) {
    // 点浮层外面（编辑器/侧栏）= 关掉，否则键位会继续被查找框吞掉，点完编辑区还打不了字。
    close();
    return FindAction::Close;
  }
  dragging_ = false;
  if (inside(field_a_, x, y)) {
    focus_ = 0;
    fresh_ = false;
    move_cursor(offset_at(0, x), shift);
    dragging_ = true;
    return FindAction::Nothing;
  }
  if (replace_mode_ && inside(field_b_, x, y)) {
    focus_ = 1;
    fresh_ = false;
    move_cursor(offset_at(1, x), shift);
    dragging_ = true;
    return FindAction::Nothing;
  }
  if (inside(close_, x, y)) {
    close();
    return FindAction::Close;
  }
  if (inside(prev_, x, y)) return FindAction::Prev;
  if (inside(next_, x, y)) return FindAction::Next;
  if (inside(case_, x, y)) {
    case_sensitive_ = !case_sensitive_;
    return FindAction::Query;
  }
  if (inside(regex_btn_, x, y)) {
    regex_ = !regex_;
    return FindAction::Query;
  }
  if (inside(sel_btn_, x, y)) {
    in_selection_ = !in_selection_;
    return FindAction::ToggleInSelection;
  }
  if (inside(toggle_, x, y)) {
    replace_mode_ = !replace_mode_;
    if (!replace_mode_) focus_ = 0;
    place(area_);
    return FindAction::Nothing;
  }
  if (inside(word_, x, y)) {
    whole_word_ = !whole_word_;
    return FindAction::Query;
  }
  if (replace_mode_ && inside(preserve_, x, y)) {
    preserve_case_ = !preserve_case_;
    return FindAction::Nothing;
  }
  if (replace_mode_ && inside(repl_one_, x, y)) return FindAction::ReplaceOne;
  if (replace_mode_ && inside(repl_all_, x, y)) return FindAction::ReplaceAll;
  return FindAction::Nothing;
}

void FindBar::mouse_move(double x, double y) {
  if (!active_) return;
  if (dragging_) {
    move_cursor(offset_at(focus_ == 0 ? 0 : 1, x), true);
    return;
  }
  layout();
  if (inside(prev_, x, y))
    hot_ = 1;
  else if (inside(next_, x, y))
    hot_ = 2;
  else if (inside(case_, x, y))
    hot_ = 3;
  else if (inside(word_, x, y))
    hot_ = 4;
  else if (inside(regex_btn_, x, y))
    hot_ = 5;
  else if (inside(sel_btn_, x, y))
    hot_ = 6;
  else if (inside(close_, x, y))
    hot_ = 7;
  else if (inside(toggle_, x, y))
    hot_ = 11;
  else if (replace_mode_ && inside(preserve_, x, y))
    hot_ = 8;
  else if (replace_mode_ && inside(repl_one_, x, y))
    hot_ = 9;
  else if (replace_mode_ && inside(repl_all_, x, y))
    hot_ = 10;
  else
    hot_ = 0;
}

void FindBar::mouse_up() { dragging_ = false; }

}  // namespace ui
