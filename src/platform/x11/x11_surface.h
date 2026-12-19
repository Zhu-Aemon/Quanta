#pragma once

#include <X11/Xlib.h>
#include <cairo.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "platform/surface_host.h"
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
  virtual void present(Display* dpy, Window win, const ui::FrameUpdate& update, double scale,
                       uint64_t& blit_count, uint64_t& upload_pixels, ui::Rect& last_rect) = 0;
  virtual void blit_rect(Display* dpy, Window win, int x, int y, int w, int h,
                         uint64_t& blit_count, uint64_t& upload_pixels, ui::Rect& last_rect) = 0;
};

/// X11 呈现后端适配器：把 X11PresentBackend 接入统一的 SurfaceHost 纯 CPU 渲染主干。
class X11RenderBackend;

class X11SurfacePresenter {
 public:
  using BackendFactory = std::function<std::unique_ptr<X11PresentBackend>(Display*)>;

  X11SurfacePresenter() = default;
  ~X11SurfacePresenter() { teardown_device(); }

  X11SurfacePresenter(const X11SurfacePresenter&) = delete;
  X11SurfacePresenter& operator=(const X11SurfacePresenter&) = delete;

  void set_backend_factory(BackendFactory factory) { backend_factory_ = std::move(factory); }
  void make_device(Display* dpy, Window win, ui::Workspace& ws, int width, int height,
                   double scale = 1.0);
  void teardown_device();
  void release_gc() {}

  bool has_backbuffer() const;
  bool using_shm() const;
  const char* backend_name() const;
  void blit(int x = 0, int y = 0, int w = -1, int h = -1);
  bool render(ui::Workspace& ws);

  int width() const { return host_.width(); }
  int height() const { return host_.height(); }
  int pixel_width() const { return pixel_width_; }
  int pixel_height() const { return pixel_height_; }
  double scale() const { return host_.scale(); }
  uint64_t blit_count() const { return blit_count_ + host_.blit_count(); }
  uint64_t upload_pixels() const { return upload_pixels_ + host_.upload_pixels(); }
  ui::Rect last_blit_rect() const {
    return has_manual_blit_ ? last_blit_rect_ : host_.last_blit_rect();
  }
  ui::CairoPainter* painter() const { return host_.painter(); }

 private:
  Display* dpy_ = nullptr;
  Window win_ = 0;
  SurfaceHost host_;
  X11RenderBackend* raw_backend_ = nullptr;
  BackendFactory backend_factory_;
  int pixel_width_ = 0;
  int pixel_height_ = 0;
  uint64_t blit_count_ = 0;
  uint64_t upload_pixels_ = 0;
  ui::Rect last_blit_rect_{};
  bool has_manual_blit_ = false;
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
double detect_x11_scale(Display* dpy);
double resolve_x11_scale(Display* dpy, double configured_scale);
/// 通过 XRandR 读取窗口所在显示器的真实刷新率（Hz，钳制在 [30, 360]，失败回落 60Hz）。
double detect_x11_refresh_hz(Display* dpy, Window win);
/// 将刷新率转换为帧周期微秒数（非 SHM / 远程场景不低于 16000us）。
long long refresh_hz_to_interval_us(double hz, bool using_shm);

}  // namespace platform
