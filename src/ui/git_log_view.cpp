#include "ui/git_log_view.h"

#include <algorithm>
#include <cctype>
#include <cmath>

#include "core/text.h"
#include "ui/file_icons.h"
#include "ui/theme.h"

namespace ui {
namespace {

bool inside_rc(const Rect& r, double x, double y) {
  return x >= r.x && x < r.right() && y >= r.y && y < r.bottom();
}

std::string to_lower_ascii(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

Color lane_color(const Theme& t, int idx) {
  const Color palette[6] = {
      t.accent,          t.syntax_string,   t.syntax_type,
      t.syntax_number,   t.syntax_function, t.syntax_preproc,
  };
  return palette[static_cast<unsigned>(idx) % 6u];
}

std::string ellipsize_end(const Painter& p, const std::string& s, double max_w) {
  if (max_w <= 8.0 || s.empty() || p.text_width(s) <= max_w) return s;
  const double ell = p.text_width("...");
  if (max_w <= ell) return "";
  size_t len = s.size();
  while (len > 0) {
    size_t prev = core::utf8_prev(s, len);
    if (p.text_width(std::string_view(s).substr(0, prev)) + ell <= max_w) {
      return s.substr(0, prev) + "...";
    }
    len = prev;
  }
  return "...";
}

std::vector<std::string> wrap_text_lines(const Painter& p, std::string_view s, double max_w,
                                         size_t max_lines) {
  std::vector<std::string> out;
  if (s.empty() || max_w <= 16.0 || max_lines == 0) return out;
  size_t pos = 0;
  while (pos < s.size() && out.size() < max_lines) {
    size_t eol = s.find('\n', pos);
    if (eol == std::string_view::npos) eol = s.size();
    std::string_view line = s.substr(pos, eol - pos);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    pos = eol + 1;
    if (line.empty()) continue;

    size_t i = 0;
    while (i < line.size() && out.size() < max_lines) {
      if (p.text_width(line.substr(i)) <= max_w) {
        out.emplace_back(line.substr(i));
        break;
      }
      size_t split = i;
      size_t j = i;
      while (j < line.size()) {
        const size_t step = core::utf8_len(static_cast<unsigned char>(line[j]));
        const size_t next = std::min(line.size(), j + step);
        if (p.text_width(line.substr(i, next - i)) > max_w) break;
        split = next;
        j = next;
      }
      if (split == i) split = std::min(line.size(), i + core::utf8_len(static_cast<unsigned char>(line[i])));
      // 若断点恰好落在连续 ASCII 词中间，尽量退回空格边界再折行，避免把长单词劈断。
      auto is_ascii_word = [](unsigned char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
               (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
      };
      if (split < line.size() && is_ascii_word(static_cast<unsigned char>(line[split - 1])) &&
          is_ascii_word(static_cast<unsigned char>(line[split]))) {
        size_t back = split;
        while (back > i && line[back - 1] != ' ' && line[back - 1] != '\t') --back;
        if (back > i + (split - i) / 3) split = back;
      }
      std::string seg(line.substr(i, split - i));
      while (!seg.empty() && seg.back() == ' ') seg.pop_back();
      out.push_back(std::move(seg));
      i = split;
      while (i < line.size() && line[i] == ' ') ++i;
      if (out.size() == max_lines && i < line.size()) {
        out.back() = ellipsize_end(p, out.back() + " " + std::string(line.substr(i)), max_w);
        break;
      }
    }
  }
  return out;
}

}  // namespace

void GitLogView::set_metrics(double advance, double advance_wide, double line_height,
                             double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

double GitLogView::toolbar_h() const {
  return lh_ <= 21.0 ? 38.0 : std::round(lh_ + 18.0);
}

void GitLogView::set_commits(std::vector<core::GitCommit> commits, bool all_branches,
                             const std::string& current_branch) {
  all_commits_ = std::move(commits);
  all_branches_ = all_branches;
  current_branch_ = current_branch;
  loading_ = false;
  rebuild_filter(true);
  if (selected_filtered_ < 0 && !filtered_.empty()) {
    selected_filtered_ = 0;
    selected_hash_ = all_commits_[static_cast<size_t>(filtered_[0])].hash;
  }
  notify_selected();
  ++ui_rev_;
}

void GitLogView::set_selected_files(const std::string& hash,
                                    std::vector<core::GitCommitFile> files) {
  if (selected_hash_ != hash) return;
  detail_hash_ = hash;
  detail_files_ = std::move(files);
  collapsed_dirs_.clear();
  rebuild_detail_tree();
  files_scroll_.reset(0);
  ++files_scroll_.rev;
  hot_file_ = -1;
  ++ui_rev_;
}

void GitLogView::set_compare(std::string base_ref, std::string base_label,
                             std::string target_ref, std::string target_label,
                             std::vector<core::GitCommitFile> files) {
  cmp_base_ref_ = std::move(base_ref);
  cmp_base_label_ = std::move(base_label);
  cmp_target_ref_ = std::move(target_ref);
  cmp_target_label_ = std::move(target_label);
  cmp_files_ = std::move(files);
  cmp_collapsed_.clear();
  cmp_scroll_.reset(0);
  ++cmp_scroll_.rev;
  hot_cmp_file_ = -1;
  compare_mode_ = true;
  rebuild_compare_tree();
  ++ui_rev_;
}

void GitLogView::rebuild_compare_tree() {
  cmp_tree_.clear();
  std::vector<std::pair<std::string, std::vector<int>>> groups;
  for (int i = 0; i < static_cast<int>(cmp_files_.size()); ++i) {
    const std::string& p = cmp_files_[static_cast<size_t>(i)].path;
    const size_t slash = p.find_last_of('/');
    std::string dir = slash == std::string::npos ? std::string() : p.substr(0, slash);
    auto it = std::find_if(groups.begin(), groups.end(),
                           [&](const auto& g) { return g.first == dir; });
    if (it == groups.end())
      groups.push_back({std::move(dir), {i}});
    else
      it->second.push_back(i);
  }
  for (const auto& [dir, idxs] : groups) {
    const bool collapsed = !dir.empty() && cmp_collapsed_.count(dir) != 0;
    if (!dir.empty()) {
      std::string pretty;
      for (char c : dir) {
        if (c == '/')
          pretty += " / ";
        else
          pretty.push_back(c);
      }
      DetailTreeRow row;
      row.is_dir = true;
      row.label = std::move(pretty);
      row.dir = dir;
      row.collapsed = collapsed;
      cmp_tree_.push_back(std::move(row));
    }
    if (collapsed) continue;
    for (int idx : idxs) {
      const std::string& p = cmp_files_[static_cast<size_t>(idx)].path;
      const size_t slash = p.find_last_of('/');
      const std::string name = slash == std::string::npos ? p : p.substr(slash + 1);
      DetailTreeRow row;
      row.indented = !dir.empty();
      row.label = name;
      row.file_idx = idx;
      cmp_tree_.push_back(std::move(row));
    }
  }
}

void GitLogView::set_compare_all_collapsed(bool collapsed) {
  cmp_collapsed_.clear();
  if (collapsed) {
    for (const core::GitCommitFile& f : cmp_files_) {
      const size_t slash = f.path.find_last_of('/');
      if (slash != std::string::npos && slash > 0)
        cmp_collapsed_.insert(f.path.substr(0, slash));
    }
  }
  rebuild_compare_tree();
  cmp_scroll_.reset(0);
  ++cmp_scroll_.rev;
  hot_cmp_file_ = -1;
  ++ui_rev_;
}

void GitLogView::set_detail_all_collapsed(bool collapsed) {
  collapsed_dirs_.clear();
  if (collapsed) {
    for (const core::GitCommitFile& f : detail_files_) {
      const size_t slash = f.path.find_last_of('/');
      if (slash != std::string::npos && slash > 0)
        collapsed_dirs_.insert(f.path.substr(0, slash));
    }
  }
  rebuild_detail_tree();
  files_scroll_.reset(0);
  ++files_scroll_.rev;
  hot_file_ = -1;
  ++ui_rev_;
}

bool GitLogView::scrollbar_geom(const Rect& area, const ScrollModel& scroll, int total,
                                double row_h, double& tx, double& ty, double& th,
                                double& thumb_h, double& thumb_y) const {
  if (area.empty() || total <= 0 || row_h <= 0.0) return false;
  const double fvis = std::max(1.0, area.h / row_h);
  if (ScrollModel::max_scroll(total, fvis) <= 0.0) return false;
  tx = area.right() - 8.0;
  ty = area.y + 4.0;
  th = std::max(0.0, area.h - 8.0);
  if (th <= 8.0) return false;
  const double shown = std::min(static_cast<double>(total), std::max(1.0, std::floor(fvis)));
  thumb_h = std::clamp(th * shown / static_cast<double>(total), 24.0, th);
  thumb_y = ty + (th - thumb_h) * scroll.ratio(total, fvis);
  return true;
}

bool GitLogView::scrollbar_hit(const Rect& area, const ScrollModel& scroll, int total,
                               double row_h, double x, double y) const {
  double tx, ty, th, thumb_h, thumb_y;
  if (!scrollbar_geom(area, scroll, total, row_h, tx, ty, th, thumb_h, thumb_y)) return false;
  return x >= tx - 3.0 && x <= tx + 9.0 && y >= area.y && y < area.bottom();
}

bool GitLogView::scrollbar_grab_at(const Rect& area, const ScrollModel& scroll, int total,
                                   double row_h, double y, double& grab) const {
  double tx, ty, th, thumb_h, thumb_y;
  if (!scrollbar_geom(area, scroll, total, row_h, tx, ty, th, thumb_h, thumb_y)) return false;
  if (y < thumb_y || y > thumb_y + thumb_h) return false;
  grab = y - thumb_y;
  return true;
}

void GitLogView::scrollbar_drag_to(const Rect& area, ScrollModel& scroll, int total,
                                   double row_h, double y, double grab) const {
  double tx, ty, th, thumb_h, thumb_y;
  if (!scrollbar_geom(area, scroll, total, row_h, tx, ty, th, thumb_h, thumb_y)) return;
  const double fvis = std::max(1.0, area.h / row_h);
  const double max_scroll = ScrollModel::max_scroll(total, fvis);
  const double span = std::max(1.0, th - thumb_h);
  const double top = std::clamp(y - grab, ty, ty + span);
  scroll.scroll_to((top - ty) / span * max_scroll, total, fvis);
}

void GitLogView::draw_list_scrollbar(Painter& p, const Theme& t, const Rect& area,
                                     const ScrollModel& scroll, int total,
                                     double row_h) const {
  double tx, ty, th, thumb_h, thumb_y;
  if (!scrollbar_geom(area, scroll, total, row_h, tx, ty, th, thumb_h, thumb_y)) return;
  p.fill(Rect{tx, ty, 6.0, th}, t.text_tertiary.with_alpha(0.10));
  p.fill(Rect{tx, thumb_y, 6.0, thumb_h}, t.text_tertiary.with_alpha(0.55));
}

void GitLogView::rebuild_detail_tree() {
  detail_tree_.clear();
  if (detail_files_.empty()) return;
  // 按父目录聚合（复刻 VS Code Git Graph 的目录分组树），避免长路径把文件名挤没。
  std::vector<std::pair<std::string, std::vector<int>>> groups;
  for (int i = 0; i < static_cast<int>(detail_files_.size()); ++i) {
    const std::string& p = detail_files_[static_cast<size_t>(i)].path;
    const size_t slash = p.find_last_of('/');
    std::string dir = slash == std::string::npos ? std::string() : p.substr(0, slash);
    auto it = std::find_if(groups.begin(), groups.end(),
                           [&](const auto& g) { return g.first == dir; });
    if (it == groups.end()) {
      groups.push_back({std::move(dir), {i}});
    } else {
      it->second.push_back(i);
    }
  }
  for (const auto& [dir, idxs] : groups) {
    const bool collapsed = !dir.empty() && collapsed_dirs_.count(dir) != 0;
    if (!dir.empty()) {
      std::string pretty;
      for (char c : dir) {
        if (c == '/')
          pretty += " / ";
        else
          pretty.push_back(c);
      }
      DetailTreeRow row;
      row.is_dir = true;
      row.label = std::move(pretty);
      row.dir = dir;
      row.collapsed = collapsed;
      detail_tree_.push_back(std::move(row));
    }
    if (collapsed) continue;
    for (int idx : idxs) {
      const std::string& p = detail_files_[static_cast<size_t>(idx)].path;
      const size_t slash = p.find_last_of('/');
      const std::string name = slash == std::string::npos ? p : p.substr(slash + 1);
      DetailTreeRow row;
      row.indented = !dir.empty();
      row.label = name;
      row.file_idx = idx;
      detail_tree_.push_back(std::move(row));
    }
  }
}

void GitLogView::select_hash(const std::string& hash) {
  if (hash.empty()) return;
  selected_hash_ = hash;
  for (size_t i = 0; i < filtered_.size(); ++i) {
    if (all_commits_[static_cast<size_t>(filtered_[i])].hash == hash) {
      selected_filtered_ = static_cast<int>(i);
      const double vis = std::max(1.0, list_area_.h / row_h());
      list_scroll_.ensure_visible(selected_filtered_, static_cast<int>(filtered_.size()), vis);
      notify_selected();
      ++ui_rev_;
      return;
    }
  }
}

const core::GitCommit* GitLogView::selected_commit() const {
  if (selected_filtered_ < 0 || selected_filtered_ >= static_cast<int>(filtered_.size()))
    return nullptr;
  return &all_commits_[static_cast<size_t>(filtered_[static_cast<size_t>(selected_filtered_)])];
}

void GitLogView::rebuild_filter(bool keep_selection) {
  filtered_.clear();
  const std::string q = to_lower_ascii(query_);
  for (size_t i = 0; i < all_commits_.size(); ++i) {
    const core::GitCommit& c = all_commits_[i];
    if (!q.empty()) {
      const bool hit = to_lower_ascii(c.subject).find(q) != std::string::npos ||
                       to_lower_ascii(c.author).find(q) != std::string::npos ||
                       to_lower_ascii(c.hash).find(q) != std::string::npos ||
                       std::any_of(c.refs.begin(), c.refs.end(), [&](const core::GitRef& r) {
                         return to_lower_ascii(r.name).find(q) != std::string::npos;
                       });
      if (!hit) continue;
    }
    filtered_.push_back(static_cast<int>(i));
  }
  selected_filtered_ = -1;
  if (keep_selection && !selected_hash_.empty()) {
    for (size_t i = 0; i < filtered_.size(); ++i) {
      if (all_commits_[static_cast<size_t>(filtered_[i])].hash == selected_hash_) {
        selected_filtered_ = static_cast<int>(i);
        break;
      }
    }
  }
  list_scroll_.clamp(static_cast<int>(filtered_.size()),
                     std::max(1.0, list_area_.h / row_h()));
}

void GitLogView::notify_selected() {
  const core::GitCommit* c = selected_commit();
  if (!c) {
    detail_hash_.clear();
    detail_files_.clear();
    return;
  }
  selected_hash_ = c->hash;
  if (detail_hash_ != c->hash) {
    detail_files_.clear();
    if (actions_.on_select_commit) actions_.on_select_commit(*c);
  }
}

bool GitLogView::caret_view_rect(double& x, double& y, double& h) const {
  if (!search_focus_ || search_box_.empty()) return false;
  const double text_x = search_box_.x + 10.0;
  x = text_x;
  y = search_box_.y + (search_box_.h - lh_) / 2.0;
  h = lh_;
  return true;
}

void GitLogView::draw(Painter& p, const Theme& t) {
  if (area_.empty()) return;
  UiFontScope ui_font(p);
  p.save();
  p.clip(area_);
  p.fill(area_, t.window);

  const double tb_h = toolbar_h();
  const Rect tb{area_.x, area_.y, area_.w, tb_h};
  p.fill(tb, t.sidebar);
  p.fill(Rect{area_.x, tb.bottom() - 1, area_.w, 1}, t.hairline);

  // 工具栏：搜索框 + 分支筛选 + 右侧操作按钮
  toolbar_btns_.clear();
  cmp_fold_all_btn_ = Rect{};
  cmp_expand_all_btn_ = Rect{};
  detail_fold_all_btn_ = Rect{};
  detail_expand_all_btn_ = Rect{};
  const double btn_h = std::max(24.0, tb_h - 12.0);
  const double btn_y = area_.y + (tb_h - btn_h) / 2.0;
  struct BtnSpec {
    const char* label;
    int id;
  };
  static constexpr BtnSpec kBtns[] = {
      {"刷新", 1}, {"Fetch", 2}, {"Pull", 3}, {"Push", 4}, {"分支", 5}, {"Stash", 6},
      {"对比", 7},
  };
  double rx = area_.right() - 10.0;
  for (int i = 6; i >= 0; --i) {
    const double bw = p.text_width(kBtns[i].label) + 18.0;
    rx -= bw;
    Rect rc{rx, btn_y, bw, btn_h};
    toolbar_btns_.push_back(ToolbarBtn{rc, kBtns[i].label, kBtns[i].id});
    const bool hot = hot_btn_ == kBtns[i].id;
    p.fill_rounded(rc, 5.0, hot ? ui_hover(t) : t.panel);
    p.frame_rounded(rc, 5.0, t.border, 1.0);
    p.text(rc.x + 9.0, rc.y + (rc.h - lh_) / 2.0 + asc_, kBtns[i].label,
           hot ? t.text_primary : t.text_secondary);
    rx -= 6.0;
  }

  const std::string br_label =
      all_branches_ ? "全部分支" : (current_branch_.empty() ? "当前分支" : current_branch_);
  const double br_w = p.text_width(br_label) + 22.0;
  rx -= br_w;
  branch_btn_ = Rect{rx, btn_y, br_w, btn_h};
  const bool br_hot = hot_btn_ == 100;
  p.fill_rounded(branch_btn_, 5.0, br_hot ? ui_hover(t) : t.panel);
  p.frame_rounded(branch_btn_, 5.0, all_branches_ ? t.border : t.accent, 1.0);
  p.text(branch_btn_.x + 11.0, branch_btn_.y + (branch_btn_.h - lh_) / 2.0 + asc_, br_label,
         all_branches_ ? t.text_secondary : t.accent);
  rx -= 10.0;

  const double sx = area_.x + 10.0;
  const double sw = std::max(120.0, rx - sx);
  search_box_ = Rect{sx, btn_y, sw, btn_h};
  p.fill_rounded(search_box_, 5.0, t.window);
  p.frame_rounded(search_box_, 5.0, search_focus_ ? t.accent : t.border, 1.0);
  p.save();
  p.clip(Rect{search_box_.x + 6, search_box_.y, std::max(0.0, search_box_.w - 12), search_box_.h});
  const double sb_base = search_box_.y + (search_box_.h - lh_) / 2.0 + asc_;
  if (query_.empty()) {
    p.text(search_box_.x + 10.0, sb_base, "过滤提交信息、分支、作者或 SHA...", t.text_tertiary);
  } else {
    p.text(search_box_.x + 10.0, sb_base, query_, t.text_primary);
  }
  if (search_focus_) {
    const size_t cur = std::min(query_cursor_, query_.size());
    const double cx = search_box_.x + 10.0 + p.text_width(std::string_view(query_).substr(0, cur));
    p.fill(Rect{cx, search_box_.y + (search_box_.h - lh_) / 2.0, 1.5, lh_}, t.accent);
  }
  p.restore();

  if (compare_mode_) {
    detail_btns_.clear();
    list_area_ = Rect{};
    detail_area_ = Rect{};
    files_area_ = Rect{};
    const Rect body{area_.x, tb.bottom(), area_.w,
                    std::max(0.0, area_.bottom() - tb.bottom())};
    p.fill(body, t.window);
    const double hdr_h = lh_ * 2.0 + 24.0;
    p.fill({body.x, body.y, body.w, hdr_h}, t.panel);
    p.fill({body.x, body.y + hdr_h - 1.0, body.w, 1.0}, t.border);
    const double pad = 14.0;
    const char* back = "返回提交";
    const double bw = p.text_width(back) + 18.0;
    cmp_back_btn_ = Rect{area_.right() - pad - bw, body.y + (hdr_h - 24.0) / 2.0, bw, 24.0};
    const bool back_hot = hot_btn_ == 101;
    p.fill_rounded(cmp_back_btn_, 5.0, back_hot ? ui_hover(t) : t.window);
    p.frame_rounded(cmp_back_btn_, 5.0, t.border, 1.0);
    p.text(cmp_back_btn_.x + 9.0, cmp_back_btn_.y + (24.0 - lh_) / 2.0 + asc_, back,
           back_hot ? t.text_primary : t.text_secondary);
    double title_right = cmp_back_btn_.x - 10.0;
    const bool cmp_has_dirs =
        std::any_of(cmp_files_.begin(), cmp_files_.end(), [](const core::GitCommitFile& f) {
          const size_t slash = f.path.find_last_of('/');
          return slash != std::string::npos && slash > 0;
        });
    if (cmp_has_dirs) {
      const double ctrl_h = 24.0;
      const double cy = body.y + (hdr_h - ctrl_h) / 2.0;
      double right = cmp_back_btn_.x - 8.0;
      auto draw_ctrl = [&](const char* label, int id, Rect& out) {
        const double w = p.text_width(label) + 16.0;
        out = Rect{right - w, cy, w, ctrl_h};
        right -= w + 6.0;
        const bool hot = hot_btn_ == id;
        p.fill_rounded(out, 5.0, hot ? ui_hover(t) : t.window);
        p.frame_rounded(out, 5.0, t.border, 1.0);
        p.text(out.x + 8.0, out.y + (ctrl_h - lh_) / 2.0 + asc_, label,
               hot ? t.text_primary : t.text_secondary);
      };
      draw_ctrl("全部折叠", 102, cmp_fold_all_btn_);
      draw_ctrl("全部展开", 103, cmp_expand_all_btn_);
      title_right = cmp_expand_all_btn_.x - 10.0;
    }
    const double title_max = std::max(40.0, title_right - (body.x + pad));
    p.text(body.x + pad, body.y + 8.0 + asc_,
           ellipsize_end(p, cmp_base_label_ + "  ↔  " + cmp_target_label_, title_max),
           t.text_primary);
    const std::string sub =
        std::to_string(cmp_files_.size()) + " 个改动文件 · 点击文件查看差异";
    p.text(body.x + pad, body.y + 8.0 + lh_ + 4.0 + asc_,
           ellipsize_end(p, sub, std::max(40.0, title_right - (body.x + pad))),
           t.text_tertiary);

    cmp_files_area_ = Rect{body.x, body.y + hdr_h, body.w,
                           std::max(0.0, body.bottom() - body.y - hdr_h)};
    p.save();
    p.clip(cmp_files_area_);
    const double fdx = cmp_files_area_.x + 14.0;
    const double fdw = std::max(60.0, cmp_files_area_.w - 26.0);
    const double frh = detail_row_h();
    const double fvis = std::max(1.0, cmp_files_area_.h / frh);
    const int n_tree = static_cast<int>(cmp_tree_.size());
    cmp_scroll_.clamp(n_tree, fvis);
    if (n_tree == 0) {
      p.text(fdx, cmp_files_area_.y + 24.0 + asc_, "两个版本之间没有文件差异",
             t.text_tertiary);
    }
    cmp_scroll_.step_frame();
    const int f0 = cmp_scroll_.draw_first_row(n_tree);
    const int f1 = cmp_scroll_.draw_end_row(n_tree, fvis);
    const double ffrac = cmp_scroll_.draw_frac_y(frh, p.pixel_scale());
    const bool light = is_light_theme(t);
    const Color add_col = light ? Color::hex(0x1A7F37) : Color::hex(0x3FB950);
    const Color del_col = light ? Color::hex(0xCF222E) : Color::hex(0xF85149);
    for (int i = f0; i < f1; ++i) {
      const DetailTreeRow& tr = cmp_tree_[static_cast<size_t>(i)];
      const double fy = cmp_files_area_.y + (i - f0) * frh - ffrac;
      const double fbase = fy + (frh - lh_) / 2.0 + asc_;
      if (tr.is_dir) {
        const std::string arrow = tr.collapsed ? "\uf285" : "\uf282";
        p.text(fdx, fbase, arrow, t.text_tertiary);
        const double arrow_gap = std::max(14.0, p.icon_width(arrow, asc_) + 4.0);
        p.text(fdx + arrow_gap, fbase, "\uf3d7", t.text_tertiary);
        const double gap = arrow_gap + std::max(18.0, p.icon_width("\uf3d7", asc_) + 6.0);
        p.text(fdx + gap, fbase, ellipsize_end(p, tr.label, std::max(20.0, fdw - gap)),
               t.text_secondary);
        continue;
      }
      if (i == hot_cmp_file_) p.fill(Rect{cmp_files_area_.x, fy, cmp_files_area_.w, frh}, ui_hover(t));
      const core::GitCommitFile& f = cmp_files_[static_cast<size_t>(tr.file_idx)];
      const double indent = tr.indented ? 16.0 : 0.0;
      const IconStyle fi = icon_for(tr.label);
      const double icon_gap = std::max(18.0, p.icon_width(fi.glyph, asc_) + 6.0);
      p.text(fdx + indent, fbase, fi.glyph, Color::hex(fi.color));
      const std::string add_s = f.added > 0 ? "+" + std::to_string(f.added) : "";
      const std::string del_s = f.removed > 0 ? "-" + std::to_string(f.removed) : "";
      const std::string st_s(1, f.status);
      double rx_stat = cmp_files_area_.right() - 12.0;
      const Color sc = f.status == 'D' ? del_col
                       : f.status == 'A' ? add_col
                       : f.status == 'R' ? t.syntax_function
                                         : t.accent;
      rx_stat -= p.text_width(st_s);
      p.text(rx_stat, fbase, st_s, sc);
      if (!del_s.empty()) {
        rx_stat -= p.text_width(del_s) + 8.0;
        p.text(rx_stat, fbase, del_s, del_col);
      }
      if (!add_s.empty()) {
        rx_stat -= p.text_width(add_s) + 8.0;
        p.text(rx_stat, fbase, add_s, add_col);
      }
      const double name_x = fdx + indent + icon_gap;
      const double name_max = std::max(20.0, rx_stat - 10.0 - name_x);
      p.text(name_x, fbase, ellipsize_end(p, tr.label, name_max), t.text_primary);
    }
    draw_list_scrollbar(p, t, cmp_files_area_, cmp_scroll_, n_tree, frh);
    p.restore();
    p.restore();
    return;
  }
  cmp_back_btn_ = Rect{};
  cmp_fold_all_btn_ = Rect{};
  cmp_expand_all_btn_ = Rect{};
  cmp_files_area_ = Rect{};
  hot_cmp_file_ = -1;

  // 主分栏：宽屏采用 VS Code Git Graph 底部分栏（上方全宽提交图谱，下方左元信息+右目录分组文件树），
  // 窄/矮窗口自动退回右侧详情栏，保持紧凑可读。
  const double body_y = tb.bottom();
  const double body_h = std::max(0.0, area_.bottom() - body_y);
  const bool bottom_split = area_.w >= 720.0 && body_h >= 380.0;
  const bool show_detail = area_.w >= 620.0 && body_h >= 240.0;
  if (bottom_split) {
    const double detail_h = std::clamp(body_h * 0.38, 185.0, 265.0);
    list_area_ = Rect{area_.x, body_y, area_.w, std::max(120.0, body_h - detail_h)};
    detail_area_ = Rect{area_.x, list_area_.bottom(), area_.w,
                        std::max(0.0, area_.bottom() - list_area_.bottom())};
  } else {
    const double detail_w = std::clamp(area_.w * 0.36, 260.0, 440.0);
    const double list_w = show_detail ? std::max(240.0, area_.w - detail_w) : area_.w;
    list_area_ = Rect{area_.x, body_y, list_w, body_h};
    detail_area_ = show_detail ? Rect{list_area_.right(), body_y, area_.w - list_w, body_h}
                               : Rect{0, 0, 0, 0};
  }

  // 左栏：提交图谱列表
  p.save();
  p.clip(list_area_);
  const double rh = row_h();
  const double vis_rows = std::max(1.0, list_area_.h / rh);
  const int n = static_cast<int>(filtered_.size());
  list_scroll_.clamp(n, vis_rows);

  if (n == 0) {
    const char* empty_msg = loading_ ? "正在加载 Git 提交历史..." : "没有匹配的提交记录";
    p.text(list_area_.x + 20.0, list_area_.y + 24.0 + asc_, empty_msg, t.text_tertiary);
  } else {
    list_scroll_.step_frame();
    const int first = list_scroll_.draw_first_row(n);
    const int end = list_scroll_.draw_end_row(n, vis_rows);
    const double frac_y = list_scroll_.draw_frac_y(rh, p.pixel_scale());
    int max_lane = 1;
    for (int i = first; i < end; ++i) {
      const size_t ci = static_cast<size_t>(filtered_[static_cast<size_t>(i)]);
      const core::GitCommit& c = all_commits_[ci];
      max_lane = std::max(max_lane, c.lane + 1);
      for (const auto& e : c.in_edges)
        max_lane = std::max({max_lane, e.from_lane + 1, e.to_lane + 1});
      for (const auto& e : c.out_edges)
        max_lane = std::max({max_lane, e.from_lane + 1, e.to_lane + 1});
    }
    const double lane_step = 15.0;
    const double graph_w = std::clamp(max_lane * lane_step + 18.0, 36.0, 148.0);
    const double gx0 = list_area_.x + 14.0;
    const bool show_meta = list_area_.w >= 460.0;
    const double meta_w = show_meta ? std::min(255.0, list_area_.w * 0.38) : 0.0;

    for (int i = first; i < end; ++i) {
      const size_t ci = static_cast<size_t>(filtered_[static_cast<size_t>(i)]);
      const core::GitCommit& c = all_commits_[ci];
      const double y = list_area_.y + (i - first) * rh - frac_y;
      const double cy = y + rh * 0.5;
      const Rect row_rc{list_area_.x, y, list_area_.w, rh};
      if (i == selected_filtered_) {
        p.fill(row_rc, ui_active_row(t));
      } else if (i == hot_row_) {
        p.fill(row_rc, ui_hover(t));
      }

      // 1) 提交图泳道线（仅在无关键词过滤时完整展示真实 DAG 拓扑）
      if (query_.empty()) {
        p.save();
        p.clip(Rect{list_area_.x, y, graph_w, rh});
        const auto lane_x = [&](int lane) { return gx0 + lane * lane_step; };
        for (const auto& e : c.in_edges) {
          const double x1 = lane_x(e.from_lane);
          const double x2 = lane_x(e.to_lane);
          const Color col = lane_color(t, e.color_idx);
          if (e.from_lane == e.to_lane) {
            p.line(x1, y, x2, cy, 1.8, col);
          } else {
            p.curve(x1, y, x1, y + rh * 0.28, x2, y + rh * 0.22, x2, cy, 1.8, col);
          }
        }
        for (const auto& e : c.out_edges) {
          const double x1 = lane_x(e.from_lane);
          const double x2 = lane_x(e.to_lane);
          const Color col = lane_color(t, e.color_idx);
          if (e.from_lane == e.to_lane) {
            p.line(x1, cy, x2, y + rh, 1.8, col);
          } else {
            p.curve(x1, cy, x1, cy + rh * 0.25, x2, cy + rh * 0.25, x2, y + rh, 1.8, col);
          }
        }
        const double cx = lane_x(c.lane);
        const Color dot_col = lane_color(t, c.color_idx);
        const double r = c.is_head ? 5.0 : (c.is_merge ? 4.4 : 4.0);
        if (c.is_head) {
          p.fill_rounded(Rect{cx - r - 2.0, cy - r - 2.0, (r + 2.0) * 2, (r + 2.0) * 2},
                         r + 2.0, t.window);
          p.frame_rounded(Rect{cx - r - 1.5, cy - r - 1.5, (r + 1.5) * 2, (r + 1.5) * 2},
                          r + 1.5, dot_col, 1.8);
          p.fill_rounded(Rect{cx - r + 1.5, cy - r + 1.5, (r - 1.5) * 2, (r - 1.5) * 2},
                         r - 1.5, dot_col);
        } else if (c.is_merge) {
          p.fill_rounded(Rect{cx - r, cy - r, r * 2, r * 2}, r, t.window);
          p.frame_rounded(Rect{cx - r, cy - r, r * 2, r * 2}, r, dot_col, 2.0);
        } else {
          p.fill_rounded(Rect{cx - r, cy - r, r * 2, r * 2}, r, dot_col);
        }
        p.restore();
      } else {
        const double cx = gx0;
        p.fill_rounded(Rect{cx - 4.0, cy - 4.0, 8.0, 8.0}, 4.0, t.accent);
      }

      // 2) Ref 胶囊 + 提交标题 + 右侧作者/日期/SHA
      double tx = list_area_.x + (query_.empty() ? graph_w : 28.0);
      const double text_right = list_area_.right() - (show_meta ? meta_w + 14.0 : 12.0);
      const double base = y + (rh - lh_) / 2.0 + asc_;
      p.save();
      p.clip(Rect{tx, y, std::max(0.0, text_right - tx), rh});
      for (const core::GitRef& ref : c.refs) {
        if (tx >= text_right - 20.0) break;
        const Color rc = ref.kind == core::GitRef::Kind::Head
                             ? t.accent
                             : ref.kind == core::GitRef::Kind::Tag
                                   ? t.syntax_type
                                   : ref.kind == core::GitRef::Kind::Remote
                                         ? t.syntax_function
                                         : t.syntax_string;
        const double pw = p.text_width(ref.name) + 12.0;
        const double ph = std::max(16.0, lh_ - 2.0);
        const Rect pill{tx, y + (rh - ph) / 2.0, pw, ph};
        const double pa = ref.kind == core::GitRef::Kind::Head ? 0.24 : 0.14;
        p.fill_rounded(pill, 4.0, rc.with_alpha(pa));
        p.frame_rounded(pill, 4.0, rc.with_alpha(0.55), 1.0);
        p.text(pill.x + 6.0, base, ref.name, rc);
        tx += pw + 6.0;
      }
      const std::string subj = ellipsize_end(p, c.subject, std::max(0.0, text_right - tx));
      const Color sc = i == selected_filtered_ ? t.text_primary : t.text_primary.with_alpha(0.92);
      p.text(tx, base, subj, sc);
      p.restore();

      if (show_meta) {
        const double mx = list_area_.right() - meta_w - 8.0;
        const std::string meta = c.author + " · " + c.rel_date + " · " + c.short_hash;
        const std::string shown_meta = ellipsize_end(p, meta, meta_w);
        const double mw = p.text_width(shown_meta);
        p.text(mx + std::max(0.0, meta_w - mw), base, shown_meta, t.text_tertiary);
      }
    }
  }
  p.restore();

  // Commit 详情与目录分组文件树（对标 VS Code Git Graph / Rebased）
  if (show_detail) {
    p.save();
    p.clip(detail_area_);
    p.fill(detail_area_, t.panel);
    if (bottom_split)
      p.fill(Rect{detail_area_.x, detail_area_.y, detail_area_.w, 1}, t.border);
    else
      p.fill(Rect{detail_area_.x, detail_area_.y, 1, detail_area_.h}, t.border);
    detail_btns_.clear();

    const core::GitCommit* sel = selected_commit();
    if (!sel) {
      p.text(detail_area_.x + 16.0, detail_area_.y + 24.0 + asc_, "选择一个提交查看详情",
             t.text_tertiary);
      p.restore();
      p.restore();
      return;
    }

    const bool light = is_light_theme(t);
    const Color add_col = light ? Color::hex(0x1A7F37) : Color::hex(0x3FB950);
    const Color del_col = light ? Color::hex(0xCF222E) : Color::hex(0xF85149);

    Rect meta_box = detail_area_;
    Rect files_box{};
    if (bottom_split) {
      const double meta_w = std::floor(detail_area_.w * 0.54);
      meta_box = Rect{detail_area_.x, detail_area_.y + 1, meta_w, detail_area_.h - 1};
      p.fill(Rect{meta_box.right(), detail_area_.y + 6, 1, detail_area_.h - 12}, t.hairline);
      files_box = Rect{meta_box.right() + 1, detail_area_.y + 1,
                       std::max(0.0, detail_area_.right() - meta_box.right() - 1),
                       detail_area_.h - 1};
    }

    double dy = meta_box.y + 10.0;
    const double dx = meta_box.x + 14.0;
    const double dw = std::max(80.0, meta_box.w - 28.0);

    // 快捷动作条：复制 SHA / Checkout / 分支 / Cherry-pick / 变基
    struct DetailAct {
      const char* label;
      int id;
    };
    static constexpr DetailAct kActs[] = {
        {"复制 SHA", 10}, {"Checkout", 11}, {"建分支", 12}, {"Cherry-pick", 13}, {"交互变基", 14},
    };
    double ax = dx;
    const double ah = std::max(21.0, lh_ + 1.0);
    for (const DetailAct& act : kActs) {
      const double aw = p.text_width(act.label) + 12.0;
      if (ax + aw > meta_box.right() - 10.0) {
        ax = dx;
        dy += ah + 5.0;
      }
      Rect rc{ax, dy, aw, ah};
      detail_btns_.push_back(ToolbarBtn{rc, act.label, act.id});
      const bool hot = hot_btn_ == act.id;
      p.fill_rounded(rc, 4.0, hot ? ui_hover(t) : t.window);
      p.frame_rounded(rc, 4.0, t.border, 1.0);
      p.text(rc.x + 6.0, rc.y + (rc.h - lh_) / 2.0 + asc_, act.label,
             hot ? t.text_primary : t.text_secondary);
      ax += aw + 5.0;
    }
    dy += ah + 8.0;

    // 类似 Git Graph 左栏的对齐元信息块：Commit / Parents / Author / Date
    p.save();
    p.clip(Rect{meta_box.x, dy, meta_box.w, std::max(0.0, meta_box.bottom() - dy)});
    auto draw_meta_row = [&](const char* key, const std::string& val, Color vc) {
      const double kw = p.text_width("Parents: ");
      p.text(dx, dy + asc_, key, t.text_secondary);
      p.text(dx + kw, dy + asc_, ellipsize_end(p, val, std::max(20.0, dw - kw)), vc);
      dy += lh_ + 1.0;
    };
    draw_meta_row("Commit:", sel->hash, t.text_primary);
    if (!sel->parents.empty()) {
      std::string ps;
      for (size_t pi = 0; pi < sel->parents.size(); ++pi) {
        if (pi > 0) ps += ", ";
        ps += sel->parents[pi].size() > 12 ? sel->parents[pi].substr(0, 12) : sel->parents[pi];
      }
      draw_meta_row("Parents:", ps, t.accent);
    }
    draw_meta_row("Author:", sel->author + " <" + sel->email + ">", t.text_tertiary);
    draw_meta_row("Date:", sel->date_iso + " (" + sel->rel_date + ")", t.text_tertiary);
    dy += 6.0;

    // 标题与正文：自动折行完整展示 commit message
    const auto subj_lines = wrap_text_lines(p, sel->subject, dw, bottom_split ? 4 : 6);
    for (const std::string& sl : subj_lines) {
      p.text(dx, dy + asc_, sl, t.text_primary);
      dy += lh_ + 1.0;
    }
    if (!sel->body.empty()) {
      dy += 2.0;
      const auto body_lines = wrap_text_lines(p, sel->body, dw, bottom_split ? 5 : 8);
      for (const std::string& bl : body_lines) {
        p.text(dx, dy + asc_, bl, t.text_secondary);
        dy += lh_ + 1.0;
      }
    }
    p.restore();

    const bool detail_has_dirs =
        std::any_of(detail_files_.begin(), detail_files_.end(),
                    [](const core::GitCommitFile& f) {
                      const size_t slash = f.path.find_last_of('/');
                      return slash != std::string::npos && slash > 0;
                    });
    const auto draw_detail_ctrls = [&](double right, double row_y) -> double {
      if (!detail_has_dirs) return right;
      const double ch = std::max(20.0, lh_ + 1.0);
      double r = right;
      auto draw_ctrl = [&](const char* label, int id, Rect& out) {
        const double w = p.text_width(label) + 14.0;
        out = Rect{r - w, row_y - 1.0, w, ch};
        r -= w + 5.0;
        const bool hot = hot_btn_ == id;
        p.fill_rounded(out, 4.0, hot ? ui_hover(t) : t.window);
        p.frame_rounded(out, 4.0, t.border, 1.0);
        p.text(out.x + 7.0, out.y + (ch - lh_) / 2.0 + asc_, label,
               hot ? t.text_primary : t.text_secondary);
      };
      draw_ctrl("全部折叠", 104, detail_fold_all_btn_);
      draw_ctrl("全部展开", 105, detail_expand_all_btn_);
      return detail_expand_all_btn_.x;
    };
    if (bottom_split) {
      const double fx = files_box.x + 14.0;
      const double fy_hdr = files_box.y + 8.0;
      const double ctrl_left = draw_detail_ctrls(files_box.right() - 10.0, fy_hdr);
      const std::string hdr =
          "改动文件 (" + std::to_string(detail_files_.size()) + ")  · 点击查看对比";
      p.text(fx, fy_hdr + asc_,
             ellipsize_end(p, hdr, std::max(20.0, ctrl_left - fx - 8.0)),
             t.text_secondary);
      const double ftop = fy_hdr + lh_ + 6.0;
      files_area_ = Rect{files_box.x, ftop, files_box.w,
                         std::max(0.0, files_box.bottom() - ftop)};
    } else {
      dy += 8.0;
      p.fill(Rect{detail_area_.x + 1, dy, detail_area_.w - 1, 1}, t.hairline);
      dy += 8.0;
      const std::string hdr =
          "改动文件 (" + std::to_string(detail_files_.size()) + ")  · 点击查看对比";
      const double ctrl_left = draw_detail_ctrls(detail_area_.right() - 10.0, dy);
      p.text(dx, dy + asc_, ellipsize_end(p, hdr, std::max(20.0, ctrl_left - dx - 8.0)),
             t.text_secondary);
      dy += lh_ + 6.0;
      files_area_ = Rect{detail_area_.x + 1, dy, std::max(0.0, detail_area_.w - 1),
                         std::max(0.0, detail_area_.bottom() - dy)};
    }

    p.save();
    p.clip(files_area_);
    const double fdx = files_area_.x + 14.0;
    const double fdw = std::max(60.0, files_area_.w - 26.0);
    const double frh = detail_row_h();
    const double fvis = std::max(1.0, files_area_.h / frh);
    const int n_tree = static_cast<int>(detail_tree_.size());
    files_scroll_.clamp(n_tree, fvis);
    files_scroll_.step_frame();
    const int f0 = files_scroll_.draw_first_row(n_tree);
    const int f1 = files_scroll_.draw_end_row(n_tree, fvis);
    const double ffrac = files_scroll_.draw_frac_y(frh, p.pixel_scale());
    for (int i = f0; i < f1; ++i) {
      const DetailTreeRow& tr = detail_tree_[static_cast<size_t>(i)];
      const double fy = files_area_.y + (i - f0) * frh - ffrac;
      const double fbase = fy + (frh - lh_) / 2.0 + asc_;
      if (tr.is_dir) {
        const std::string arrow = tr.collapsed ? "\uf285" : "\uf282";
        p.text(fdx, fbase, arrow, t.text_tertiary);
        const double arrow_gap = std::max(14.0, p.icon_width(arrow, asc_) + 4.0);
        p.text(fdx + arrow_gap, fbase, "\uf3d7", t.text_tertiary);
        const double gap = arrow_gap + std::max(18.0, p.icon_width("\uf3d7", asc_) + 6.0);
        p.text(fdx + gap, fbase, ellipsize_end(p, tr.label, std::max(20.0, fdw - gap)),
               t.text_secondary);
        continue;
      }
      if (i == hot_file_) p.fill(Rect{files_area_.x, fy, files_area_.w, frh}, ui_hover(t));
      const core::GitCommitFile& f = detail_files_[static_cast<size_t>(tr.file_idx)];
      const double indent = tr.indented ? 16.0 : 0.0;
      const IconStyle fi = icon_for(tr.label);
      const double icon_gap = std::max(18.0, p.icon_width(fi.glyph, asc_) + 6.0);
      p.text(fdx + indent, fbase, fi.glyph, Color::hex(fi.color));

      // 右侧统计：绿色 +N、红色 -M 与状态徽标 A/M/D
      const std::string add_s = f.added > 0 ? "+" + std::to_string(f.added) : "";
      const std::string del_s = f.removed > 0 ? "-" + std::to_string(f.removed) : "";
      const std::string st_s(1, f.status);
      double rx_stat = files_area_.right() - 12.0;
      const Color sc = f.status == 'D' ? del_col
                       : f.status == 'A' ? add_col
                       : f.status == 'R' ? t.syntax_function
                                         : t.accent;
      rx_stat -= p.text_width(st_s);
      p.text(rx_stat, fbase, st_s, sc);
      if (!del_s.empty()) {
        rx_stat -= p.text_width(del_s) + 8.0;
        p.text(rx_stat, fbase, del_s, del_col);
      }
      if (!add_s.empty()) {
        rx_stat -= p.text_width(add_s) + 8.0;
        p.text(rx_stat, fbase, add_s, add_col);
      }
      const double name_x = fdx + indent + icon_gap;
      const double name_max = std::max(20.0, rx_stat - 10.0 - name_x);
      p.text(name_x, fbase, ellipsize_end(p, tr.label, name_max), t.text_primary);
    }
    draw_list_scrollbar(p, t, files_area_, files_scroll_, n_tree, frh);
    p.restore();
    p.restore();
  } else {
    files_area_ = Rect{0, 0, 0, 0};
  }
  p.restore();
}

bool GitLogView::key(const KeyEvent& ev) {
  if (ev.key == Key::Escape && search_focus_) {
    search_focus_ = false;
    ++ui_rev_;
    return true;
  }
  if (search_focus_) {
    if (ev.key == Key::Backspace) {
      if (query_cursor_ > 0) {
        const size_t prev = core::utf8_prev(query_, query_cursor_);
        query_.erase(prev, query_cursor_ - prev);
        query_cursor_ = prev;
        rebuild_filter(true);
        notify_selected();
        ++ui_rev_;
      }
      return true;
    }
    if (ev.key == Key::Delete) {
      if (query_cursor_ < query_.size()) {
        const size_t next = core::utf8_next(query_, query_cursor_);
        query_.erase(query_cursor_, next - query_cursor_);
        rebuild_filter(true);
        notify_selected();
        ++ui_rev_;
      }
      return true;
    }
    if (ev.key == Key::Left) {
      if (query_cursor_ > 0) {
        query_cursor_ = core::utf8_prev(query_, query_cursor_);
        ++ui_rev_;
      }
      return true;
    }
    if (ev.key == Key::Right) {
      if (query_cursor_ < query_.size()) {
        query_cursor_ = core::utf8_next(query_, query_cursor_);
        ++ui_rev_;
      }
      return true;
    }
    if (ev.key == Key::Home) {
      query_cursor_ = 0;
      ++ui_rev_;
      return true;
    }
    if (ev.key == Key::End) {
      query_cursor_ = query_.size();
      ++ui_rev_;
      return true;
    }
    if (ev.key == Key::Enter) {
      search_focus_ = false;
      ++ui_rev_;
      return true;
    }
    return false;
  }

  if (compare_mode_) {
    if (ev.key == Key::Escape) {
      compare_mode_ = false;
      hot_cmp_file_ = -1;
      ++ui_rev_;
      return true;
    }
    const double fvis = std::max(1.0, cmp_files_area_.h / detail_row_h());
    const int n = static_cast<int>(cmp_tree_.size());
    if (ev.key == Key::Down)
      cmp_scroll_.scroll_by(1, n, fvis);
    else if (ev.key == Key::Up)
      cmp_scroll_.scroll_by(-1, n, fvis);
    else if (ev.key == Key::PageDown)
      cmp_scroll_.scroll_by(std::max(1, static_cast<int>(fvis) - 1), n, fvis);
    else if (ev.key == Key::PageUp)
      cmp_scroll_.scroll_by(-std::max(1, static_cast<int>(fvis) - 1), n, fvis);
    else if (ev.key == Key::Home)
      cmp_scroll_.scroll_to(0, n, fvis);
    else if (ev.key == Key::End)
      cmp_scroll_.scroll_to(std::max(0, n - 1), n, fvis);
    return true;
  }

  const int n = static_cast<int>(filtered_.size());
  if (n == 0) return false;
  const double vis = std::max(1.0, list_area_.h / row_h());
  int next = selected_filtered_;
  if (ev.key == Key::Down) {
    next = std::min(n - 1, std::max(0, selected_filtered_ + 1));
  } else if (ev.key == Key::Up) {
    next = std::max(0, selected_filtered_ - 1);
  } else if (ev.key == Key::PageDown) {
    const int step = std::max(1, static_cast<int>(vis) - 1);
    next = std::min(n - 1, std::max(0, selected_filtered_) + step);
  } else if (ev.key == Key::PageUp) {
    next = std::max(0, std::max(0, selected_filtered_) - std::max(1, static_cast<int>(vis) - 1));
  } else if (ev.key == Key::Home) {
    next = 0;
  } else if (ev.key == Key::End) {
    next = n - 1;
  } else if (ev.key == Key::Enter) {
    if (const core::GitCommit* c = selected_commit(); c && !detail_files_.empty() &&
                                                      actions_.on_open_file_diff) {
      actions_.on_open_file_diff(*c, detail_files_[0]);
    }
    return true;
  } else {
    return false;
  }
  if (next != selected_filtered_) {
    selected_filtered_ = next;
    list_scroll_.ensure_visible(selected_filtered_, vis, n);
    notify_selected();
    ++ui_rev_;
  }
  return true;
}

bool GitLogView::text(const std::string& utf8) {
  if (!search_focus_ || utf8.empty()) return false;
  query_.insert(query_cursor_, utf8);
  query_cursor_ += utf8.size();
  rebuild_filter(true);
  notify_selected();
  ++ui_rev_;
  return true;
}

bool GitLogView::mouse_down(double x, double y, bool double_click) {
  last_x_ = x;
  last_y_ = y;
  ++ui_rev_;
  if (!inside_rc(area_, x, y)) {
    search_focus_ = false;
    return false;
  }
  if (inside_rc(search_box_, x, y)) {
    search_focus_ = true;
    query_cursor_ = query_.size();
    return true;
  }
  search_focus_ = false;
  if (inside_rc(branch_btn_, x, y)) {
    if (actions_.on_toggle_branch_filter) {
      actions_.on_toggle_branch_filter(all_branches_ ? current_branch_ : "");
    }
    return true;
  }
  for (const ToolbarBtn& btn : toolbar_btns_) {
    if (inside_rc(btn.box, x, y)) {
      if (btn.id == 1 && actions_.on_refresh) actions_.on_refresh();
      else if (btn.id == 2 && actions_.on_fetch) actions_.on_fetch();
      else if (btn.id == 3 && actions_.on_pull) actions_.on_pull();
      else if (btn.id == 4 && actions_.on_push) actions_.on_push();
      else if (btn.id == 5 && actions_.on_branches) actions_.on_branches();
      else if (btn.id == 6 && actions_.on_stashes) actions_.on_stashes();
      else if (btn.id == 7 && actions_.on_compare_versions) actions_.on_compare_versions();
      return true;
    }
  }
  if (compare_mode_) {
    if (inside_rc(cmp_back_btn_, x, y)) {
      compare_mode_ = false;
      hot_cmp_file_ = -1;
      ++ui_rev_;
      return true;
    }
    if (!cmp_fold_all_btn_.empty() && inside_rc(cmp_fold_all_btn_, x, y)) {
      set_compare_all_collapsed(true);
      return true;
    }
    if (!cmp_expand_all_btn_.empty() && inside_rc(cmp_expand_all_btn_, x, y)) {
      set_compare_all_collapsed(false);
      return true;
    }
    if (scrollbar_hit(cmp_files_area_, cmp_scroll_, static_cast<int>(cmp_tree_.size()),
                      detail_row_h(), x, y)) {
      cmp_scroll_drag_ = true;
      if (!scrollbar_grab_at(cmp_files_area_, cmp_scroll_, static_cast<int>(cmp_tree_.size()),
                             detail_row_h(), y, cmp_scroll_grab_))
        cmp_scroll_grab_ = 14.0;
      scrollbar_drag_to(cmp_files_area_, cmp_scroll_, static_cast<int>(cmp_tree_.size()),
                        detail_row_h(), y, cmp_scroll_grab_);
      ++ui_rev_;
      return true;
    }
    if (inside_rc(cmp_files_area_, x, y)) {
      const int tidx = cmp_scroll_.hit_row(y - cmp_files_area_.y, detail_row_h(),
                                           static_cast<int>(cmp_tree_.size()));
      if (tidx >= 0 && tidx < static_cast<int>(cmp_tree_.size())) {
        const DetailTreeRow tr = cmp_tree_[static_cast<size_t>(tidx)];
        if (tr.is_dir && !tr.dir.empty()) {
          if (cmp_collapsed_.count(tr.dir))
            cmp_collapsed_.erase(tr.dir);
          else
            cmp_collapsed_.insert(tr.dir);
          rebuild_compare_tree();
          ++ui_rev_;
          return true;
        }
        if (!tr.is_dir && tr.file_idx >= 0 && actions_.on_open_compare_file) {
          actions_.on_open_compare_file(cmp_base_ref_, cmp_target_ref_,
                                        cmp_files_[static_cast<size_t>(tr.file_idx)]);
          return true;
        }
      }
    }
    return true;
  }
  if (!detail_fold_all_btn_.empty() && inside_rc(detail_fold_all_btn_, x, y)) {
    set_detail_all_collapsed(true);
    return true;
  }
  if (!detail_expand_all_btn_.empty() && inside_rc(detail_expand_all_btn_, x, y)) {
    set_detail_all_collapsed(false);
    return true;
  }
  if (scrollbar_hit(files_area_, files_scroll_, static_cast<int>(detail_tree_.size()),
                    detail_row_h(), x, y)) {
    detail_scroll_drag_ = true;
    if (!scrollbar_grab_at(files_area_, files_scroll_, static_cast<int>(detail_tree_.size()),
                           detail_row_h(), y, detail_scroll_grab_))
      detail_scroll_grab_ = 14.0;
    scrollbar_drag_to(files_area_, files_scroll_, static_cast<int>(detail_tree_.size()),
                      detail_row_h(), y, detail_scroll_grab_);
    ++ui_rev_;
    return true;
  }
  for (const ToolbarBtn& btn : detail_btns_) {
    if (inside_rc(btn.box, x, y)) {
      if (const core::GitCommit* c = selected_commit()) {
        if (btn.id == 10 && actions_.on_copy) actions_.on_copy(c->hash);
        else if (actions_.on_detail_action) actions_.on_detail_action(*c, btn.id);
      }
      return true;
    }
  }
  if (inside_rc(list_area_, x, y)) {
    const int idx =
        list_scroll_.hit_row(y - list_area_.y, row_h(), static_cast<int>(filtered_.size()));
    if (idx >= 0) {
      selected_filtered_ = idx;
      notify_selected();
      if (double_click) {
        if (const core::GitCommit* c = selected_commit()) {
          if (actions_.on_compare_commit) {
            actions_.on_compare_commit(*c);
          } else if (!detail_files_.empty() && actions_.on_open_file_diff) {
            actions_.on_open_file_diff(*c, detail_files_[0]);
          }
        }
      }
      return true;
    }
  }
  if (inside_rc(files_area_, x, y)) {
    const int tidx = files_scroll_.hit_row(y - files_area_.y, detail_row_h(),
                                           static_cast<int>(detail_tree_.size()));
    if (tidx >= 0 && tidx < static_cast<int>(detail_tree_.size())) {
      const DetailTreeRow tr = detail_tree_[static_cast<size_t>(tidx)];
      if (tr.is_dir && !tr.dir.empty()) {
        if (collapsed_dirs_.count(tr.dir))
          collapsed_dirs_.erase(tr.dir);
        else
          collapsed_dirs_.insert(tr.dir);
        rebuild_detail_tree();
        ++ui_rev_;
        return true;
      }
      if (!tr.is_dir && tr.file_idx >= 0 && actions_.on_open_file_diff) {
        if (const core::GitCommit* c = selected_commit()) {
          actions_.on_open_file_diff(*c, detail_files_[static_cast<size_t>(tr.file_idx)]);
          return true;
        }
      }
    }
  }
  return true;
}

bool GitLogView::right_click(double x, double y) {
  if (!inside_rc(list_area_, x, y)) return false;
  const int idx =
      list_scroll_.hit_row(y - list_area_.y, row_h(), static_cast<int>(filtered_.size()));
  if (idx < 0) return false;
  selected_filtered_ = idx;
  notify_selected();
  if (const core::GitCommit* c = selected_commit(); c && actions_.on_commit_context) {
    actions_.on_commit_context(x, y, *c);
    return true;
  }
  return false;
}

void GitLogView::mouse_move(double x, double y) {
  (void)mouse_move_changed(x, y);
}

bool GitLogView::mouse_move_changed(double x, double y) {
  const int prev_btn = hot_btn_;
  const int prev_row = hot_row_;
  const int prev_file = hot_file_;
  const int prev_cmp = hot_cmp_file_;
  last_x_ = x;
  last_y_ = y;
  if (cmp_scroll_drag_) {
    scrollbar_drag_to(cmp_files_area_, cmp_scroll_, static_cast<int>(cmp_tree_.size()),
                      detail_row_h(), y, cmp_scroll_grab_);
    ++ui_rev_;
    return true;
  }
  if (detail_scroll_drag_) {
    scrollbar_drag_to(files_area_, files_scroll_, static_cast<int>(detail_tree_.size()),
                      detail_row_h(), y, detail_scroll_grab_);
    ++ui_rev_;
    return true;
  }
  hot_btn_ = -1;
  hot_row_ = -1;
  hot_file_ = -1;
  hot_cmp_file_ = -1;
  if (!inside_rc(area_, x, y)) {
    return hot_btn_ != prev_btn || hot_row_ != prev_row || hot_file_ != prev_file ||
           hot_cmp_file_ != prev_cmp;
  }
  if (inside_rc(branch_btn_, x, y)) hot_btn_ = 100;
  if (compare_mode_ && inside_rc(cmp_back_btn_, x, y)) hot_btn_ = 101;
  if (!cmp_fold_all_btn_.empty() && inside_rc(cmp_fold_all_btn_, x, y)) hot_btn_ = 102;
  if (!cmp_expand_all_btn_.empty() && inside_rc(cmp_expand_all_btn_, x, y)) hot_btn_ = 103;
  if (!detail_fold_all_btn_.empty() && inside_rc(detail_fold_all_btn_, x, y)) hot_btn_ = 104;
  if (!detail_expand_all_btn_.empty() && inside_rc(detail_expand_all_btn_, x, y)) hot_btn_ = 105;
  for (const ToolbarBtn& b : toolbar_btns_)
    if (inside_rc(b.box, x, y)) hot_btn_ = b.id;
  for (const ToolbarBtn& b : detail_btns_)
    if (inside_rc(b.box, x, y)) hot_btn_ = b.id;
  if (compare_mode_ && inside_rc(cmp_files_area_, x, y)) {
    const int tidx = cmp_scroll_.hit_row(y - cmp_files_area_.y, detail_row_h(),
                                         static_cast<int>(cmp_tree_.size()));
    if (tidx >= 0 && tidx < static_cast<int>(cmp_tree_.size()) &&
        !cmp_tree_[static_cast<size_t>(tidx)].is_dir) {
      hot_cmp_file_ = tidx;
    }
  } else if (inside_rc(list_area_, x, y)) {
    hot_row_ = list_scroll_.hit_row(y - list_area_.y, row_h(), static_cast<int>(filtered_.size()));
  } else if (inside_rc(files_area_, x, y)) {
    const int tidx = files_scroll_.hit_row(y - files_area_.y, detail_row_h(),
                                           static_cast<int>(detail_tree_.size()));
    if (tidx >= 0 && tidx < static_cast<int>(detail_tree_.size()) &&
        !detail_tree_[static_cast<size_t>(tidx)].is_dir) {
      hot_file_ = tidx;
    }
  }
  const bool changed = hot_btn_ != prev_btn || hot_row_ != prev_row || hot_file_ != prev_file ||
                       hot_cmp_file_ != prev_cmp;
  if (changed) ++ui_rev_;
  return changed;
}

void GitLogView::mouse_up() {
  if (!cmp_scroll_drag_ && !detail_scroll_drag_) return;
  cmp_scroll_drag_ = false;
  detail_scroll_drag_ = false;
  ++ui_rev_;
}

void GitLogView::scroll(double rows) {
  if (compare_mode_) {
    const double frh = detail_row_h();
    const double fvis = std::max(1.0, cmp_files_area_.h / frh);
    cmp_scroll_.wheel_by_rows(rows, lh_, frh, static_cast<int>(cmp_tree_.size()), fvis);
    return;
  }
  if (inside_rc(files_area_, last_x_, last_y_)) {
    const double frh = detail_row_h();
    const double fvis = std::max(1.0, files_area_.h / frh);
    files_scroll_.wheel_by_rows(rows, lh_, frh, static_cast<int>(detail_tree_.size()), fvis);
    return;
  }
  const double rh = row_h();
  const double vis = std::max(1.0, list_area_.h / rh);
  list_scroll_.wheel_by_rows(rows, lh_, rh, static_cast<int>(filtered_.size()), vis);
}

}  // namespace ui
