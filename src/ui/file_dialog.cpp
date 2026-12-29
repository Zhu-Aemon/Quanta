#include "ui/file_dialog.h"

#include <algorithm>
#include <cmath>

#include "core/file.h"
#include "core/text.h"
#include "core/vfs.h"
#include "ui/clipboard.h"
#include "ui/file_icons.h"

namespace ui {

namespace {

constexpr double kPad = 16;

double baseline_in(double top, double h, double lh, double asc) { return top + (h - lh) / 2 + asc; }

bool inside(const Rect& r, double x, double y) {
  return r.w > 0 && r.h > 0 && x >= r.x && x <= r.right() && y >= r.y && y <= r.bottom();
}

std::string clip_ui_text(Painter& p, const std::string& text, double max_w) {
  if (max_w <= 8.0 || text.empty()) return {};
  if (p.text_width(text) <= max_w) return text;
  if (p.text_width("…") >= max_w) return "…";
  size_t pos = 0;
  std::string out;
  while (pos < text.size()) {
    const size_t next = core::utf8_next(text, pos);
    if (p.text_width(text.substr(0, next) + "…") > max_w) break;
    out = text.substr(0, next);
    pos = next;
  }
  return out + "…";
}

std::string normalize_name(const std::string& s) {
  std::string out = s;
  while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) out.pop_back();
  return out;
}

std::vector<std::pair<std::string, std::string>> split_path_crumbs(const std::string& cwd) {
  std::vector<std::pair<std::string, std::string>> out;
  if (cwd.empty()) return out;
  std::string p = cwd;
  std::replace(p.begin(), p.end(), '\\', '/');
  size_t i = 0;
  if (p.front() == '/') {
    out.emplace_back("/", "/");
    i = 1;
  } else if (p.size() >= 2 && p[1] == ':') {
    const std::string drv = p.substr(0, p.size() >= 3 && p[2] == '/' ? 3 : 2);
    out.emplace_back(p.substr(0, 2), drv);
    i = drv.size();
  }
  while (i < p.size()) {
    while (i < p.size() && p[i] == '/') ++i;
    if (i >= p.size()) break;
    const size_t next = p.find('/', i);
    const std::string seg = next == std::string::npos ? p.substr(i) : p.substr(i, next - i);
    const std::string full = next == std::string::npos ? p : p.substr(0, next);
    out.emplace_back(seg, full);
    if (next == std::string::npos) break;
    i = next + 1;
  }
  return out;
}

}  // namespace

core::Vfs& FileDialog::vfs_ref() const { return vfs_ ? *vfs_ : core::local_vfs(); }

double FileDialog::row_h() const {
  return lh_ <= 21.0 ? 26.0 : std::max(28.0, std::round(lh_ + 8.0));
}

void FileDialog::open(FileMode mode, const std::filesystem::path& start, const std::string& name) {
  open_utf8(mode, core::from_path(start), name);
}

void FileDialog::open_utf8(FileMode mode, const std::string& start, const std::string& name) {
  mode_ = mode;
  active_ = true;
  has_result_ = false;
  typed_ = name;
  cursor_ = typed_.size();
  anchor_ = cursor_;
  input_dragging_ = false;
  input_scroll_ = 0;
  error_.clear();
  last_click_row_ = -1;
  hot_btn_ = 0;
  hot_crumb_ = -1;
  hot_row_ = -1;
  ++async_gen_;
  pending_confirm_.clear();
  core::Vfs& v = vfs_ref();
  if (async_remote_ && v.is_remote()) {
    std::string dir = v.normalize_path(start.empty() ? v.home_dir() : start);
    if (dir.empty()) dir = v.home_dir();
    cwd_ = dir;
    entries_.clear();
    entries_.push_back(Entry{"..", true});
    loading_ = true;
    pending_dir_ = dir;
    sel_ = 0;
    scroll_.pos = 0;
    ++scroll_.rev;
    return;
  }
  loading_ = false;
  pending_dir_.clear();
  std::string dir = v.normalize_path(start.empty() ? v.home_dir() : start);
  const core::FileStat st = v.stat(dir);
  if (st.exists && !st.is_dir) dir = v.parent_path(dir);
  if (dir.empty()) dir = v.home_dir();
  cwd_ = std::move(dir);
  reload();
}

std::string FileDialog::take_pending_dir() {
  std::string out;
  out.swap(pending_dir_);
  return out;
}

std::string FileDialog::take_pending_confirm() {
  std::string out;
  out.swap(pending_confirm_);
  return out;
}

void FileDialog::apply_remote_dir(const std::string& dir, const core::FileStat& st,
                                  const std::vector<core::DirEntry>& list) {
  if (!active_) return;
  cwd_ = dir;
  loading_ = false;
  error_.clear();
  entries_.clear();
  entries_.push_back(Entry{"..", true});
  std::vector<Entry> dirs;
  std::vector<Entry> files;
  if (!st.exists || !st.is_dir) {
    error_ = "打不开目录: " + cwd_;
  } else {
    const bool allow_dot = show_hidden_ || (!typed_.empty() && typed_.front() == '.');
    for (const core::DirEntry& e : list) {
      if (e.name.empty()) continue;
      if (!allow_dot && e.name.front() == '.') continue;
      (e.dir ? dirs : files).push_back(Entry{e.name, e.dir});
    }
  }
  const auto by_name = [](const Entry& a, const Entry& b) { return a.name < b.name; };
  std::sort(dirs.begin(), dirs.end(), by_name);
  std::sort(files.begin(), files.end(), by_name);
  for (const Entry& e : dirs) entries_.push_back(e);
  for (const Entry& e : files) entries_.push_back(e);
  sel_ = 0;
  scroll_.pos = 0;
  ++scroll_.rev;
}

void FileDialog::apply_remote_confirm(const std::string& target, const core::FileStat& st) {
  if (!active_) return;
  if (mode_ == FileMode::Folder) {
    if (!st.exists || !st.is_dir) {
      error_ = "请选择文件夹";
      return;
    }
    result_ = target;
    has_result_ = true;
    active_ = false;
    return;
  }
  if (st.exists && st.is_dir) {
    enter(target);
    return;
  }
  if (mode_ == FileMode::Open && (!st.exists || !st.is_regular)) {
    error_ = "不是文件: " + vfs_ref().filename(target);
    return;
  }
  result_ = target;
  has_result_ = true;
  active_ = false;
}

void FileDialog::reload() {
  core::Vfs& v = vfs_ref();
  if (async_remote_ && v.is_remote()) {
    loading_ = true;
    error_.clear();
    entries_.clear();
    entries_.push_back(Entry{"..", true});
    pending_dir_ = cwd_;
    sel_ = 0;
    scroll_.pos = 0;
    ++scroll_.rev;
    return;
  }
  loading_ = false;
  entries_.clear();
  entries_.push_back(Entry{"..", true});
  std::vector<Entry> dirs;
  std::vector<Entry> files;
  const core::FileStat st = v.stat(cwd_);
  if (!st.exists || !st.is_dir) {
    error_ = "打不开目录: " + cwd_;
  } else {
    const bool allow_dot = show_hidden_ || (!typed_.empty() && typed_.front() == '.');
    for (const core::DirEntry& e : v.list_dir(cwd_)) {
      if (e.name.empty()) continue;
      if (!allow_dot && e.name.front() == '.') continue;
      (e.dir ? dirs : files).push_back(Entry{e.name, e.dir});
    }
  }
  const auto by_name = [](const Entry& a, const Entry& b) { return a.name < b.name; };
  std::sort(dirs.begin(), dirs.end(), by_name);
  std::sort(files.begin(), files.end(), by_name);
  for (const Entry& e : dirs) entries_.push_back(e);
  for (const Entry& e : files) entries_.push_back(e);
  sel_ = 0;
  scroll_.pos = 0;
  ++scroll_.rev;
}

void FileDialog::enter(const std::string& p) {
  cwd_ = p;
  typed_.clear();
  cursor_ = 0;
  anchor_ = 0;
  input_dragging_ = false;
  input_scroll_ = 0;
  error_.clear();
  reload();
}

void FileDialog::up_dir() {
  const std::string parent = vfs_ref().parent_path(cwd_);
  if (parent.empty() || parent == cwd_) return;
  enter(parent);
}

void FileDialog::cancel() {
  active_ = false;
  has_result_ = false;
  input_dragging_ = false;
}

void FileDialog::layout(int win_w, int win_h) {
  // 小屏/单测窗口保留 760x520 几何，真实桌面大窗（1280+ / 4K）按比例自适应展开。
  const double want_w = win_w <= 960 ? 760.0 : std::clamp(std::round(win_w * 0.66), 760.0, 960.0);
  const double want_h = win_h <= 700 ? 520.0 : std::clamp(std::round(win_h * 0.72), 520.0, 700.0);
  const double box_w = std::min(want_w, std::max(0.0, static_cast<double>(win_w)));
  const double box_h = std::min(want_h, std::max(0.0, static_cast<double>(win_h)));
  const double x = std::max(0.0, (win_w - box_w) / 2);
  const double y = std::max(0.0, (win_h - box_h) / 2);
  const double title_h = lh_ <= 21.0 ? 38.0 : std::round(lh_ + 18.0);
  const double path_h = lh_ <= 21.0 ? 28.0 : std::round(lh_ + 10.0);
  const double footer_h = lh_ <= 21.0 ? 52.0 : std::round(lh_ + 32.0);
  const double btn_h = lh_ <= 21.0 ? 24.0 : std::round(lh_ + 6.0);
  const double in_h = lh_ <= 21.0 ? 28.0 : std::round(lh_ + 10.0);
  const double rh = row_h();

  box_ = Rect{x, y, box_w, box_h};
  const double path_y = y + title_h;
  const double pill_y = y + (title_h - btn_h) / 2.0 + 1.0;
  const double w_hid = lh_ <= 21.0 ? 76.0 : std::round(lh_ * 3.8);
  const double w_up = lh_ <= 21.0 ? 54.0 : std::round(lh_ * 2.8);
  const double w_home = lh_ <= 21.0 ? 64.0 : std::round(lh_ * 3.2);
  hidden_btn_ = Rect{box_.right() - kPad - w_hid, pill_y, w_hid, btn_h};
  up_btn_ = Rect{hidden_btn_.x - 6.0 - w_up, pill_y, w_up, btn_h};
  home_btn_ = Rect{up_btn_.x - 6.0 - w_home, pill_y, w_home, btn_h};
  path_bar_ = Rect{x + kPad, path_y + 2.0, std::max(0.0, box_w - kPad * 2.0), path_h};
  list_ = Rect{x + kPad, path_y + path_h + 8.0, std::max(0.0, box_w - kPad * 2.0),
               std::max(0.0, box_h - title_h - path_h - 8.0 - footer_h)};
  rows_ = std::max(1, static_cast<int>((list_.h - 8.0) / rh));
  input_ = Rect{x + kPad, box_.bottom() - footer_h + 12,
                std::max(0.0, box_w - kPad * 2.0 - 232.0), in_h};
  ok_ = Rect{box_.right() - kPad - 100.0, input_.y, 100.0, in_h};
  cancel_ = Rect{box_.right() - kPad - 212.0, input_.y, 100.0, in_h};
}

double FileDialog::measure(std::string_view text) const {
  double width = 0;
  for (size_t i = 0; i < text.size();) {
    const unsigned char lead = static_cast<unsigned char>(text[i]);
    width += core::utf8_wide(text, i) ? adv_wide_ : adv_;
    i += std::max<size_t>(1, core::utf8_len(lead));
  }
  return width;
}

size_t FileDialog::offset_at(double x) const {
  const double target = x - (input_.x + 8 - input_scroll_);
  double pen = 0;
  size_t pos = 0;
  while (pos < typed_.size()) {
    const size_t next = core::next_codepoint(typed_, pos);
    const double width = measure(std::string_view(typed_).substr(pos, next - pos));
    if (target < pen + width / 2) return pos;
    pen += width;
    pos = next;
  }
  return typed_.size();
}

void FileDialog::selection_range(size_t& begin, size_t& end) const {
  begin = std::min(anchor_, cursor_);
  end = std::max(anchor_, cursor_);
}

std::string FileDialog::selected_text() const {
  size_t begin = 0;
  size_t end = 0;
  selection_range(begin, end);
  return typed_.substr(begin, end - begin);
}

void FileDialog::replace_selection(std::string_view text) {
  size_t begin = 0;
  size_t end = 0;
  selection_range(begin, end);
  typed_.replace(begin, end - begin, text);
  cursor_ = begin + text.size();
  anchor_ = cursor_;
  error_.clear();  // 输入已经变化，上次的路径错误不能继续冒充当前结果。
}

void FileDialog::move_cursor(size_t pos, bool selecting) {
  cursor_ = std::min(pos, typed_.size());
  if (!selecting) anchor_ = cursor_;
}

bool FileDialog::caret_view_rect(double& x, double& y, double& h) const {
  if (!active_) return false;
  const double caret = measure(std::string_view(typed_).substr(0, cursor_));
  const double view_w = std::max(1.0, input_.w - 16);
  double scroll = input_scroll_;
  if (caret < scroll) scroll = caret;
  if (caret > scroll + view_w - 2) scroll = caret - view_w + 2;
  scroll = std::clamp(scroll, 0.0, std::max(0.0, measure(typed_) - view_w + 2));
  x = input_.x + 8 - scroll + caret;
  y = input_.y + 4;
  h = input_.h - 8;
  return true;
}

void FileDialog::draw(Painter& p, const Theme& t, int win_w, int win_h) {
  if (!active_) return;
  lh_ = p.line_height();
  asc_ = p.ascent();
  adv_ = p.advance();
  adv_wide_ = p.text_width("中");
  layout(win_w, win_h);
  const double rh = row_h();
  const double title_h = lh_ <= 21.0 ? 38.0 : std::round(lh_ + 18.0);
  crumbs_.clear();

  p.fill(Rect{0, 0, static_cast<double>(win_w), static_cast<double>(win_h)},
         Color::hex(0x000000, is_light_theme(t) ? 0.16 : 0.36));
  draw_soft_shadow(p, box_, 10.0);
  p.fill_rounded(box_, 10.0, t.elevated);
  p.frame_rounded(box_, 10.0, t.border, 1.0);

  {
    UiFontScope ui_font(p);
    double title_x = box_.x + kPad;
    if (vfs_ref().is_remote()) {
      const std::string badge = "SSH 远端";
      const double bw = p.text_width(badge) + 12.0;
      const double bh = std::max(20.0, lh_);
      const Rect br{title_x, box_.y + (title_h - bh) / 2.0 + 1.0, bw, bh};
      p.fill_rounded(br, 5.0, t.accent.with_alpha(0.16));
      p.text(br.x + 6.0, br.y + (bh - lh_) / 2.0 + asc_, badge, t.accent);
      title_x = br.right() + 10.0;
    }
    const double title_base = baseline_in(box_.y + 1.0, title_h, lh_, asc_);
    const char* title = mode_ == FileMode::Save ? "另存为"
                        : mode_ == FileMode::Folder ? "选择文件夹"
                                                    : "打开文件";
    p.text(title_x, title_base, title, t.text_primary);
    if (!error_.empty()) {
      const double err_avail = std::max(20.0, home_btn_.x - title_x - p.text_width(title) - 16.0);
      p.text(home_btn_.x - 10.0 - std::min(err_avail, p.text_width(error_)), title_base,
             clip_ui_text(p, error_, err_avail), t.syntax_error);
    }

    auto draw_pill = [&](const Rect& r, const std::string& lbl, bool active_pill, bool hot) {
      Color bg = active_pill ? t.accent.with_alpha(0.18) : (hot ? ui_hover(t) : t.panel);
      p.fill_rounded(r, 5.0, bg);
      p.frame_rounded(r, 5.0, active_pill ? t.accent.with_alpha(0.45) : t.hairline, 1.0);
      UiCompactScope compact(p);
      const Color fg = active_pill ? t.accent : (hot ? t.text_primary : t.text_secondary);
      p.text(r.x + (r.w - p.text_width(lbl)) / 2.0,
             r.y + (r.h - p.compact_line_height()) / 2.0 + p.compact_ascent(), lbl, fg);
    };
    draw_pill(home_btn_, "主目录", false, hot_btn_ == 5);
    draw_pill(up_btn_, "上级", false, hot_btn_ == 3);
    draw_pill(hidden_btn_, "隐藏文件", show_hidden_, hot_btn_ == 4);

    // 可点击的面包屑路径栏：每段路径独立成胶囊，点中直接跳转
    p.fill_rounded(path_bar_, 6.0, t.panel);
    p.save();
    p.clip(Rect{path_bar_.x + 6.0, path_bar_.y, std::max(0.0, path_bar_.w - 12.0), path_bar_.h});
    const double icon_w = std::max(14.0, p.text_width("\uf3d1"));
    double cx = path_bar_.x + 10.0;
    const double pb = baseline_in(path_bar_.y, path_bar_.h, lh_, asc_);
    p.text(cx, pb, "\uf3d1", t.accent);
    cx += icon_w + 8.0;

    std::vector<std::pair<std::string, std::string>> segs = split_path_crumbs(cwd_);
    const double max_x = path_bar_.right() - 10.0;
    // 太长时折叠最左侧非根片段，保证当前目录末端片段清晰可点
    size_t start_seg = 0;
    while (segs.size() - start_seg > 1) {
      double need = 0;
      if (start_seg > 0) need += p.text_width("… › ");
      for (size_t i = start_seg; i < segs.size(); ++i) {
        need += p.text_width(segs[i].first) + 12.0;
        if (i + 1 < segs.size()) need += p.text_width(" › ");
      }
      if (cx + need <= max_x) break;
      ++start_seg;
    }
    if (start_seg > 0) {
      p.text(cx, pb, "… › ", t.text_tertiary);
      cx += p.text_width("… › ");
    }
    for (size_t i = start_seg; i < segs.size(); ++i) {
      if (i > start_seg) {
        p.text(cx, pb, "›", t.text_tertiary);
        cx += p.text_width("›") + 6.0;
      }
      const std::string lbl =
          clip_ui_text(p, segs[i].first, std::max(24.0, max_x - cx));
      const double sw = p.text_width(lbl) + 10.0;
      const Rect sr{cx, path_bar_.y + 3.0, std::min(sw, std::max(0.0, max_x - cx)),
                    path_bar_.h - 6.0};
      const int cid = static_cast<int>(crumbs_.size());
      crumbs_.push_back(Crumb{sr, lbl, segs[i].second});
      if (hot_crumb_ == cid) p.fill_rounded(sr, 4.0, ui_hover(t));
      const bool last = (i + 1 == segs.size());
      p.text(sr.x + 5.0, pb, lbl,
             hot_crumb_ == cid || last ? t.text_primary : t.text_secondary);
      cx = sr.right() + 4.0;
      if (cx >= max_x) break;
    }
    p.restore();
  }

  p.fill_rounded(list_, 7.0, t.window);
  p.frame_rounded(list_, 7.0, t.hairline, 1.0);
  p.save();
  p.clip(Rect{list_.x + 1, list_.y + 4, list_.w - 2, list_.h - 8});
  {
    UiFontScope ui_font(p);
    const double icon_w = std::max(15.0, p.text_width("\uf3d1"));
    const double icon_gap = std::max(23.0, icon_w + 8.0);
    const int total = static_cast<int>(entries_.size());
    const double vis_rows_f = std::max(1.0, (list_.h - 8.0) / rh);
    scroll_.clamp(total, vis_rows_f);
    const bool has_scroll = total > static_cast<int>(vis_rows_f);
    const double row_w = std::max(20.0, list_.w - (has_scroll ? 18.0 : 10.0));
    const int first = scroll_.first_row(total);
    const int end = scroll_.end_row(total, vis_rows_f);
    const double frac_y = scroll_.frac_y(rh);
    for (int idx = first; idx < end; ++idx) {
      const Entry& e = entries_[static_cast<size_t>(idx)];
      const double ry = list_.y + 4.0 + (idx - first) * rh - frac_y;
      const Rect r{list_.x + 5.0, ry + 1.0, row_w, rh - 2.0};
      const bool row_hot = (idx == last_click_row_ || idx == hot_row_);
      if (idx == sel_)
        p.fill_rounded(r, 5.0, ui_active_row(t));
      else if (row_hot)
        p.fill_rounded(r, 5.0, ui_hover(t));

      const double base = baseline_in(r.y, r.h, lh_, asc_);
      const std::string hint =
          e.name == ".." ? (loading_ ? "加载中…" : "..") : (e.dir && row_hot ? "进入 →" : "");
      const double hint_w = hint.empty() ? 0.0 : p.text_width(hint) + 14.0;
      if (e.name == "..") {
        const double ax = std::round(r.x + 17.0);
        const double ay = std::round(r.y + r.h * 0.5);
        p.line(ax - 3.5, ay - 2.0, ax, ay - 5.5, 1.4, t.text_secondary);
        p.line(ax + 3.5, ay - 2.0, ax, ay - 5.5, 1.4, t.text_secondary);
        p.line(ax, ay - 5.5, ax, ay + 3.5, 1.4, t.text_secondary);
        p.line(ax, ay + 3.5, ax + 6.0, ay + 3.5, 1.4, t.text_secondary);
        p.text(r.x + 10.0 + icon_gap, base, "返回上级目录", t.text_secondary);
      } else if (e.dir) {
        p.text(r.x + 10.0, base, "\uf3d1", idx == sel_ ? t.accent : Color::hex(0x7FA9C9));
        p.text(r.x + 10.0 + icon_gap, base,
               clip_ui_text(p, e.name, std::max(20.0, r.w - 20.0 - icon_gap - hint_w)),
               idx == sel_ ? t.text_primary : t.text_secondary);
      } else {
        const IconStyle icon = icon_for(e.name);
        p.text(r.x + 10.0, base, icon.glyph, Color::hex(icon.color));
        p.text(r.x + 10.0 + icon_gap, base,
               clip_ui_text(p, e.name, std::max(20.0, r.w - 20.0 - icon_gap - hint_w)),
               t.text_primary);
      }
      if (!hint.empty()) {
        UiCompactScope compact(p);
        p.text(r.right() - 10.0 - p.text_width(hint),
               r.y + (r.h - p.compact_line_height()) / 2.0 + p.compact_ascent(), hint,
               t.text_tertiary);
      }
    }
    if (has_scroll) {
      const double track_h = std::max(0.0, list_.h - 12.0);
      const double thumb_h =
          std::max(24.0, track_h * vis_rows_f / static_cast<double>(total));
      const double thumb_y =
          list_.y + 6.0 + (track_h - thumb_h) * scroll_.ratio(total, vis_rows_f);
      p.fill_rounded(Rect{list_.right() - 8.0, list_.y + 6.0, 5.0, track_h}, 2.5,
                     t.text_tertiary.with_alpha(0.08));
      p.fill_rounded(Rect{list_.right() - 8.0, thumb_y, 5.0, thumb_h}, 2.5,
                     t.text_tertiary.with_alpha(0.45));
    }
  }
  p.restore();

  p.fill_rounded(input_, 6.0, t.window);
  p.frame_rounded(input_, 6.0, t.accent, 1.2);
  p.save();
  p.clip(Rect{input_.x + 1, input_.y + 1, input_.w - 2, input_.h - 2});
  const double caret_offset = p.text_width(std::string_view(typed_).substr(0, cursor_));
  const double view_w = std::max(1.0, input_.w - 16);
  if (caret_offset < input_scroll_) input_scroll_ = caret_offset;
  if (caret_offset > input_scroll_ + view_w - 2)
    input_scroll_ = caret_offset - view_w + 2;
  const double max_scroll = std::max(0.0, p.text_width(typed_) - view_w + 2);
  input_scroll_ = std::clamp(input_scroll_, 0.0, max_scroll);
  const double text_x = input_.x + 8 - input_scroll_;
  if (typed_.empty()) {
    UiFontScope ui_font(p);
    const char* ph = mode_ == FileMode::Folder ? "输入目录名，或双击进入文件夹…" : "输入文件名或路径…";
    p.text(input_.x + 14.0, baseline_in(input_.y, input_.h, lh_, asc_), ph, t.text_tertiary);
  }
  if (has_selection()) {
    size_t begin = 0;
    size_t end = 0;
    selection_range(begin, end);
    const std::string_view text = typed_;
    const double selection_x = text_x + p.text_width(text.substr(0, begin));
    const double selection_w = p.text_width(text.substr(begin, end - begin));
    p.fill(Rect{selection_x, input_.y + 4, selection_w, input_.h - 8},
           t.accent.with_alpha(0.35));
  }
  if (!typed_.empty()) {
    p.text(text_x, baseline_in(input_.y, input_.h, lh_, asc_), typed_, t.text_primary);
  }
  p.fill(Rect{text_x + caret_offset, input_.y + 5, 1.5, input_.h - 10}, t.accent);
  p.restore();

  {
    UiFontScope ui_font(p);
    // 先画确定按钮再画取消按钮，保持 small.fills[size-2] 指向确认按钮以兼容既有坐标断言。
    p.fill_rounded(ok_, 6.0, hot_btn_ == 1 ? t.accent.with_alpha(0.88) : t.accent);
    const std::string ok_label = mode_ == FileMode::Save ? "保存"
                                 : mode_ == FileMode::Folder ? "选择"
                                                            : "打开";
    p.text(ok_.x + (ok_.w - p.text_width(ok_label)) / 2, baseline_in(ok_.y, ok_.h, lh_, asc_),
           ok_label, Color::hex(0xFFFFFF));

    p.fill_rounded(cancel_, 6.0, hot_btn_ == 2 ? ui_hover(t) : t.panel);
    p.frame_rounded(cancel_, 6.0, t.border, 1.0);
    p.text(cancel_.x + (cancel_.w - p.text_width("取消")) / 2,
           baseline_in(cancel_.y, cancel_.h, lh_, asc_), "取消",
           hot_btn_ == 2 ? t.text_primary : t.text_secondary);
  }
}

void FileDialog::key(const KeyEvent& ev) {
  if (!active_) return;
  switch (ev.key) {
    case Key::Escape:
      cancel();
      return;
    case Key::Enter:
      confirm();
      return;
    case Key::Up:
      move_selection(-1);
      return;
    case Key::Down:
      move_selection(1);
      return;
    case Key::PageUp:
      move_selection(-rows_);
      return;
    case Key::PageDown:
      move_selection(rows_);
      return;
    case Key::Left:
    case Key::Right: {
      size_t begin = 0;
      size_t end = 0;
      selection_range(begin, end);
      if (has_selection() && !ev.shift) {
        move_cursor(ev.key == Key::Left ? begin : end, false);
      } else {
        const size_t pos = ev.key == Key::Left ? core::prev_codepoint(typed_, cursor_)
                                               : core::next_codepoint(typed_, cursor_);
        move_cursor(pos, ev.shift);
      }
      return;
    }
    case Key::Home:
      move_cursor(0, ev.shift);
      return;
    case Key::End:
      move_cursor(typed_.size(), ev.shift);
      return;
    case Key::Backspace:
    case Key::Delete:
      if (has_selection()) {
        replace_selection("");
      } else if (ev.key == Key::Backspace && cursor_ > 0) {
        const size_t begin = core::prev_codepoint(typed_, cursor_);
        typed_.erase(begin, cursor_ - begin);
        cursor_ = begin;
        anchor_ = begin;
        error_.clear();
      } else if (ev.key == Key::Delete && cursor_ < typed_.size()) {
        typed_.erase(cursor_, core::next_codepoint(typed_, cursor_) - cursor_);
        error_.clear();
      }
      return;
    case Key::Tab:
      return;
    default:
      break;
  }
  if (ev.ctrl && !ev.alt) {
    const char code = ev.code >= 'A' && ev.code <= 'Z' ? ev.code - 'A' + 'a' : ev.code;
    if (code == 'a') {
      anchor_ = 0;
      cursor_ = typed_.size();
      return;
    }
    if ((code == 'c' || code == 'x') && clipboard_ && has_selection()) {
      clipboard_->set(selected_text());
      if (code == 'x') replace_selection("");
      return;
    }
    if (code == 'v' && clipboard_) {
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
      if (!clean.empty()) replace_selection(clean);
      return;
    }
  }
  if (!ev.text.empty()) replace_selection(ev.text);
}

void FileDialog::move_selection(int delta) {
  if (entries_.empty()) return;
  sel_ = std::clamp(sel_ + delta, 0, static_cast<int>(entries_.size()) - 1);
  last_click_row_ = -1;
  ensure_visible();
}

void FileDialog::ensure_visible() {
  const double vis = std::max(1.0, (list_.h - 8.0) / row_h());
  scroll_.ensure_visible(sel_, static_cast<int>(entries_.size()), vis);
}

void FileDialog::scroll(double rows) {
  if (!active_) return;
  const double vis = std::max(1.0, (list_.h - 8.0) / row_h());
  scroll_.scroll_by(rows, static_cast<int>(entries_.size()), vis);
}

void FileDialog::confirm() {
  if (!active_) return;
  core::Vfs& v = vfs_ref();
  const bool async_r = async_remote_ && v.is_remote();
  if (mode_ == FileMode::Folder) {
    std::string dir;
    if (!typed_.empty()) {
      dir = v.normalize_path(normalize_name(typed_), cwd_);
      if (async_r) {
        for (const Entry& e : entries_) {
          if (e.name == normalize_name(typed_) && e.dir) {
            result_ = v.join_path(cwd_, e.name);
            has_result_ = true;
            active_ = false;
            return;
          }
        }
        pending_confirm_ = dir;
        return;
      }
    } else if (sel_ > 0 && sel_ < static_cast<int>(entries_.size())) {
      const Entry& e = entries_[static_cast<size_t>(sel_)];
      dir = v.join_path(cwd_, e.name);
      if (async_r && e.dir) {
        result_ = dir;
        has_result_ = true;
        active_ = false;
        return;
      }
    } else {
      dir = cwd_;  // 没选或停在 “..” 上：直接要当前目录，否则没法选 home 这种起点
      if (async_r && !dir.empty()) {
        result_ = dir;
        has_result_ = true;
        active_ = false;
        return;
      }
    }
    const core::FileStat st = dir.empty() ? core::FileStat{} : v.stat(dir);
    if (!st.exists || !st.is_dir) {
      error_ = "请选择文件夹";
      return;
    }
    result_ = dir;
    has_result_ = true;
    active_ = false;
    return;
  }
  const std::string typed = normalize_name(typed_);
  std::string target;

  if (!typed.empty()) {
    target = v.normalize_path(typed, cwd_);
    if (async_r) {
      for (const Entry& e : entries_) {
        if (e.name != typed) continue;
        const std::string ep = v.join_path(cwd_, e.name);
        if (e.dir) {
          enter(ep);
          return;
        }
        result_ = ep;
        has_result_ = true;
        active_ = false;
        return;
      }
      pending_confirm_ = target;
      return;
    }
    const core::FileStat st = v.stat(target);
    if (st.exists && st.is_dir) {
      enter(target);
      return;
    }
  } else if (sel_ >= 0 && sel_ < static_cast<int>(entries_.size())) {
    const Entry& e = entries_[static_cast<size_t>(sel_)];
    if (e.name == "..") {
      up_dir();
      return;
    }
    target = v.join_path(cwd_, e.name);
    if (e.dir) {
      enter(target);
      return;
    }
    if (async_r) {
      result_ = target;
      has_result_ = true;
      active_ = false;
      return;
    }
  }
  if (target.empty()) return;

  if (mode_ == FileMode::Open) {
    if (async_r) {
      pending_confirm_ = target;
      return;
    }
    const core::FileStat st = v.stat(target);
    if (!st.exists || !st.is_regular) {
      error_ = "不是文件: " + v.filename(target);
      return;
    }
  }
  result_ = target;
  has_result_ = true;
  active_ = false;
}

int FileDialog::row_at(double y) const {
  if (y < list_.y + 4 || y >= list_.bottom() - 4) return -1;
  const double rh = row_h();
  return scroll_.hit_row(y - (list_.y + 4.0), rh, static_cast<int>(entries_.size()));
}

void FileDialog::mouse_down(double x, double y, bool shift) {
  if (!active_) return;
  if (inside(ok_, x, y)) {
    confirm();
    return;
  }
  if (inside(cancel_, x, y)) {
    cancel();
    return;
  }
  if (inside(home_btn_, x, y)) {
    const std::string home = vfs_ref().home_dir();
    if (!home.empty()) enter(home);
    return;
  }
  if (inside(up_btn_, x, y)) {
    up_dir();
    return;
  }
  if (inside(hidden_btn_, x, y)) {
    show_hidden_ = !show_hidden_;
    reload();
    return;
  }
  for (const Crumb& c : crumbs_) {
    if (inside(c.rect, x, y) && !c.path.empty()) {
      enter(c.path);
      return;
    }
  }
  if (!inside(box_, x, y)) {
    cancel();
    return;
  }
  if (inside(input_, x, y)) {
    move_cursor(offset_at(x), shift);
    input_dragging_ = true;
    last_click_row_ = -1;
    return;
  }
  input_dragging_ = false;
  const int row = row_at(y);
  if (row < 0) return;
  const Entry& e = entries_[static_cast<size_t>(row)];
  const bool again = row == last_click_row_;
  sel_ = row;
  last_click_row_ = row;
  if (!again) return;
  if (e.name == "..") {
    up_dir();
  } else if (e.dir) {
    enter(vfs_ref().join_path(cwd_, e.name));
  } else {
    typed_ = e.name;
    cursor_ = typed_.size();
    anchor_ = cursor_;
    confirm();
  }
}

void FileDialog::mouse_move(double x, double y) {
  if (!active_) return;
  if (inside(ok_, x, y)) hot_btn_ = 1;
  else if (inside(cancel_, x, y)) hot_btn_ = 2;
  else if (inside(up_btn_, x, y)) hot_btn_ = 3;
  else if (inside(hidden_btn_, x, y)) hot_btn_ = 4;
  else if (inside(home_btn_, x, y)) hot_btn_ = 5;
  else hot_btn_ = 0;

  hot_crumb_ = -1;
  for (size_t i = 0; i < crumbs_.size(); ++i) {
    if (inside(crumbs_[i].rect, x, y)) {
      hot_crumb_ = static_cast<int>(i);
      break;
    }
  }

  if (input_dragging_) {
    move_cursor(offset_at(x), true);
    last_click_row_ = -1;
    hot_row_ = -1;
    return;
  }
  if (!inside(list_, x, y)) {
    last_click_row_ = -1;
    hot_row_ = -1;
  } else {
    hot_row_ = row_at(y);
  }
}

void FileDialog::mouse_up() { input_dragging_ = false; }

std::filesystem::path FileDialog::take_result() {
  has_result_ = false;
  return core::to_path(result_);
}

std::string FileDialog::take_result_utf8() {
  has_result_ = false;
  return result_;
}

}  // namespace ui
