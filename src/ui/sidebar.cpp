#include "ui/sidebar.h"

#include "ui/file_icons.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <system_error>

namespace ui {

namespace {

bool inside(const Rect& r, double x, double y) {
  return x >= r.x && x <= r.right() && y >= r.y && y <= r.bottom();
}

}  // namespace

void Sidebar::set_root(const std::string& path) {
  roots_ = {path};
  root_ = core::fs_root(path);
  scroll_ = 0;
  hot_row_ = -1;
  dirty_ = true;
}

void Sidebar::set_roots(const std::vector<std::string>& paths) {
  if (paths.size() <= 1) {
    set_root(paths.empty() ? std::string(".") : paths.front());
    return;
  }
  roots_ = paths;
  // 虚拟根：没有磁盘路径，children 就是各个工作区文件夹
  root_ = core::FsNode{};
  root_.name = "工作区";
  root_.dir = true;
  root_.loaded = true;  // 别让 fs_load 去读空路径
  for (const std::string& p : paths) {
    core::FsNode n;
    n.path = p;
    n.name = std::filesystem::path(p).filename().string();
    if (n.name.empty()) n.name = p;
    n.dir = true;
    n.expanded = true;
    core::fs_load(n);
    root_.children.push_back(std::move(n));
  }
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

void Sidebar::set_actions(std::function<void()> new_file, std::function<void()> new_folder,
                          std::function<void()> refresh, std::function<void()> collapse_all) {
  act_new_file_ = std::move(new_file);
  act_new_folder_ = std::move(new_folder);
  act_refresh_ = std::move(refresh);
  act_collapse_ = std::move(collapse_all);
}

void Sidebar::collapse_all() {
  std::function<void(core::FsNode&)> walk = [&](core::FsNode& n) {
    for (core::FsNode& c : n.children) {
      if (!c.dir) continue;
      c.expanded = false;
      walk(c);
    }
  };
  walk(root_);
  dirty_ = true;
  scroll_ = 0;
  expanded_changed_ = true;
}

void Sidebar::set_filter(std::string f) {
  if (f == filter_) return;
  filter_ = std::move(f);
  dirty_ = true;
  scroll_ = 0;
  focused_row_ = -1;
  hot_row_ = -1;
}

void Sidebar::rebuild() {
  rows_.clear();
  if (!filter_.empty()) {
    // 过滤模式：先把整棵树读满，再只保留命中项和它们的祖先目录
    std::function<void(core::FsNode&)> load_all = [&](core::FsNode& n) {
      if (!n.dir) return;
      if (!n.loaded) core::fs_load(n);
      for (core::FsNode& c : n.children) load_all(c);
    };
    load_all(root_);
    const auto match = [this](const std::string& name) {
      const std::string needle = filter_;
      auto it = std::search(name.begin(), name.end(), needle.begin(), needle.end(),
                            [](char a, char b) {
                              return std::tolower(static_cast<unsigned char>(a)) ==
                                     std::tolower(static_cast<unsigned char>(b));
                            });
      return it != name.end();
    };
    std::map<const core::FsNode*, bool> hit;
    std::function<bool(core::FsNode&)> mark = [&](core::FsNode& n) -> bool {
      bool any = !n.dir && match(n.name);
      for (core::FsNode& c : n.children) any = mark(c) || any;
      hit[&n] = any;
      return any;
    };
    mark(root_);
    std::function<void(core::FsNode&, int)> walk = [&](core::FsNode& n, int depth) {
      for (core::FsNode& c : n.children) {
        if (!hit[&c]) continue;
        rows_.push_back(Row{&c, depth});
        if (c.dir) walk(c, depth + 1);
      }
    };
    walk(root_, 0);
    dirty_ = false;
    clamp_scroll();
    return;
  }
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

std::vector<std::string> Sidebar::expanded_paths() const {
  std::vector<std::string> out;
  std::function<void(const core::FsNode&)> walk = [&](const core::FsNode& n) {
    for (const core::FsNode& c : n.children) {
      if (!c.dir || !c.expanded) continue;
      out.push_back(c.path);
      walk(c);
    }
  };
  walk(root_);
  return out;
}

void Sidebar::set_expanded(const std::vector<std::string>& paths) {
  want_expanded_ = paths;
  if (paths.empty() || !root_.dir) return;
  std::function<void(core::FsNode&)> walk = [&](core::FsNode& n) {
    for (core::FsNode& c : n.children) {
      if (!c.dir) continue;
      const bool want = std::find(want_expanded_.begin(), want_expanded_.end(), c.path) !=
                        want_expanded_.end();
      if (!want) continue;
      c.expanded = true;
      core::fs_load(c);
      walk(c);
    }
  };
  if (!root_.loaded) core::fs_load(root_);
  walk(root_);
  dirty_ = true;
  scroll_ = 0;
}

bool Sidebar::reveal(const std::string& path) {
  if (!root_.dir) return false;
  if (!root_.loaded) core::fs_load(root_);
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path target = fs::absolute(path, ec).lexically_normal();
  if (ec) return false;
  fs::path base;
  core::FsNode* branch = &root_;
  if (root_.path.empty()) {
    // 多根工作区：挑最长的、确实包含目标的那个根
    size_t best = 0;
    for (core::FsNode& c : root_.children) {
      if (!c.dir) continue;
      const fs::path cb = fs::absolute(c.path, ec).lexically_normal();
      if (ec) continue;
      const fs::path rel0 = target.lexically_relative(cb);
      if (rel0.empty() || *rel0.begin() == fs::path("..")) continue;
      if (cb.string().size() >= best) {
        best = cb.string().size();
        base = cb;
        branch = &c;
      }
    }
    if (base.empty()) return false;
  } else {
    base = fs::absolute(root_.path, ec).lexically_normal();
    if (ec) return false;
  }
  // 逐级展开：root/sub/a.txt → 打开 root/sub
  fs::path cur = base;
  const fs::path rel = target.lexically_relative(base);
  if (rel.empty()) return false;
  for (const fs::path& part : rel) {
    if (part == rel.filename() && part.has_extension()) break;  // 最后一段是文件本身
    cur /= part;
    std::function<core::FsNode*(core::FsNode&)> find = [&](core::FsNode& n) -> core::FsNode* {
      for (core::FsNode& c : n.children) {
        if (c.dir && c.path == cur.string()) return &c;
      }
      return nullptr;
    };
    core::FsNode* node = find(*branch);
    if (!node) return false;
    branch = node;  // 下一层从刚展开的目录往下找
    node->expanded = true;
    core::fs_load(*node);
  }
  dirty_ = true;
  rebuild();
  for (size_t i = 0; i < rows_.size(); ++i) {
    if (rows_[i].node->path != target.string()) continue;
    focused_ = true;
    focused_row_ = static_cast<int>(i);
    select_only(static_cast<int>(i));
    clamp_scroll();
    return true;
  }
  return false;
}

double Sidebar::timeline_h() const {
  if (timeline_.empty()) return 0;
  if (!timeline_open_) return kTimelineHeaderH;
  const int n = std::min(static_cast<int>(timeline_.size()), kTimelineRows);
  return kTimelineHeaderH + n * row_h();
}

int Sidebar::timeline_row_at(double y) const {
  if (timeline_.empty() || y < list_bottom() + kTimelineHeaderH) return -1;
  const int i = timeline_scroll_ + static_cast<int>((y - list_bottom() - kTimelineHeaderH) / row_h());
  return (i >= 0 && i < static_cast<int>(timeline_.size())) ? i : -1;
}

void Sidebar::clamp_timeline() {
  const int visible = std::min(static_cast<int>(timeline_.size()), kTimelineRows);
  const int max_scroll = std::max(0, static_cast<int>(timeline_.size()) - visible);
  timeline_scroll_ = std::clamp(timeline_scroll_, 0, max_scroll);
}

void Sidebar::set_timeline(std::vector<TimelineItem> items) {
  timeline_ = std::move(items);
  timeline_scroll_ = 0;
  hot_timeline_ = -1;
  clamp_scroll();
}

void Sidebar::set_open_editors(std::vector<std::string> paths) {
  if (paths == open_editors_) return;
  open_editors_ = std::move(paths);
}

double Sidebar::open_block_h() const {
  if (open_editors_.empty()) return 0;
  if (open_collapsed_) return kOpenHeaderH;
  const double n = std::min<double>(static_cast<double>(open_editors_.size()), 8);
  return kOpenHeaderH + n * row_h();
}

double Sidebar::tree_top() const { return area_.y + kHeaderH + open_block_h(); }

int Sidebar::open_row_at(double y) const {
  if (open_editors_.empty() || open_collapsed_) return -1;
  const double t = area_.y + kHeaderH + kOpenHeaderH;
  if (y < t) return -1;
  const int i = static_cast<int>((y - t) / row_h());
  return (i >= 0 && i < std::min<int>(8, static_cast<int>(open_editors_.size()))) ? i : -1;
}

void Sidebar::clamp_scroll() {
  const double list_h = std::max(0.0, list_bottom() - tree_top());
  const int visible = static_cast<int>(list_h / row_h());
  const int max_scroll = std::max(0, static_cast<int>(rows_.size()) - visible);
  scroll_ = std::clamp(scroll_, 0, max_scroll);
}

int Sidebar::row_at(double y) const {
  const double top = tree_top();
  if (y < top || y > list_bottom()) return -1;
  const int i = scroll_ + static_cast<int>((y - top) / row_h());
  return (i >= 0 && i < static_cast<int>(rows_.size())) ? i : -1;
}

void Sidebar::scroll(double rows) {
  if (!timeline_.empty() && hot_timeline_ >= 0) {
    timeline_scroll_ += static_cast<int>(rows);
    clamp_timeline();
    return;
  }
  scroll_ += static_cast<int>(rows);
  clamp_scroll();
}

void Sidebar::mouse_move(double x, double y) {
  if (!visible_ || x < area_.x || x > area_.right()) {
    hot_row_ = -1;
    hot_action_ = -1;
    return;
  }
  hot_action_ = -1;
  if (y < area_.y + kHeaderH) {
    for (int i = 0; i < 4; ++i)
      if (inside(action_boxes_[i], x, y)) hot_action_ = i;
    hot_row_ = -1;
    hot_timeline_ = -1;
    return;
  }
  hot_action_ = -1;
  hot_open_ = open_row_at(y);
  hot_row_ = row_at(y);
  hot_timeline_ = row_at(y) < 0 && y >= list_bottom() ? timeline_row_at(y) : -1;
}

void Sidebar::focus_row() {
  if (dirty_) rebuild();
  if (rows_.empty()) {
    focused_row_ = -1;
    return;
  }
  if (focused_row_ < 0) focused_row_ = 0;
  if (selected_.empty() && focused_row_ >= 0) select_only(focused_row_);
  if (focused_row_ >= static_cast<int>(rows_.size())) focused_row_ = static_cast<int>(rows_.size()) - 1;
  const int visible = std::max(1, static_cast<int>((list_bottom() - tree_top()) / row_h()));
  if (focused_row_ < scroll_) scroll_ = focused_row_;
  if (focused_row_ >= scroll_ + visible) scroll_ = focused_row_ - visible + 1;
  clamp_scroll();
}

bool Sidebar::key(const KeyEvent& ev, std::string& out) {
  if (!visible_ || !focused_) return false;
  if (dirty_) rebuild();
  if (rows_.empty()) return false;
  focus_row();
  core::FsNode* n = rows_[static_cast<size_t>(focused_row_)].node;
  switch (ev.key) {
    case Key::Down:
      focused_row_ = std::min(focused_row_ + 1, static_cast<int>(rows_.size()) - 1);
      select_only(focused_row_);
      break;
    case Key::Up:
      focused_row_ = std::max(focused_row_ - 1, 0);
      select_only(focused_row_);
      break;
    case Key::Right:
      if (n->dir && !n->expanded) {
        n->expanded = true;
        core::fs_load(*n);
        dirty_ = true;
        expanded_changed_ = true;
      }
      break;
    case Key::Left:
      if (n->dir && n->expanded) {
        n->expanded = false;
        dirty_ = true;
        expanded_changed_ = true;
      }
      break;
    case Key::Enter:
      if (n->dir) {
        n->expanded = !n->expanded;
        if (n->expanded) core::fs_load(*n);
        dirty_ = true;
        expanded_changed_ = true;
      } else {
        out = n->path;
      }
      break;
    default:
      return false;
  }
  focus_row();
  return true;
}

void Sidebar::jump_to_letter(std::string_view s) {
  if (!visible_ || !focused_ || s.empty()) return;
  if (dirty_) rebuild();
  if (rows_.empty()) return;
  const char want = static_cast<char>(std::tolower(static_cast<unsigned char>(s[0])));
  const int count = static_cast<int>(rows_.size());
  for (int k = 1; k <= count; ++k) {
    const int i = (focused_row_ + k) % count;
    const std::string& name = rows_[static_cast<size_t>(i)].node->name;
    if (!name.empty() && static_cast<char>(std::tolower(static_cast<unsigned char>(name[0]))) == want) {
      focused_row_ = i;
      select_only(i);
      clamp_scroll();
      return;
    }
  }
}

bool Sidebar::mouse_down(double x, double y, std::string& out, bool ctrl, bool shift) {
  if (!visible_) return false;
  if (x < area_.x || x > area_.right() || y < area_.y) return false;
  if (y < area_.y + kHeaderH) {
    for (int i = 0; i < 4; ++i) {
      if (!inside(action_boxes_[i], x, y)) continue;
      std::function<void()>* act = &act_new_file_;
      if (i == 1) act = &act_new_folder_;
      else if (i == 2) act = &act_refresh_;
      else if (i == 3) act = &act_collapse_;
      if (*act) (*act)();
      return true;
    }
    return true;
  }
  // 顶部“打开的编辑器”
  if (!open_editors_.empty() && y < tree_top()) {
    if (y < area_.y + kHeaderH + kOpenHeaderH) {
      open_collapsed_ = !open_collapsed_;
      clamp_scroll();
      return true;
    }
    const int oi = open_row_at(y);
    if (oi >= 0 && open_handler_) open_handler_(oi);
    return true;
  }
  if (dirty_) rebuild();
  if (!timeline_.empty() && y >= list_bottom()) {
    if (y < list_bottom() + kTimelineHeaderH) {
      timeline_open_ = !timeline_open_;
      clamp_scroll();
      return true;
    }
    const int ti = timeline_row_at(y);
    if (ti >= 0 && on_timeline_) on_timeline_(timeline_[static_cast<size_t>(ti)].key);
    return true;
  }
  const int i = row_at(y);
  if (i < 0) {
    if (!ctrl && !shift) clear_selection();
    return true;  // 点在空白处也算侧边栏的
  }
  focused_ = true;
  focused_row_ = i;
  core::FsNode* n = rows_[static_cast<size_t>(i)].node;
  if (ctrl) {
    toggle_row(i);
    return true;
  }
  if (shift) {
    select_range(i);
    return true;
  }
  select_only(i);
  if (n->dir) {
    n->expanded = !n->expanded;
    if (n->expanded) core::fs_load(*n);
    dirty_ = true;
    expanded_changed_ = true;
    return true;
  }
  out = n->path;
  return true;
}

bool Sidebar::is_selected(const std::string& path) const {
  for (const std::string& p : selected_)
    if (p == path) return true;
  return false;
}

void Sidebar::clear_selection() {
  selected_.clear();
  anchor_row_ = -1;
}

void Sidebar::select_only(int row) {
  if (row < 0 || row >= static_cast<int>(rows_.size())) return;
  selected_.clear();
  selected_.push_back(rows_[static_cast<size_t>(row)].node->path);
  anchor_row_ = row;
}

void Sidebar::toggle_row(int row) {
  if (row < 0 || row >= static_cast<int>(rows_.size())) return;
  const std::string& path = rows_[static_cast<size_t>(row)].node->path;
  for (size_t k = 0; k < selected_.size(); ++k) {
    if (selected_[k] == path) {
      selected_.erase(selected_.begin() + static_cast<long>(k));
      anchor_row_ = row;
      return;
    }
  }
  selected_.push_back(path);
  anchor_row_ = row;
}

void Sidebar::select_range(int row) {
  if (row < 0 || row >= static_cast<int>(rows_.size())) return;
  const int from = anchor_row_ < 0 ? row : anchor_row_;
  const int lo = std::min(from, row);
  const int hi = std::max(from, row);
  selected_.clear();
  for (int k = lo; k <= hi; ++k) selected_.push_back(rows_[static_cast<size_t>(k)].node->path);
}

bool Sidebar::focused_target(std::string& out, bool& is_dir) const {
  if (focused_row_ < 0 || focused_row_ >= static_cast<int>(rows_.size())) return false;
  const core::FsNode* n = rows_[static_cast<size_t>(focused_row_)].node;
  if (!n) return false;
  out = n->path;
  is_dir = n->dir;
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
  static const char* kGlyphs[4] = {"\uf37d", "\uf3d3", "\uf116", "\uf281"};
  const double bw = 20;
  for (int i = 0; i < 4; ++i) {
    action_boxes_[i] = Rect{area_.right() - 8 - bw - (3 - i) * (bw + 2),
                            area_.y + (kHeaderH - bw) / 2, bw, bw};
    const Rect& b = action_boxes_[i];
    if (i == hot_action_) p.fill(b, t.hover);
    p.text(b.x + (b.w - p.text_width(kGlyphs[i])) / 2, b.y + (b.h - lh_) / 2 + asc_, kGlyphs[i],
           i == hot_action_ ? t.text_primary : t.text_tertiary);
  }
  const double title_w = area_.w - 24 - 4 * (bw + 2);
  p.save();
  p.clip(Rect{area_.x + 14, area_.y, std::max(20.0, title_w), kHeaderH});
  p.text(area_.x + 14, hb, root_.name, t.text_secondary);
  p.restore();

  const double rh = row_h();
  // 顶部“打开的编辑器”，和 VS Code 一样列在文件树上方
  if (!open_editors_.empty()) {
    const double oy = area_.y + kHeaderH;
    p.fill(Rect{area_.x, oy, area_.w, kOpenHeaderH}, t.sidebar);
    const std::string arrow = open_collapsed_ ? "\uf285" : "\uf282";
    p.text(area_.x + 12, oy + (kOpenHeaderH - lh_) / 2 + asc_, arrow, t.text_tertiary);
    p.text(area_.x + 26, oy + (kOpenHeaderH - lh_) / 2 + asc_, "打开的编辑器", t.text_secondary);
    if (!open_collapsed_) {
      const int shown = std::min<int>(8, static_cast<int>(open_editors_.size()));
      for (int i = 0; i < shown; ++i) {
        const double y = oy + kOpenHeaderH + i * rh;
        const Rect line{area_.x, y, area_.w, rh};
        const bool is_active = open_editors_[static_cast<size_t>(i)] == active_path;
        if (is_active)
          p.fill(line, t.accent.with_alpha(0.18));
        else if (i == hot_open_)
          p.fill(line, t.hover);
        namespace fs = std::filesystem;
        const std::string name = fs::path(open_editors_[static_cast<size_t>(i)]).filename().string();
        const IconStyle icon = icon_for(name);
        const double bx = y + (rh - lh_) / 2 + asc_;
        p.text(area_.x + 26, bx, icon.glyph, Color::hex(icon.color));
        p.text(area_.x + 44, bx, name,
               is_active ? t.text_primary : t.text_primary.with_alpha(0.86));
      }
    }
  }
  const double top = tree_top();
  p.save();
  p.clip(Rect{area_.x, top, area_.w, std::max(0.0, list_bottom() - top)});

  const int first = scroll_;
  const int visible_rows = static_cast<int>((list_bottom() - top) / rh) + 1;
  for (int i = first; i < static_cast<int>(rows_.size()) && i < first + visible_rows; ++i) {
    const Row& row = rows_[static_cast<size_t>(i)];
    const double y = top + (i - first) * rh;
    const Rect line{area_.x, y, area_.w, rh};
    const bool is_active = !row.node->dir && row.node->path == active_path;
    const bool multi = is_selected(row.node->path) && (selected_.size() > 1 || !(focused_ && i == focused_row_));
    if (multi)
      p.fill(line, t.accent.with_alpha(0.12));
    else if (is_active)
      p.fill(line, t.accent.with_alpha(0.18));
    else if (i == hot_row_)
      p.fill(line, t.hover);
    if (focused_ && i == focused_row_) {
      p.fill(line, t.accent.with_alpha(is_active ? 0.10 : 0.16));
      p.fill(Rect{area_.x, y, 2, rh}, t.accent);
    }

    const double x = area_.x + 12 + row.depth * 14;
    const double baseline = y + (rh - lh_) / 2 + asc_;
    for (int d = 0; d < row.depth; ++d) {
      const double gx = area_.x + 12 + d * 14 + 4;
      p.fill(Rect{gx, y, 1, rh}, t.hairline.with_alpha(0.45));
    }
    if (row.node->dir) {
      p.text(x, baseline, row.node->expanded ? "\uf282" : "\uf285", t.text_tertiary);
      p.text(x + 10, baseline, "\uf3d1", Color::hex(0x7FA9C9));
      p.text(x + 28, baseline, row.node->name, t.text_secondary);
    } else {
      const IconStyle icon = icon_for(row.node->name);
      p.text(x + 10, baseline, icon.glyph, Color::hex(icon.color));
      p.text(x + 28, baseline, row.node->name,
             is_active ? t.text_primary : t.text_primary.with_alpha(0.86));
      const auto mark = marks_.find(row.node->path);
      if (mark != marks_.end()) {
        const Color color = mark->second == 'M' ? t.syntax_type
                            : mark->second == 'D' ? t.syntax_error
                            : mark->second == 'A' ? t.syntax_string
                                                  : t.accent;
        const std::string letter(1, mark->second);
        p.text(area_.right() - 16, baseline, letter, color);
      }
    }
  }
  p.restore();

  // 底部“时间线”：当前文件的本地快照与提交记录，点一行跳过去
  if (!timeline_.empty()) {
    const double tl_top = list_bottom();
    p.fill(Rect{area_.x, tl_top, area_.w, kTimelineHeaderH}, t.sidebar);
    p.fill(Rect{area_.x, tl_top, area_.w, 1}, t.hairline);
    const double hb2 = tl_top + (kTimelineHeaderH - lh_) / 2 + asc_;
    p.text(area_.x + 14, hb2, "时间线", t.text_secondary);
    const std::string arrow = timeline_open_ ? "\uf282" : "\uf285";
    p.text(area_.right() - 22, hb2, arrow, t.text_tertiary);
    if (timeline_open_) {
      p.save();
      p.clip(Rect{area_.x, tl_top + kTimelineHeaderH, area_.w,
                  std::max(0.0, timeline_h() - kTimelineHeaderH)});
      for (int i = 0; i < kTimelineRows; ++i) {
        const int idx = timeline_scroll_ + i;
        if (idx >= static_cast<int>(timeline_.size())) break;
        const double y = tl_top + kTimelineHeaderH + i * rh;
        if (idx == hot_timeline_) p.fill(Rect{area_.x, y, area_.w, rh}, t.hover);
        p.text(area_.x + 14, y + (rh - lh_) / 2 + asc_, timeline_[static_cast<size_t>(idx)].label,
               t.text_primary.with_alpha(0.86));
      }
      p.restore();
    }
  }

  // 和编辑区之间的分隔线
  p.fill(Rect{area_.right() - 1, area_.y, 1, area_.h}, t.border);
}

}  // namespace ui
