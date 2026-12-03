#include "ui/file_dialog.h"

#include <algorithm>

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

void FileDialog::open(FileMode mode, const std::filesystem::path& start, const std::string& name) {
  mode_ = mode;
  active_ = true;
  has_result_ = false;
  typed_ = name;
  error_.clear();
  last_click_row_ = -1;
  std::error_code ec;
  std::filesystem::path dir = std::filesystem::absolute(start, ec);  // 相对路径统一成绝对，否则 cwd_ 会叠成 samples/samples
  if (ec) dir = start;
  if (!std::filesystem::is_directory(dir, ec)) dir = dir.parent_path();
  if (dir.empty()) dir = std::filesystem::current_path();
  cwd_ = dir;
  reload();
}

void FileDialog::reload() {
  entries_.clear();
  entries_.push_back(Entry{"..", true});
  std::vector<Entry> dirs;
  std::vector<Entry> files;
  std::error_code ec;
  std::filesystem::directory_iterator it(cwd_, ec);
  const std::filesystem::directory_iterator end;
  if (ec) {
    error_ = "打不开目录: " + cwd_.string();
  } else {
    while (it != end) {
      std::error_code entry_ec;
      const bool dir = it->is_directory(entry_ec);
      const std::string name = it->path().filename().string();
      if (!entry_ec && !name.empty()) (dir ? dirs : files).push_back(Entry{name, dir});
      it.increment(ec);
      if (ec) break;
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

void FileDialog::enter(const std::filesystem::path& p) {
  cwd_ = p;
  typed_.clear();
  error_.clear();
  reload();
}

void FileDialog::up_dir() {
  if (!cwd_.has_parent_path()) return;
  enter(cwd_.parent_path());
}

void FileDialog::cancel() {
  active_ = false;
  has_result_ = false;
}

void FileDialog::layout(int win_w, int win_h) {
  const double x = std::max(0.0, (win_w - kBoxW) / 2);
  const double y = std::max(0.0, (win_h - kBoxH) / 2);
  box_ = Rect{x, y, kBoxW, kBoxH};
  const double path_y = y + kTitleH;
  list_ = Rect{x + kPad, path_y + kPathH + 6, kBoxW - kPad * 2, kBoxH - kTitleH - kPathH - 6 - kFooterH};
  rows_ = std::max(1, static_cast<int>(list_.h / kRowH));
  input_ = Rect{x + kPad, box_.bottom() - kFooterH + 12, kBoxW - kPad * 2 - 232, 26};
  ok_ = Rect{box_.right() - kPad - 100, input_.y, 100, 26};
  cancel_ = Rect{box_.right() - kPad - 212, input_.y, 100, 26};
}

void FileDialog::draw(Painter& p, const Theme& t, int win_w, int win_h) {
  if (!active_) return;
  layout(win_w, win_h);
  lh_ = p.line_height();
  asc_ = p.ascent();
  adv_ = p.advance();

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
  p.text(box_.x + kPad, path_base, cwd_.string(), t.text_secondary);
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
  p.text(input_.x + 8, baseline_in(input_.y, input_.h, lh_, asc_), typed_, t.text_primary);
  const double caret_x = input_.x + 8 + p.text_width(typed_);
  p.fill(Rect{caret_x, input_.y + 4, 1.5, input_.h - 8}, t.accent);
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
    case Key::Home:
      sel_ = 0;
      ensure_visible();
      return;
    case Key::End:
      sel_ = static_cast<int>(entries_.size()) - 1;
      ensure_visible();
      return;
    case Key::Backspace:
      if (!typed_.empty()) typed_.pop_back();
      return;
    case Key::Tab:
      return;
    default:
      break;
  }
  if (!ev.text.empty()) typed_ += ev.text;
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
  if (mode_ == FileMode::Folder) {
    std::error_code fec;
    std::filesystem::path dir;
    if (!typed_.empty()) {
      const std::filesystem::path typed = normalize_name(typed_);
      dir = typed.is_absolute() ? typed : cwd_ / typed;
    } else if (sel_ > 0 && sel_ < static_cast<int>(entries_.size())) {
      const Entry& e = entries_[static_cast<size_t>(sel_)];
      dir = cwd_ / e.name;
    } else {
      dir = cwd_;  // 没选或停在 “..” 上：直接要当前目录，否则没法选 home 这种起点
    }
    if (dir.empty() || !std::filesystem::is_directory(dir, fec)) {
      error_ = "请选择文件夹";
      return;
    }
    result_ = dir;
    has_result_ = true;
    active_ = false;
    return;
  }
  const std::string typed = normalize_name(typed_);
  std::filesystem::path target;
  std::error_code ec;

  if (!typed.empty()) {
    target = std::filesystem::path(typed).is_absolute() ? std::filesystem::path(typed) : cwd_ / typed;
    if (std::filesystem::is_directory(target, ec)) {
      enter(target);
      return;
    }
  } else if (sel_ >= 0 && sel_ < static_cast<int>(entries_.size())) {
    const Entry& e = entries_[static_cast<size_t>(sel_)];
    if (e.name == "..") {
      up_dir();
      return;
    }
    target = cwd_ / e.name;
    if (e.dir) {
      enter(target);
      return;
    }
  }
  if (target.empty()) return;

  if (mode_ == FileMode::Open && !std::filesystem::is_regular_file(target, ec)) {
    error_ = "不是文件: " + target.filename().string();
    return;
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

void FileDialog::mouse_down(double x, double y) {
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
    enter(cwd_ / e.name);
  } else {
    typed_ = e.name;
    confirm();
  }
}

void FileDialog::mouse_move(double x, double y) {
  if (!active_) return;
  if (!inside(list_, x, y)) last_click_row_ = -1;
}

std::filesystem::path FileDialog::take_result() {
  has_result_ = false;
  return result_;
}

}  // namespace ui
