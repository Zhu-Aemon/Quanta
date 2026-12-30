#include "ui/sidebar.h"

#include "ui/file_icons.h"

#include "core/file.h"
#include "core/vfs.h"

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

std::string sidebar_path_key(const std::string& path, core::Vfs& vfs) {
  if (path.empty()) return {};
  if (vfs.is_remote()) return vfs.normalize_path(path);
  std::error_code ec;
  std::filesystem::path p = core::to_path(path);
  if (p.is_relative()) p = std::filesystem::absolute(p, ec);
  std::string out = core::from_path(p.lexically_normal());
#ifdef _WIN32
  for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
#endif
  return out;
}

int git_mark_priority(char code) {
  switch (code) {
    case 'D': return 4;
    case 'M': return 3;
    case 'A': return 2;
    case 'U': return 1;
    default: return 0;
  }
}

void merge_git_mark(std::map<std::string, char>& dst, const std::string& key, char code) {
  const auto it = dst.find(key);
  if (it == dst.end() || git_mark_priority(code) > git_mark_priority(it->second)) {
    dst[key] = code;
  }
}

Color git_mark_color(const Theme& t, char code) {
  const bool light = is_light_theme(t);
  switch (code) {
    case 'M': return light ? Color::hex(0xB87514) : Color::hex(0xE2C08D);
    case 'D': return t.syntax_error;
    case 'A':
    case 'U':
    default: return light ? Color::hex(0x2E8540) : Color::hex(0x73C991);
  }
}

}  // namespace

core::Vfs& Sidebar::vfs_ref() const { return vfs_ ? *vfs_ : core::local_vfs(); }

void Sidebar::set_marks(std::map<std::string, char> marks) {
  if (marks == marks_) return;
  marks_ = std::move(marks);
  file_marks_.clear();
  dir_marks_.clear();
  core::Vfs& v = vfs_ref();
  std::vector<std::string> root_keys;
  for (const std::string& r : roots_) {
    const std::string rk = sidebar_path_key(r, v);
    if (!rk.empty()) root_keys.push_back(rk);
  }
  if (root_keys.empty() && !root_.path.empty()) {
    const std::string rk = sidebar_path_key(root_.path, v);
    if (!rk.empty()) root_keys.push_back(rk);
  }
  auto is_root = [&](const std::string& k) {
    return std::find(root_keys.begin(), root_keys.end(), k) != root_keys.end();
  };
  auto inside_any_root = [&](const std::string& k) {
    if (root_keys.empty()) return true;
    for (const std::string& rk : root_keys) {
      if (v.path_inside(k, rk)) return true;
    }
    return false;
  };
  for (const auto& [raw_path, code] : marks_) {
    std::string key = sidebar_path_key(raw_path, v);
    while (key.size() > 1 && (key.back() == '/' || key.back() == '\\')) key.pop_back();
    if (key.empty()) continue;
    merge_git_mark(file_marks_, key, code);
    // 若 git status 报出未跟踪目录自身（如 ?? server/factors/），目录本身也要带标。
    if (!is_root(key)) merge_git_mark(dir_marks_, key, code);
    std::string cur = key;
    for (int guard = 0; guard < 64; ++guard) {
      const std::string parent = sidebar_path_key(v.parent_path(cur), v);
      if (parent.empty() || parent == cur || is_root(parent) || !inside_any_root(parent)) break;
      merge_git_mark(dir_marks_, parent, code);
      cur = parent;
    }
  }
  ++ui_rev_;
}

namespace {
std::string dir_signature(const std::vector<core::DirEntry>& list) {
  std::vector<std::string> entries;
  entries.reserve(list.size());
  for (const core::DirEntry& entry : list) {
    if (entry.name.empty()) continue;
    entries.push_back(std::string(entry.dir ? "D:" : "F:") + entry.name);
  }
  std::sort(entries.begin(), entries.end());
  std::string signature;
  for (const std::string& entry : entries)
    signature += std::to_string(entry.size()) + ":" + entry;
  return signature;
}
}  // namespace

void Sidebar::set_root(const std::string& path) {
  scroll_.reset(0);
  hot_row_ = -1;
  focused_row_ = -1;
  clear_selection();
  pending_dir_loads_.clear();
  loading_dirs_.clear();
  ++ui_rev_;
  if (path.empty()) {
    roots_.clear();
    root_ = core::FsNode{};
    root_.name = "未打开文件夹";
    root_.dir = true;
    root_.loaded = true;
    rows_.clear();
    dirty_ = false;
    return;
  }
  roots_ = {path};
  root_ = core::fs_root(path, vfs_);
  dirty_ = true;
}

void Sidebar::apply_preloaded_tree(
    const std::string& root_path, const std::map<std::string, std::vector<core::DirEntry>>& dirs,
    const std::vector<std::string>& expanded) {
  scroll_.reset(0);
  hot_row_ = -1;
  focused_row_ = -1;
  clear_selection();
  pending_dir_loads_.clear();
  loading_dirs_.clear();
  want_expanded_ = expanded;
  disk_dirs_.clear();
  for (const auto& [dp, list] : dirs) disk_dirs_[dp] = dir_signature(list);

  if (root_path.empty()) {
    set_root("");
    return;
  }
  core::Vfs& v = vfs_ref();
  roots_ = {root_path};
  root_ = core::FsNode{};
  root_.path = root_path;
  root_.name = v.filename(root_path);
  if (root_.name.empty()) root_.name = root_path;
  root_.dir = true;
  root_.expanded = true;

  const auto populate = [&](core::FsNode& n, auto&& self) -> void {
    auto it = dirs.find(n.path);
    if (it == dirs.end()) return;
    core::fs_load_entries(n, it->second, vfs_);
    for (core::FsNode& c : n.children) {
      if (!c.dir) continue;
      if (std::find(want_expanded_.begin(), want_expanded_.end(), c.path) ==
          want_expanded_.end()) {
        continue;
      }
      c.expanded = true;
      self(c, self);
    }
  };
  populate(root_, populate);
  dirty_ = true;
  ++ui_rev_;
}

std::vector<std::string> Sidebar::take_pending_dir_loads() {
  std::vector<std::string> out;
  out.swap(pending_dir_loads_);
  return out;
}

void Sidebar::clear_loading_dirs() {
  if (loading_dirs_.empty()) return;
  loading_dirs_.clear();
  ++ui_rev_;
}

bool Sidebar::apply_remote_dir(const std::string& dir_path,
                               const std::vector<core::DirEntry>& entries) {
  loading_dirs_.erase(dir_path);
  core::Vfs& v = vfs_ref();
  bool applied = false;
  const auto visit = [&](core::FsNode& n, auto&& self) -> void {
    if (applied || !n.dir) return;
    if (v.same_path(n.path, dir_path)) {
      n.children.clear();
      n.loaded = false;
      core::fs_load_entries(n, entries, vfs_);
      disk_dirs_[n.path] = dir_signature(entries);
      // 若展开过程中父节点里本身就有记住要展开的子目录，继续排队异步加载，不阻塞主线程。
      for (core::FsNode& c : n.children) {
        if (!c.dir) continue;
        if (std::find(want_expanded_.begin(), want_expanded_.end(), c.path) !=
            want_expanded_.end()) {
          c.expanded = true;
          if (!c.loaded) {
            pending_dir_loads_.push_back(c.path);
            loading_dirs_.insert(c.path);
          }
        }
      }
      applied = true;
      return;
    }
    for (core::FsNode& c : n.children) self(c, self);
  };
  visit(root_, visit);
  if (applied) {
    dirty_ = true;
    ++ui_rev_;
  }
  return applied;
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
  core::Vfs& v = vfs_ref();
  for (const std::string& p : paths) {
    core::FsNode n;
    n.path = p;
    n.name = v.filename(p);
    if (n.name.empty()) n.name = p;
    n.dir = true;
    n.expanded = true;
    core::fs_load(n, vfs_);
    root_.children.push_back(std::move(n));
  }
  scroll_.reset(0);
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

void Sidebar::set_empty_actions(std::function<void()> open_folder,
                                std::function<void()> open_remote) {
  act_open_folder_ = std::move(open_folder);
  act_open_remote_ = std::move(open_remote);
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
  scroll_.reset(0);
  focused_row_ = -1;
  hot_row_ = -1;
  clear_selection();  // 折叠后不可见的子项不能继续参与批量操作。
  expanded_changed_ = true;
  ++ui_rev_;
}

void Sidebar::set_filter(std::string f) {
  if (f == filter_) return;
  filter_ = std::move(f);
  dirty_ = true;
  scroll_.reset(0);
  focused_row_ = -1;
  hot_row_ = -1;
  clear_selection();  // 过滤前的隐藏多选不能继续成为复制、删除的目标。
  ++ui_rev_;
}

void Sidebar::rebuild() {
  rows_.clear();
  if (!filter_.empty()) {
    // 过滤模式：本地直接补全树；远端只在已加载子树里过滤，不在 UI 线程发全树阻塞 RPC。
    if (!vfs_ref().is_remote()) {
      std::function<void(core::FsNode&)> load_all = [&](core::FsNode& n) {
        if (!n.dir) return;
        if (!n.loaded) core::fs_load(n, vfs_);
        for (core::FsNode& c : n.children) load_all(c);
      };
      load_all(root_);
    }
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
    if (!vfs_ref().is_remote()) disk_dirs_ = directory_snapshot();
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
  if (!vfs_ref().is_remote()) disk_dirs_ = directory_snapshot();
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
      core::fs_load(c, vfs_);
      walk(c);
    }
  };
  if (!root_.loaded) core::fs_load(root_, vfs_);
  walk(root_);
  dirty_ = true;
  scroll_.reset(0);
}

bool Sidebar::reveal(const std::string& path) {
  if (!root_.dir) return false;
  if (!root_.loaded) core::fs_load(root_, vfs_);
  core::Vfs& v = vfs_ref();
  const std::string target = v.normalize_path(path);
  if (target.empty()) return false;
  std::string base;
  core::FsNode* branch = &root_;
  if (root_.path.empty()) {
    // 多根工作区：挑最长的、确实包含目标的那个根
    size_t best = 0;
    for (core::FsNode& c : root_.children) {
      if (!c.dir) continue;
      const std::string cb = v.normalize_path(c.path);
      if (cb.empty() || !v.path_inside(target, cb)) continue;
      if (cb.size() >= best) {
        best = cb.size();
        base = cb;
        branch = &c;
      }
    }
    if (base.empty()) return false;
  } else {
    base = v.normalize_path(root_.path);
    if (base.empty() || !v.path_inside(target, base)) return false;
  }
  // 逐级展开：root/sub/a.txt → 打开 root/sub
  const std::string rel = v.relative_path(target, base);
  if (rel.empty() || rel == ".") return false;
  std::vector<std::string> parts;
  size_t pos = 0;
  while (pos < rel.size()) {
    size_t next = rel.find_first_of("/\\", pos);
    if (next == std::string::npos) next = rel.size();
    if (next > pos) parts.push_back(rel.substr(pos, next - pos));
    pos = next + 1;
  }
  if (parts.empty()) return false;
  std::string cur = base;
  for (size_t idx = 0; idx + 1 < parts.size(); ++idx) {
    cur = v.join_path(cur, parts[idx]);
    std::function<core::FsNode*(core::FsNode&)> find = [&](core::FsNode& n) -> core::FsNode* {
      for (core::FsNode& c : n.children) {
        if (c.dir && v.same_path(c.path, cur)) return &c;
      }
      return nullptr;
    };
    core::FsNode* node = find(*branch);
    if (!node) return false;
    branch = node;  // 下一层从刚展开的目录往下找
    node->expanded = true;
    core::fs_load(*node, vfs_);
  }
  dirty_ = true;
  rebuild();
  for (size_t i = 0; i < rows_.size(); ++i) {
    if (!v.same_path(rows_[i].node->path, target)) continue;
    focused_ = true;
    focused_row_ = static_cast<int>(i);
    select_only(static_cast<int>(i));
    const double list_h = std::max(0.0, list_bottom() - tree_top());
    scroll_.ensure_visible(static_cast<int>(i), static_cast<int>(rows_.size()),
                           std::max(1.0, list_h / row_h()));
    clamp_scroll();
    ++ui_rev_;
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
  timeline_scroll_.reset(0);
  hot_timeline_ = -1;
  clamp_scroll();
  ++ui_rev_;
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
    timeline_scroll_.wheel_by_rows(rows, lh_, row_h(), static_cast<int>(timeline_.size()), visible);
    return;
  }
  const double list_h = std::max(0.0, list_bottom() - tree_top());
  scroll_.wheel_by_rows(rows, lh_, row_h(), static_cast<int>(rows_.size()),
                        std::max(1.0, list_h / row_h()));
}

void Sidebar::mouse_move(double x, double y) {
  // 拖滚动条时别因为指针跑出侧栏就断掉
  if (scroll_drag_) {
    scroll_to_y(y);
    return;
  }
  const int prev_row = hot_row_;
  const int prev_act = hot_action_;
  const int prev_empty = hot_empty_;
  const int prev_tl = hot_timeline_;
  if (!visible_ || x < area_.x || x > area_.right()) {
    hot_row_ = -1;
    hot_action_ = -1;
    hot_empty_ = -1;
    hot_timeline_ = -1;
  } else {
    hot_action_ = -1;
    hot_empty_ = -1;
    if (root_.path.empty() && roots_.empty()) {
      if (inside(empty_open_box_, x, y)) hot_empty_ = 0;
      else if (inside(empty_remote_box_, x, y)) hot_empty_ = 1;
      hot_row_ = -1;
      hot_timeline_ = -1;
    } else if (y < tree_top()) {
      for (int i = 0; i < 4; ++i)
        if (inside(action_boxes_[i], x, y)) hot_action_ = i;
      hot_row_ = -1;
      hot_timeline_ = -1;
    } else {
      hot_action_ = -1;
      hot_row_ = row_at(y);
      hot_timeline_ = row_at(y) < 0 && y >= list_bottom() ? timeline_row_at(y) : -1;
    }
  }
  if (hot_row_ != prev_row || hot_action_ != prev_act || hot_empty_ != prev_empty ||
      hot_timeline_ != prev_tl) {
    ++ui_rev_;
  }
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
        if (!n->loaded) {
          if (async_remote_ && vfs_ref().is_remote()) {
            pending_dir_loads_.push_back(n->path);
            loading_dirs_.insert(n->path);
          } else {
            core::fs_load(*n, vfs_);
          }
        }
        dirty_ = true;
        expanded_changed_ = true;
        ++ui_rev_;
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
        if (n->expanded && !n->loaded) {
          if (async_remote_ && vfs_ref().is_remote()) {
            pending_dir_loads_.push_back(n->path);
            loading_dirs_.insert(n->path);
          } else {
            core::fs_load(*n, vfs_);
          }
        }
        dirty_ = true;
        expanded_changed_ = true;
        ++ui_rev_;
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
  if (root_.path.empty() && roots_.empty()) {
    if (inside(empty_open_box_, x, y) && act_open_folder_) {
      act_open_folder_();
      return true;
    }
    if (inside(empty_remote_box_, x, y) && act_open_remote_) {
      act_open_remote_();
      return true;
    }
    return true;
  }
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
  // 右侧滚动条：按下就滚过去，按住拖跟着走（热区比绘制宽一些，且与侧栏拉伸边界错开）
  if (x >= area_.right() - 17 && x <= area_.right() - 4 && y >= tree_top() &&
      y <= list_bottom()) {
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
    if (n->expanded && !n->loaded) {
      if (async_remote_ && vfs_ref().is_remote()) {
        pending_dir_loads_.push_back(n->path);
        loading_dirs_.insert(n->path);
      } else {
        core::fs_load(*n, vfs_);
      }
    }
    dirty_ = true;
    expanded_changed_ = true;
    ++ui_rev_;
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
      // 目录枚举统一走 Vfs（本地走平台注入以兼容 Windows 长路径，远端走 SSH agent）。
      for (const core::DirEntry& entry : vfs_ref().list_dir(n.path)) {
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

std::vector<std::string> Sidebar::loaded_dir_paths() const {
  std::vector<std::string> out;
  if (!root_.dir) return out;
  const auto walk = [&](const core::FsNode& n, auto&& self) -> void {
    if (!n.dir || !n.loaded) return;
    if (!n.path.empty()) out.push_back(n.path);
    for (const core::FsNode& child : n.children) self(child, self);
  };
  walk(root_, walk);
  return out;
}

bool Sidebar::apply_remote_dirs(const std::map<std::string, std::vector<core::DirEntry>>& dirs,
                                const std::map<std::string, core::FileStat>& stats) {
  if (!root_.dir) return false;
  std::map<std::string, std::string> next_snap;
  for (const auto& [dir_path, list] : dirs) {
    next_snap[dir_path] = dir_signature(list);
  }
  if (next_snap == disk_dirs_) return false;
  disk_dirs_ = next_snap;

  std::string focused_path;
  if (focused_row_ >= 0 && focused_row_ < static_cast<int>(rows_.size()))
    focused_path = rows_[static_cast<size_t>(focused_row_)].node->path;
  std::string anchor_path;
  if (anchor_row_ >= 0 && anchor_row_ < static_cast<int>(rows_.size()))
    anchor_path = rows_[static_cast<size_t>(anchor_row_)].node->path;

  std::vector<std::string> opened;
  const auto collect = [&](const core::FsNode& n, auto&& self) -> void {
    if (!n.dir) return;
    if (n.expanded) opened.push_back(n.path);
    for (const core::FsNode& c : n.children) self(c, self);
  };
  collect(root_, collect);

  const auto apply_node = [&](core::FsNode& n, auto&& self) -> void {
    if (!n.dir) return;
    auto it = dirs.find(n.path);
    if (it == dirs.end()) return;
    n.children.clear();
    n.loaded = false;
    core::fs_load_entries(n, it->second, vfs_);
    for (core::FsNode& c : n.children) {
      if (!c.dir) continue;
      if (std::find(opened.begin(), opened.end(), c.path) != opened.end()) {
        c.expanded = true;
        self(c, self);
      }
    }
  };
  if (root_.path.empty() && roots_.size() > 1) {
    for (core::FsNode& c : root_.children) {
      if (std::find(opened.begin(), opened.end(), c.path) != opened.end()) c.expanded = true;
      apply_node(c, apply_node);
    }
  } else {
    apply_node(root_, apply_node);
  }
  rebuild();
  const auto row_for = [this](const std::string& path) {
    if (path.empty()) return -1;
    for (size_t i = 0; i < rows_.size(); ++i)
      if (rows_[i].node->path == path) return static_cast<int>(i);
    return -1;
  };
  focused_row_ = row_for(focused_path);
  anchor_row_ = row_for(anchor_path);
  selected_.erase(std::remove_if(selected_.begin(), selected_.end(),
                                 [&](const std::string& path) {
                                   if (auto sit = stats.find(path); sit != stats.end())
                                     return !sit->second.exists;
                                   return row_for(path) < 0;
                                 }),
                  selected_.end());
  if (hot_row_ >= static_cast<int>(rows_.size())) hot_row_ = -1;
  return true;
}

void Sidebar::reload() {
  ++ui_rev_;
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
    core::Vfs& v = vfs_ref();
    for (const std::string& path : roots_) {
      core::FsNode n;
      n.path = path;
      n.name = v.filename(path);
      if (n.name.empty()) n.name = path;
      n.dir = true;
      core::fs_load(n, vfs_);
      root_.children.push_back(std::move(n));
    }
  } else {
    root_.loaded = false;
    core::fs_load(root_, vfs_);
  }
  std::function<void(core::FsNode&)> restore = [&](core::FsNode& n) {
    if (&n == &root_) return;  // 根已经重新加载过，再调一次 fs_load 会追加一份
    if (!n.dir) return;
    if (std::find(opened.begin(), opened.end(), n.path) == opened.end()) return;
    n.expanded = true;
    n.loaded = false;
    n.children.clear();  // fs_load 只追加；重读前必须清掉旧的一份
    core::fs_load(n, vfs_);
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
  selected_.erase(std::remove_if(selected_.begin(), selected_.end(),
                                 [this](const std::string& path) {
                                   return !vfs_ref().stat(path).exists;
                                 }),
                  selected_.end());
  if (hot_row_ >= static_cast<int>(rows_.size())) hot_row_ = -1;
}

void Sidebar::draw(Painter& p, const Theme& t, const std::string& active_path,
                   const std::string& emphasized_path) {
  if (!visible_) return;
  UiFontScope ui_font(p);
  if (dirty_) rebuild();
  core::Vfs& v = vfs_ref();
  const std::string emphasized_key = sidebar_path_key(emphasized_path, v);

  p.fill(area_, t.sidebar);

  // 顶部对齐标签栏：显示根目录名，视觉上像一个分组标题
  const double hh = header_h();
  p.fill(Rect{area_.x, area_.y, area_.w, hh}, t.sidebar);
  p.fill(Rect{area_.x, area_.y + hh - 1, area_.w, 1}, t.hairline);
  const double hb = area_.y + (hh - lh_) / 2 + asc_;
  const bool empty_ws = root_.path.empty() && roots_.empty();
  if (empty_ws) {
    for (Rect& b : action_boxes_) b = Rect{};
    p.save();
    p.clip(Rect{area_.x + 14, area_.y, std::max(20.0, area_.w - 28), hh});
    p.text(area_.x + 14, hb, root_.name, t.text_secondary);
    p.restore();
    empty_open_box_ = Rect{};
    empty_remote_box_ = Rect{};
    const double pad = 16.0;
    const double cw = std::max(80.0, area_.w - pad * 2);
    double ey = tree_top() + 18.0;
    p.save();
    p.clip(Rect{area_.x, tree_top(), area_.w, std::max(0.0, list_bottom() - tree_top())});
    p.text(area_.x + pad, ey + asc_, "尚未打开项目文件夹。", t.text_secondary);
    ey += lh_ + 8.0;
    const double btn_h = std::max(30.0, lh_ + 10.0);
    empty_open_box_ = Rect{area_.x + pad, ey, cw, btn_h};
    const Color open_bg = hot_empty_ == 0 ? t.accent.with_alpha(0.88) : t.accent;
    p.fill_rounded(empty_open_box_, 6.0, open_bg);
    const std::string open_lbl = "打开文件夹";
    p.text(empty_open_box_.x + (cw - p.text_width(open_lbl)) / 2.0,
           empty_open_box_.y + (btn_h - lh_) / 2.0 + asc_, open_lbl, Color::hex(0xFFFFFF));
    ey += btn_h + 16.0;
    p.text(area_.x + pad, ey + asc_, "也可连接远端 Linux 主机开发。", t.text_tertiary);
    ey += lh_ + 8.0;
    empty_remote_box_ = Rect{area_.x + pad, ey, cw, btn_h};
    p.fill_rounded(empty_remote_box_, 6.0, hot_empty_ == 1 ? ui_hover(t) : t.window);
    p.frame_rounded(empty_remote_box_, 6.0, t.border, 1.0);
    const std::string ssh_lbl = "连接远端 SSH…";
    p.text(empty_remote_box_.x + (cw - p.text_width(ssh_lbl)) / 2.0,
           empty_remote_box_.y + (btn_h - lh_) / 2.0 + asc_, ssh_lbl, t.text_primary);
    p.restore();
    return;
  }
  empty_open_box_ = Rect{};
  empty_remote_box_ = Rect{};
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
  scroll_.step_frame();
  const int first = scroll_.draw_first_row(static_cast<int>(rows_.size()));
  const int end = scroll_.draw_end_row(static_cast<int>(rows_.size()), vis_rows_f);
  const double frac_y = scroll_.draw_frac_y(rh, p.pixel_scale());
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
      const std::string dir_key = sidebar_path_key(row.node->path, v);
      const auto dmark = dir_marks_.find(dir_key);
      const bool has_dmark = dmark != dir_marks_.end();
      const Color dcolor = has_dmark ? git_mark_color(t, dmark->second) : t.text_secondary;
      const double text_right = has_dmark ? (mark_right - 14.0) : mark_right;
      const bool dir_loading = loading_dirs_.count(row.node->path) > 0;
      const std::string dir_label =
          dir_loading ? (row.node->name + " (加载中…)") : row.node->name;
      p.text(x, baseline, row.node->expanded ? "\uf282" : "\uf285", t.text_tertiary);
      p.text(icon_x, baseline, "\uf3d1", Color::hex(0x7FA9C9));
      p.save();
      p.clip(Rect{name_x, y, std::max(0.0, text_right - name_x), rh});
      p.text(name_x, baseline, dir_label, dir_loading ? t.text_tertiary : dcolor);
      p.restore();
      if (has_dmark) {
        p.fill_rounded(Rect{mark_right - 6.0, y + (rh - 6.0) * 0.5, 6.0, 6.0}, 3.0, dcolor);
      }
    } else {
      const IconStyle icon = icon_for(row.node->name);
      p.text(icon_x, baseline, icon.glyph, Color::hex(icon.color));
      const std::string file_key = sidebar_path_key(row.node->path, v);
      char file_code = 0;
      if (const auto it = file_marks_.find(file_key); it != file_marks_.end())
        file_code = it->second;
      else if (const auto it2 = marks_.find(row.node->path); it2 != marks_.end())
        file_code = it2->second;
      // 只有 git status 直接报出的未跟踪目录（如 ?? dir/）才记录在 file_marks_ 里；
      // 不能查 dir_marks_，否则目录里只要有 1 个未跟踪文件，整目录所有干净文件都会被误标成 U。
      if (file_code == 0) {
        std::string anc = sidebar_path_key(v.parent_path(row.node->path), v);
        for (int guard = 0; guard < 64 && !anc.empty(); ++guard) {
          const auto it = file_marks_.find(anc);
          if (it != file_marks_.end() && it->second == 'U') {
            file_code = 'U';
            break;
          }
          const std::string parent = sidebar_path_key(v.parent_path(anc), v);
          if (parent.empty() || parent == anc) break;
          anc = parent;
        }
      }
      double text_right = mark_right;
      double mark_x = mark_right;
      std::string letter;
      if (file_code != 0) {
        letter.assign(1, file_code);
        mark_x = mark_right - p.text_width(letter);
        text_right = mark_x - 8.0;
      }
      const Color mark_col = file_code != 0 ? git_mark_color(t, file_code) : t.text_primary;
      const Color name_col =
          file_code != 0 ? mark_col
                         : (is_active ? t.text_primary : t.text_primary.with_alpha(0.86));
      p.save();
      p.clip(Rect{name_x, y, std::max(0.0, text_right - name_x), rh});
      if (!emphasized_key.empty() && file_key == emphasized_key)
        p.text_styled(name_x, baseline, row.node->name, name_col, true, false);
      else
        p.text(name_x, baseline, row.node->name, name_col);
      p.restore();
      if (!letter.empty()) {
        // 徽标靠右内缩，与滚动条及右侧边线之间留足空隙，避免被半截裁掉或贴线。
        p.text(mark_x, baseline, letter, mark_col);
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
        top + (track_h - thumb_h) * scroll_.draw_ratio(static_cast<int>(rows_.size()), vis_rows_f);
    p.fill_rounded(Rect{area_.right() - 13, top + 2, 8, std::max(0.0, track_h - 4)}, 4.0,
                   t.text_tertiary.with_alpha(0.08));
    p.fill_rounded(Rect{area_.right() - 13, thumb_y, 8, thumb_h}, 4.0,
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
