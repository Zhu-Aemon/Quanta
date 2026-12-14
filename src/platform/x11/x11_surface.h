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
  uint64_t blit_count() const { return blit_count_; }
  ui::Rect last_blit_rect() const { return last_blit_rect_; }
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
  uint64_t blit_count_ = 0;
  ui::Rect last_blit_rect_{};
};

struct X11EventDisposition {
  bool dirty = false;
  bool interactive = false;
};

/// 显式白名单判定 X11 事件是否允许触发下一帧渲染，避免滚轮释放/空事件引发多余重绘。
X11EventDisposition classify_x11_dirty_event(int ev_type, unsigned int button, bool size_changed,
                                            bool move_redraw, bool client_dirty,
                                            bool drop_opened);

void set_x11_window_icon(Display* dpy, Window win);
bool detect_x11_smooth_scroll(Display* dpy);

}  // namespace platform
