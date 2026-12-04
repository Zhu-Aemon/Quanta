#include "ui/find_bar.h"

#include <algorithm>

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
  replace_mode_ = replace;
  focus_ = 0;
  index_ = 0;
  total_ = 0;
  in_selection_ = false;
  fresh_ = true;  // 和 VS Code 一致：打开后第一次输入覆盖上次的搜索词
  if (!seed.empty()) query_.assign(seed);
}

void FindBar::close() {
  active_ = false;
  focus_ = 0;
  total_ = 0;
  index_ = 0;
}

void FindBar::set_status(int index, int total) {
  index_ = index;
  total_ = total;
}

void FindBar::place(Rect area) {
  const double h = replace_mode_ ? kPad * 3 + kRowH * 2 : kPad * 2 + kRowH;
  box_ = Rect{area.right() - kBarW - 18, area.y + 8, kBarW, h};
  layout();
}

void FindBar::layout() {
  double x = box_.x + kPad;
  const double y = box_.y + kPad;
  const double side = kBtn + kGap;  // 每个右侧小按钮占的宽度

  // 右侧按钮从右往左排：× ↑ ↓ Aa，替换模式下第二行放「替换」「全部替换」
  close_ = Rect{box_.right() - kPad - kBtn, y, kBtn, kBtn};
  next_ = Rect{close_.x - kGap - kBtn, y, kBtn, kBtn};
  prev_ = Rect{next_.x - kGap - kBtn, y, kBtn, kBtn};
  case_ = Rect{prev_.x - kGap - kBtn - 10, y, kBtn + 10, kBtn};
  word_ = Rect{case_.x - kGap - kBtn - 10, y, kBtn + 10, kBtn};
  regex_btn_ = Rect{word_.x - kGap - kBtn - 10, y, kBtn + 10, kBtn};
  sel_btn_ = Rect{regex_btn_.x - kGap - kBtn - 10, y, kBtn + 10, kBtn};

  field_a_ = Rect{x, y, sel_btn_.x - kGap - x, kRowH};
  field_b_ = Rect{0, 0, 0, 0};
  repl_one_ = Rect{0, 0, 0, 0};
  repl_all_ = Rect{0, 0, 0, 0};
  if (replace_mode_) {
    const double y2 = y + kRowH + kGap;
    repl_all_ = Rect{box_.right() - kPad - 96, y2, 96, kRowH};
    repl_one_ = Rect{repl_all_.x - kGap - 64, y2, 64, kRowH};
    field_b_ = Rect{x, y2, repl_one_.x - kGap - x, kRowH};
  }
  (void)side;
}

void FindBar::draw(Painter& p, const Theme& t) {
  if (!active_) return;
  layout();

  p.fill(Rect{box_.x + 2, box_.y + 3, box_.w, box_.h}, Color::hex(0x000000, 0.28));
  p.fill(box_, t.elevated);
  p.frame(box_, t.border, 1);

  const auto field = [&](const Rect& r, const std::string& s, bool focused, std::string_view hint) {
    p.fill(r, t.panel);
    p.frame(r, focused ? t.accent : t.hairline, 1);
    const double base = r.y + (r.h - p.line_height()) / 2 + p.ascent();
    if (s.empty()) {
      p.text(r.x + 8, base, hint, t.text_tertiary);
    } else {
      if (focused && fresh_)
        p.fill({r.x + 5, r.y + 3, p.text_width(s) + 6, r.h - 6}, t.selection);
      p.text(r.x + 8, base, s, t.text_primary);
    }
    if (focused) {
      const double cx = r.x + 8 + p.text_width(s) + 1;
      p.fill({cx, r.y + 5, 1.5, r.h - 10}, t.accent);
    }
  };

  field(field_a_, query_, focus_ == 0, "查找");
  if (replace_mode_) field(field_b_, replacement_, focus_ == 1, "替换为");

  const auto button = [&](const Rect& r, std::string_view label, bool hot) {
    p.fill(r, hot ? t.hover : t.panel);
    p.frame(r, t.hairline, 1);
    const double w = p.text_width(label);
    p.text(r.x + (r.w - w) / 2, r.y + (r.h - p.line_height()) / 2 + p.ascent(), label,
           hot ? t.text_primary : t.text_secondary);
  };

  button(prev_, "↑", false);
  button(next_, "↓", false);
  button(case_, "Aa", case_sensitive_);
  button(word_, "ab", whole_word_);
  button(regex_btn_, ".*", regex_);
  button(sel_btn_, "选", in_selection_);
  button(close_, "×", false);
  if (replace_mode_) {
    button(repl_one_, "替换", false);
    button(repl_all_, "全部替换", false);
  }

  // 计数：放在查找框右端外侧空间（找不到就省略，不挤爆布局）
  std::string status;
  if (!query_.empty()) {
    if (total_ == 0)
      status = "无结果";
    else
      status = std::to_string(index_) + "/" + std::to_string(total_);
  }
  if (!status.empty()) {
    const double w = p.text_width(status);
    const double x = word_.x - kGap - w;
    if (x > field_a_.x + 40) {
      p.fill({x - 4, field_a_.y + 4, w + 8, field_a_.h - 8}, t.panel);
      p.text(x, field_a_.y + (field_a_.h - p.line_height()) / 2 + p.ascent(), status,
             total_ == 0 ? t.syntax_string : t.text_tertiary);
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
      focus_ = 0;
      fresh_ = false;
      return FindAction::Query;
    }
    case Key::Tab:
      focus_ = (focus_ + 1) % (replace_mode_ ? 2 : 1);
      return FindAction::Nothing;
    case Key::Backspace:
      if (!editable()) return FindAction::Nothing;
      if (fresh_) {
        focused().clear();
        fresh_ = false;
        return FindAction::Query;
      }
      if (auto& f = focused(); !f.empty()) {
        f.pop_back();
        return FindAction::Query;
      }
      return FindAction::Nothing;
    default:
      break;
  }
  return FindAction::Nothing;
}

FindAction FindBar::text(std::string_view s) {
  if (!active_) return FindAction::Nothing;
  if (!editable()) return FindAction::Nothing;
  if (focus_ == 1 && !replace_mode_) return FindAction::Nothing;
  if (fresh_) {
    focused().clear();
    fresh_ = false;
  }
  focused().append(s);
  return FindAction::Query;
}

bool FindBar::hit(double x, double y) const { return active_ && inside(box_, x, y); }

FindAction FindBar::mouse_down(double x, double y) {
  if (!active_) return FindAction::Nothing;
  if (!inside(box_, x, y)) return FindAction::Close;  // 点浮层外面 = 关掉
  if (inside(field_a_, x, y)) {
    focus_ = 0;
    fresh_ = false;
    return FindAction::Nothing;
  }
  if (replace_mode_ && inside(field_b_, x, y)) {
    focus_ = 1;
    fresh_ = false;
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
  if (inside(word_, x, y)) {
    whole_word_ = !whole_word_;
    return FindAction::Query;
  }
  if (replace_mode_ && inside(repl_one_, x, y)) return FindAction::ReplaceOne;
  if (replace_mode_ && inside(repl_all_, x, y)) return FindAction::ReplaceAll;
  return FindAction::Nothing;
}

}  // namespace ui
