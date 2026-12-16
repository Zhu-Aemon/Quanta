#include "ui/menu_bar.h"

#include <algorithm>
#include <cmath>

namespace ui {

namespace {

constexpr double kPadX = 16;      // 标题与条目的左右内边距
constexpr double kMinEntryH = 28;
constexpr double kPopupPad = 8;
constexpr double kMinPopupW = 220;

double baseline_in(double top, double h, double lh, double asc) { return top + (h - lh) / 2 + asc; }

bool inside(const Rect& r, double x, double y) {
  return x >= r.x && x <= r.right() && y >= r.y && y <= r.bottom();
}

}  // namespace

void MenuBar::open_index(int index) {
  if (index < 0 || index >= static_cast<int>(menus_.size())) return;
  open_ = index;
  hot_title_ = index;
  hot_entry_ = -1;
  first_ = 0;
}

void MenuBar::close() {
  open_ = -1;
  hot_entry_ = -1;
  first_ = 0;
  max_first_ = 0;
}

bool MenuBar::hit(double x, double y) const {
  return open_ >= 0 && inside(popup_, x, y);
}

void MenuBar::scroll(double rows) {
  if (open_ < 0 || max_first_ <= 0) return;
  const int step = rows > 0 ? 3 : -3;
  first_ = std::clamp(first_ + step, 0, max_first_);
}

void MenuBar::draw(Painter& p, const Theme& t, double width, double height) {
  UiFontScope ui_font(p);
  const double lh = p.line_height();
  const double asc = p.ascent();
  height_ = lh <= 21.0 ? kHeight : std::round(lh + 14.0);
  const double pad_x = lh <= 21.0 ? kPadX : std::round(lh * 0.58);
  const double gap_x = lh <= 21.0 ? 2.0 : 6.0;
  const double entry_h = lh <= 21.0 ? std::max(kMinEntryH, lh + 8.0) : std::round(lh + 4.0);
  const double sep_h = lh <= 21.0 ? std::max(10.0, std::round(lh * 0.45))
                                    : std::max(8.0, std::round(lh * 0.30));
  const double header_h = std::round(lh + 10.0);
  auto hidden = [](const MenuEntry& e) { return e.palette_only; };
  auto is_rule = [](const MenuEntry& e) { return e.separator || (e.header && e.label.empty()); };
  auto step_of = [&](const MenuEntry& e) {
    if (is_rule(e)) return sep_h;
    if (e.header) return header_h;
    return entry_h;
  };

  p.fill(Rect{0, 0, width, height_}, t.panel);
  p.fill(Rect{0, height_ - 1, width, 1}, t.hairline);

  titles_.assign(menus_.size(), Box{});
  double x = lh <= 21.0 ? 8.0 : 12.0;
  for (size_t i = 0; i < menus_.size(); ++i) {
    const double w = p.text_width(menus_[i].title) + pad_x * 1.5;
    titles_[i] = Box{x, x + w};
    if (open_ == static_cast<int>(i))
      p.fill_rounded(Rect{x + 2, 4, w - 4, height_ - 8}, 6, ui_active_row(t));
    else if (hot_title_ == static_cast<int>(i))
      p.fill_rounded(Rect{x + 2, 4, w - 4, height_ - 8}, 6, ui_hover(t));
    p.text(x + pad_x * 0.75, baseline_in(0, height_, lh, asc), menus_[i].title, t.text_primary);
    x += w + gap_x;
  }

  popup_entries_.clear();
  popup_ = Rect{};
  if (open_ < 0 || open_ >= static_cast<int>(menus_.size())) return;
  const Menu& m = menus_[static_cast<size_t>(open_)];

  double w = kMinPopupW;
  for (const MenuEntry& e : m.entries) {
    if (hidden(e) || is_rule(e)) continue;
    double ew = pad_x * 3 + p.text_width(e.label);
    if (!e.accel.empty()) ew += p.text_width(e.accel) + pad_x * 2;
    w = std::max(w, ew);
  }
  double content_h = kPopupPad * 2;
  for (const MenuEntry& e : m.entries)
    if (!hidden(e)) content_h += step_of(e);
  content_h_ = content_h;
  const double py = height_ + 2;
  // 窗口矮时菜单收在窗口内，先固定页高 h，再按 h 从末尾反推最大起始索引，保证末页占满不裁切。
  const double available = std::max(entry_h * 2, height - py - 8);
  const bool need_scroll = content_h > available;
  if (need_scroll) w += 8.0;

  // 以第一页能放下的完整条目数固定面板高度；滚动时菜单不会忽高忽低。
  double page_h = kPopupPad * 2;
  int page_shown = 0;
  for (int i = 0; i < static_cast<int>(m.entries.size()); ++i) {
    const MenuEntry& e = m.entries[static_cast<size_t>(i)];
    if (hidden(e)) continue;
    const double step = step_of(e);
    if (page_shown > 0 && page_h + step > available) break;
    page_h += step;
    ++page_shown;
  }
  const double h = std::min(content_h, page_h);
  int last = static_cast<int>(m.entries.size()) - 1;
  while (last >= 0 && hidden(m.entries[static_cast<size_t>(last)])) --last;
  int max_first = 0;
  if (need_scroll && last >= 0) {
    double tail_h = kPopupPad * 2;
    int k = last;
    while (k >= 0) {
      const MenuEntry& e = m.entries[static_cast<size_t>(k)];
      if (hidden(e)) {
        --k;
        continue;
      }
      const double step = step_of(e);
      if (k < last && tail_h + step > h + 0.5) break;
      tail_h += step;
      max_first = k;
      --k;
    }
  }
  max_first_ = max_first;
  first_ = std::clamp(first_, 0, max_first_);
  const double content_bottom = py + h - kPopupPad;

  // 右侧菜单和长快捷键也可能超出窗口；先限宽，再整体向左收。
  w = std::min(w, std::max(0.0, width - 8));
  const double px = std::clamp(titles_[static_cast<size_t>(open_)].x0, 4.0,
                               std::max(4.0, width - w - 4));
  popup_ = Rect{px, py, w, h};
  draw_soft_shadow(p, popup_, 8);
  p.fill_rounded(popup_, 8, t.elevated);
  p.frame_rounded(popup_, 8, t.border, 1);

  p.save();
  p.clip(popup_);
  const double accel_pad = kPadX + (need_scroll ? 8.0 : 0.0);
  double y = py + kPopupPad;
  for (int i = first_; i < static_cast<int>(m.entries.size()); ++i) {
    const MenuEntry& e = m.entries[static_cast<size_t>(i)];
    if (hidden(e)) continue;
    const double step = step_of(e);
    if (y + step > content_bottom + 0.5) break;
    if (is_rule(e)) {
      p.fill(Rect{px + 14, y + step / 2, w - 28, 1}, t.hairline);
      y += step;
      continue;
    }
    if (e.header) {
      p.text(px + kPadX, baseline_in(y, header_h, lh, asc), e.label, t.text_tertiary);
      y += header_h;
      continue;
    }
    const Rect r{px + 6, y + 1, w - (need_scroll ? 18.0 : 12.0), entry_h - 2};
    popup_entries_.push_back(PopupEntry{r, static_cast<size_t>(i)});
    if (hot_entry_ == i && e.enabled) p.fill_rounded(r, 6, ui_active_row(t));
    p.text(px + kPadX, baseline_in(y, entry_h, lh, asc), e.label,
           e.enabled ? t.text_primary : t.text_tertiary);
    if (!e.accel.empty())
      p.text(px + w - accel_pad - p.text_width(e.accel), baseline_in(y, entry_h, lh, asc), e.accel,
             hot_entry_ == i && e.enabled ? t.text_secondary : t.text_tertiary);
    y += entry_h;
  }
  p.restore();

  // 还有条目在视口外时，在右侧画一条细圆角滚动条，别让人以为菜单被截断了。
  if (content_h > available) {
    const double track_x = px + w - 5;
    const double track_y = py + 6;
    const double track_h = std::max(1.0, h - 12);
    const double thumb_h = std::max(18.0, track_h * h / content_h);
    const double span = std::max(1.0, track_h - thumb_h);
    const double frac = max_first_ > 0 ? static_cast<double>(first_) / max_first_ : 0.0;
    p.fill_rounded(Rect{track_x, track_y, 3, track_h}, 1.5, t.text_tertiary.with_alpha(0.10));
    p.fill_rounded(Rect{track_x, track_y + span * frac, 3, thumb_h}, 1.5,
                   t.text_tertiary.with_alpha(0.5));
  }
}

void MenuBar::mouse_move(double x, double y) {
  const int title = y < height_ ? title_at(x) : -1;
  // 菜单已经打开时，鼠标横着扫过其他标题要直接切过去（VS Code/Windows 菜单的肌肉记忆）。
  // 否则用户得先点空白关掉、再点下一个，手感很硬。
  if (open_ >= 0 && title >= 0 && title != open_) {
    open_ = title;
    hot_entry_ = -1;
    first_ = 0;
  }
  hot_title_ = title;
  hot_entry_ = entry_at(x, y);
}

void MenuBar::mouse_down(double x, double y) {
  if (y < height_) {
    const int i = title_at(x);
    if (i < 0) {
      close();
      return;
    }
    open_ = (open_ == i) ? -1 : i;
    hot_entry_ = -1;
    first_ = 0;
    return;
  }
  if (open_ < 0) return;
  const int i = entry_at(x, y);
  if (i < 0) {
    if (!inside(popup_, x, y)) close();
    return;
  }
  const MenuEntry& e = menus_[static_cast<size_t>(open_)].entries[static_cast<size_t>(i)];
  if (e.header || e.palette_only || !e.enabled || !e.run) return;
  close();
  e.run();
}

void MenuBar::key(const KeyEvent& ev) {
  if (ev.key == Key::Escape) {
    close();
    return;
  }
  if (open_ < 0) return;

  if (ev.key == Key::Left || ev.key == Key::Right) {
    const int n = static_cast<int>(menus_.size());
    if (n == 0) return;
    const int step = ev.key == Key::Right ? 1 : -1;
    open_ = (open_ + step + n) % n;
    hot_entry_ = -1;
    first_ = 0;
    return;
  }

  if (ev.key == Key::Up || ev.key == Key::Down) {
    const Menu& m = menus_[static_cast<size_t>(open_)];
    const int n = static_cast<int>(m.entries.size());
    if (n == 0) return;
    int idx = hot_entry_;
    if (idx < 0) idx = ev.key == Key::Down ? -1 : n;
    for (int step = 0; step < n; ++step) {
      idx = (idx + (ev.key == Key::Down ? 1 : -1) + n) % n;
      const MenuEntry& e = m.entries[static_cast<size_t>(idx)];
      if (!e.separator && !e.header && !e.palette_only && e.enabled) break;
    }
    hot_entry_ = idx;
    // 让键盘选中的条目落在已经画出来的那一页里；分页范围由上一帧 draw 记录。
    if (!popup_entries_.empty()) {
      const int first = static_cast<int>(popup_entries_.front().index);
      const int last = static_cast<int>(popup_entries_.back().index);
      if (idx < first) first_ = idx;
      else if (idx > last) first_ = std::min(max_first_, idx - (last - first));
    }
    return;
  }

  if (ev.key == Key::Enter && hot_entry_ >= 0) {
    const Menu& m = menus_[static_cast<size_t>(open_)];
    if (hot_entry_ >= static_cast<int>(m.entries.size())) return;
    const MenuEntry& e = m.entries[static_cast<size_t>(hot_entry_)];
    if (e.separator || e.header || e.palette_only) return;
    const bool run = e.enabled && static_cast<bool>(e.run);
    close();
    if (run) e.run();
  }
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
