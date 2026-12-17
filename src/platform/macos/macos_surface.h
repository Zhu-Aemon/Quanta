#pragma once

#import <AppKit/AppKit.h>

#include "platform/surface_host.h"
#include "ui/workspace.h"

namespace platform {

class MacIOSurfaceBackend;

/// macOS 窗口 IOSurface 多缓冲呈现器：接入统一的 SurfaceHost 纯 CPU 渲染主干。
/// 平时维护 2 个 sRGB IOSurface，高频滚动时按需懒分配至多 4 槽；配合 CairoPainter::set_scroll_source
/// 实现单趟前帧直拷，消除双拷贝内存带宽浪费。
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

  double current_line_height() const { return host_.current_line_height(); }
  int width() const { return host_.width(); }
  int height() const { return host_.height(); }
  double scale() const { return host_.scale(); }

 private:
  SurfaceHost host_;
  MacIOSurfaceBackend* raw_backend_ = nullptr;
};

}  // namespace platform
