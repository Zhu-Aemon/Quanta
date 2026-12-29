#include "ui/ref_popup.h"

#include <algorithm>
#include <cmath>

#include "core/highlight.h"
#include "core/text.h"
#include "ui/file_icons.h"
#include "ui/syntax_paint.h"

namespace ui {

namespace {

Color popup_surface(const Theme& t) {
  if (is_light_theme(t)) {
    const int d = std::abs(t.elevated.r - t.window.r) + std::abs(t.elevated.g - t.window.g) +
                  std::abs(t.elevated.b - t.window.b);
    return d < 18 ? Color::hex(0xF5F7FA) : t.elevated;
  }
  const int d = std::abs(t.elevated.r - t.window.r) + std::abs(t.elevated.g - t.window.g) +
                std::abs(t.elevated.b - t.window.b);
  return d < 12 ? Color::hex(0x252932) : t.elevated;
}

std::string clip_utf8(Painter& p, std::string_view s, double max_w) {
  if (max_w <= 0 || s.empty()) return {};
  if (p.text_width(s) <= max_w) return std::string(s);
  const std::string str(s);
  const double ell_w = p.text_width("…");
  size_t pos = 0;
  while (pos < str.size()) {
    const size_t next = core::next_codepoint(str, pos);
    if (p.text_width(std::string_view(str).substr(0, next)) + ell_w > max_w) break;
    pos = next;
  }
  return str.substr(0, pos) + "…";
}

std::string trim_left(std::string_view s) {
  size_t i = 0;
  while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
  return std::string(s.substr(i));
}

}  // namespace

void RefPopup::open(std::string symbol, std::vector<Item> items,
                    std::function<void(const Item&)> on_jump,
                    std::function<void(Item&)> on_load_context) {
  active_ = !items.empty();
  symbol_ = std::move(symbol);
  items_ = std::move(items);
  on_jump_ = std::move(on_jump);
  on_load_context_ = std::move(on_load_context);
  selected_ = 0;
  hot_ = -1;
  hot_close_ = false;
  scroll_.reset(0.0);
  if (active_) ensure_context(0);
}

void RefPopup::close() {
  active_ = false;
  items_.clear();
  on_jump_ = nullptr;
  on_load_context_ = nullptr;
  hot_ = -1;
  hot_close_ = false;
}

void RefPopup::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

double RefPopup::row_h() const { return std::max(28.0, std::round(lh_ + 8.0)); }

Rect RefPopup::box() const {
  const double bw = std::min(lh_ <= 21.0 ? 780.0 : std::round(lh_ * 34.0),
                             std::max(320.0, area_.w - 32.0));
  const double header_h = std::max(38.0, lh_ + 18.0);
  const double rh = row_h();
  const int vis_rows = std::clamp(static_cast<int>(items_.size()), 2, 7);
  const double list_h = vis_rows * rh + 8.0;
  const double prev_h = std::clamp(std::round(lh_ * 7.8), 140.0, 210.0);
  const double bh = std::min(header_h + list_h + prev_h, std::max(240.0, area_.h - 60.0));
  const double bx = area_.x + std::max(8.0, (area_.w - bw) / 2.0);
  const double by = area_.y + std::clamp(48.0, 16.0, std::max(16.0, (area_.h - bh) * 0.28));
  return Rect{bx, by, bw, bh};
}

Rect RefPopup::list_rect(const Rect& b) const {
  const double header_h = std::max(38.0, lh_ + 18.0);
  const double prev_h = std::clamp(std::round(lh_ * 7.8), 140.0, 210.0);
  const double lh_avail = std::max(row_h() * 2.0, b.h - header_h - prev_h);
  return Rect{b.x, b.y + header_h, b.w, lh_avail};
}

Rect RefPopup::preview_rect(const Rect& b) const {
  const Rect lr = list_rect(b);
  return Rect{b.x, lr.bottom(), b.w, std::max(0.0, b.bottom() - lr.bottom())};
}

void RefPopup::ensure_context(int idx) {
  if (idx < 0 || idx >= static_cast<int>(items_.size())) return;
  Item& it = items_[static_cast<size_t>(idx)];
  if (it.context_lines.empty() && on_load_context_) on_load_context_(it);
}

void RefPopup::jump_selected() {
  if (selected_ < 0 || selected_ >= static_cast<int>(items_.size())) return;
  const Item chosen = items_[static_cast<size_t>(selected_)];
  auto cb = on_jump_;
  close();
  if (cb) cb(chosen);
}

void RefPopup::draw(Painter& p, const Theme& t) {
  if (!active_) return;
  const Rect b = box();
  const Color bg = popup_surface(t);
  draw_soft_shadow(p, b, 10.0);
  p.fill_rounded(b, 10.0, bg);
  p.frame_rounded(b, 10.0, t.border, 1.0);

  const double header_h = std::max(38.0, lh_ + 18.0);
  {
    UiFontScope ui_font(p);
    const double ulh = p.line_height();
    const double uasc = p.ascent();

    // 标题栏
    p.fill_rounded(Rect{b.x + 1.0, b.y + 1.0, b.w - 2.0, header_h - 1.0}, 9.0,
                   is_light_theme(t) ? t.sidebar : t.panel);
    p.fill(Rect{b.x + 1.0, b.y + header_h - 8.0, b.w - 2.0, 8.0},
           is_light_theme(t) ? t.sidebar : t.panel);
    p.fill(Rect{b.x + 1.0, b.y + header_h, b.w - 2.0, 1.0}, t.hairline);

    double hx = b.x + 14.0;
    const double badge_w = p.text_width("引用") + 14.0;
    const double badge_h = ulh + 4.0;
    const Rect badge{hx, b.y + (header_h - badge_h) / 2.0, badge_w, badge_h};
    p.fill_rounded(badge, 5.0, t.accent.with_alpha(0.15));
    p.text(badge.x + 7.0, badge.y + (badge_h - ulh) / 2.0 + uasc, "引用", t.accent);
    hx = badge.right() + 10.0;

    close_box_ = Rect{b.right() - 32.0, b.y + (header_h - 24.0) / 2.0, 24.0, 24.0};
    if (hot_close_) p.fill_rounded(close_box_, 5.0, ui_hover(t));
    p.text(close_box_.x + (close_box_.w - p.text_width("×")) / 2.0,
           close_box_.y + (24.0 - ulh) / 2.0 + uasc, "×",
           hot_close_ ? t.text_primary : t.text_tertiary);

    const std::string hint = "双击跳转 · Esc 关闭";
    const double hint_w = p.text_width(hint);
    const double hint_x = close_box_.x - 12.0 - hint_w;
    {
      UiCompactScope compact(p);
      const double clh = p.compact_line_height();
      const double casc = p.compact_ascent();
      p.text(hint_x, b.y + (header_h - clh) / 2.0 + casc, hint, t.text_tertiary);
    }

    const std::string count_s = std::to_string(items_.size()) + " 处";
    const double count_w = p.text_width(count_s) + 12.0;
    const double title_avail = std::max(40.0, hint_x - hx - count_w - 18.0);
    const std::string sym = clip_utf8(p, symbol_.empty() ? "符号" : symbol_, title_avail);
    p.text(hx, b.y + (header_h - ulh) / 2.0 + uasc, sym, t.text_primary);
    hx += p.text_width(sym) + 8.0;
    const Rect cnt_pill{hx, b.y + (header_h - badge_h) / 2.0, count_w, badge_h};
    p.fill_rounded(cnt_pill, 5.0, ui_hover(t));
    p.text(cnt_pill.x + 6.0, cnt_pill.y + (badge_h - ulh) / 2.0 + uasc, count_s, t.text_secondary);

    // 调用列表
    const Rect lr = list_rect(b);
    const double rh = row_h();
    const double vis = std::max(1.0, (lr.h - 8.0) / rh);
    scroll_.clamp(static_cast<int>(items_.size()), vis);
    p.save();
    p.clip(lr);
    const bool need_sb = static_cast<double>(items_.size()) > vis;
    const double sb_pad = need_sb ? 12.0 : 4.0;
    if (need_sb) {
      const double track_h = std::max(1.0, lr.h - 10.0);
      const double thumb_h =
          std::max(18.0, track_h * vis / static_cast<double>(items_.size()));
      const double max_pos = std::max(0.001, static_cast<double>(items_.size()) - vis);
      const double frac = std::clamp(scroll_.pos / max_pos, 0.0, 1.0);
      p.fill_rounded(Rect{lr.right() - 7.0, lr.y + 5.0, 3.0, track_h}, 1.5,
                     t.text_tertiary.with_alpha(0.12));
      p.fill_rounded(Rect{lr.right() - 7.0, lr.y + 5.0 + (track_h - thumb_h) * frac, 3.0, thumb_h},
                     1.5, t.text_tertiary.with_alpha(0.45));
    }

    const int first = std::max(0, static_cast<int>(std::floor(scroll_.pos)));
    const int last = std::min(static_cast<int>(items_.size()),
                              first + static_cast<int>(std::ceil(vis)) + 2);
    for (int i = first; i < last; ++i) {
      const double ry = lr.y + 4.0 + (i - scroll_.pos) * rh;
      const Rect row{lr.x + 6.0, ry + 1.0, lr.w - 8.0 - sb_pad, rh - 2.0};
      if (i == selected_)
        p.fill_rounded(row, 6.0, ui_active_row(t));
      else if (i == hot_)
        p.fill_rounded(row, 6.0, ui_hover(t));

      const Item& it = items_[static_cast<size_t>(i)];
      const size_t slash = it.rel_path.find_last_of("/\\");
      const std::string fname =
          slash == std::string::npos ? it.rel_path : it.rel_path.substr(slash + 1);
      const IconStyle ic = icon_for(fname);
      const double base = ry + (rh - ulh) / 2.0 + uasc;
      double ix = row.x + 10.0;
      p.text(ix, base, ic.glyph, Color::hex(ic.color));
      ix += std::max(18.0, p.icon_width(ic.glyph, uasc) + 7.0);

      const std::string line_tag = ":" + std::to_string(it.line + 1);
      const double tag_w = p.text_width(line_tag);
      const std::string snip = trim_left(it.preview_line);
      const double snip_avail = std::min(row.w * 0.44, std::max(0.0, p.text_width(snip)));
      const double path_avail = std::max(60.0, row.right() - 12.0 - snip_avail - 14.0 - tag_w - ix);
      const std::string rpath = clip_utf8(p, it.rel_path, path_avail);
      p.text(ix, base, rpath, i == selected_ ? t.text_primary : t.text_secondary);
      const double pw = p.text_width(rpath);
      p.text(ix + pw, base, line_tag, t.accent);

      if (!snip.empty() && snip_avail > 20.0) {
        const double sx = ix + pw + tag_w + 14.0;
        const double sw = std::max(0.0, row.right() - 10.0 - sx);
        if (sw > 24.0) {
          const std::string sclip = clip_utf8(p, snip, sw);
          p.text(row.right() - 10.0 - p.text_width(sclip), base, sclip, t.text_tertiary);
        }
      }
    }
    p.restore();
  }

  // 底部高亮代码预览窗格
  const Rect pr = preview_rect(b);
  p.fill(Rect{pr.x + 1.0, pr.y, pr.w - 2.0, 1.0}, t.hairline);
  if (selected_ >= 0 && selected_ < static_cast<int>(items_.size())) {
    const Item& sel = items_[static_cast<size_t>(selected_)];
    p.fill_rounded(Rect{pr.x + 1.0, pr.y + 1.0, pr.w - 2.0, pr.h - 2.0}, 9.0, t.window);
    p.fill(Rect{pr.x + 1.0, pr.y + 1.0, pr.w - 2.0, 10.0}, t.window);
    p.save();
    p.clip(Rect{pr.x + 2.0, pr.y + 2.0, pr.w - 4.0, pr.h - 4.0});

    const int nlines = static_cast<int>(sel.context_lines.size());
    if (nlines > 0) {
      const std::vector<std::vector<SyntaxSpan>> per_line =
          highlight_document_lines(sel.context_lines, sel.lang);
      const double gutter_w = 52.0;
      const double code_x = pr.x + gutter_w + 10.0;
      const double code_right = pr.right() - 10.0;
      p.fill(Rect{pr.x + gutter_w, pr.y + 1.0, 1.0, pr.h - 2.0}, t.hairline);
      double cy = pr.y + 8.0;
      for (int i = 0; i < nlines && cy + lh_ <= pr.bottom() - 2.0; ++i) {
        const int line_no = sel.context_start_line + i;
        const std::string& ltext = sel.context_lines[static_cast<size_t>(i)];
        const bool is_target = (line_no == sel.line);
        if (is_target) {
          p.fill(Rect{pr.x + 1.0, cy, pr.w - 2.0, lh_}, t.selection);
          p.fill(Rect{pr.x + 1.0, cy, 3.0, lh_}, t.accent);
        }
        const std::string num_s = std::to_string(line_no + 1);
        p.text(pr.x + gutter_w - 10.0 - p.text_width(num_s), cy + asc_, num_s,
               is_target ? t.accent : t.text_tertiary);
        draw_highlighted_line_slice(p, t, code_x, code_x, code_right, cy + asc_, ltext,
                                    per_line[static_cast<size_t>(i)], 0, ltext.size(), adv_,
                                    adv_wide_);
        cy += lh_;
      }
    } else {
      UiFontScope ui_font(p);
      p.text(pr.x + 14.0, pr.y + 24.0, "正在加载预览…", t.text_tertiary);
    }
    p.restore();
  }
}

bool RefPopup::key(const KeyEvent& ev) {
  if (!active_) return false;
  switch (ev.key) {
    case Key::Escape:
      close();
      return true;
    case Key::Enter:
      jump_selected();
      return true;
    case Key::Up:
      if (selected_ > 0) --selected_;
      break;
    case Key::Down:
      if (selected_ + 1 < static_cast<int>(items_.size())) ++selected_;
      break;
    case Key::PageUp:
      selected_ = std::max(0, selected_ - 5);
      break;
    case Key::PageDown:
      if (!items_.empty())
        selected_ = std::min(static_cast<int>(items_.size()) - 1, selected_ + 5);
      break;
    default:
      return true;
  }
  ensure_context(selected_);
  const Rect b = box();
  const Rect lr = list_rect(b);
  scroll_.ensure_visible(selected_, static_cast<int>(items_.size()), (lr.h - 8.0) / row_h());
  return true;
}

bool RefPopup::scroll(double rows) {
  if (!active_ || items_.empty()) return false;
  const Rect b = box();
  const Rect lr = list_rect(b);
  const double vis = std::max(1.0, (lr.h - 8.0) / row_h());
  const double prev = scroll_.pos;
  scroll_.scroll_by(rows, static_cast<int>(items_.size()), vis);
  return scroll_.pos != prev;
}

bool RefPopup::mouse_down(double x, double y, bool double_click) {
  if (!active_) return false;
  const Rect b = box();
  if (x < b.x || x > b.right() || y < b.y || y > b.bottom()) {
    close();
    return true;
  }
  if (x >= close_box_.x && x <= close_box_.right() && y >= close_box_.y &&
      y <= close_box_.bottom()) {
    close();
    return true;
  }
  const Rect lr = list_rect(b);
  if (x >= lr.x && x <= lr.right() && y >= lr.y && y <= lr.bottom()) {
    const int idx = scroll_.hit_row(y - (lr.y + 4.0), row_h(), static_cast<int>(items_.size()));
    if (idx >= 0) {
      selected_ = idx;
      ensure_context(selected_);
      if (double_click) jump_selected();
    }
    return true;
  }
  return true;
}

bool RefPopup::mouse_move(double x, double y) {
  if (!active_) return false;
  const Rect b = box();
  const bool next_close =
      x >= close_box_.x && x <= close_box_.right() && y >= close_box_.y && y <= close_box_.bottom();
  int next_hot = -1;
  const Rect lr = list_rect(b);
  if (x >= lr.x && x <= lr.right() && y >= lr.y && y <= lr.bottom()) {
    next_hot = scroll_.hit_row(y - (lr.y + 4.0), row_h(), static_cast<int>(items_.size()));
  }
  if (next_close == hot_close_ && next_hot == hot_) return false;
  hot_close_ = next_close;
  hot_ = next_hot;
  return true;
}

}  // namespace ui
