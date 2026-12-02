#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/theme.h"

namespace ui {

enum class FileMode { Open, Save, Folder };

/// 自绘的打开/另存对话框：目录列表 + 文件名输入。
/// 不链 GTK，跨平台只靠 std::filesystem，和编辑器共用同一套字体与配色。
class FileDialog {
 public:
  void open(FileMode mode, const std::filesystem::path& start, const std::string& name);
  bool active() const { return active_; }

  void draw(Painter& p, const Theme& t, int win_w, int win_h);
  void mouse_down(double x, double y);
  void mouse_move(double x, double y);
  void scroll(double rows);
  void key(const KeyEvent& ev);
  void cancel();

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

  bool active_ = false;
  bool has_result_ = false;
  FileMode mode_ = FileMode::Open;
  std::filesystem::path cwd_;
  std::filesystem::path result_;
  std::vector<Entry> entries_;
  std::string typed_;
  std::string error_;
  int sel_ = 0;
  int scroll_ = 0;
  int rows_ = 1;
  double adv_ = 8;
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
