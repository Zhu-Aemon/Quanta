#include "platform/x11/x11_surface.h"

#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <cairo-xlib.h>
#include <sys/ipc.h>
#include <sys/shm.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "ui/embedded_assets.h"

namespace platform {

namespace {
bool g_shm_error = false;
int shm_error_handler(Display*, XErrorEvent*) {
  g_shm_error = true;
  return 0;
}
}  // namespace

void X11SurfacePresenter::teardown_device() {
  if (cr_) {
    cairo_destroy(cr_);
    cr_ = nullptr;
  }
  if (shm_attached_ && dpy_) {
    XShmDetach(dpy_, &shm_info_);
    XSync(dpy_, False);
    shm_attached_ = false;
    shm_busy_ = false;
  }
  if (ximg_) {
    // 像素缓冲归 Cairo image surface 或 SysV SHM 所有，释放 XImage 前必须置空 data。
    ximg_->data = nullptr;
    XDestroyImage(ximg_);
    ximg_ = nullptr;
  }
  if (surface_) {
    cairo_surface_destroy(surface_);
    surface_ = nullptr;
  }
  if (shm_info_.shmaddr && shm_info_.shmaddr != reinterpret_cast<char*>(-1)) {
    shmdt(shm_info_.shmaddr);
    shm_info_.shmaddr = nullptr;
  }
  if (shm_info_.shmid >= 0) {
    shmctl(shm_info_.shmid, IPC_RMID, nullptr);
    shm_info_.shmid = -1;
  }
  if (back_pix_ && dpy_) {
    XFreePixmap(dpy_, back_pix_);
    back_pix_ = 0;
  }
  painter_.reset();
}

void X11SurfacePresenter::release_gc() {
  if (blit_gc_ && dpy_) {
    XFreeGC(dpy_, blit_gc_);
    blit_gc_ = nullptr;
  }
}

void X11SurfacePresenter::make_device(Display* dpy, Window win, ui::Workspace& ws, int width,
                                      int height) {
  dpy_ = dpy;
  win_ = win;
  width = std::max(1, width);
  height = std::max(1, height);
  teardown_device();
  const int screen = DefaultScreen(dpy_);
  if (!blit_gc_) {
    XGCValues gcv{};
    gcv.graphics_exposures = False;
    blit_gc_ = XCreateGC(dpy_, win_, GCGraphicsExposures, &gcv);
  }
  Visual* vis = DefaultVisual(dpy_, screen);
  const int depth = DefaultDepth(dpy_, screen);
  shm_info_.shmid = -1;
  shm_info_.shmaddr = nullptr;
  if ((depth == 24 || depth == 32) && ImageByteOrder(dpy_) == LSBFirst &&
      vis->red_mask == 0xFF0000 && vis->green_mask == 0xFF00 && vis->blue_mask == 0xFF) {
    // 本地 X11/XWayland 优先使用 MIT-SHM 零拷贝共享内存：4K 下避免每帧 30MB socket memcpy。
    if (XShmQueryExtension(dpy_)) {
      XImage* simg = XShmCreateImage(dpy_, vis, static_cast<unsigned>(depth), ZPixmap, nullptr,
                                     &shm_info_, static_cast<unsigned>(width),
                                     static_cast<unsigned>(height));
      if (simg) {
        const size_t bytes =
            static_cast<size_t>(simg->bytes_per_line) * static_cast<size_t>(simg->height);
        shm_info_.shmid = shmget(IPC_PRIVATE, bytes, IPC_CREAT | 0600);
        if (shm_info_.shmid >= 0) {
          void* addr = shmat(shm_info_.shmid, nullptr, 0);
          if (addr != reinterpret_cast<void*>(-1)) {
            shm_info_.shmaddr = static_cast<char*>(addr);
            shm_info_.readOnly = False;
            simg->data = shm_info_.shmaddr;
            XSync(dpy_, False);
            g_shm_error = false;
            auto prev_handler = XSetErrorHandler(shm_error_handler);
            const Status ok = XShmAttach(dpy_, &shm_info_);
            XSync(dpy_, False);
            XSetErrorHandler(prev_handler);
            if (ok && !g_shm_error) {
              // 双方映射完成后立即标记 RMID，保证异常退出也能自动释放内核共享内存。
              shmctl(shm_info_.shmid, IPC_RMID, nullptr);
              shm_info_.shmid = -1;
              shm_attached_ = true;
              ximg_ = simg;
              surface_ = cairo_image_surface_create_for_data(
                  reinterpret_cast<unsigned char*>(shm_info_.shmaddr), CAIRO_FORMAT_RGB24, width,
                  height, simg->bytes_per_line);
            } else {
              simg->data = nullptr;
              XDestroyImage(simg);
              shmdt(shm_info_.shmaddr);
              shm_info_.shmaddr = nullptr;
              shmctl(shm_info_.shmid, IPC_RMID, nullptr);
              shm_info_.shmid = -1;
            }
          } else {
            simg->data = nullptr;
            XDestroyImage(simg);
            shmctl(shm_info_.shmid, IPC_RMID, nullptr);
            shm_info_.shmid = -1;
          }
        } else {
          simg->data = nullptr;
          XDestroyImage(simg);
        }
      }
    }
    // 远程转发或 SHM 不可用时退回普通客户端 image surface + XPutImage。
    if (!ximg_) {
      surface_ = cairo_image_surface_create(CAIRO_FORMAT_RGB24, width, height);
      ximg_ = XCreateImage(dpy_, vis, static_cast<unsigned>(depth), ZPixmap, 0,
                           reinterpret_cast<char*>(cairo_image_surface_get_data(surface_)),
                           static_cast<unsigned>(width), static_cast<unsigned>(height), 32,
                           cairo_image_surface_get_stride(surface_));
    }
  }
  if (!ximg_) {
    if (surface_) {
      cairo_surface_destroy(surface_);
      surface_ = nullptr;
    }
    back_pix_ = XCreatePixmap(dpy_, win_, static_cast<unsigned>(width),
                              static_cast<unsigned>(height), static_cast<unsigned>(depth));
    surface_ = cairo_xlib_surface_create(dpy_, back_pix_, vis, width, height);
  }
  cr_ = cairo_create(surface_);
  width_ = width;
  height_ = height;
  painter_ = std::make_unique<ui::CairoPainter>(cr_, width, height, ws.font_px());
  ws.set_metrics(painter_->advance(), painter_->advance_wide(), painter_->line_height(),
                 painter_->ascent());
  ws.resize(width, height);
}

void X11SurfacePresenter::blit(int x, int y, int w, int h) {
  if (!dpy_ || !win_ || !blit_gc_) return;
  const int bx = std::clamp(x, 0, width_);
  const int by = std::clamp(y, 0, height_);
  const int bw = std::clamp(w < 0 ? width_ : w, 0, width_ - bx);
  const int bh = std::clamp(h < 0 ? height_ : h, 0, height_ - by);
  if (bw <= 0 || bh <= 0) return;
  ++blit_count_;
  last_blit_rect_ = ui::Rect{static_cast<double>(bx), static_cast<double>(by),
                             static_cast<double>(bw), static_cast<double>(bh)};
  if (shm_attached_ && ximg_) {
    XShmPutImage(dpy_, win_, blit_gc_, ximg_, bx, by, bx, by, static_cast<unsigned>(bw),
                 static_cast<unsigned>(bh), False);
    // 异步冲出后让 XWayland 在本进程 poll 休眠期间并行合成，仅在下一帧写入 SHM 前再 XSync 防撕裂。
    XFlush(dpy_);
    shm_busy_ = true;
    return;
  }
  if (ximg_) {
    XPutImage(dpy_, win_, blit_gc_, ximg_, bx, by, bx, by, static_cast<unsigned>(bw),
              static_cast<unsigned>(bh));
  } else if (back_pix_) {
    XCopyArea(dpy_, back_pix_, win_, blit_gc_, bx, by, static_cast<unsigned>(bw),
              static_cast<unsigned>(bh), bx, by);
  }
  XFlush(dpy_);
}

bool X11SurfacePresenter::render(ui::Workspace& ws) {
  if (!painter_ || !has_backbuffer() || !blit_gc_) return false;
  if (shm_busy_ && dpy_) {
    XSync(dpy_, False);
    shm_busy_ = false;
  }
  ui::Rect dmg;
  if (!ws.draw_retained(*painter_, dmg) || dmg.empty()) return false;
  cairo_surface_flush(surface_);
  const int dx = static_cast<int>(std::floor(dmg.x));
  const int dy = static_cast<int>(std::floor(dmg.y));
  const int dw = static_cast<int>(std::ceil(dmg.right())) - dx;
  const int dh = static_cast<int>(std::ceil(dmg.bottom())) - dy;
  blit(dx, dy, dw, dh);
  return true;
}

void set_x11_window_icon(Display* dpy, Window win) {
  std::vector<unsigned long> net_icon;
  auto append_png = [&](ui::assets::Blob blob) {
    if (!blob.data || blob.size == 0) return;
    struct Cursor {
      const unsigned char* data;
      size_t size;
      size_t pos;
    } cur{blob.data, blob.size, 0};
    auto reader = [](void* closure, unsigned char* out, unsigned int length) -> cairo_status_t {
      auto* c = static_cast<Cursor*>(closure);
      if (c->pos + length > c->size) return CAIRO_STATUS_READ_ERROR;
      std::memcpy(out, c->data + c->pos, length);
      c->pos += length;
      return CAIRO_STATUS_SUCCESS;
    };
    cairo_surface_t* surf = cairo_image_surface_create_from_png_stream(reader, &cur);
    if (cairo_surface_status(surf) == CAIRO_STATUS_SUCCESS &&
        cairo_image_surface_get_format(surf) == CAIRO_FORMAT_ARGB32) {
      cairo_surface_flush(surf);
      const int w = cairo_image_surface_get_width(surf);
      const int h = cairo_image_surface_get_height(surf);
      const int stride = cairo_image_surface_get_stride(surf);
      const unsigned char* px = cairo_image_surface_get_data(surf);
      net_icon.push_back(static_cast<unsigned long>(w));
      net_icon.push_back(static_cast<unsigned long>(h));
      for (int y = 0; y < h; ++y) {
        const uint32_t* row = reinterpret_cast<const uint32_t*>(px + y * stride);
        for (int x = 0; x < w; ++x) {
          const uint32_t p = row[x];
          const uint32_t a = (p >> 24) & 0xFFu;
          uint32_t argb = p;
          if (a > 0 && a < 255) {
            const uint32_t r = std::min(255u, (((p >> 16) & 0xFFu) * 255u) / a);
            const uint32_t g = std::min(255u, (((p >> 8) & 0xFFu) * 255u) / a);
            const uint32_t b = std::min(255u, ((p & 0xFFu) * 255u) / a);
            argb = (a << 24) | (r << 16) | (g << 8) | b;
          }
          net_icon.push_back(static_cast<unsigned long>(argb));
        }
      }
    }
    cairo_surface_destroy(surf);
  };
  append_png(ui::assets::icon_logo_32());
  append_png(ui::assets::icon_logo_64());
  if (!net_icon.empty()) {
    Atom prop = XInternAtom(dpy, "_NET_WM_ICON", False);
    XChangeProperty(dpy, win, prop, XA_CARDINAL, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char*>(net_icon.data()),
                    static_cast<int>(net_icon.size()));
  }
}

bool detect_x11_smooth_scroll(Display* dpy) {
  if (const char* ov = std::getenv("QUANTA_SMOOTH_SCROLL"); ov && *ov) {
    return std::strcmp(ov, "0") != 0 && std::strcmp(ov, "false") != 0;
  }
  if (std::getenv("VNCDESKTOP") || std::getenv("X2GO_SESSION") || std::getenv("NXSESSIONID")) {
    return false;
  }
  const char* disp = dpy ? DisplayString(dpy) : nullptr;
  const bool remote_tcp =
      disp && *disp && disp[0] != ':' && std::strncmp(disp, "unix:", 5) != 0;
  if (remote_tcp) return false;
  bool has_vnc = false;
  bool has_dri3 = false;
  bool has_xwayland = false;
  if (dpy) {
    int n_ext = 0;
    if (char** exts = XListExtensions(dpy, &n_ext)) {
      for (int i = 0; i < n_ext; ++i) {
        if (std::strcmp(exts[i], "VNC-EXTENSION") == 0) has_vnc = true;
        if (std::strcmp(exts[i], "DRI3") == 0) has_dri3 = true;
        if (std::strcmp(exts[i], "XWAYLAND") == 0) has_xwayland = true;
      }
      XFreeExtensionList(exts);
    }
  }
  if (has_vnc) return false;
  if (std::getenv("SSH_CONNECTION") && !has_dri3 && !has_xwayland) return false;
  return true;
}

X11EventDisposition classify_x11_dirty_event(int ev_type, unsigned int button, bool size_changed,
                                            bool move_redraw, bool client_dirty,
                                            bool drop_opened) {
  switch (ev_type) {
    case KeyPress:
    case ButtonPress:
      return {true, true};
    case ButtonRelease:
      return button == Button1 ? X11EventDisposition{true, true} : X11EventDisposition{};
    case MotionNotify:
      return move_redraw ? X11EventDisposition{true, true} : X11EventDisposition{};
    case ConfigureNotify:
      return size_changed ? X11EventDisposition{true, true} : X11EventDisposition{};
    case FocusIn:
    case FocusOut:
      return {true, false};
    case ClientMessage:
      return client_dirty ? X11EventDisposition{true, false} : X11EventDisposition{};
    case SelectionNotify:
      return drop_opened ? X11EventDisposition{true, true} : X11EventDisposition{};
    default:
      return {};
  }
}

}  // namespace platform
