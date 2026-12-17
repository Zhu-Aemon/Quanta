#pragma once

#include <memory>
#include <string>
#include <vector>

#include "core/document.h"
#include "ui/tab_content.h"

namespace ui {

/// 独立图片预览标签页：封装预乘 ARGB32 原图、视口裁剪缩放缓存、锚点缩放与拖拽平移。
class ImageTabContent final : public TabContent {
 public:
  ImageTabContent(core::Document& doc, std::vector<unsigned char> argb32, int width, int height);

  TabKind kind() const override { return TabKind::Image; }
  std::string title() const override;
  IconStyle tab_icon(const Theme& t, const std::string& path_hint) const override;
  double scroll_pos() const override { return zoom_ + pan_x_ * 1e-3 + pan_y_ * 1e-6; }
  uint64_t content_revision() const override { return ui_rev_; }
  uint64_t scroll_revision() const override {
    uint64_t h = rev_mix_double(0, zoom_);
    h = rev_mix_double(h, pan_x_);
    return rev_mix_double(h, pan_y_);
  }
  void place(const Rect& pane) override { pane_ = pane; }
  void draw(Painter& p, const Theme& t, const Rect& pane, bool allow_scroll_blit) override;

  bool mouse_down(int x, int y, bool double_click, bool ctrl, bool shift) override;
  void mouse_move(int x, int y) override;
  bool mouse_move_changed(int x, int y) override {
    const bool d = dragging_;
    mouse_move(x, y);
    return d;
  }
  void mouse_up() override { dragging_ = false; }
  bool scroll(double rows, bool horizontal, bool ctrl, int x, int y) override;

  std::string status_info() const override;
  bool click_status_info() override;

  ImageTabContent* as_image() override { return this; }
  const ImageTabContent* as_image() const override { return this; }

  void zoom_at(double anchor_x, double anchor_y, int delta);
  void zoom_center(int delta);
  void toggle_fit_zoom(double anchor_x, double anchor_y);
  bool dragging() const { return dragging_; }
  int width() const { return width_; }
  int height() const { return height_; }

 private:
  double fit_scale(const Rect& pane) const;
  double current_scale(const Rect& pane) const;
  void clamp_pan(const Rect& pane, double scale);

  core::Document& doc_;
  std::vector<unsigned char> pixels_;
  int width_ = 0;
  int height_ = 0;
  double zoom_ = 0.0;  // <= 0 表示自适应视口居中
  double pan_x_ = 0.0;
  double pan_y_ = 0.0;
  Rect pane_{};

  bool dragging_ = false;
  uint64_t ui_rev_ = 0;
  double drag_x_ = 0.0;
  double drag_y_ = 0.0;
  double last_click_ms_ = 0.0;
  double last_click_x_ = 0.0;
  double last_click_y_ = 0.0;

  mutable std::vector<unsigned char> scaled_image_;
  mutable int scaled_w_ = 0;
  mutable int scaled_h_ = 0;
  mutable int cache_sx_ = -1;
  mutable int cache_sy_ = -1;
  mutable int cache_sw_ = 0;
  mutable int cache_sh_ = 0;
  mutable double cache_zoom_ = -1.0;
  mutable double cache_dpr_ = 1.0;
};

std::unique_ptr<TabContent> make_image_tab_content(core::Document& doc,
                                                   std::vector<unsigned char> argb32, int width,
                                                   int height);

}  // namespace ui
