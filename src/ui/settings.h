#pragma once

#include <string>
#include <vector>

#include "core/json.h"
#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/theme.h"
#include "ui/themes/themes.h"

namespace ui {

/// Ctrl+, 打开的设置浮层：主题、行号、缩进宽度。
class Settings {
 public:
  void open() { active_ = true; }
  void close() { active_ = false; }
  bool active() const { return active_; }

  void key(const KeyEvent& ev);
  void draw(Painter& p, const Theme& t, double w, double h);
  void mouse_down(double x, double y, double w, double h);
  void mouse_move(double x, double y);

  /// 从 .quanta/settings.json 读回来的值覆盖当前设置（不触发保存）。
  void load(const core::Json& j);
  /// 导出成 JSON，交给工作区写盘。
  core::Json save() const;

  /// 当前主题名（配置里存的就是这个稳定标识）。
  const std::string& theme() const { return theme_; }
  /// 主题命令切换时同步设置面板里的选中项。
  void set_theme(std::string name) { theme_ = std::move(name); }
  bool line_numbers() const { return numbers_; }
  int indent() const { return indent_; }
  void set_indent(int n) { indent_ = n; }
  int font_px() const { return font_px_; }
  void set_font_px(int px) { font_px_ = px < 12 ? 12 : (px > 32 ? 32 : px); }
  bool wrap() const { return wrap_; }
  bool auto_save() const { return auto_save_; }
  bool use_tabs() const { return use_tabs_; }
  double sidebar_width() const { return sidebar_w_; }
  void set_sidebar_width(double w) { sidebar_w_ = w; }
  /// 资源管理器里展开过的目录（跨会话记住）。
  const std::vector<std::string>& expanded() const { return expanded_; }
  void set_expanded(std::vector<std::string> v) { expanded_ = std::move(v); }
  /// 取走一次“有设置变了”的标记。
  bool take_changed() {
    const bool was = changed_;
    changed_ = false;
    return was;
  }

 private:
  static constexpr int kItems = 7;
  std::string value_text(int index) const;
  void cycle(int index, int dir);
  Rect panel(double w, double h) const;

  bool active_ = false;
  bool changed_ = false;
  std::string theme_ = default_theme_name();
  bool numbers_ = true;
  int indent_ = 4;
  int font_px_ = 15;
  bool wrap_ = false;
  bool auto_save_ = false;
  bool use_tabs_ = false;
  std::vector<std::string> expanded_;
  double sidebar_w_ = 240;
  int index_ = 0;
  int hot_ = -1;
};

}  // namespace ui
