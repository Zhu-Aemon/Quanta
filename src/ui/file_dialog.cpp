#include "ui/file_dialog.h"

#include <algorithm>

#include "core/file.h"
#include "core/text.h"
#include "core/vfs.h"
#include "ui/clipboard.h"

namespace ui {

namespace {

constexpr double kBoxW = 760;
constexpr double kBoxH = 520;
constexpr double kRowH = 22;
constexpr double kPad = 14;
constexpr double kTitleH = 34;
constexpr double kPathH = 26;
constexpr double kFooterH = 52;

double baseline_in(double top, double h, double lh, double asc) { return top + (h - lh) / 2 + asc; }

bool inside(const Rect& r, double x, double y) {
  return x >= r.x && x <= r.right() && y >= r.y && y <= r.bottom();
}

std::string normalize_name(const std::string& s) {
  std::string out = s;
  while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) out.pop_back();
  return out;
}

}  // namespace

core::Vfs& FileDialog::vfs_ref() const { return vfs_ ? *vfs_ : core::local_vfs(); }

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
  core::Vfs& v = vfs_ref();
  std::string dir = v.normalize_path(start.empty() ? v.home_dir() : start);
  const core::FileStat st = v.stat(dir);
  if (st.exists && !st.is_dir) dir = v.parent_path(dir);
  if (dir.empty()) dir = v.home_dir();
  cwd_ = std::move(dir);
  reload();
}

void FileDialog::reload() {
  entries_.clear();
  entries_.push_back(Entry{"..", true});
  std::vector<Entry> dirs;
  std::vector<Entry> files;
  core::Vfs& v = vfs_ref();
  const core::FileStat st = v.stat(cwd_);
  if (!st.exists || !st.is_dir) {
    error_ = "打不开目录: " + cwd_;
  } else {
    for (const core::DirEntry& e : v.list_dir(cwd_)) {
      if (!e.name.empty()) (e.dir ? dirs : files).push_back(Entry{e.name, e.dir});
    }
  }
  const auto by_name = [](const Entry& a, const Entry& b) { return a.name < b.name; };
  std::sort(dirs.begin(), dirs.end(), by_name);
  std::sort(files.begin(), files.end(), by_name);
  for (const Entry& e : dirs) entries_.push_back(e);
  for (const Entry& e : files) entries_.push_back(e);
  sel_ = 0;
  scroll_ = 0;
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
  const double box_w = std::min(kBoxW, std::max(0.0, static_cast<double>(win_w)));
  const double box_h = std::min(kBoxH, std::max(0.0, static_cast<double>(win_h)));
  const double x = std::max(0.0, (win_w - box_w) / 2);
  const double y = std::max(0.0, (win_h - box_h) / 2);
  box_ = Rect{x, y, box_w, box_h};
  const double path_y = y + kTitleH;
  list_ = Rect{x + kPad, path_y + kPathH + 6, std::max(0.0, box_w - kPad * 2),
               std::max(0.0, box_h - kTitleH - kPathH - 6 - kFooterH)};
  rows_ = std::max(1, static_cast<int>(list_.h / kRowH));
  input_ = Rect{x + kPad, box_.bottom() - kFooterH + 12,
                std::max(0.0, box_w - kPad * 2 - 232), 26};
  ok_ = Rect{box_.right() - kPad - 100, input_.y, 100, 26};
  cancel_ = Rect{box_.right() - kPad - 212, input_.y, 100, 26};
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
  layout(win_w, win_h);
  lh_ = p.line_height();
  asc_ = p.ascent();
  adv_ = p.advance();
  adv_wide_ = p.text_width("中");

  p.fill(Rect{0, 0, static_cast<double>(win_w), static_cast<double>(win_h)}, Color::hex(0x000000, 0.45));
  p.fill(Rect{box_.x + 4, box_.y + 6, box_.w, box_.h}, Color::hex(0x000000, 0.30));
  p.fill(box_, t.panel);
  p.frame(box_, t.border, 1);

  const double title_base = baseline_in(box_.y, kTitleH, lh_, asc_);
  const char* title = mode_ == FileMode::Save ? "另存为"
                      : mode_ == FileMode::Folder ? "打开文件夹"
                                                  : "打开文件";
  p.text(box_.x + kPad, title_base, title, t.text_primary);
  if (!error_.empty())
    p.text(box_.right() - kPad - p.text_width(error_), title_base, error_, Color::hex(0xDC322F));

  const double path_base = baseline_in(box_.y + kTitleH, kPathH, lh_, asc_);
  p.save();
  p.clip(Rect{box_.x + kPad, box_.y + kTitleH, box_.w - kPad * 2, kPathH});
  p.text(box_.x + kPad, path_base, cwd_, t.text_secondary);
  p.restore();

  p.fill(list_, t.window);
  p.frame(list_, t.hairline, 1);
  p.save();
  p.clip(Rect{list_.x + 1, list_.y + 1, list_.w - 2, list_.h - 2});
  for (int i = 0; i < rows_; ++i) {
    const int idx = scroll_ + i;
    if (idx >= static_cast<int>(entries_.size())) break;
    const Entry& e = entries_[static_cast<size_t>(idx)];
    const Rect r{list_.x + 1, list_.y + 1 + i * kRowH, list_.w - 2, kRowH};
    if (idx == sel_) p.fill(r, t.selection);
    else if (idx == last_click_row_) p.fill(r, t.hover);
    const std::string label = e.dir ? e.name + "/" : e.name;
    p.text(r.x + 8, baseline_in(r.y, kRowH, lh_, asc_), label, e.dir ? t.accent : t.text_primary);
  }
  p.restore();

  p.fill(input_, t.elevated);
  p.frame(input_, t.border, 1);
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
  p.text(text_x, baseline_in(input_.y, input_.h, lh_, asc_), typed_, t.text_primary);
  p.fill(Rect{text_x + caret_offset, input_.y + 4, 1.5, input_.h - 8}, t.accent);
  p.restore();

  p.fill(ok_, t.accent);
  const std::string ok_label = mode_ == FileMode::Save ? "保存"
                               : mode_ == FileMode::Folder ? "选择"
                                                          : "打开";
  p.text(ok_.x + (ok_.w - p.text_width(ok_label)) / 2, baseline_in(ok_.y, ok_.h, lh_, asc_), ok_label,
         Color::hex(0x002B36));
  p.fill(cancel_, t.elevated);
  p.frame(cancel_, t.border, 1);
  p.text(cancel_.x + (cancel_.w - p.text_width("取消")) / 2, baseline_in(cancel_.y, cancel_.h, lh_, asc_),
         "取消", t.text_primary);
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
  if (sel_ < scroll_) scroll_ = sel_;
  if (sel_ >= scroll_ + rows_) scroll_ = sel_ - rows_ + 1;
  scroll_ = std::max(0, scroll_);
}

void FileDialog::scroll(double rows) {
  if (!active_) return;
  const int max_scroll = std::max(0, static_cast<int>(entries_.size()) - rows_);
  scroll_ = std::clamp(scroll_ + static_cast<int>(rows), 0, max_scroll);
}

void FileDialog::confirm() {
  if (!active_) return;
  core::Vfs& v = vfs_ref();
  if (mode_ == FileMode::Folder) {
    std::string dir;
    if (!typed_.empty()) {
      dir = v.normalize_path(normalize_name(typed_), cwd_);
    } else if (sel_ > 0 && sel_ < static_cast<int>(entries_.size())) {
      const Entry& e = entries_[static_cast<size_t>(sel_)];
      dir = v.join_path(cwd_, e.name);
    } else {
      dir = cwd_;  // 没选或停在 “..” 上：直接要当前目录，否则没法选 home 这种起点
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
  }
  if (target.empty()) return;

  if (mode_ == FileMode::Open) {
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
  if (y < list_.y + 1 || y >= list_.bottom() - 1) return -1;
  const int row = static_cast<int>((y - list_.y - 1) / kRowH);
  if (row < 0 || row >= rows_) return -1;
  const int idx = scroll_ + row;
  return idx < static_cast<int>(entries_.size()) ? idx : -1;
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
  if (input_dragging_) {
    move_cursor(offset_at(x), true);
    last_click_row_ = -1;
    return;
  }
  if (!inside(list_, x, y)) last_click_row_ = -1;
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
