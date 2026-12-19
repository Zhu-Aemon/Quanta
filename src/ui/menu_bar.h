#pragma once

#include <functional>
#include <string>
#include <vector>

#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/retained.h"
#include "ui/theme.h"

namespace ui {

struct MenuEntry {
  std::string label;
  std::string accel;
  std::function<void()> run;
  bool separator = false;
  bool enabled = true;
  /// 分组标题：只读展示，不可点击/悬停/键盘选择；label 为空时按分隔线绘制。
  bool header = false;
  /// 仅命令面板可见：不出现在下拉里（不占高度/不可交互），但保留在 menus() 中。
  bool palette_only = false;
};

struct Menu {
  std::string title;
  std::vector<MenuEntry> entries;
};

/// 自绘菜单栏：点标题展开下拉，悬停高亮，点条目执行回调，Esc / 点别处关闭。
/// 几何尺寸在 draw() 里算并缓存，鼠标事件只查缓存，所以事件处理不依赖字体查询。
class MenuBar {
 public:
  static constexpr double kHeight = 30;
  double height() const { return height_; }

  void add(Menu m) { menus_.push_back(std::move(m)); }
  /// 命令面板要把所有菜单项摊平成一份命令清单。
  const std::vector<Menu>& menus() const { return menus_; }
  bool open() const { return open_ >= 0; }
  int hot_title() const { return hot_title_; }
  uint64_t revision() const {
    uint64_t h = rev_mix(0, static_cast<uint64_t>(open_ + 2));
    h = rev_mix(h, static_cast<uint64_t>(hot_title_ + 2));
    h = rev_mix(h, static_cast<uint64_t>(hot_entry_ + 2));
    h = rev_mix(h, static_cast<uint64_t>(first_ + 2));
    return h;
  }
  /// Alt+F / Alt+E 这类助记键：直接展开对应菜单。
  void open_index(int index);
  void close();

  void draw(Painter& p, const Theme& t, double width, double height);
  void mouse_move(double x, double y);
  void mouse_down(double x, double y);
  void key(const KeyEvent& ev);
  /// 滚轮在展开的下拉里滚动条目（菜单比窗口高时必须能滚到底）。
  void scroll(double rows);
  bool hit(double x, double y) const;

 private:
  struct Box {
    double x0 = 0, x1 = 0;
  };
  struct PopupEntry {
    Rect rect;
    size_t index = 0;
  };

  int title_at(double x) const;
  int entry_at(double x, double y) const;

  std::vector<Menu> menus_;
  std::vector<Box> titles_;
  std::vector<PopupEntry> popup_entries_;
  Rect popup_;
  double height_ = kHeight;
  double content_h_ = 0;
  int first_ = 0;       // 第一个可见条目（逐条滚，避免半行被裁掉）
  int max_first_ = 0;
  int open_ = -1;
  int hot_title_ = -1;
  int hot_entry_ = -1;
};

}  // namespace ui
