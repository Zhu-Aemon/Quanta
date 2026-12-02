#include "ui/sidebar.h"

#include <algorithm>
#include <functional>

namespace ui {

void Sidebar::set_root(const std::string& path) {
  root_ = core::fs_root(path);
  scroll_ = 0;
  hot_row_ = -1;
  dirty_ = true;
}

void Sidebar::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void Sidebar::resize(Rect area) { area_ = area; }

void Sidebar::rebuild() {
  rows_.clear();
  const auto walk = [&](core::FsNode& n, int depth, auto&& self) -> void {
    for (core::FsNode& c : n.children) {
      rows_.push_back(Row{&c, depth});
      if (c.dir && c.expanded) self(c, depth + 1, self);
    }
  };
  walk(root_, 0, walk);
  dirty_ = false;
  clamp_scroll();
}

void Sidebar::clamp_scroll() {
  const double list_h = std::max(0.0, area_.h - kHeaderH);
  const int visible = static_cast<int>(list_h / row_h());
  const int max_scroll = std::max(0, static_cast<int>(rows_.size()) - visible);
  scroll_ = std::clamp(scroll_, 0, max_scroll);
}

int Sidebar::row_at(double y) const {
  const double top = area_.y + kHeaderH;
  if (y < top || y > area_.bottom()) return -1;
  const int i = scroll_ + static_cast<int>((y - top) / row_h());
  return (i >= 0 && i < static_cast<int>(rows_.size())) ? i : -1;
}

void Sidebar::scroll(double rows) {
  scroll_ += static_cast<int>(rows);
  clamp_scroll();
}

void Sidebar::mouse_move(double x, double y) {
  if (!visible_ || x < area_.x || x > area_.right()) {
    hot_row_ = -1;
    return;
  }
  hot_row_ = row_at(y);
}

bool Sidebar::mouse_down(double x, double y, std::string& out) {
  if (!visible_) return false;
  if (x < area_.x || x > area_.right() || y < area_.y) return false;
  if (dirty_) rebuild();
  const int i = row_at(y);
  if (i < 0) return true;  // 点在空白处也算侧边栏的
  core::FsNode* n = rows_[static_cast<size_t>(i)].node;
  if (n->dir) {
    n->expanded = !n->expanded;
    if (n->expanded) core::fs_load(*n);
    dirty_ = true;
    return true;
  }
  out = n->path;
  return true;
}

bool Sidebar::hit(double x, double y, std::string& out, bool& is_dir) {
  if (!visible_) return false;
  if (dirty_) rebuild();
  if (x < area_.x || x > area_.right() || y < area_.y) return false;
  const int i = row_at(y);
  if (i < 0) return false;
  const core::FsNode* n = rows_[static_cast<size_t>(i)].node;
  if (!n) return false;
  out = n->path;
  is_dir = n->dir;
  return true;
}

void Sidebar::reload() {
  std::vector<std::string> opened;
  std::function<void(core::FsNode&)> collect = [&](core::FsNode& n) {
    if (!n.dir) return;
    if (n.expanded) opened.push_back(n.path);
    for (core::FsNode& c : n.children) collect(c);
  };
  collect(root_);
  root_.children.clear();
  root_.loaded = false;
  core::fs_load(root_);
  std::function<void(core::FsNode&)> restore = [&](core::FsNode& n) {
    if (!n.dir) return;
    if (std::find(opened.begin(), opened.end(), n.path) == opened.end()) return;
    n.expanded = true;
    n.loaded = false;
    core::fs_load(n);
    for (core::FsNode& c : n.children) restore(c);
  };
  restore(root_);
  dirty_ = true;
}

void Sidebar::draw(Painter& p, const Theme& t, const std::string& active_path) {
  if (!visible_) return;
  if (dirty_) rebuild();

  p.fill(area_, t.sidebar);

  // 顶部对齐标签栏：显示根目录名，视觉上像一个分组标题
  p.fill(Rect{area_.x, area_.y, area_.w, kHeaderH}, t.sidebar);
  p.fill(Rect{area_.x, area_.y + kHeaderH - 1, area_.w, 1}, t.hairline);
  const double hb = area_.y + (kHeaderH - lh_) / 2 + asc_;
  p.text(area_.x + 14, hb, root_.name, t.text_secondary);

  const double rh = row_h();
  const double top = area_.y + kHeaderH;
  p.save();
  p.clip(Rect{area_.x, top, area_.w, std::max(0.0, area_.h - kHeaderH)});

  const int first = scroll_;
  const int visible_rows = static_cast<int>((area_.h - kHeaderH) / rh) + 1;
  for (int i = first; i < static_cast<int>(rows_.size()) && i < first + visible_rows; ++i) {
    const Row& row = rows_[static_cast<size_t>(i)];
    const double y = top + (i - first) * rh;
    const Rect line{area_.x, y, area_.w, rh};
    const bool is_active = !row.node->dir && row.node->path == active_path;
    if (is_active)
      p.fill(line, t.accent.with_alpha(0.18));
    else if (i == hot_row_)
      p.fill(line, t.hover);

    double x = area_.x + 12 + row.depth * 14;
    const double baseline = y + (rh - lh_) / 2 + asc_;
    if (row.node->dir) {
      p.text(x, baseline, row.node->expanded ? "▾" : "▸", t.text_tertiary);
      x += adv_wide_ * 0.7;
      p.text(x + 2, baseline, row.node->name, t.text_secondary);
    } else {
      p.text(x, baseline, row.node->name, is_active ? t.text_primary : t.text_primary.with_alpha(0.86));
    }
  }
  p.restore();

  // 和编辑区之间的分隔线
  p.fill(Rect{area_.right() - 1, area_.y, 1, area_.h}, t.border);
}

}  // namespace ui
