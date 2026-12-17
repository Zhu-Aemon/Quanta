#pragma once

#include <string>
#include <vector>

#include "core/json.h"
#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/scroll_model.h"
#include "ui/theme.h"
#include "ui/themes/themes.h"

namespace ui {

/// Ctrl+, 打开的 VS Code 风格独立设置页：主题、行号、缩进、字号、换行与自动保存。
class Settings {
 public:
  void open() {
    if (!active_) {
      scroll_.pos = 0;
      hot_ = -1;
    }
    active_ = true;
  }
  void close() { active_ = false; }
  bool active() const { return active_; }
  void place(Rect area) { area_ = area; }
  const Rect& area() const { return area_; }
  double scroll_pos() const { return scroll_.pos; }

  void key(const KeyEvent& ev);
  void draw(Painter& p, const Theme& t, double w, double h);
  void mouse_down(double x, double y, double w, double h);
  bool mouse_move(double x, double y);
  void mouse_up() { scroll_drag_ = false; }
  void scroll(double rows);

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
  void set_wrap(bool on) { wrap_ = on; }
  bool tab_wrap() const { return tab_wrap_; }
  void set_tab_wrap(bool on) { tab_wrap_ = on; }
  bool auto_save() const { return auto_save_; }
  bool use_tabs() const { return use_tabs_; }
  bool smooth_scroll() const { return smooth_scroll_; }
  bool has_smooth_scroll_override() const { return smooth_scroll_set_; }
  void set_smooth_scroll_default(bool on) {
    if (!smooth_scroll_set_) smooth_scroll_ = on;
  }
  const std::string& glyph_mode() const { return glyph_mode_; }
  void set_glyph_mode(std::string mode) {
    if (mode == "quantized") mode = "subpixel_quantized";
    if (mode == "subpixel_quantized" || mode == "aliased" || mode == "default")
      glyph_mode_ = std::move(mode);
    else
      glyph_mode_ = "auto";
  }
  void set_glyph_mode_default(GlyphRasterMode mode) { default_glyph_mode_ = mode; }
  GlyphRasterMode resolved_glyph_mode() const {
    if (glyph_mode_ == "subpixel_quantized") return GlyphRasterMode::SubpixelQuantized;
    if (glyph_mode_ == "aliased") return GlyphRasterMode::Aliased;
    if (glyph_mode_ == "default") return GlyphRasterMode::Default;
    return default_glyph_mode_;
  }
  bool trim_trailing_whitespace() const { return trim_trailing_; }
  bool insert_final_newline() const { return insert_final_newline_; }
  bool format_on_save() const { return format_on_save_; }
  bool indent_guides() const { return indent_guides_; }
  bool render_whitespace() const { return render_ws_; }
  void set_indent_guides(bool on) { indent_guides_ = on; }
  void set_render_whitespace(bool on) { render_ws_ = on; }
  void set_trim_trailing_whitespace(bool on) { trim_trailing_ = on; }
  void set_insert_final_newline(bool on) { insert_final_newline_ = on; }
  void set_format_on_save(bool on) { format_on_save_ = on; }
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
  static constexpr int kItems = 15;
  std::string value_text(int index) const;
  void cycle(int index, int dir);
  Rect page_rect(double w, double h) const;

  bool active_ = false;
  bool changed_ = false;
  Rect area_;
  double max_scroll_ = 0;
  double last_body_h_ = 400.0;
  double last_total_h_ = 0.0;
  ScrollModel scroll_;
  bool scroll_drag_ = false;
  Rect body_box_{};
  Rect close_box_;
  bool hot_close_ = false;
  Rect row_boxes_[kItems]{};
  Rect dec_boxes_[kItems]{};  // 仅用于 < 主题 > 与 - 字号 + 的减号命中区
  Rect inc_boxes_[kItems]{};  // 仅用于 < 主题 > 与 - 字号 + 的加号命中区
  Rect seg_boxes_[3]{};       // 缩进 2 / 4 / 8 分段胶囊
  std::string theme_ = default_theme_name();
  bool numbers_ = true;
  int indent_ = 4;
  int font_px_ = 15;
  bool wrap_ = false;
  bool tab_wrap_ = false;
  bool auto_save_ = false;
  bool use_tabs_ = false;
  bool smooth_scroll_ = true;
  bool smooth_scroll_set_ = false;
  bool trim_trailing_ = false;
  bool insert_final_newline_ = false;
  bool format_on_save_ = false;
  bool indent_guides_ = true;
  bool render_ws_ = true;
  std::string glyph_mode_ = "auto";
  GlyphRasterMode default_glyph_mode_ = GlyphRasterMode::Default;
  std::vector<std::string> expanded_;
  double sidebar_w_ = 240;
  int index_ = 0;
  int hot_ = -1;
};

}  // namespace ui
