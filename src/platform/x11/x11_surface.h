#pragma once

#include <X11/Xlib.h>
#include <X11/extensions/XShm.h>
#include <cairo.h>

#include <memory>

#include "ui/cairo_painter.h"
#include "ui/workspace.h"

namespace platform {

/// X11 双缓冲离屏呈现器：
/// - 在 24/32-bit LSBFirst TrueColor 视觉下优先用客户端 cairo_image_surface + XPutImage，
///   避免无 GPU 服务器上每帧上千次 XRender IPC 往返；
/// - 否则回落到服务端 Pixmap + cairo_xlib_surface + XCopyArea。
class X11SurfacePresenter {
 public:
  X11SurfacePresenter() = default;
  ~X11SurfacePresenter() { teardown_device(); }

  X11SurfacePresenter(const X11SurfacePresenter&) = delete;
  X11SurfacePresenter& operator=(const X11SurfacePresenter&) = delete;

  void make_device(Display* dpy, Window win, ui::Workspace& ws, int width, int height);
  void teardown_device();
  void release_gc();

  bool has_backbuffer() const { return ximg_ != nullptr || back_pix_ != 0; }
  bool using_shm() const { return shm_attached_; }
  void blit(int x = 0, int y = 0, int w = -1, int h = -1);
  bool render(ui::Workspace& ws);

  int width() const { return width_; }
  int height() const { return height_; }
  ui::CairoPainter* painter() const { return painter_.get(); }

 private:
  Display* dpy_ = nullptr;
  Window win_ = 0;
  Pixmap back_pix_ = 0;
  XImage* ximg_ = nullptr;
  XShmSegmentInfo shm_info_{};
  bool shm_attached_ = false;
  bool shm_busy_ = false;
  GC blit_gc_ = nullptr;
  cairo_surface_t* surface_ = nullptr;
  cairo_t* cr_ = nullptr;
  std::unique_ptr<ui::CairoPainter> painter_;
  int width_ = 0;
  int height_ = 0;
};

void set_x11_window_icon(Display* dpy, Window win);
bool detect_x11_smooth_scroll(Display* dpy);

}  // namespace platform
