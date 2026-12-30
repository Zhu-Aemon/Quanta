#pragma once

#include <functional>
#include <string>
#include <vector>

#include "core/json.h"
#include "core/python_env.h"
#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/python_lsp_settings.h"
#include "ui/scroll_model.h"
#include "ui/theme.h"
#include "ui/themes/themes.h"

namespace ui {

/// Ctrl+, 打开的 VS Code 风格独立设置页：主题、行号、缩进、字号、换行与自动保存。
class Settings {
 public:
  void open() {
    if (!active_) {
      scroll_.reset(0);
      hot_ = -1;
      ++ui_rev_;
    }
    active_ = true;
  }
  void close() {
    if (active_) ++ui_rev_;
    active_ = false;
  }
  bool active() const { return active_; }
  void place(Rect area) { area_ = area; }
  const Rect& area() const { return area_; }
  double scroll_pos() const { return scroll_.pos; }
  uint64_t content_revision() const { return ui_rev_; }
  uint64_t scroll_revision() const { return scroll_.rev; }
  bool animating() const { return scroll_.animating(); }
  void set_anim_dt_ms(double dt_ms) { scroll_.set_dt_ms(dt_ms); }
  void set_smooth_scroll(bool on) {
    scroll_.smooth_enabled = on;
    if (!on) scroll_.reset(scroll_.pos);
  }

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
  void set_theme(std::string name) {
    if (theme_ == name) return;
    theme_ = std::move(name);
    ++ui_rev_;
  }
  bool line_numbers() const { return numbers_; }
  int indent() const { return indent_; }
  void set_indent(int n) {
    if (indent_ == n) return;
    indent_ = n;
    ++ui_rev_;
  }
  int font_px() const { return font_px_; }
  void set_font_px(int px) {
    const int clamped = px < 12 ? 12 : (px > 32 ? 32 : px);
    if (font_px_ == clamped) return;
    font_px_ = clamped;
    ++ui_rev_;
  }
  bool wrap() const { return wrap_; }
  void set_wrap(bool on) {
    if (wrap_ == on) return;
    wrap_ = on;
    ++ui_rev_;
  }
  bool tab_wrap() const { return tab_wrap_; }
  void set_tab_wrap(bool on) {
    if (tab_wrap_ == on) return;
    tab_wrap_ = on;
    ++ui_rev_;
  }
  bool auto_save() const { return auto_save_; }
  bool use_tabs() const { return use_tabs_; }
  bool smooth_scroll() const { return smooth_scroll_; }
  bool has_smooth_scroll_override() const { return smooth_scroll_set_; }
  void set_smooth_scroll_default(bool on) {
    if (!smooth_scroll_set_) smooth_scroll_ = on;
  }
  std::string glyph_mode() const { return glyph_mode_; }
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
  static double parse_ui_scale(const core::Json& v);
  /// 界面缩放倍率：0.0 表示自动（Linux 读 Xft.dpi/GDK_SCALE），> 0 为显式倍率（1.0~3.0）。
  double ui_scale() const { return ui_scale_; }
  void set_ui_scale(double scale);
  /// IPython 绘图方式："inline"（全部内嵌）或 "popup"（全部原生弹窗）。
  const std::string& ipython_plot_mode() const { return ipython_plot_mode_; }
  void set_ipython_plot_mode(std::string mode) {
    if (mode != "inline" && mode != "popup") mode = "inline";
    if (ipython_plot_mode_ == mode) return;
    ipython_plot_mode_ = mode;
    changed_ = true;
    ++ui_rev_;
  }
  bool trim_trailing_whitespace() const { return trim_trailing_; }
  bool insert_final_newline() const { return insert_final_newline_; }
  bool format_on_save() const { return format_on_save_; }
  bool indent_guides() const { return indent_guides_; }
  bool render_whitespace() const { return render_ws_; }
  void set_indent_guides(bool on) {
    if (indent_guides_ == on) return;
    indent_guides_ = on;
    ++ui_rev_;
  }
  void set_render_whitespace(bool on) {
    if (render_ws_ == on) return;
    render_ws_ = on;
    ++ui_rev_;
  }
  void set_trim_trailing_whitespace(bool on) {
    if (trim_trailing_ == on) return;
    trim_trailing_ = on;
    ++ui_rev_;
  }
  void set_insert_final_newline(bool on) {
    if (insert_final_newline_ == on) return;
    insert_final_newline_ = on;
    ++ui_rev_;
  }
  void set_format_on_save(bool on) {
    if (format_on_save_ == on) return;
    format_on_save_ = on;
    ++ui_rev_;
  }
  double sidebar_width() const { return sidebar_w_; }
  void set_sidebar_width(double w) { sidebar_w_ = w; }
  /// 资源管理器里展开过的目录（跨会话记住）。
  const std::vector<std::string>& expanded() const { return expanded_; }
  void set_expanded(std::vector<std::string> v) { expanded_ = std::move(v); }
  PythonLspSettingsSection& python_lsp_section() { return python_lsp_; }
  const PythonLspSettingsSection& python_lsp_section() const { return python_lsp_; }
  const std::string& python_lsp() const { return python_lsp_.backend_id(); }
  void set_python_lsp(std::string id) {
    if (python_lsp_.set_backend_id(std::move(id))) {
      changed_ = true;
      ++ui_rev_;
    }
  }
  const std::string& python_lsp_command() const { return python_lsp_.custom_command(); }
  void set_python_lsp_command(std::string cmd) {
    if (python_lsp_.set_custom_command(std::move(cmd))) {
      changed_ = true;
      ++ui_rev_;
    }
  }
  bool python_jedi_assist() const { return python_lsp_.jedi_assist(); }
  void set_python_jedi_assist(bool on) {
    if (python_lsp_.set_jedi_assist(on)) {
      changed_ = true;
      ++ui_rev_;
    }
  }
  void set_python_lsp_status(std::string status) {
    if (python_lsp_.set_status_text(std::move(status))) ++ui_rev_;
  }
  /// 取走一次“有设置变了”的标记。
  bool take_changed() {
    const bool was = changed_;
    changed_ = false;
    return was;
  }

 private:
  enum class ControlKind { ArrowCycle, SegmentedIndent, Stepper, Toggle };
  struct SettingDesc {
    const char* section;
    const char* name;
    const char* desc;
    ControlKind kind;
    bool Settings::*toggle_member;
    const char* on_label;
    const char* off_label;
    bool accent_value;
  };
  static const SettingDesc* core_specs();
  static constexpr int kCoreItems = 17;
  static constexpr int kItems = kCoreItems + PythonLspSettingsSection::kItemCount;
  std::string value_text(int index) const;
  void cycle(int index, int dir);
  Rect page_rect(double w, double h) const;

  bool active_ = false;
  bool changed_ = false;
  uint64_t ui_rev_ = 0;
  Rect area_;
  double max_scroll_ = 0;
  double last_body_h_ = 400.0;
  double last_total_h_ = 0.0;
  double last_lh_ = 20.0;
  ScrollModel scroll_;
  bool scroll_drag_ = false;
  Rect body_box_{};
  Rect close_box_;
  bool hot_close_ = false;
  Rect row_boxes_[kItems]{};
  Rect dec_boxes_[kItems]{};  // 仅用于 < 主题 > 与 - 字号 + 的减号命中区
  Rect inc_boxes_[kItems]{};  // 仅用于 < 主题 > 与 - 字号 + 的加号命中区
  Rect seg_boxes_[3]{};       // 缩进 2 / 4 / 8 分段胶囊
  PythonLspSettingsSection python_lsp_;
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
  double ui_scale_ = 0.0;
  std::string ipython_plot_mode_ = "inline";
  std::vector<std::string> expanded_;
  double sidebar_w_ = 240;
  int index_ = 0;
  int hot_ = -1;
};

}  // namespace ui
