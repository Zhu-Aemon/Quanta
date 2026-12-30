#include "ui/problems.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <unordered_map>

#include "core/text.h"
#include "ui/clipboard.h"
#include "ui/file_icons.h"

namespace ui {

namespace {

std::string lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

/// 逐码点按实际像素宽度省略超长文本，绝不切断 UTF-8。
std::string elide(const Painter& p, std::string_view text, double available) {
  if (available <= 0) return {};
  if (p.text_width(text) <= available) return std::string(text);
  constexpr std::string_view kEllipsis = "…";
  const double ellipsis_width = p.text_width(kEllipsis);
  if (ellipsis_width > available) return {};
  double width = ellipsis_width;
  size_t end = 0;
  while (end < text.size()) {
    const size_t next =
        std::min(text.size(), end + core::utf8_len(static_cast<unsigned char>(text[end])));
    const double next_width = width + p.text_width(text.substr(end, next - end));
    if (next_width > available) break;
    width = next_width;
    end = next;
  }
  return std::string(text.substr(0, end)) + std::string(kEllipsis);
}

/// 提取父目录末级名（如 `/a/b/26-12-18/doc.tex` → `26-12-18`），供分组头副标签展示。
std::string short_parent_dir(std::string_view path, std::string_view name) {
  if (path.empty() || path == name) return {};
  const size_t last = path.find_last_of("/\\");
  if (last == std::string_view::npos || last == 0) return {};
  const size_t prev = path.find_last_of("/\\", last - 1);
  if (prev == std::string_view::npos) return std::string(path.substr(0, last));
  return std::string(path.substr(prev + 1, last - prev - 1));
}

/// 按像素宽度把长报错安全折成多行（优先在空白/标点边界断开，绝不切断 UTF-8 字符）。
template <typename MeasureFn>
std::vector<std::string> wrap_text_lines(std::string_view text, double max_w,
                                         MeasureFn&& width_of) {
  std::vector<std::string> out;
  if (text.empty()) {
    out.push_back({});
    return out;
  }
  const double limit = std::max(40.0, max_w);
  size_t pos = 0;
  while (pos < text.size()) {
    const size_t nl = text.find('\n', pos);
    const size_t seg_end = (nl == std::string_view::npos) ? text.size() : nl;
    size_t line_start = pos;
    while (line_start < seg_end) {
      while (line_start < seg_end && text[line_start] == ' ' && line_start > pos) ++line_start;
      if (line_start >= seg_end) break;
      size_t cur = line_start;
      size_t last_break = 0;
      while (cur < seg_end) {
        const size_t next = std::min(
            seg_end,
            cur + std::max<size_t>(1, core::utf8_len(static_cast<unsigned char>(text[cur]))));
        if (width_of(text.substr(line_start, next - line_start)) > limit) break;
        const char ch = text[cur];
        if (ch == ' ' || ch == ',' || ch == '|' || ch == ';' || ch == ':' || ch == ')') {
          last_break = next;
        }
        cur = next;
      }
      if (cur == line_start) {
        cur = std::min(
            seg_end,
            line_start +
                std::max<size_t>(1, core::utf8_len(static_cast<unsigned char>(text[line_start]))));
      } else if (cur < seg_end && last_break > line_start &&
                 (last_break - line_start) * 2 >= (cur - line_start)) {
        cur = last_break;
      }
      std::string piece(text.substr(line_start, cur - line_start));
      while (!piece.empty() && piece.back() == ' ') piece.pop_back();
      out.push_back(std::move(piece));
      line_start = cur;
    }
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }
  if (out.empty()) out.push_back({});
  return out;
}

std::string loc_label(const Problems::Row& row) {
  return "[Ln " + std::to_string(row.row + 1) + ", Col " + std::to_string(row.col + 1) + "]";
}

constexpr double kDiagIndent = 34.0;
constexpr double kIconSlotW = 20.0;
constexpr double kRightPad = 14.0;

}  // namespace

void Problems::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  (void)ascent;
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
}

void Problems::resize(Rect area) { area_ = area; }

void Problems::set_rows(std::vector<Row> rows) {
  // 工作区每帧会重取诊断；内容没变时保留滚动、展开和悬停状态。
  if (rows_ == rows) return;
  rows_ = std::move(rows);
  rebuild_shown(true);
}

void Problems::clear() {
  rows_.clear();
  collapsed_.clear();
  rebuild_shown(true);
}

void Problems::rebuild_shown(bool reset_scroll) {
  ++ui_rev_;
  shown_.clear();
  const std::string q = lower(filter_);
  for (size_t i = 0; i < rows_.size(); ++i) {
    const Row& r = rows_[i];
    if (!q.empty() &&
        lower(r.name + " " + r.path + " " + r.message).find(q) == std::string::npos) {
      continue;
    }
    shown_.push_back(static_cast<int>(i));
  }
  rebuild_display_items();
  if (reset_scroll) {
    scroll_.pos = 0;
    ++scroll_.rev;
  }
  hot_display_ = -1;
  if (selected_row_ >= static_cast<int>(shown_.size())) selected_row_ = -1;
  if (expanded_row_ >= static_cast<int>(shown_.size())) expanded_row_ = -1;
}

void Problems::rebuild_display_items() {
  display_.clear();
  std::unordered_map<std::string, int> group_counts;
  std::vector<std::string> group_order;
  std::unordered_map<std::string, std::vector<int>> group_members;
  std::unordered_map<std::string, const Row*> group_sample;
  for (size_t si = 0; si < shown_.size(); ++si) {
    const Row& r = rows_[static_cast<size_t>(shown_[si])];
    const std::string key = r.path.empty() ? r.name : r.path;
    if (group_counts.find(key) == group_counts.end()) {
      group_order.push_back(key);
      group_sample[key] = &r;
    }
    ++group_counts[key];
    group_members[key].push_back(static_cast<int>(si));
  }
  file_count_ = static_cast<int>(group_order.size());
  for (const std::string& key : group_order) {
    const Row* sample = group_sample[key];
    DisplayItem hdr;
    hdr.is_group = true;
    hdr.group_count = group_counts[key];
    hdr.group_key = key;
    hdr.group_name = sample ? sample->name : key;
    hdr.group_dir = sample ? short_parent_dir(sample->path, sample->name) : std::string{};
    display_.push_back(std::move(hdr));
    if (collapsed_.count(key)) continue;
    for (int si : group_members[key]) {
      DisplayItem item;
      item.is_group = false;
      item.shown_index = si;
      display_.push_back(std::move(item));
    }
  }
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
  const double bar_h = header_h_ > 0 ? header_h_ : filter_h_;
  const double w = std::min(260.0, std::max(120.0, area_.w * 0.28));
  const double h = std::max(20.0, bar_h - 8.0);
  return Rect{area_.right() - w - 12.0, area_.y + (bar_h - h) / 2.0, w, h};
}

bool Problems::caret_view_rect(double& x, double& y, double& h) const {
  if (!visible_ || !filter_focus_) return false;
  const Rect fr = filter_rect();
  const double pad_l = filter_pad_left();
  const double caret = measure(std::string_view(filter_).substr(0, filter_cursor_));
  const double view_w = std::max(1.0, fr.w - pad_l - filter_pad_right());
  double scroll = filter_scroll_;
  if (caret < scroll) scroll = caret;
  if (caret > scroll + view_w - 2) scroll = caret - view_w + 2;
  scroll = std::clamp(scroll, 0.0, std::max(0.0, measure(filter_) - view_w + 2));
  x = fr.x + pad_l - scroll + caret + 1;
  y = fr.y + 4;
  h = fr.h - 8;
  return true;
}

void Problems::draw_filter(Painter& p, const Theme& t) {
  const Rect fr = filter_rect();
  const double pad_l = filter_pad_left();
  const double pad_r = filter_pad_right();
  if (filter_focus_) {
    p.fill_rounded(Rect{fr.x - 1.5, fr.y - 1.5, fr.w + 3.0, fr.h + 3.0}, 7.0,
                   t.accent.with_alpha(0.14));
  }
  p.fill_rounded(fr, 6.0, t.window);
  p.frame_rounded(fr, 6.0, filter_focus_ ? t.accent : t.border.with_alpha(0.8), 1);
  p.text(fr.x + 9.0, fr.y + (fr.h - lh_) / 2.0 + p.ascent(), "\uf52a",
         filter_focus_ ? t.accent : t.text_tertiary);

  const bool empty = filter_.empty();
  const double caret = p.text_width(std::string_view(filter_).substr(0, filter_cursor_));
  const double view_w = std::max(1.0, fr.w - pad_l - pad_r);
  if (filter_focus_) {
    if (caret < filter_scroll_) filter_scroll_ = caret;
    if (caret > filter_scroll_ + view_w - 2) filter_scroll_ = caret - view_w + 2;
  }
  filter_scroll_ =
      std::clamp(filter_scroll_, 0.0, std::max(0.0, p.text_width(filter_) - view_w + 2));
  const double text_x = fr.x + pad_l - filter_scroll_;
  p.save();
  p.clip({fr.x + pad_l - 2.0, fr.y + 1, std::max(1.0, fr.w - pad_l), fr.h - 2});
  if (filter_focus_ && filter_has_selection()) {
    size_t begin = 0;
    size_t end = 0;
    filter_selection(begin, end);
    const double sx = text_x + p.text_width(std::string_view(filter_).substr(0, begin));
    const double sw = p.text_width(std::string_view(filter_).substr(begin, end - begin));
    p.fill({sx, fr.y + 4, sw, fr.h - 8}, t.selection);
  }
  p.text(text_x, fr.y + (fr.h - lh_) / 2.0 + p.ascent(), empty ? "筛选…" : filter_,
         empty ? t.text_tertiary : t.text_primary);
  if (filter_focus_) p.fill(Rect{text_x + caret + 1, fr.y + 4, 1, fr.h - 8}, t.accent);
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
  rebuild_shown(true);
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
          rebuild_shown(true);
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
          rebuild_shown(true);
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
      rebuild_shown(true);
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
  rebuild_shown(true);
}

size_t Problems::filter_offset_at(double x) const {
  const Rect fr = filter_rect();
  const double target = x - (fr.x + filter_pad_left() - filter_scroll_);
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

double Problems::msg_width_for(const Row& row, double right_edge) const {
  const double text_x = area_.x + kDiagIndent + kIconSlotW;
  const double loc_w = measure(loc_label(row));
  return std::max(60.0, right_edge - loc_w - 14.0 - text_x);
}

double Problems::item_height_for(int display_idx) const {
  const double base = row_h();
  if (display_idx < 0 || display_idx >= static_cast<int>(display_.size())) return base;
  const DisplayItem& item = display_[static_cast<size_t>(display_idx)];
  if (item.is_group || item.shown_index != expanded_row_) return base;
  const Row& row = row_for(item.shown_index);
  const auto lines =
      wrap_text_lines(row.message, msg_width_for(row, area_.right() - kRightPad),
                      [this](std::string_view sv) { return measure(sv); });
  if (lines.size() <= 1) return base;
  return base + static_cast<double>(lines.size() - 1) * lh_ + 4.0;
}

double Problems::total_content_height() const {
  double total = 0.0;
  for (int i = 0; i < static_cast<int>(display_.size()); ++i) total += item_height_for(i);
  return total;
}

int Problems::display_at(double y) const {
  const double top = list_top();
  if (y < top || y >= area_.bottom()) return -1;
  const double rel_y = y - top + scroll_.pos * row_h();
  double acc = 0.0;
  for (int i = 0; i < static_cast<int>(display_.size()); ++i) {
    const double h = item_height_for(i);
    if (rel_y >= acc && rel_y < acc + h) return i;
    acc += h;
  }
  return -1;
}

int Problems::display_index_of_shown(int shown_idx) const {
  for (int i = 0; i < static_cast<int>(display_.size()); ++i) {
    if (!display_[static_cast<size_t>(i)].is_group &&
        display_[static_cast<size_t>(i)].shown_index == shown_idx) {
      return i;
    }
  }
  return -1;
}

void Problems::clear_focus() {
  if (filter_focus_ || filter_dragging_ || list_focus_) ++ui_rev_;
  filter_focus_ = false;
  filter_dragging_ = false;
  list_focus_ = false;
}

int Problems::visible_rows() const {
  return std::max(1, static_cast<int>((area_.h - header_h_ - filter_h_) / row_h()));
}

void Problems::ensure_selected_visible() {
  if (selected_row_ < 0) return;
  const int di = display_index_of_shown(selected_row_);
  if (di < 0) return;
  scroll_.ensure_visible(di, static_cast<int>(display_.size()), visible_rows());
}

bool Problems::list_key(const KeyEvent& ev, int& open_row) {
  open_row = -1;
  if (!visible_ || !list_focus_ || ev.ctrl || ev.alt) return false;
  if (ev.key == Key::Escape) {
    clear_focus();
    return true;
  }
  const int last = static_cast<int>(shown_.size()) - 1;
  if (last < 0) return false;
  switch (ev.key) {
    case Key::Up:
      selected_row_ = selected_row_ < 0 ? last : std::max(0, selected_row_ - 1);
      break;
    case Key::Down:
      selected_row_ = selected_row_ < 0 ? 0 : std::min(last, selected_row_ + 1);
      break;
    case Key::PageUp:
      selected_row_ = std::max(0, (selected_row_ < 0 ? 0 : selected_row_) - visible_rows());
      break;
    case Key::PageDown:
      selected_row_ = std::min(last, (selected_row_ < 0 ? 0 : selected_row_) + visible_rows());
      break;
    case Key::Home:
      selected_row_ = 0;
      break;
    case Key::End:
      selected_row_ = last;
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
  const int next = visible_ ? display_at(y) : -1;
  if (next != hot_display_) {
    hot_display_ = next;
    ++ui_rev_;
  }
}

void Problems::scroll(double rows) {
  if (!visible_) return;
  const double rh = row_h();
  const double body_h = std::max(1.0, area_.h - header_h_ - filter_h_);
  const double vis_rows = std::max(1.0, body_h / rh);
  const int total_equiv = static_cast<int>(std::ceil(total_content_height() / rh));
  // 问题列表行高随分组/展开态变化，scroll(rows) 的入参按列表内容行计；用 rh 作基准保持 1:1。
  scroll_.wheel_by_rows(rows, rh, rh, total_equiv, vis_rows);
}

int Problems::mouse_down(double x, double y) {
  if (!visible_ || x < area_.x || x >= area_.right() || y < area_.y || y >= area_.bottom())
    return -1;
  filter_focus_ = false;
  filter_dragging_ = false;
  list_focus_ = true;
  const int di = display_at(y);
  if (di < 0) return -1;
  const DisplayItem& item = display_[static_cast<size_t>(di)];
  if (item.is_group) {
    if (collapsed_.count(item.group_key))
      collapsed_.erase(item.group_key);
    else
      collapsed_.insert(item.group_key);
    rebuild_display_items();
    ++ui_rev_;
    return -1;
  }
  selected_row_ = item.shown_index;
  expanded_row_ = (expanded_row_ == item.shown_index) ? -1 : item.shown_index;
  ++ui_rev_;
  return item.shown_index;
}

void Problems::draw(Painter& p, const Theme& t) {
  if (!visible_) return;
  UiFontScope ui_font(p);
  p.fill(area_, t.window);

  // 统一顶部工具栏：左侧极简汇总，右侧圆角搜索框（无多余错误筛选胶囊）。
  const double bar_h = header_h_ > 0 ? header_h_ : filter_h_;
  if (bar_h > 0) {
    p.fill(Rect{area_.x, area_.y, area_.w, bar_h}, t.panel);
    p.fill(Rect{area_.x, area_.y + bar_h - 1, area_.w, 1}, t.hairline);
    const Rect fr = filter_rect();
    const double base_y = area_.y + (bar_h - lh_) / 2.0 + p.ascent();
    const std::string summary = shown_.empty()
                                    ? (filter_.empty() ? "没有问题" : "0 个匹配")
                                    : (show_header_
                                           ? ("问题 " + std::to_string(shown_.size()))
                                           : (std::to_string(shown_.size()) + " 个问题 · " +
                                              std::to_string(file_count_) + " 个文件"));
    if (area_.x + 14.0 + p.text_width(summary) < fr.x - 10.0) {
      p.text(area_.x + 14.0, base_y, summary, show_header_ ? t.text_primary : t.text_tertiary);
    }
    draw_filter(p, t);
  }

  const double top = list_top();
  const double body_h = std::max(0.0, area_.bottom() - top);
  p.save();
  p.clip({area_.x, top, std::max(0.0, area_.w), body_h});
  if (rows_.empty() || shown_.empty()) {
    const std::string msg = filter_.empty() ? "✓  没有发现问题" : "未找到匹配的问题";
    const double mx = area_.x + std::max(14.0, (area_.w - p.text_width(msg)) / 2.0);
    const double my = top + (body_h - lh_) / 2.0 + p.ascent();
    p.text(mx, my, msg, t.text_tertiary);
    p.restore();
    return;
  }

  const double rh = row_h();
  const double vis_rows = std::max(1.0, body_h / rh);
  const double total_h = total_content_height();
  scroll_.clamp(static_cast<int>(std::ceil(total_h / rh)), vis_rows);
  scroll_.step_frame();
  const double scroll_px = scroll_.draw_pos() * rh;
  const bool has_sb = total_h > body_h + 1.0;
  const double right_edge = area_.right() - (has_sb ? 16.0 : kRightPad);

  double acc_y = 0.0;
  for (int di = 0; di < static_cast<int>(display_.size()); ++di) {
    const DisplayItem& item = display_[static_cast<size_t>(di)];
    const bool is_hot = (di == hot_display_);

    if (item.is_group) {
      const double y = top + acc_y - scroll_px;
      acc_y += rh;
      if (y + rh < top) continue;
      if (y > area_.bottom()) break;

      const Rect gbox{area_.x + 6.0, y + 1.0,
                      std::max(0.0, area_.w - (has_sb ? 18.0 : 12.0)),
                      std::max(0.0, rh - 2.0)};
      if (is_hot) p.fill_rounded(gbox, 5.0, ui_hover(t));

      const double base = y + (rh - lh_) / 2.0 + p.ascent();
      const bool folded = collapsed_.count(item.group_key) != 0;
      const std::string chev = folded ? "›" : "⌄";
      p.text(area_.x + 12.0, base + (folded ? -0.5 : -2.0), chev, t.text_tertiary);

      const IconStyle fi = icon_for(item.group_name);
      const Color icon_color = fi.color ? Color::hex(fi.color) : t.text_secondary;
      double gx = area_.x + 27.0;
      if (fi.glyph && *fi.glyph) {
        p.text(gx, base, fi.glyph, icon_color);
        gx += p.text_width(fi.glyph) + 7.0;
      }
      const std::string count_txt = std::to_string(item.group_count);
      const double badge_w = std::max(20.0, p.text_width(count_txt) + 12.0);
      const double max_name_w = std::max(40.0, right_edge - gx - badge_w - 14.0);
      const std::string shown_name = elide(p, item.group_name, max_name_w);
      p.text_styled(gx, base, shown_name, t.text_primary, true, false);
      gx += p.text_width(shown_name) + 8.0;

      if (!item.group_dir.empty() && gx + 30.0 < right_edge - badge_w - 8.0) {
        const std::string shown_dir =
            elide(p, item.group_dir, right_edge - badge_w - 10.0 - gx);
        p.text(gx, base, shown_dir, t.text_tertiary);
        gx += p.text_width(shown_dir) + 10.0;
      }

      // 紧跟文件标题与目录后的圆形数量角标（对标 VS Code 分组风格）。
      const double badge_h = std::max(17.0, lh_ - 2.0);
      const Rect badge{std::min(gx, right_edge - badge_w), y + (rh - badge_h) / 2.0, badge_w,
                       badge_h};
      p.fill_rounded(badge, badge_h / 2.0, t.elevated);
      p.frame_rounded(badge, badge_h / 2.0, t.hairline, 1);
      p.text(badge.x + (badge.w - p.text_width(count_txt)) / 2.0,
             badge.y + (badge.h - lh_) / 2.0 + p.ascent(), count_txt, t.text_secondary);
      continue;
    }

    const Row& row = row_for(item.shown_index);
    const std::string loc = loc_label(row);
    const double loc_w = p.text_width(loc);
    const double text_x = area_.x + kDiagIndent + kIconSlotW;
    const double msg_w = std::max(60.0, right_edge - loc_w - 14.0 - text_x);
    const bool is_expanded = (item.shown_index == expanded_row_);
    const std::vector<std::string> wrapped =
        is_expanded ? wrap_text_lines(row.message, msg_w,
                                      [&p](std::string_view sv) { return p.text_width(sv); })
                    : std::vector<std::string>{};
    const double item_h =
        is_expanded && wrapped.size() > 1
            ? rh + static_cast<double>(wrapped.size() - 1) * lh_ + 4.0
            : rh;

    const double y = top + acc_y - scroll_px;
    acc_y += item_h;
    if (y + item_h < top) continue;
    if (y > area_.bottom()) break;

    const bool is_sel = (list_focus_ && item.shown_index == selected_row_);
    const Rect row_box{area_.x + 6.0, y + 1.0,
                       std::max(0.0, area_.w - (has_sb ? 18.0 : 12.0)),
                       std::max(0.0, item_h - 2.0)};
    // 干净圆角高亮底（禁止左侧竖条镶边）。
    if (is_sel)
      p.fill_rounded(row_box, 5.0, t.selection);
    else if (is_hot)
      p.fill_rounded(row_box, 5.0, ui_hover(t));

    // 圆形语义徽标（错误柔红 ×，警告柔琥珀 !）。
    const bool is_err = row.severity <= 1;
    const Color fg = is_err ? t.syntax_error : t.syntax_type;
    const double badge_d = std::min(15.0, std::max(13.0, rh - 11.0));
    const Rect icon_r{area_.x + kDiagIndent, y + (rh - badge_d) / 2.0, badge_d, badge_d};
    p.fill_rounded(icon_r, badge_d / 2.0, fg.with_alpha(0.14));
    const std::string sym = is_err ? "×" : "!";
    p.text(icon_r.x + (badge_d - p.text_width(sym)) / 2.0,
           icon_r.y + (badge_d - lh_) / 2.0 + p.ascent(), sym, fg);

    const double base0 = y + (rh - lh_) / 2.0 + p.ascent();
    if (is_expanded && wrapped.size() > 1) {
      for (size_t li = 0; li < wrapped.size(); ++li) {
        p.text(text_x, base0 + static_cast<double>(li) * lh_, wrapped[li], t.text_primary);
      }
    } else {
      const std::string shown_msg = elide(p, row.message, msg_w);
      p.text(text_x, base0, shown_msg, t.text_primary);
      // 紧随报错文本后展示简洁行列位置（不再每行重复文件名！）。
      const double loc_x = text_x + p.text_width(shown_msg) + 12.0;
      if (loc_x + loc_w <= right_edge + 2.0) {
        p.text(loc_x, base0, loc, t.text_tertiary);
      }
      continue;
    }
    // 展开态把 [Ln X, Col Y] 置于右侧顶对齐首行，不遮挡多行报错。
    p.text(right_edge - loc_w, base0, loc, t.text_tertiary);
  }

  // 右侧超细圆角滚动条
  if (has_sb && body_h > 24.0) {
    const double thumb_h = std::max(24.0, body_h * body_h / std::max(1.0, total_h));
    const double max_s = std::max(1.0, total_h - body_h);
    const double frac = std::clamp(scroll_px / max_s, 0.0, 1.0);
    const double thumb_y = top + 3.0 + (body_h - 6.0 - thumb_h) * frac;
    p.fill_rounded(Rect{area_.right() - 7.0, thumb_y, 4.0, thumb_h}, 2.0,
                   t.text_tertiary.with_alpha(0.36));
  }
  p.restore();
}

}  // namespace ui
