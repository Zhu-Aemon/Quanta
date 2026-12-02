#pragma once

#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "core/document.h"
#include "ui/clipboard.h"
#include "ui/editor_view.h"
#include "ui/file_dialog.h"
#include "ui/find_bar.h"
#include "ui/keys.h"
#include "ui/menu_bar.h"
#include "ui/output_panel.h"
#include "ui/painter.h"
#include "ui/process_host.h"
#include "ui/sidebar.h"
#include "ui/theme.h"

namespace ui {

/// 一个窗口的完整界面：菜单栏 + 标签栏 + 编辑区 + 模态文件对话框。
/// 平台层只负责把事件翻译成这里的调用，UI 逻辑全在这层，方便加 win32/cocoa 后端。
class Workspace {
 public:
  explicit Workspace(const Theme& theme);
  ~Workspace();

  Workspace(const Workspace&) = delete;
  Workspace& operator=(const Workspace&) = delete;

  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void resize(int width, int height);
  void draw(Painter& p);

  void key(const KeyEvent& ev);
  void text(std::string_view s);
  void mouse_down(double x, double y, bool shift);
  void mouse_move(double x, double y);
  void mouse_up(double x, double y);
  void scroll(double rows);

  void open_path(const std::string& path);
  void open_or_focus(const std::string& path);
  void new_blank();

  void set_theme(const Theme& theme);
  void set_clipboard(Clipboard* clipboard) { clipboard_ = clipboard; }
  void set_process_host(ProcessHost* host) { proc_ = host; }

  /// 编译当前文件；run=true 时编译成功接着跑。
  void run_current(bool compile_only);
  void stop_process();
  bool process_running() const;
  int process_fd() const;
  bool poll_process();  // 有新输出或进程结束返回 true（需要重绘）
  void toggle_panel();
  std::string title() const;
  bool dirty() const;
  bool quit() const { return quit_; }

 private:
  struct Tab {
    std::unique_ptr<core::Document> doc;
    std::unique_ptr<EditorView> view;
    Rect box;
  };

  Tab* active();
  const Tab* active() const;
  void add_tab(core::Document doc);
  void close_active();
  void next_tab();
  void save_active();
  void show_open_dialog();
  void show_save_dialog();
  void consume_dialog_result();
  void build_menus();
  void copy_selection(bool cut);
  void paste_clipboard();
  void show_find(bool replace);
  void find_action(FindAction a);
  void refresh_find(bool move_caret);
  void find_step(int direction);
  void replace_current();
  void replace_all_find();
  void draw_tabs(Painter& p);
  void ensure_root(const std::string& hint);
  void toggle_sidebar();
  void tab_mouse_down(double x, double y);
  void editor_key(const KeyEvent& ev);
  void layout_views();

  const Theme* theme_;
  Clipboard* clipboard_ = nullptr;
  MenuBar menu_;
  FileDialog dialog_;
  FindBar find_;
  Sidebar sidebar_;
  OutputPanel panel_;
  ProcessHost* proc_ = nullptr;
  int last_exit_ = -2;
  bool root_set_ = false;
  double editor_x_ = 0;
  double last_x_ = -1;
  double last_y_ = -1;
  std::vector<size_t> find_hits_;
  size_t find_cur_ = static_cast<size_t>(-1);
  FileMode dialog_mode_ = FileMode::Open;

  std::vector<Tab> tabs_;
  int active_ = -1;
  int hot_tab_ = -1;
  Rect plus_;
  bool dragging_ = false;
  bool quit_ = false;

  int w_ = 0;
  int h_ = 0;
  double adv_ = 8;
  double adv_wide_ = 16;
  double lh_ = 20;
  double asc_ = 14;
};

}  // namespace ui
