#pragma once

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>
#include <cairo.h>

#include <memory>
#include <vector>

#include "ui/cairo_painter.h"
#include "ui/painter.h"
#include "ui/workspace.h"

namespace platform {

/// macOS 窗口双/多缓冲 IOSurface 呈现器：
/// - 平时维护 2 个 sRGB IOSurface 直挂 CALayer.contents（WindowServer 零颜色转换合成）；
/// - 60–120Hz 高频滚动时通过 IOSurfaceIsInUse 按需懒分配至多第 3/4 个槽位，绝不覆写扫描中缓冲；
/// - 缩放或改尺寸期间保留旧 layer.contents 直至新帧提交，避免中间闪白。
class MacSurfacePresenter {
 public:
  MacSurfacePresenter() = default;
  ~MacSurfacePresenter() { teardown_device(nullptr); }

  MacSurfacePresenter(const MacSurfacePresenter&) = delete;
  MacSurfacePresenter& operator=(const MacSurfacePresenter&) = delete;

  bool ensure_device(NSView* view, ui::Workspace* ws, int width, int height, double scale,
                     bool& recreated);
  void teardown_device(NSView* view);
  void teardown_surfaces();

  /// 返回 true 表示成功绘制并提交到 layer；若所有缓冲全忙则返回 false（调用方延后 4ms 重试）。
  bool render_and_present(NSView* view, ui::Workspace& ws, double scale, bool& presented);

  double current_line_height() const;
  int width() const { return width_; }
  int height() const { return height_; }
  double scale() const { return scale_; }

 private:
  static constexpr int kMaxSurfs = 4;

  bool init_slot(int idx);
  void copy_surface_rect(int src_idx, int dst_idx, const ui::Rect& r);

  IOSurfaceRef io_surfs_[kMaxSurfs]{nullptr, nullptr, nullptr, nullptr};
  void* io_base_[kMaxSurfs]{nullptr, nullptr, nullptr, nullptr};
  int io_stride_[kMaxSurfs]{0, 0, 0, 0};
  cairo_surface_t* io_cairo_[kMaxSurfs]{nullptr, nullptr, nullptr, nullptr};
  cairo_t* io_cr_[kMaxSurfs]{nullptr, nullptr, nullptr, nullptr};
  std::unique_ptr<ui::CairoPainter> io_painters_[kMaxSurfs];
  std::vector<ui::Rect> surf_dirty_[kMaxSurfs];
  int front_idx_ = 0;
  bool has_presented_ = false;
  int width_ = 0;
  int height_ = 0;
  int px_width_ = 0;
  int px_height_ = 0;
  double scale_ = 1.0;
  int painter_font_px_ = 0;
  ui::GlyphRasterMode painter_glyph_mode_ = ui::GlyphRasterMode::Default;
};

}  // namespace platform
