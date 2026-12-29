#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/scroll_model.h"
#include "ui/theme.h"

namespace core {
struct DirEntry;
struct FileStat;
class Vfs;
}

namespace ui {

class Clipboard;

enum class FileMode { Open, Save, Folder };

/// 自绘的打开/另存对话框：目录列表 + 文件名输入。
/// 经由 core::Vfs 枚举和校验路径，本地与远端 SSH 目录共用同一套字体与交互。
class FileDialog {
 public:
  void set_vfs(core::Vfs* vfs) { vfs_ = vfs; }
  void set_async_remote(bool on) { async_remote_ = on; }
  void open(FileMode mode, const std::filesystem::path& start, const std::string& name);
  void open_utf8(FileMode mode, const std::string& start, const std::string& name);
  std::string take_pending_dir();
  std::string take_pending_confirm();
  void apply_remote_dir(const std::string& dir, const core::FileStat& st,
                        const std::vector<core::DirEntry>& list);
  void apply_remote_confirm(const std::string& target, const core::FileStat& st);
  bool active() const { return active_; }
  bool hit_input(double x, double y) const {
    return active_ && input_.w > 0 && x >= input_.x && x <= input_.right() && y >= input_.y &&
           y <= input_.bottom();
  }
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
  std::string take_result_utf8();
  void clear_result() { has_result_ = false; }

 private:
  struct Entry {
    std::string name;
    bool dir = false;
  };
  struct Crumb {
    Rect rect;
    std::string label;
    std::string path;
  };

  core::Vfs& vfs_ref() const;
  double row_h() const;
  void layout(int win_w, int win_h);
  void reload();
  void enter(const std::string& p);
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
  bool show_hidden_ = false;
  bool async_remote_ = false;
  bool loading_ = false;
  std::string pending_dir_;
  std::string pending_confirm_;
  uint64_t async_gen_ = 0;
  int hot_btn_ = 0;    // 0=无, 1=确认, 2=取消, 3=上级, 4=隐藏文件, 5=主目录
  int hot_crumb_ = -1;
  int hot_row_ = -1;
  FileMode mode_ = FileMode::Open;
  core::Vfs* vfs_ = nullptr;
  Clipboard* clipboard_ = nullptr;
  std::string cwd_;
  std::string result_;
  std::vector<Entry> entries_;
  std::vector<Crumb> crumbs_;
  std::string typed_;
  size_t cursor_ = 0;
  size_t anchor_ = 0;
  double input_scroll_ = 0;
  std::string error_;
  int sel_ = 0;
  ScrollModel scroll_;
  int rows_ = 1;
  double adv_ = 8;
  double adv_wide_ = 16;
  double lh_ = 20;
  double asc_ = 14;

  Rect box_;
  Rect home_btn_;
  Rect up_btn_;
  Rect hidden_btn_;
  Rect path_bar_;
  Rect list_;
  Rect input_;
  Rect ok_;
  Rect cancel_;
  int last_click_row_ = -1;
};

}  // namespace ui
