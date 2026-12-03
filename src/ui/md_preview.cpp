#include "ui/md_preview.h"

#include <algorithm>
#include <cctype>
#include <cstdio>

#include "core/text.h"

namespace ui {

namespace {

constexpr double kPadX = 18;
constexpr double kPadY = 12;
constexpr double kRuleH = 2;

bool starts_with(const std::string& s, const char* p) {
  const size_t n = std::char_traits<char>::length(p);
  return s.size() >= n && s.compare(0, n, p) == 0;
}

std::string rtrim(std::string s) {
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.pop_back();
  return s;
}

}  // namespace

void MdPreview::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void MdPreview::resize(Rect area) {
  area_ = area;
  if (wrap_w_ > 0) layout();
}

void MdPreview::clear() {
  source_.clear();
  lines_.clear();
  display_.clear();
  scroll_ = 0;
}

void MdPreview::set_text(std::string markdown) {
  source_ = std::move(markdown);
  lines_.clear();
  display_.clear();
  scroll_ = 0;
  bool in_code = false;
  size_t begin = 0;
  while (begin <= source_.size()) {
    size_t end = source_.find('\n', begin);
    if (end == std::string::npos) end = source_.size();
    std::string raw = rtrim(source_.substr(begin, end - begin));
    begin = end + 1;
    if (starts_with(raw, "```")) {
      in_code = !in_code;
      continue;
    }
    Line l;
    if (in_code) {
      l.text = raw;
      l.code = true;
      lines_.push_back(std::move(l));
      continue;
    }
    // 标题：去掉 # 前缀，级别存起来
    if (starts_with(raw, "#")) {
      int level = 0;
      while (level < static_cast<int>(raw.size()) && raw[static_cast<size_t>(level)] == '#') ++level;
      if (raw.size() > static_cast<size_t>(level) && raw[static_cast<size_t>(level)] == ' ') {
        l.text = raw.substr(static_cast<size_t>(level) + 1);
        l.scale = std::min(level, 6);
        l.bold = true;
        lines_.push_back(std::move(l));
        continue;
      }
    }
    if (raw.size() >= 3 && raw.find_first_not_of("-*_ ") == std::string::npos) {
      l.rule = true;
      lines_.push_back(std::move(l));
      continue;
    }
    if (starts_with(raw, "> ")) {
      l.quote = true;
      l.text = raw.substr(2);
    } else if (starts_with(raw, "- ") || starts_with(raw, "* ")) {
      l.bullet = true;
      l.indent = 2;
      l.text = raw.substr(2);
    } else if (starts_with(raw, "  - ") || starts_with(raw, "  * ")) {
      l.bullet = true;
      l.indent = 4;
      l.text = raw.substr(4);
    } else {
      l.text = raw;
    }
    l.text = strip_inline(l.text);
    lines_.push_back(std::move(l));
  }
  layout();
  scroll_ = 0;
}

std::string MdPreview::strip_inline(const std::string& s) const {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    // 行内代码：去掉反引号
    if (s[i] == '`') continue;
    // 粗体/斜体标记：去掉成对的 * 与 _
    if (s[i] == '*' && i + 1 < s.size() && s[i + 1] == '*') {
      ++i;
      continue;
    }
    // 链接 [文字](地址)：只留文字
    if (s[i] == '[') {
      const size_t close = s.find(']', i);
      if (close != std::string::npos && close + 1 < s.size() && s[close + 1] == '(') {
        const size_t paren = s.find(')', close);
        if (paren != std::string::npos) {
          out.append(s, i + 1, close - i - 1);
          i = paren;
          continue;
        }
      }
    }
    out.push_back(s[i]);
  }
  return out;
}

double MdPreview::line_h(const Line& l) const {
  if (l.rule) return kRuleH + 6;
  if (l.scale == 1) return lh_ * 1.5;
  if (l.scale == 2) return lh_ * 1.25;
  return lh_;
}

double MdPreview::text_x(const Line& l) const {
  double x = area_.x + kPadX + static_cast<double>(l.indent) * adv_;
  if (l.code) x += adv_ * 2;
  if (l.quote) x += adv_ * 2;
  if (l.scale > 0) x += static_cast<double>(std::max(0, 4 - l.scale)) * adv_;
  return x;
}

void MdPreview::layout() {
  display_.clear();
  const double width = area_.w - kPadX * 2;
  if (width <= adv_ * 4) return;
  wrap_w_ = width;
  for (const Line& src : lines_) {
    if (src.rule || src.text.empty() || src.code) {
      display_.push_back(src);
      continue;
    }
    const double avail = width - static_cast<double>(src.indent) * adv_ - (src.quote ? adv_ * 2 : 0);
    std::string cur;
    double w = 0;
    Line cur_line = src;
    for (size_t i = 0; i < src.text.size(); ++i) {
      const char c = src.text[i];
      const double cw = core::utf8_wide(src.text, i) ? adv_wide_ : adv_;
      if (w + cw > avail && !cur.empty()) {
        cur_line.text = rtrim(cur);
        display_.push_back(cur_line);
        cur.clear();
        w = 0;
        if (src.bullet) cur_line.bullet = false;  // 续行不再画圆点
      }
      cur.push_back(c);
      w += cw;
    }
    if (!cur.empty()) {
      cur_line.text = rtrim(cur);
      display_.push_back(cur_line);
    }
  }
  clamp_scroll();
}

void MdPreview::clamp_scroll() {
  const double view_h = area_.h - kPadY * 2;
  double total = 0;
  for (const Line& l : display_) total += line_h(l);
  const int max_scroll = std::max(0, static_cast<int>(total - view_h));
  scroll_ = std::clamp(scroll_, 0, max_scroll);
}

void MdPreview::scroll(int delta) {
  scroll_ = std::max(0, scroll_ + delta);
  clamp_scroll();
}

void MdPreview::page(int dir) {
  const int step = std::max(1, static_cast<int>(area_.h / lh_) - 2);
  scroll(dir * step * static_cast<int>(lh_));
}

bool MdPreview::in_scratch(double x, double y) const {
  return x >= area_.x && x <= area_.right() && y >= area_.y && y <= area_.bottom();
}

void MdPreview::draw(Painter& p, const Theme& t) {
  if (!visible_) return;
  p.fill(area_, t.window);
  if (wrap_w_ <= 0) layout();

  // 顶部标题条：文件名 + 操作提示
  const Rect head{area_.x, area_.y, area_.w, lh_ + 10};
  p.fill(head, t.panel);
  p.fill(Rect{area_.x, head.bottom(), area_.w, 1}, t.hairline);
  p.text(area_.x + kPadX, area_.y + (head.h - lh_) / 2 + asc_, title_, t.text_primary);
  const std::string hint = "Ctrl+Shift+V 关闭";
  p.text(area_.right() - kPadX - p.text_width(hint), area_.y + (head.h - lh_) / 2 + asc_, hint,
         t.text_tertiary);

  p.save();
  p.clip(Rect{area_.x, head.bottom() + 1, area_.w, area_.h - head.h - 1});
  double y = head.bottom() + kPadY - static_cast<double>(scroll_);
  for (const Line& l : display_) {
    const double h = line_h(l);
    if (y + h < head.bottom()) {
      y += h;
      continue;
    }
    if (y > area_.bottom()) break;
    const double base = y + (h - lh_) / 2 + asc_;
    if (l.rule) {
      p.fill(Rect{area_.x + kPadX, y + 2, area_.w - kPadX * 2, 1}, t.hairline);
    } else if (l.code) {
      p.fill(Rect{area_.x + kPadX - 6, y, area_.w - kPadX * 2 + 12, h}, t.panel);
      p.text(text_x(l), base, l.text, t.syntax_string);
    } else if (l.quote) {
      p.fill(Rect{area_.x + kPadX - 8, y, 3, h}, t.accent);
      p.text(text_x(l), base, l.text, t.text_secondary);
    } else {
      if (l.bullet) p.text(text_x(l) - adv_, base, "•", t.accent);
      Color c = t.text_primary;
      if (l.scale == 1) c = t.accent;
      else if (l.scale == 2) c = t.text_primary;
      else if (l.scale > 2) c = t.text_primary;
      p.text(text_x(l), base, l.text, c);
      if (l.scale == 1) p.fill(Rect{area_.x + kPadX, y + h - 3, area_.w - kPadX * 2, 1}, t.accent);
    }
    y += h;
  }
  p.restore();
}

}  // namespace ui
