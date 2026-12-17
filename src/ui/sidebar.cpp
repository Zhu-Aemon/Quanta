#include "ui/sidebar.h"

#include "ui/file_icons.h"

#include "core/file.h"

#include <algorithm>
#include <cctype>
#include <cmath>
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

std::string sidebar_path_key(const std::string& path) {
  if (path.empty()) return {};
  std::error_code ec;
  std::filesystem::path p = core::to_path(path);
  if (p.is_relative()) p = std::filesystem::absolute(p, ec);
  std::string out = core::from_path(p.lexically_normal());
#ifdef _WIN32
  for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
#endif
  return out;
}

}  // namespace

void Sidebar::set_root(const std::string& path) {
  roots_ = {path};
  root_ = core::fs_root(path);
  scroll_.pos = 0;
  hot_row_ = -1;
  focused_row_ = -1;
  clear_selection();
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
    n.name = core::from_path(core::to_path(p).filename());
    if (n.name.empty()) n.name = p;
    n.dir = true;
    n.expanded = true;
    core::fs_load(n);
    root_.children.push_back(std::move(n));
  }
  scroll_.pos = 0;
  hot_row_ = -1;
  focused_row_ = -1;
  clear_selection();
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
  scroll_.pos = 0;
  focused_row_ = -1;
  hot_row_ = -1;
  clear_selection();  // 折叠后不可见的子项不能继续参与批量操作。
  expanded_changed_ = true;
}

void Sidebar::set_filter(std::string f) {
  if (f == filter_) return;
  filter_ = std::move(f);
  dirty_ = true;
  scroll_.pos = 0;
  focused_row_ = -1;
  hot_row_ = -1;
  clear_selection();  // 过滤前的隐藏多选不能继续成为复制、删除的目标。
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
    disk_dirs_ = directory_snapshot();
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
  disk_dirs_ = directory_snapshot();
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
  scroll_.pos = 0;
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
  return timeline_scroll_.hit_row(y - list_bottom() - kTimelineHeaderH, row_h(),
                                  static_cast<int>(timeline_.size()));
}

void Sidebar::clamp_timeline() {
  const int visible = std::min(static_cast<int>(timeline_.size()), kTimelineRows);
  timeline_scroll_.clamp(static_cast<int>(timeline_.size()), visible);
}

void Sidebar::set_timeline(std::vector<TimelineItem> items) {
  timeline_ = std::move(items);
  timeline_scroll_.pos = 0;
  hot_timeline_ = -1;
  clamp_scroll();
}

void Sidebar::clamp_scroll() {
  const double list_h = std::max(0.0, list_bottom() - tree_top());
  scroll_.clamp(static_cast<int>(rows_.size()), std::max(1.0, list_h / row_h()));
}

void Sidebar::scroll_to_y(double y) {
  const double top = tree_top();
  const double track_h = std::max(0.0, list_bottom() - top);
  if (track_h <= 0) return;
  const double vis_rows = std::max(1.0, track_h / row_h());
  const double max_scroll = ScrollModel::max_scroll(static_cast<int>(rows_.size()), vis_rows);
  if (max_scroll <= 0) return;
  const double total = static_cast<double>(std::max<size_t>(1, rows_.size()));
  const double thumb_h = std::max(24.0, track_h * vis_rows / total);
  const double usable = std::max(1.0, track_h - thumb_h);
  // 让滑块中心跟着鼠标走，手感跟编辑器滚动条一致
  const double rel = (y - top - thumb_h / 2) / usable;
  scroll_.scroll_to(std::clamp(rel, 0.0, 1.0) * max_scroll, static_cast<int>(rows_.size()),
                    vis_rows);
}

int Sidebar::row_at(double y) const {
  const double top = tree_top();
  if (y < top || y > list_bottom()) return -1;
  return scroll_.hit_row(y - top, row_h(), static_cast<int>(rows_.size()));
}

void Sidebar::scroll(double rows) {
  if (!timeline_.empty() && hot_timeline_ >= 0) {
    const int visible = std::min(static_cast<int>(timeline_.size()), kTimelineRows);
    timeline_scroll_.scroll_by(rows, static_cast<int>(timeline_.size()), visible);
    return;
  }
  const double list_h = std::max(0.0, list_bottom() - tree_top());
  scroll_.scroll_by(rows, static_cast<int>(rows_.size()), std::max(1.0, list_h / row_h()));
}

void Sidebar::mouse_move(double x, double y) {
  // 拖滚动条时别因为指针跑出侧栏就断掉
  if (scroll_drag_) {
    scroll_to_y(y);
    return;
  }
  if (!visible_ || x < area_.x || x > area_.right()) {
    hot_row_ = -1;
    hot_action_ = -1;
    return;
  }
  hot_action_ = -1;
  if (y < tree_top()) {
    for (int i = 0; i < 4; ++i)
      if (inside(action_boxes_[i], x, y)) hot_action_ = i;
    hot_row_ = -1;
    hot_timeline_ = -1;
    return;
  }
  hot_action_ = -1;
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
  const double list_h = std::max(0.0, list_bottom() - tree_top());
  scroll_.ensure_visible(focused_row_, static_cast<int>(rows_.size()),
                         std::max(1.0, list_h / row_h()));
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
    case Key::Home:
      focused_row_ = 0;
      select_only(focused_row_);
      break;
    case Key::End:
      focused_row_ = static_cast<int>(rows_.size()) - 1;
      select_only(focused_row_);
      break;
    case Key::PageUp:
    case Key::PageDown: {
      const int page = std::max(1, static_cast<int>((list_bottom() - tree_top()) / row_h()));
      const int delta = ev.key == Key::PageUp ? -page : page;
      focused_row_ = std::clamp(focused_row_ + delta, 0, static_cast<int>(rows_.size()) - 1);
      select_only(focused_row_);
      break;
    }
    case Key::Right:
      if (n->dir && !n->expanded) {
        n->expanded = true;
        core::fs_load(*n);
        dirty_ = true;
        expanded_changed_ = true;
      } else if (n->dir && focused_row_ + 1 < static_cast<int>(rows_.size()) &&
                 rows_[static_cast<size_t>(focused_row_ + 1)].depth >
                     rows_[static_cast<size_t>(focused_row_)].depth) {
        ++focused_row_;
        select_only(focused_row_);
      }
      break;
    case Key::Left:
      if (n->dir && n->expanded) {
        n->expanded = false;
        dirty_ = true;
        expanded_changed_ = true;
      } else {
        const int depth = rows_[static_cast<size_t>(focused_row_)].depth;
        for (int i = focused_row_ - 1; i >= 0; --i) {
          if (rows_[static_cast<size_t>(i)].depth >= depth) continue;
          focused_row_ = i;
          select_only(i);
          break;
        }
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
  const int count = static_cast<int>(rows_.size());
  for (int k = 1; k <= count; ++k) {
    const int i = (focused_row_ + k) % count;
    const std::string& name = rows_[static_cast<size_t>(i)].node->name;
    if (s.size() > name.size()) continue;
    const bool prefix =
        std::equal(s.begin(), s.end(), name.begin(), [](unsigned char a, unsigned char b) {
          // 只折叠 ASCII；UTF-8 多字节序列必须完整一致，不能只比较首字节。
          const unsigned char left = a < 0x80 ? static_cast<unsigned char>(std::tolower(a)) : a;
          const unsigned char right = b < 0x80 ? static_cast<unsigned char>(std::tolower(b)) : b;
          return left == right;
        });
    if (!prefix) continue;
    focused_row_ = i;
    select_only(i);
    focus_row();
    return;
  }
}

bool Sidebar::mouse_down(double x, double y, std::string& out, bool ctrl, bool shift, bool dbl) {
  if (!visible_) return false;
  if (x < area_.x || x > area_.right() || y < area_.y) return false;
  if (y < tree_top()) {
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
  if (dirty_) rebuild();
  // 右侧滚动条：按下就滚过去，按住拖跟着走
  if (x >= area_.right() - 12 && y >= tree_top() && y <= list_bottom()) {
    scroll_drag_ = true;
    scroll_to_y(y);
    return true;
  }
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
    // 第一次单击已经展开/收起，双击的第二次点击不要再翻回去。
    if (!dbl) n->expanded = !n->expanded;
    if (n->expanded) core::fs_load(*n);
    dirty_ = true;
    expanded_changed_ = true;
    return true;
  }
  // 单击只选中，双击才打开文件。
  if (dbl) out = n->path;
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

bool Sidebar::focused_target(std::string& out, bool& is_dir) {
  // reload 会释放旧节点；键盘复制/粘贴前必须重建行指针，不能只验下标。
  if (dirty_) rebuild();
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

std::map<std::string, std::string> Sidebar::directory_snapshot() const {
  std::map<std::string, std::string> out;
  const auto walk = [&](const core::FsNode& n, auto&& self) -> void {
    if (!n.dir || !n.loaded) return;
    if (!n.path.empty()) {
      std::vector<std::string> entries;
      // 目录枚举走平台注入实现（Windows 长路径安全）；按名字+类型做快照。
      for (const core::DirEntry& entry : core::list_dir(n.path)) {
        if (entry.name.empty()) continue;
        entries.push_back(std::string(entry.dir ? "D:" : "F:") + entry.name);
      }
      std::sort(entries.begin(), entries.end());
      std::string signature;
      for (const std::string& entry : entries)
        signature += std::to_string(entry.size()) + ":" + entry;
      out[n.path] = std::move(signature);
    }
    for (const core::FsNode& child : n.children) self(child, self);
  };
  walk(root_, walk);
  return out;
}

bool Sidebar::sync_disk() {
  if (!root_.dir || directory_snapshot() == disk_dirs_) return false;
  reload();
  return true;
}

void Sidebar::reload() {
  std::string focused_path;
  if (focused_row_ >= 0 && focused_row_ < static_cast<int>(rows_.size()))
    focused_path = rows_[static_cast<size_t>(focused_row_)].node->path;
  std::string anchor_path;
  if (anchor_row_ >= 0 && anchor_row_ < static_cast<int>(rows_.size()))
    anchor_path = rows_[static_cast<size_t>(anchor_row_)].node->path;
  std::vector<std::string> opened;
  std::function<void(core::FsNode&)> collect = [&](core::FsNode& n) {
    if (!n.dir) return;
    if (n.expanded) opened.push_back(n.path);
    for (core::FsNode& c : n.children) collect(c);
  };
  collect(root_);
  root_.children.clear();
  if (root_.path.empty() && roots_.size() > 1) {
    // 多根的根节点只是容器，空路径不能交给 fs_load，否则会误读进程当前目录。
    root_.loaded = true;
    for (const std::string& path : roots_) {
      core::FsNode n;
      n.path = path;
      n.name = core::from_path(core::to_path(path).filename());
      if (n.name.empty()) n.name = path;
      n.dir = true;
      core::fs_load(n);
      root_.children.push_back(std::move(n));
    }
  } else {
    root_.loaded = false;
    core::fs_load(root_);
  }
  std::function<void(core::FsNode&)> restore = [&](core::FsNode& n) {
    if (&n == &root_) return;  // 根已经重新加载过，再调一次 fs_load 会追加一份
    if (!n.dir) return;
    if (std::find(opened.begin(), opened.end(), n.path) == opened.end()) return;
    n.expanded = true;
    n.loaded = false;
    n.children.clear();  // fs_load 只追加；重读前必须清掉旧的一份
    core::fs_load(n);
    for (core::FsNode& c : n.children) restore(c);
  };
  for (core::FsNode& c : root_.children) restore(c);
  rebuild();
  const auto row_for = [this](const std::string& path) {
    if (path.empty()) return -1;
    for (size_t i = 0; i < rows_.size(); ++i)
      if (rows_[i].node->path == path) return static_cast<int>(i);
    return -1;
  };
  focused_row_ = row_for(focused_path);
  anchor_row_ = row_for(anchor_path);
  selected_.erase(std::remove_if(selected_.begin(), selected_.end(), [](const std::string& path) {
                    std::error_code ec;
                    const bool exists = std::filesystem::exists(core::io_path(path), ec);
                    return !ec && !exists;
                  }),
                  selected_.end());
  if (hot_row_ >= static_cast<int>(rows_.size())) hot_row_ = -1;
}

void Sidebar::draw(Painter& p, const Theme& t, const std::string& active_path,
                   const std::string& emphasized_path) {
  if (!visible_) return;
  UiFontScope ui_font(p);
  if (dirty_) rebuild();
  const std::string emphasized_key = sidebar_path_key(emphasized_path);

  p.fill(area_, t.sidebar);

  // 顶部对齐标签栏：显示根目录名，视觉上像一个分组标题
  const double hh = header_h();
  p.fill(Rect{area_.x, area_.y, area_.w, hh}, t.sidebar);
  p.fill(Rect{area_.x, area_.y + hh - 1, area_.w, 1}, t.hairline);
  const double hb = area_.y + (hh - lh_) / 2 + asc_;
  static const char* kGlyphs[4] = {"\uf37d", "\uf3d3", "\uf116", "\uf281"};
  const double bw = lh_ <= 21 ? 22.0 : 26.0;
  for (int i = 0; i < 4; ++i) {
    action_boxes_[i] = Rect{area_.right() - 8 - bw - (3 - i) * (bw + 3),
                            area_.y + (hh - bw) / 2, bw, bw};
    const Rect& b = action_boxes_[i];
    if (i == hot_action_) p.fill_rounded(b, 5, ui_hover(t));
    p.text(b.x + (b.w - p.text_width(kGlyphs[i])) / 2, b.y + (b.h - lh_) / 2 + asc_, kGlyphs[i],
           i == hot_action_ ? t.text_primary : t.text_tertiary);
  }
  const double title_w = area_.w - 24 - 4 * (bw + 3);
  p.save();
  p.clip(Rect{area_.x + 14, area_.y, std::max(20.0, title_w), hh});
  p.text(area_.x + 14, hb, root_.name, t.text_secondary);
  p.restore();

  const double rh = row_h();
  const double top = tree_top();
  p.save();
  p.clip(Rect{area_.x, top, area_.w, std::max(0.0, list_bottom() - top)});

  const double icon_w = std::max(15.0, std::ceil(p.icon_width("\uf3d1", asc_)));
  const double indent = std::max(14.0, std::round(icon_w * 0.95));
  const double vis_rows_f = std::max(1.0, (list_bottom() - top) / rh);
  const int vis_rows = std::max(1, static_cast<int>(vis_rows_f));
  const bool has_scroll = static_cast<int>(rows_.size()) > vis_rows;
  const double mark_right = area_.right() - (has_scroll ? 16.0 : 12.0);
  const double row_w = std::max(0.0, area_.w - (has_scroll ? 16.0 : 10.0));
  const int first = scroll_.first_row(static_cast<int>(rows_.size()));
  const int end = scroll_.end_row(static_cast<int>(rows_.size()), vis_rows_f);
  const double frac_y = scroll_.frac_y(rh);
  for (int i = first; i < end; ++i) {
    const Row& row = rows_[static_cast<size_t>(i)];
    const double y = top + (i - first) * rh - frac_y;
    const Rect line{area_.x + 5, y + 1, row_w, rh - 2};
    const bool is_active = !row.node->dir && row.node->path == active_path;
    const bool is_focused = focused_ && i == focused_row_;
    const bool multi = is_selected(row.node->path) && (selected_.size() > 1 || !is_focused);

    // 先画缩进参考线，再画胶囊底色，避免浅色参考线叠在选中/悬停行上切出一道白线。
    for (int d = 0; d < row.depth; ++d) {
      const double gx = area_.x + 12 + d * indent + 4;
      p.fill(Rect{gx, y, 1, rh}, t.text_tertiary.with_alpha(0.16));
    }
    if (is_focused) {
      p.fill_rounded(line, 6, ui_focus_row(t));
    } else if (is_active) {
      p.fill_rounded(line, 6, ui_active_row(t));
    } else if (multi) {
      p.fill_rounded(line, 6, t.accent.with_alpha(0.11));
    } else if (i == hot_row_) {
      p.fill_rounded(line, 6, ui_hover(t));
    }

    const double x = area_.x + 12 + row.depth * indent;
    const double baseline = y + (rh - lh_) / 2 + asc_;
    // 目录箭头单独占一列，文件没有箭头也留同样宽度；图标与文件名之间留出呼吸间距避免紧贴。
    const double icon_x = x + std::max(18.0, icon_w + 4.0);
    const double name_x = icon_x + std::max(23.0, icon_w + 8.0);
    if (row.node->dir) {
      p.text(x, baseline, row.node->expanded ? "\uf282" : "\uf285", t.text_tertiary);
      p.text(icon_x, baseline, "\uf3d1", Color::hex(0x7FA9C9));
      p.save();
      p.clip(Rect{name_x, y, std::max(0.0, mark_right - name_x), rh});
      p.text(name_x, baseline, row.node->name, t.text_secondary);
      p.restore();
    } else {
      const IconStyle icon = icon_for(row.node->name);
      p.text(icon_x, baseline, icon.glyph, Color::hex(icon.color));
      const auto mark = marks_.find(row.node->path);
      double text_right = mark_right;
      double mark_x = mark_right;
      std::string letter;
      if (mark != marks_.end()) {
        letter.assign(1, mark->second);
        mark_x = mark_right - p.text_width(letter);
        text_right = mark_x - 8.0;
      }
      p.save();
      p.clip(Rect{name_x, y, std::max(0.0, text_right - name_x), rh});
      if (!emphasized_key.empty() && sidebar_path_key(row.node->path) == emphasized_key)
        p.text_styled(name_x, baseline, row.node->name, t.text_primary, true, false);
      else
        p.text(name_x, baseline, row.node->name,
               is_active ? t.text_primary : t.text_primary.with_alpha(0.86));
      p.restore();
      if (mark != marks_.end()) {
        const Color color = mark->second == 'M' ? t.syntax_type
                            : mark->second == 'D' ? t.syntax_error
                            : mark->second == 'A' ? t.syntax_string
                                                  : t.accent;
        // 徽标靠右内缩，与滚动条及右侧边线之间留足空隙，避免被半截裁掉或贴线。
        p.text(mark_x, baseline, letter, color);
      }
    }
  }
  p.restore();

  // 滚动条：文件多到一屏放不下才画，可拖动
  if (has_scroll) {
    const double track_h = std::max(0.0, list_bottom() - top);
    const double thumb_h =
        std::max(24.0, track_h * vis_rows_f / static_cast<double>(rows_.size()));
    const double thumb_y =
        top + (track_h - thumb_h) * scroll_.ratio(static_cast<int>(rows_.size()), vis_rows_f);
    p.fill_rounded(Rect{area_.right() - 8, top + 2, 5, std::max(0.0, track_h - 4)}, 2.5,
                   t.text_tertiary.with_alpha(0.08));
    p.fill_rounded(Rect{area_.right() - 8, thumb_y, 5, thumb_h}, 2.5,
                   t.text_tertiary.with_alpha(0.45));
  }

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
      const int tl_n = static_cast<int>(timeline_.size());
      const int tl_vis = std::min(tl_n, kTimelineRows);
      const int tl_first = timeline_scroll_.first_row(tl_n);
      const int tl_end = timeline_scroll_.end_row(tl_n, tl_vis);
      const double tl_frac = timeline_scroll_.frac_y(rh);
      for (int idx = tl_first; idx < tl_end; ++idx) {
        const double y = tl_top + kTimelineHeaderH + (idx - tl_first) * rh - tl_frac;
        if (idx == hot_timeline_) p.fill(Rect{area_.x, y, area_.w, rh}, t.hover);
        p.text(area_.x + 14, y + (rh - lh_) / 2 + asc_, timeline_[static_cast<size_t>(idx)].label,
               t.text_primary.with_alpha(0.86));
      }
      p.restore();
    }
  }

  // 和编辑区之间的分隔线
  p.fill(Rect{area_.right() - 1, area_.y, 1, area_.h}, t.border);

  // 头部四个图标只有字形没有文字，悬停给出名字（尤其「全部折叠」）。
  if (hot_action_ >= 0 && hot_action_ < 4) {
    static const char* kTips[4] = {"新建文件", "新建文件夹", "刷新", "折叠全部文件夹"};
    const Rect& b = action_boxes_[hot_action_];
    const double tip_w = p.text_width(kTips[hot_action_]) + 16;
    const double tip_h = lh_ + 10;
    const double tip_x = std::clamp(b.x + b.w / 2 - tip_w / 2, area_.x + 4,
                                    std::max(area_.x + 4, area_.right() - 4 - tip_w));
    const Rect box{tip_x, b.bottom() + 6, tip_w, tip_h};
    p.fill_rounded(box, 5, t.elevated);
    p.frame_rounded(box, 5, t.border, 1);
    p.text(box.x + 8, box.y + (tip_h - lh_) / 2 + asc_, kTips[hot_action_], t.text_primary);
  }
}

}  // namespace ui
