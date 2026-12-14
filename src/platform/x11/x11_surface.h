#pragma once

#include <X11/Xlib.h>
#include <cairo.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "ui/cairo_painter.h"
#include "ui/workspace.h"

namespace platform {

/// 可插拔的 X11 帧呈现后端策略：
/// 将「像素缓冲分配 / 帧提交 / Expose 恢复」解耦为独立实现（MIT-SHM、Remote XCopyArea、Xlib Pixmap），
/// 避免呈现器主流程里硬编码平台/VNC 分支判断。
class X11PresentBackend {
 public:
  virtual ~X11PresentBackend() = default;
  virtual const char* name() const = 0;
  virtual bool using_shm() const { return false; }
  virtual bool create(Display* dpy, Window win, int width, int height,
                      cairo_surface_t*& out_surface) = 0;
  virtual void destroy(Display* dpy) = 0;
  virtual void sync_before_draw(Display* dpy) { (void)dpy; }
  virtual void present(Display* dpy, Window win, const ui::FrameUpdate& update,
                       uint64_t& blit_count, uint64_t& upload_pixels, ui::Rect& last_rect) = 0;
  virtual void blit_rect(Display* dpy, Window win, int x, int y, int w, int h,
                         uint64_t& blit_count, uint64_t& upload_pixels, ui::Rect& last_rect) = 0;
};

/// X11 双缓冲离屏呈现器：持有逻辑画布（CairoPainter）并委托已挂载的呈现后端把局部变更落屏。
class X11SurfacePresenter {
 public:
  using BackendFactory = std::function<std::unique_ptr<X11PresentBackend>(Display*)>;

  X11SurfacePresenter() = default;
  ~X11SurfacePresenter() { teardown_device(); }

  X11SurfacePresenter(const X11SurfacePresenter&) = delete;
  X11SurfacePresenter& operator=(const X11SurfacePresenter&) = delete;

  void set_backend_factory(BackendFactory factory) { backend_factory_ = std::move(factory); }
  void make_device(Display* dpy, Window win, ui::Workspace& ws, int width, int height);
  void teardown_device();
  void release_gc() {}

  bool has_backbuffer() const { return surface_ != nullptr && backend_ != nullptr; }
  bool using_shm() const { return backend_ && backend_->using_shm(); }
  const char* backend_name() const { return backend_ ? backend_->name() : "none"; }
  void blit(int x = 0, int y = 0, int w = -1, int h = -1);
  bool render(ui::Workspace& ws);

  int width() const { return width_; }
  int height() const { return height_; }
  uint64_t blit_count() const { return blit_count_; }
  uint64_t upload_pixels() const { return upload_pixels_; }
  ui::Rect last_blit_rect() const { return last_blit_rect_; }
  ui::CairoPainter* painter() const { return painter_.get(); }

 private:
  Display* dpy_ = nullptr;
  Window win_ = 0;
  cairo_surface_t* surface_ = nullptr;
  cairo_t* cr_ = nullptr;
  std::unique_ptr<X11PresentBackend> backend_;
  BackendFactory backend_factory_;
  std::unique_ptr<ui::CairoPainter> painter_;
  int width_ = 0;
  int height_ = 0;
  uint64_t blit_count_ = 0;
  uint64_t upload_pixels_ = 0;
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

std::unique_ptr<X11PresentBackend> create_x11_shm_backend();
std::unique_ptr<X11PresentBackend> create_x11_remote_copy_backend();
std::unique_ptr<X11PresentBackend> create_x11_pixmap_backend();
std::unique_ptr<X11PresentBackend> create_x11_present_backend(Display* dpy);

struct X11DisplayCaps {
  bool remote_tcp = false;
  bool vnc_extension = false;
  bool dri3 = false;
  bool xwayland = false;
  bool env_remote_desktop = false;  // VNCDESKTOP / X2GO / NX / XRDP
  bool ssh_connection = false;
};

struct X11DisplayProfile {
  bool smooth_scroll = true;
  int wheel_rows = 3;
  ui::GlyphRasterMode glyph_mode = ui::GlyphRasterMode::Default;
};

void set_x11_window_icon(Display* dpy, Window win);
X11DisplayCaps probe_x11_display_caps(Display* dpy);
X11DisplayProfile resolve_x11_display_profile(const X11DisplayCaps& caps);
X11DisplayProfile detect_x11_display_profile(Display* dpy);
bool detect_x11_smooth_scroll(Display* dpy);

}  // namespace platform
