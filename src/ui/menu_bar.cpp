#include "ui/menu_bar.h"

#include <algorithm>

namespace ui {

namespace {

constexpr double kPadX = 14;      // 标题与条目的左右内边距
constexpr double kEntryH = 24;
constexpr double kSepH = 9;
constexpr double kPopupPad = 6;
constexpr double kMinPopupW = 180;

double baseline_in(double top, double h, double lh, double asc) { return top + (h - lh) / 2 + asc; }

bool inside(const Rect& r, double x, double y) {
  return x >= r.x && x <= r.right() && y >= r.y && y <= r.bottom();
}

}  // namespace

void MenuBar::close() {
  open_ = -1;
  hot_entry_ = -1;
}

void MenuBar::draw(Painter& p, const Theme& t, double width) {
  p.fill(Rect{0, 0, width, kHeight}, t.panel);
  p.fill(Rect{0, kHeight - 1, width, 1}, t.hairline);

  const double lh = p.line_height();
  const double asc = p.ascent();

  titles_.assign(menus_.size(), Box{});
  double x = 6;
  for (size_t i = 0; i < menus_.size(); ++i) {
    const double w = p.text_width(menus_[i].title) + kPadX * 2;
    titles_[i] = Box{x, x + w};
    if (open_ == static_cast<int>(i))
      p.fill(Rect{x, 0, w, kHeight}, t.elevated);
    else if (hot_title_ == static_cast<int>(i))
      p.fill(Rect{x, 0, w, kHeight}, t.hover);
    p.text(x + kPadX, baseline_in(0, kHeight, lh, asc), menus_[i].title, t.text_primary);
    x += w + 2;
  }

  popup_entries_.clear();
  popup_ = Rect{};
  if (open_ < 0 || open_ >= static_cast<int>(menus_.size())) return;
  const Menu& m = menus_[static_cast<size_t>(open_)];

  double w = kMinPopupW;
  for (const MenuEntry& e : m.entries) {
    if (e.separator) continue;
    double ew = kPadX * 3 + p.text_width(e.label);
    if (!e.accel.empty()) ew += p.text_width(e.accel) + kPadX * 2;
    w = std::max(w, ew);
  }
  double h = kPopupPad * 2;
  for (const MenuEntry& e : m.entries) h += e.separator ? kSepH : kEntryH;

  const double px = titles_[static_cast<size_t>(open_)].x0;
  const double py = kHeight;
  popup_ = Rect{px, py, w, h};
  p.fill(Rect{px + 3, py + 4, w, h}, Color::hex(0x000000, 0.28));
  p.fill(popup_, t.elevated);
  p.frame(popup_, t.border, 1);

  double y = py + kPopupPad;
  for (size_t i = 0; i < m.entries.size(); ++i) {
    const MenuEntry& e = m.entries[i];
    if (e.separator) {
      p.fill(Rect{px + 8, y + kSepH / 2, w - 16, 1}, t.border);
      y += kSepH;
      continue;
    }
    const Rect r{px + 1, y, w - 2, kEntryH};
    popup_entries_.push_back(PopupEntry{r, i});
    if (hot_entry_ == static_cast<int>(i) && e.enabled) p.fill(r, t.hover);
    p.text(px + kPadX, baseline_in(y, kEntryH, lh, asc), e.label, e.enabled ? t.text_primary : t.text_tertiary);
    if (!e.accel.empty())
      p.text(px + w - kPadX - p.text_width(e.accel), baseline_in(y, kEntryH, lh, asc), e.accel,
             t.text_tertiary);
    y += kEntryH;
  }
}

void MenuBar::mouse_move(double x, double y) {
  hot_title_ = y < kHeight ? title_at(x) : -1;
  hot_entry_ = entry_at(x, y);
}

void MenuBar::mouse_down(double x, double y) {
  if (y < kHeight) {
    const int i = title_at(x);
    if (i < 0) {
      close();
      return;
    }
    open_ = (open_ == i) ? -1 : i;
    hot_entry_ = -1;
    return;
  }
  if (open_ < 0) return;
  const int i = entry_at(x, y);
  if (i < 0) {
    if (!inside(popup_, x, y)) close();
    return;
  }
  const MenuEntry& e = menus_[static_cast<size_t>(open_)].entries[static_cast<size_t>(i)];
  const bool run = e.enabled && static_cast<bool>(e.run);
  close();
  if (run) e.run();
}

void MenuBar::key(const KeyEvent& ev) {
  if (ev.key == Key::Escape) close();
}

int MenuBar::title_at(double x) const {
  for (size_t i = 0; i < titles_.size(); ++i)
    if (x >= titles_[i].x0 && x <= titles_[i].x1) return static_cast<int>(i);
  return -1;
}

int MenuBar::entry_at(double x, double y) const {
  if (open_ < 0 || !inside(popup_, x, y)) return -1;
  for (const PopupEntry& pe : popup_entries_)
    if (inside(pe.rect, x, y)) return static_cast<int>(pe.index);
  return -1;
}

}  // namespace ui
