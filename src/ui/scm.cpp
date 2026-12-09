#include "ui/scm.h"

#include <algorithm>

namespace ui {

void Scm::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void Scm::set_status(std::string_view raw) {
  entries_.clear();
  branch_.clear();
  size_t i = 0;
  while (i < raw.size()) {
    size_t j = raw.find('\n', i);
    if (j == std::string_view::npos) j = raw.size();
    std::string_view line = raw.substr(i, j - i);
    i = j + 1;
    if (line.size() >= 3 && line[0] == '#' && line[1] == '#') {
      std::string_view b = line.substr(3);
      const size_t sp = b.find(' ');
      branch_ = std::string(b.substr(0, sp == std::string_view::npos ? b.size() : sp));
      const size_t dots = branch_.find("...");
      if (dots != std::string::npos) branch_.resize(dots);
      continue;
    }
    if (line.size() < 4) continue;
    ScmEntry e;
    e.x = line[0];
    e.y = line[1];
    e.path = std::string(line.substr(3));
    const size_t arrow = e.path.find(" -> ");
    if (arrow != std::string::npos) e.path = e.path.substr(arrow + 4);
    entries_.push_back(std::move(e));
  }
  scroll_.pos = 0;
  hot_ = -1;
}

Rect Scm::commit_rect() const {
  const double w = std::max(46.0, adv_ * 4 + 16);
  const double hh = header_h();
  const double bh = std::max(24.0, hh - 10.0);
  return Rect{area_.right() - w - 8, area_.y + (hh - bh) / 2.0, w, bh};
}

Rect Scm::icon_rect(int i) const {
  const Rect cb = commit_rect();
  return Rect{cb.x - 6 - (i + 1) * 26, cb.y, 22, cb.h};
}

int Scm::header_hit(double x, double y) const {
  if (!visible_) return 0;
  const Rect cb = commit_rect();
  if (x >= cb.x && x < cb.right() && y >= cb.y && y < cb.bottom()) return 4;
  for (int i = 0; i < 2; ++i) {
    const Rect r = icon_rect(i);
    if (x >= r.x && x < r.right() && y >= r.y && y < r.bottom()) return i == 0 ? 1 : 2;
  }
  return 0;
}

void Scm::mouse_move(double x, double y) {
  if (!visible_) return;
  const double top = area_.y + header_h();
  if (x < area_.x || x >= area_.right() || y < top || y >= area_.bottom()) {
    hot_ = -1;
    return;
  }
  hot_ = scroll_.hit_row(y - top, row_h(), static_cast<int>(entries_.size()));
}

void Scm::scroll(double rows) {
  const double vis_rows = std::max(1.0, (area_.h - header_h() - kFooterH) / row_h());
  scroll_.scroll_by(rows, static_cast<int>(entries_.size()), vis_rows);
}

int Scm::mouse_down(double x, double y, std::string& path, bool& unstage) {
  if (!visible_) return 0;
  const Rect cb = commit_rect();
  if (x >= cb.x && x < cb.right() && y >= cb.y && y < cb.bottom()) return 3;
  const double top = area_.y + header_h();
  if (y < top) return 0;
  const int idx = scroll_.hit_row(y - top, row_h(), static_cast<int>(entries_.size()));
  if (idx < 0) return 0;
  path = entries_[static_cast<size_t>(idx)].path;
  unstage = entries_[static_cast<size_t>(idx)].staged();
  return x > area_.right() - 42 ? 2 : 1;
}

void Scm::draw(Painter& p, const Theme& t) {
  if (!visible_) return;
  UiFontScope ui_font(p);
  p.save();
  p.clip(area_);
  const double hh = header_h();
  p.fill(area_, t.sidebar);
  p.fill(Rect{area_.x, area_.y, area_.w, hh}, t.sidebar);
  p.fill(Rect{area_.x, area_.y + hh - 1, area_.w, 1}, t.hairline);
  p.fill(Rect{area_.right() - 1, area_.y, 1, area_.h}, t.border);
  const double hb = area_.y + (hh - lh_) / 2 + asc_;

  // 标题栏右侧：拉取 / 推送 / 提交按钮（文字各自居中，留足左侧分支名空间）。
  static const char* const kSyncGlyph[2] = {"拉", "推"};
  for (int i = 0; i < 2; ++i) {
    const Rect r = icon_rect(i);
    p.fill(r, t.hover.with_alpha(0.35));
    p.frame(r, t.hairline, 1.0);
    const double tw = p.text_width(kSyncGlyph[i]);
    p.text(r.x + std::max(0.0, (r.w - tw) / 2.0), hb, kSyncGlyph[i], t.text_secondary);
  }
  const Rect cb = commit_rect();
  p.fill(cb, t.accent.with_alpha(0.22));
  p.frame(cb, t.accent.with_alpha(0.5), 1.0);
  const double cw = p.text_width("提交");
  p.text(cb.x + std::max(0.0, (cb.w - cw) / 2.0), hb, "提交", t.accent);

  const double title_right = icon_rect(1).x - 8;
  const double title_x = area_.x + 12;
  p.save();
  p.clip(Rect{title_x, area_.y, std::max(0.0, title_right - title_x), hh});
  if (branch_.empty()) {
    p.text(title_x, hb, "源代码管理", t.text_secondary);
    branch_rect_ = Rect{0, 0, 0, 0};
  } else {
    const double icon_w = std::max(14.0, p.icon_width("\uf69d", asc_));
    p.text(title_x, hb, "\uf69d", t.accent);
    p.text(title_x + icon_w + 5, hb, branch_, t.text_secondary);
    branch_rect_ = Rect{area_.x + 8, area_.y,
                        std::max(0.0, title_right - (area_.x + 8)), hh};
  }
  p.restore();

  const double rh = row_h();
  const double top = area_.y + hh;
  const double list_h = std::max(0.0, area_.h - hh - kFooterH);
  const double vis_rows = std::max(1.0, list_h / rh);
  const int n_entries = static_cast<int>(entries_.size());
  scroll_.clamp(n_entries, vis_rows);
  p.save();
  p.clip(Rect{area_.x, top, area_.w, list_h});
  const int first = scroll_.first_row(n_entries);
  const int end = scroll_.end_row(n_entries, vis_rows);
  const double frac_y = scroll_.frac_y(rh);
  for (int i = first; i < end; ++i) {
    const ScmEntry& e = entries_[static_cast<size_t>(i)];
    const double y = top + (i - first) * rh - frac_y;
    if (i == hot_) p.fill(Rect{area_.x, y, area_.w, rh}, t.hover);
    const double baseline = y + (rh - lh_) / 2 + asc_;

    const char st = e.staged() ? e.x : e.y;
    const Color sc = st == 'D' ? t.syntax_error
                     : st == '?' ? t.syntax_comment
                     : st == 'A' ? t.syntax_string
                                 : t.syntax_type;
    p.text(area_.right() - 24, baseline, std::string(1, st), sc);

    // 右侧给状态字母留 34px；路径太长时从左边省略，别让 M/A/D 盖住文件名。
    const double avail = area_.right() - 34 - (area_.x + 14);
    std::string shown = e.path;
    if (p.text_width(shown) > avail) {
      const double ell = p.text_width("...");
      size_t cut = 0;
      while (cut < shown.size() && p.text_width(shown.substr(cut)) + ell > avail) ++cut;
      shown = "..." + shown.substr(cut);
    }
    const size_t slash = shown.find_last_of('/');
    double x = area_.x + 14;
    if (slash != std::string::npos) {
      const std::string_view dir = std::string_view(shown).substr(0, slash + 1);
      p.text(x, baseline, dir, t.text_tertiary);
      x += p.text_width(dir);
    }
    const std::string name = slash == std::string::npos ? shown : shown.substr(slash + 1);
    p.text(x, baseline, name, t.text_primary.with_alpha(0.9));
  }
  p.restore();

  // 底部：改动计数 + 最近一次操作的结果
  const double fb = area_.bottom() - kFooterH + (kFooterH - lh_) / 2 + asc_;
  p.fill(Rect{area_.x, area_.bottom() - kFooterH, area_.w, kFooterH}, t.sidebar);
  p.fill(Rect{area_.x, area_.bottom() - kFooterH, area_.w, 1}, t.hairline);
  const std::string summary = message_.empty() ? std::to_string(entries_.size()) + " 个改动" : message_;
  p.text(area_.x + 14, fb, summary, t.text_tertiary);
  p.restore();
}

}  // namespace ui
