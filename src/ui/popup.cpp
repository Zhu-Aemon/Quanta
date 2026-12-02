#include "ui/popup.h"

#include <algorithm>

#include "core/text.h"

namespace ui {
namespace {

constexpr double kPadX = 14;
constexpr double kPadY = 4;

double run_width(std::string_view s, double adv, double adv_wide) {
  double w = 0;
  for (size_t i = 0; i < s.size();) {
    const unsigned char lead = static_cast<unsigned char>(s[i]);
    w += core::utf8_wide(lead) ? adv_wide : adv;
    i += std::max<size_t>(1, core::utf8_len(lead));
  }
  return w;
}

}  // namespace

void ContextMenu::open(double x, double y, std::vector<Item> items) {
  if (items.empty()) return;
  items_ = std::move(items);
  hot_ = 0;
  active_ = true;
  const Rect b = box();
  // 贴边时往回收，别让菜单跑出窗口
  x_ = std::clamp(x, area_.x, std::max(area_.x, area_.right() - b.w));
  y_ = std::clamp(y, area_.y, std::max(area_.y, area_.bottom() - b.h));
}

void ContextMenu::close() {
  active_ = false;
  items_.clear();
  hot_ = -1;
}

void ContextMenu::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

Rect ContextMenu::box() const {
  double w = 0;
  for (const Item& it : items_) w = std::max(w, run_width(it.label, adv_, adv_wide_));
  w = std::max(140.0, w + kPadX * 2 + 40);
  return {x_, y_, w, static_cast<double>(items_.size()) * row_h() + kPadY * 2};
}

int ContextMenu::row_at(double x, double y) const {
  const Rect b = box();
  if (x < b.x || x > b.right() || y < b.y || y > b.bottom()) return -1;
  const int i = static_cast<int>((y - b.y - kPadY) / row_h());
  return (i >= 0 && i < static_cast<int>(items_.size())) ? i : -1;
}

void ContextMenu::draw(Painter& p, const Theme& t) {
  if (!active_) return;
  const Rect b = box();
  p.save();
  p.fill({b.x + 2, b.y + 3, b.w, b.h}, t.window.with_alpha(0.35));
  p.fill(b, t.elevated);
  p.frame(b, t.hairline, 1);
  for (size_t i = 0; i < items_.size(); ++i) {
    const double y = b.y + kPadY + static_cast<double>(i) * row_h();
    if (items_[i].separator) {
      p.fill({b.x + kPadX, y + row_h() / 2, b.w - kPadX * 2, 1}, t.hairline);
      continue;
    }
    if (static_cast<int>(i) == hot_) p.fill({b.x + 1, y, b.w - 2, row_h()}, t.selection);
    p.text(b.x + kPadX, y + (row_h() - lh_) / 2 + asc_, items_[i].label,
           static_cast<int>(i) == hot_ ? t.text_primary : t.text_secondary);
  }
  p.restore();
}

bool ContextMenu::mouse_down(double x, double y) {
  if (!active_) return false;
  const int i = row_at(x, y);
  // 回调里可能再开一个菜单（删除确认），所以先把状态收干净再回调
  std::function<void()> run = (i >= 0 && i < static_cast<int>(items_.size())) ? items_[i].run : nullptr;
  close();
  if (run) run();
  return true;
}

void ContextMenu::mouse_move(double x, double y) {
  if (!active_) return;
  const int i = row_at(x, y);
  if (i >= 0) hot_ = i;
}

bool ContextMenu::key(const KeyEvent& ev) {
  if (!active_) return false;
  if (ev.key == Key::Escape) {
    close();
    return true;
  }
  if (ev.key == Key::Up || ev.key == Key::Down) {
    const int step = ev.key == Key::Down ? 1 : -1;
    const int n = static_cast<int>(items_.size());
    int i = hot_ + step;
    // 分隔线不可选，跳过去
    while (i >= 0 && i < n && items_[static_cast<size_t>(i)].separator) i += step;
    if (i >= 0 && i < n) hot_ = i;
    return true;
  }
  if (ev.key == Key::Enter) {
    const int i = hot_;
    std::function<void()> run = (i >= 0 && i < static_cast<int>(items_.size())) ? items_[i].run : nullptr;
    close();
    if (run) run();
    return true;
  }
  return true;
}

void Prompt::open(std::string title, std::string value, std::function<void(const std::string&)> submit) {
  title_ = std::move(title);
  value_ = std::move(value);
  submit_ = std::move(submit);
  active_ = true;
  fresh_ = !value_.empty();
}

void Prompt::close() {
  active_ = false;
  title_.clear();
  value_.clear();
  submit_ = nullptr;
}

void Prompt::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

Rect Prompt::box() const {
  const double w = std::min(520.0, std::max(240.0, area_.w - 120));
  return {area_.x + (area_.w - w) / 2, area_.y + 110, w, 78};
}

void Prompt::draw(Painter& p, const Theme& t) {
  if (!active_) return;
  const Rect b = box();
  p.save();
  p.fill({b.x + 3, b.y + 4, b.w, b.h}, t.window.with_alpha(0.4));
  p.fill(b, t.elevated);
  p.frame(b, t.hairline, 1);
  p.text(b.x + 18, b.y + 8 + asc_, title_, t.text_secondary);
  const Rect input{b.x + 16, b.y + 38, b.w - 32, 30};
  p.fill(input, t.window);
  p.frame(input, t.accent, 1);
  p.save();
  p.clip({input.x + 6, input.y, input.w - 12, input.h});
  if (fresh_ && !value_.empty()) {
    const double sw = run_width(value_, adv_, adv_wide_);
    p.fill({input.x + 8, input.y + 4, sw + 4, input.h - 8}, t.accent.with_alpha(0.35));
  }
  p.text(input.x + 10, input.y + (input.h - lh_) / 2 + asc_, value_, t.text_primary);
  const double w = run_width(value_, adv_, adv_wide_);
  p.fill({input.x + 10 + w + 1, input.y + 6, 1.5, input.h - 12}, t.accent);
  p.restore();
  p.restore();
}

void Prompt::text(std::string_view s) {
  if (!active_) return;
  if (fresh_) {
    value_.clear();
    fresh_ = false;
  }
  value_.append(s);
}

bool Prompt::key(const KeyEvent& ev) {
  if (!active_) return false;
  if (ev.key == Key::Escape) {
    close();
    return true;
  }
  if (ev.key == Key::Backspace) {
    fresh_ = false;
    // 按 UTF-8 删一整个字符
    while (!value_.empty() && (static_cast<unsigned char>(value_.back()) & 0xC0) == 0x80) value_.pop_back();
    if (!value_.empty()) value_.pop_back();
    return true;
  }
  if (ev.key == Key::Enter) {
    const std::string v = value_;
    std::function<void(const std::string&)> submit = submit_;
    close();
    if (submit && !v.empty()) submit(v);
    return true;
  }
  return true;
}

}  // namespace ui
