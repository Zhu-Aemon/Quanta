#include "ui/output_panel.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>

namespace ui {
namespace {

/// 把一行里的 ANSI SGR 序列剥掉，返回最后一个前景色（0 表示默认）。
size_t cp_len(unsigned char c) {
  if (c < 0x80) return 1;
  if ((c & 0xE0) == 0xC0) return 2;
  if ((c & 0xF0) == 0xE0) return 3;
  if ((c & 0xF8) == 0xF0) return 4;
  return 1;
}

int strip_ansi(std::string& s) {
  if (s.find('\x1b') == std::string::npos) return 0;
  int tone = 0;
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    if (s[i] == '\x1b' && i + 1 < s.size() && s[i + 1] == '[') {
      size_t j = i + 2;
      while (j < s.size() && (std::isdigit(static_cast<unsigned char>(s[j])) != 0 || s[j] == ';')) ++j;
      // 任何 CSI 序列（含 gcc 的 \x1b[K 擦除行尾）都不显示；只有 m（SGR）顺带取颜色
      if (j < s.size() && std::isalpha(static_cast<unsigned char>(s[j])) != 0) {
        if (s[j] == 'm') {
          // 一条 SGR 可能带多个参数（如 01;31 表示粗体红），逐个看，取最后一个前景色
          const std::string params = s.substr(i + 2, j - (i + 2));
          size_t k = 0;
          for (;;) {
            const size_t semi = params.find(';', k);
            const std::string part =
                params.substr(k, semi == std::string::npos ? std::string::npos : semi - k);
            if (!part.empty()) {
              const int code = std::atoi(part.c_str());
              if (code == 0 || code == 39)
                tone = 0;
              else if ((code >= 30 && code <= 37) || (code >= 90 && code <= 97))
                tone = code % 10;
            }
            if (semi == std::string::npos) break;
            k = semi + 1;
          }
        }
        i = j + 1;
        continue;
      }
    }
    out.push_back(s[i++]);
  }
  s = std::move(out);
  return tone;
}

}  // namespace

void OutputPanel::append(std::string_view text) {
  partial_.append(text);
  size_t start = 0;
  for (;;) {
    const size_t nl = partial_.find('\n', start);
    if (nl == std::string::npos) break;
    std::string line = partial_.substr(start, nl - start);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    Line row;
    row.tone = strip_ansi(line);
    row.text = std::move(line);
    lines_.push_back(std::move(row));
    start = nl + 1;
  }
  partial_.erase(0, start);
  if (lines_.size() > 5000) {
    lines_.erase(lines_.begin(), lines_.begin() + 2000);
    clear_selection();
  }
  scroll_ = 0;  // 新输出回到跟随尾部
  clamp_scroll();
  ++ui_rev_;
}

void OutputPanel::clear() {
  lines_.clear();
  partial_.clear();
  scroll_ = 0;
  exit_code_ = -2;
  clear_selection();
  ++ui_rev_;
}

void OutputPanel::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void OutputPanel::resize(Rect area) { area_ = area; }

bool OutputPanel::has_selection() const {
  return sel_anchor_.line >= 0 && sel_focus_.line >= 0 &&
         (sel_anchor_.line != sel_focus_.line || sel_anchor_.off != sel_focus_.off);
}

void OutputPanel::clear_selection() {
  if (!has_selection() && !selecting_) return;
  sel_anchor_ = {};
  sel_focus_ = {};
  selecting_ = false;
  ++ui_rev_;
}

void OutputPanel::selection_bounds(int& l1, size_t& o1, int& l2, size_t& o2) const {
  l1 = sel_anchor_.line;
  o1 = sel_anchor_.off;
  l2 = sel_focus_.line;
  o2 = sel_focus_.off;
  if (l1 > l2 || (l1 == l2 && o1 > o2)) {
    std::swap(l1, l2);
    std::swap(o1, o2);
  }
}

OutputPanel::TextPos OutputPanel::pos_at(double x, double y) const {
  if (layout_.empty()) return {};
  size_t best = 0;
  if (y >= layout_.back().y + lh_) {
    best = layout_.size() - 1;
  } else if (y > layout_.front().y) {
    for (size_t i = 1; i < layout_.size(); ++i) {
      if (y < layout_[i].y) break;
      best = i;
    }
  }
  const LayoutLine& L = layout_[best];
  if (L.line < 0 || L.xs.empty()) return {};
  size_t bi = 0;
  if (x <= L.xs.front()) {
    bi = 0;
  } else if (x >= L.xs.back()) {
    bi = L.xs.size() - 1;
  } else {
    const auto it = std::lower_bound(L.xs.begin(), L.xs.end(), x);
    bi = static_cast<size_t>(it - L.xs.begin());
    if (bi > 0 && x - L.xs[bi - 1] < L.xs[bi] - x) --bi;
  }
  if (bi >= L.offsets.size()) bi = L.offsets.size() - 1;
  return {L.line, L.offsets[bi]};
}

void OutputPanel::mouse_down(double x, double y, bool shift) {
  if (!visible_ || lines_.empty()) {
    clear_selection();
    return;
  }
  // 右侧滚动条：按在滑块上按住拖，按在轨道上跳过去并继续拖
  double top = 0, track_h = 0, thumb_y = 0, thumb_h = 0;
  if (scrollbar_geom(top, track_h, thumb_y, thumb_h) && x >= area_.right() - 14) {
    if (y >= thumb_y && y <= thumb_y + thumb_h) {
      scroll_drag_ = true;
      scroll_grab_ = y - thumb_y;
    } else if (y >= top && y <= top + track_h) {
      scroll_drag_ = true;
      scroll_grab_ = thumb_h / 2.0;
      drag_scrollbar_to(y);
    }
    if (scroll_drag_) {
      clear_selection();
      selecting_ = false;
      return;
    }
  }
  const TextPos p = pos_at(x, y);
  if (p.line < 0) return;
  if (!shift || sel_anchor_.line < 0) sel_anchor_ = p;
  sel_focus_ = p;
  selecting_ = true;
  ++ui_rev_;
}

void OutputPanel::mouse_move(double x, double y) {
  if (scroll_drag_) {
    drag_scrollbar_to(y);
    return;
  }
  if (!selecting_) return;
  const TextPos p = pos_at(x, y);
  if (p.line < 0) return;
  if (sel_focus_.line != p.line || sel_focus_.off != p.off) {
    sel_focus_ = p;
    ++ui_rev_;
  }
}

void OutputPanel::mouse_up() {
  selecting_ = false;
  scroll_drag_ = false;
}

std::string OutputPanel::selected_text() const {
  if (!has_selection()) return {};
  int l1 = 0, l2 = 0;
  size_t o1 = 0, o2 = 0;
  selection_bounds(l1, o1, l2, o2);
  l1 = std::clamp(l1, 0, static_cast<int>(lines_.size()) - 1);
  l2 = std::clamp(l2, 0, static_cast<int>(lines_.size()) - 1);
  std::string out;
  for (int l = l1; l <= l2; ++l) {
    const std::string& text = lines_[static_cast<size_t>(l)].text;
    size_t from = 0;
    size_t to = text.size();
    if (l == l1) from = std::min(o1, text.size());
    if (l == l2) to = std::min(o2, text.size());
    if (to > from) out.append(text, from, to - from);
    if (l < l2) out.push_back('\n');
  }
  return out;
}

void OutputPanel::clamp_scroll() {
  const int visible = static_cast<int>((area_.h - header_h_) / lh_);
  const int max_scroll = std::max(0, static_cast<int>(lines_.size()) - visible);
  scroll_ = std::clamp(scroll_, 0, max_scroll);
}

void OutputPanel::scroll(double rows) {
  const int prev = scroll_;
  scroll_ -= static_cast<int>(rows);
  clamp_scroll();
  if (scroll_ != prev) ++ui_rev_;
}

void OutputPanel::draw(Painter& p, const Theme& t, int exit_code) {
  if (!visible_) return;
  exit_code_ = exit_code;
  clamp_scroll();

  p.fill(area_, t.panel);
  p.fill(Rect{area_.x, area_.y, area_.w, 1}, t.hairline);

  // 标题行：左边是面板名，右边是状态
  if (header_h_ > 0) {
    const double hb = area_.y + (header_h_ - lh_) / 2 + asc_;
    p.text(area_.x + 14, hb, title_, t.text_secondary);
    std::string status;
    if (exit_code == -1)
      status = "运行中…";
    else if (exit_code >= 0)
      status = exit_code == 0 ? "完成（退出码 0）" : "失败（退出码 " + std::to_string(exit_code) + "）";
    if (!status.empty()) {
      const Color c = exit_code == -1 ? t.text_tertiary : (exit_code == 0 ? t.accent : t.syntax_string);
      p.text(area_.right() - 18 - p.text_width(status), hb, status, c);
    }
  }

  p.save();
  p.clip(Rect{area_.x, area_.y + header_h_, area_.w, std::max(0.0, area_.h - header_h_)});
  const int total = static_cast<int>(lines_.size());
  const int visible = static_cast<int>((area_.h - header_h_) / lh_);
  const int first = std::max(0, total - visible - scroll_);
  layout_.clear();
  int sel_l1 = 0, sel_l2 = 0;
  size_t sel_o1 = 0, sel_o2 = 0;
  const bool selecting = has_selection();
  if (selecting) selection_bounds(sel_l1, sel_o1, sel_l2, sel_o2);
  double y = area_.y + header_h_;
  for (int i = first; i < total && i < first + visible + 1; ++i) {
    const Line& line = lines_[static_cast<size_t>(i)];
    LayoutLine L;
    L.line = i;
    L.x = area_.x + 14;
    L.y = y;
    double cursor_x = L.x;
    size_t pos = 0;
    while (pos < line.text.size()) {
      const size_t len = std::min(cp_len(static_cast<unsigned char>(line.text[pos])),
                                  line.text.size() - pos);
      L.offsets.push_back(pos);
      L.xs.push_back(cursor_x);
      cursor_x += p.text_width(std::string_view(line.text).substr(pos, len));
      pos += len;
    }
    L.offsets.push_back(line.text.size());
    L.xs.push_back(cursor_x);
    if (selecting && i >= sel_l1 && i <= sel_l2) {
      const size_t from = i == sel_l1 ? std::min(sel_o1, line.text.size()) : 0;
      const size_t to = i == sel_l2 ? std::min(sel_o2, line.text.size()) : line.text.size();
      const auto x_at = [&](size_t off) {
        const auto it = std::lower_bound(L.offsets.begin(), L.offsets.end(), off);
        const size_t k = static_cast<size_t>(it - L.offsets.begin());
        return L.xs[std::min(k, L.xs.size() - 1)];
      };
      const double x1 = x_at(from);
      const double x2 = x_at(to);
      if (x2 > x1) p.fill(Rect{x1, y, x2 - x1, lh_}, t.selection);
    }
    layout_.push_back(std::move(L));
    Color color = t.text_primary.with_alpha(0.9);
    switch (line.tone) {
      // 按 Solarized 调色板的色相对应：红、绿、黄、蓝、品红、青、白
      case 1: color = t.syntax_error; break;
      case 2: color = t.syntax_keyword; break;
      case 3: color = t.syntax_type; break;
      case 4: color = t.accent; break;
      case 5: color = t.syntax_number; break;
      case 6: color = t.syntax_string; break;
      case 7: color = t.text_primary; break;
      default: break;
    }
    p.text(area_.x + 14, y + (lh_ - lh_) / 2 + asc_, line.text, color);
    y += lh_;
  }
  if (!partial_.empty() && total - first < visible) p.text(area_.x + 14, y + asc_, partial_, t.text_primary);
  p.restore();

  // 内容超出一屏时在右侧画滚动条（轨道 + 滑块），位置随 scroll_ 变化。
  double track_top = 0, track_h = 0, thumb_y = 0, thumb_h = 0;
  if (scrollbar_geom(track_top, track_h, thumb_y, thumb_h)) {
    p.fill_rounded(Rect{area_.right() - 9, track_top, 5, track_h}, 2.5,
                   t.text_tertiary.with_alpha(0.08));
    p.fill_rounded(Rect{area_.right() - 9, thumb_y, 5, thumb_h}, 2.5,
                   t.text_tertiary.with_alpha(0.45));
  }
}

bool OutputPanel::scrollbar_geom(double& top, double& track_h, double& thumb_y,
                                 double& thumb_h) const {
  const int total = static_cast<int>(lines_.size());
  const int visible = std::max(1, static_cast<int>((area_.h - header_h_) / lh_));
  if (total <= visible || area_.h <= header_h_) return false;
  top = area_.y + header_h_ + 4;
  track_h = std::max(10.0, area_.h - header_h_ - 8);
  thumb_h = std::clamp(track_h * static_cast<double>(visible) / static_cast<double>(total), 20.0,
                       track_h);
  const int max_scroll = std::max(1, total - visible);
  const int first = std::max(0, total - visible - scroll_);
  const double frac = std::clamp(static_cast<double>(first) / max_scroll, 0.0, 1.0);
  thumb_y = top + (track_h - thumb_h) * frac;
  return true;
}

void OutputPanel::drag_scrollbar_to(double y) {
  double top = 0, track_h = 0, thumb_y = 0, thumb_h = 0;
  if (!scrollbar_geom(top, track_h, thumb_y, thumb_h)) return;
  const int total = static_cast<int>(lines_.size());
  const int visible = std::max(1, static_cast<int>((area_.h - header_h_) / lh_));
  const double usable = std::max(1.0, track_h - thumb_h);
  const double frac = std::clamp((y - scroll_grab_ - top) / usable, 0.0, 1.0);
  const int max_scroll = std::max(0, total - visible);
  const int first = static_cast<int>(std::lround(frac * max_scroll));
  scroll_ = max_scroll - first;
  clamp_scroll();
  ++ui_rev_;
}

}  // namespace ui
