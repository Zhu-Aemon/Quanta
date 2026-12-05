#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/theme.h"

namespace ui {

class Clipboard;

enum class FileMode { Open, Save, Folder };

/// 自绘的打开/另存对话框：目录列表 + 文件名输入。
/// 不链 GTK，跨平台只靠 std::filesystem，和编辑器共用同一套字体与配色。
class FileDialog {
 public:
  void open(FileMode mode, const std::filesystem::path& start, const std::string& name);
  bool active() const { return active_; }
  void set_clipboard(Clipboard* clipboard) { clipboard_ = clipboard; }

  void draw(Painter& p, const Theme& t, int win_w, int win_h);
  void mouse_down(double x, double y, bool shift = false);
  void mouse_move(double x, double y);
  void mouse_up();
  void scroll(double rows);
  void key(const KeyEvent& ev);
  void cancel();
  bool caret_view_rect(double& x, double& y, double& h) const;

  bool has_result() const { return has_result_; }
  std::filesystem::path take_result();
  void clear_result() { has_result_ = false; }

 private:
  struct Entry {
    std::string name;
    bool dir = false;
  };

  void layout(int win_w, int win_h);
  void reload();
  void enter(const std::filesystem::path& p);
  void up_dir();
  void confirm();
  void move_selection(int delta);
  void ensure_visible();
  int row_at(double y) const;
  double measure(std::string_view text) const;
  size_t offset_at(double x) const;
  bool has_selection() const { return anchor_ != cursor_; }
  void selection_range(size_t& begin, size_t& end) const;
  std::string selected_text() const;
  void replace_selection(std::string_view text);
  void move_cursor(size_t pos, bool selecting);

  bool active_ = false;
  bool has_result_ = false;
  bool input_dragging_ = false;
  FileMode mode_ = FileMode::Open;
  Clipboard* clipboard_ = nullptr;
  std::filesystem::path cwd_;
  std::filesystem::path result_;
  std::vector<Entry> entries_;
  std::string typed_;
  size_t cursor_ = 0;
  size_t anchor_ = 0;
  double input_scroll_ = 0;
  std::string error_;
  int sel_ = 0;
  int scroll_ = 0;
  int rows_ = 1;
  double adv_ = 8;
  double adv_wide_ = 16;
  double lh_ = 20;
  double asc_ = 14;

  Rect box_;
  Rect list_;
  Rect input_;
  Rect ok_;
  Rect cancel_;
  int last_click_row_ = -1;
};

}  // namespace ui
