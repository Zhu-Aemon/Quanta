#include "platform/x11/x11_surface.h"

#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#ifdef QUANTA_HAVE_XRANDR
#include <X11/extensions/Xrandr.h>
#endif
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

bool truecolor_lsb_24_32(Display* dpy, Visual*& out_vis, int& out_depth) {
  const int screen = DefaultScreen(dpy);
  out_vis = DefaultVisual(dpy, screen);
  out_depth = DefaultDepth(dpy, screen);
  return (out_depth == 24 || out_depth == 32) && ImageByteOrder(dpy) == LSBFirst &&
         out_vis->red_mask == 0xFF0000 && out_vis->green_mask == 0xFF00 &&
         out_vis->blue_mask == 0xFF;
}

void clamp_rect_bounds(int width, int height, int x, int y, int w, int h, int& bx, int& by, int& bw,
                       int& bh) {
  bx = std::clamp(x, 0, width);
  by = std::clamp(y, 0, height);
  bw = std::clamp(w < 0 ? width : w, 0, width - bx);
  bh = std::clamp(h < 0 ? height : h, 0, height - by);
}

void clamp_ui_rect(int width, int height, const ui::Rect& r, double scale, int& bx, int& by,
                   int& bw, int& bh) {
  const double sc = std::max(1.0, scale);
  const int x0 = static_cast<int>(std::floor(r.x * sc));
  const int y0 = static_cast<int>(std::floor(r.y * sc));
  const int w0 = static_cast<int>(std::ceil(r.right() * sc)) - x0;
  const int h0 = static_cast<int>(std::ceil(r.bottom() * sc)) - y0;
  clamp_rect_bounds(width, height, x0, y0, w0, h0, bx, by, bw, bh);
}

double parse_scale_env(const char* name) {
  const char* raw = std::getenv(name);
  if (!raw || !*raw) return 0.0;
  char* end = nullptr;
  const double v = std::strtod(raw, &end);
  if (end == raw || !std::isfinite(v) || v <= 0.0) return 0.0;
  return std::clamp(v, 1.0, 3.0);
}

double parse_xft_dpi_scale(Display* dpy) {
  if (!dpy) return 0.0;
  const char* rms = XResourceManagerString(dpy);
  if (!rms || !*rms) return 0.0;
  std::string_view sv(rms);
  size_t pos = 0;
  while (pos < sv.size()) {
    const size_t nl = sv.find('\n', pos);
    const std::string_view line =
        nl == std::string_view::npos ? sv.substr(pos) : sv.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? sv.size() : nl + 1;
    if (line.rfind("Xft.dpi:", 0) != 0) continue;
    const std::string val(line.substr(8));
    char* end = nullptr;
    const double dpi = std::strtod(val.c_str(), &end);
    if (end != val.c_str() && std::isfinite(dpi) && dpi >= 96.0) {
      const double snapped = std::round((dpi / 96.0) * 4.0) / 4.0;
      return std::clamp(snapped, 1.0, 3.0);
    }
  }
  return 0.0;
}

bool is_remote_tcp_display(Display* dpy) {
  const char* disp = dpy ? DisplayString(dpy) : nullptr;
  return disp && *disp && disp[0] != ':' && std::strncmp(disp, "unix:", 5) != 0;
}

bool is_remote_caps(const X11DisplayCaps& c) {
  return c.env_remote_desktop || c.remote_tcp || c.vnc_extension ||
         (c.ssh_connection && !c.dri3 && !c.xwayland);
}

/// 本地 X11 / XWayland 零拷贝共享内存呈现后端：4K 下绕过 socket 拷贝，流水线异步 XShmPutImage。
class ShmPresentBackend final : public X11PresentBackend {
 public:
  const char* name() const override { return "shm"; }
  bool using_shm() const override { return shm_attached_; }

  bool create(Display* dpy, Window win, int width, int height,
              cairo_surface_t*& out_surface) override {
    Visual* vis = nullptr;
    int depth = 0;
    if (!truecolor_lsb_24_32(dpy, vis, depth) || !XShmQueryExtension(dpy)) return false;

    shm_info_.shmid = -1;
    shm_info_.shmaddr = nullptr;
    XImage* simg = XShmCreateImage(dpy, vis, static_cast<unsigned>(depth), ZPixmap, nullptr,
                                   &shm_info_, static_cast<unsigned>(width),
                                   static_cast<unsigned>(height));
    if (!simg) return false;
    const size_t bytes =
        static_cast<size_t>(simg->bytes_per_line) * static_cast<size_t>(simg->height);
    shm_info_.shmid = shmget(IPC_PRIVATE, bytes, IPC_CREAT | 0600);
    if (shm_info_.shmid < 0) {
      simg->data = nullptr;
      XDestroyImage(simg);
      return false;
    }
    void* addr = shmat(shm_info_.shmid, nullptr, 0);
    if (addr == reinterpret_cast<void*>(-1)) {
      simg->data = nullptr;
      XDestroyImage(simg);
      shmctl(shm_info_.shmid, IPC_RMID, nullptr);
      shm_info_.shmid = -1;
      return false;
    }
    shm_info_.shmaddr = static_cast<char*>(addr);
    shm_info_.readOnly = False;
    simg->data = shm_info_.shmaddr;
    XSync(dpy, False);
    g_shm_error = false;
    auto prev_handler = XSetErrorHandler(shm_error_handler);
    const Status ok = XShmAttach(dpy, &shm_info_);
    XSync(dpy, False);
    XSetErrorHandler(prev_handler);
    if (!ok || g_shm_error) {
      simg->data = nullptr;
      XDestroyImage(simg);
      shmdt(shm_info_.shmaddr);
      shm_info_.shmaddr = nullptr;
      shmctl(shm_info_.shmid, IPC_RMID, nullptr);
      shm_info_.shmid = -1;
      return false;
    }
    // 双方映射完成后立即标记 RMID，保证进程异常退出也能自动回收内核共享内存段。
    shmctl(shm_info_.shmid, IPC_RMID, nullptr);
    shm_info_.shmid = -1;
    shm_attached_ = true;
    ximg_ = simg;
    width_ = width;
    height_ = height;

    XGCValues gcv{};
    gcv.graphics_exposures = False;
    blit_gc_ = XCreateGC(dpy, win, GCGraphicsExposures, &gcv);
    copy_gc_ = XCreateGC(dpy, win, GCGraphicsExposures, &gcv);
    win_initialized_ = false;
    out_surface = cairo_image_surface_create_for_data(
        reinterpret_cast<unsigned char*>(shm_info_.shmaddr), CAIRO_FORMAT_RGB24, width, height,
        simg->bytes_per_line);
    return true;
  }

  void destroy(Display* dpy) override {
    if (shm_attached_ && dpy) {
      XShmDetach(dpy, &shm_info_);
      XSync(dpy, False);
      shm_attached_ = false;
      shm_busy_ = false;
    }
    if (ximg_) {
      ximg_->data = nullptr;
      XDestroyImage(ximg_);
      ximg_ = nullptr;
    }
    if (shm_info_.shmaddr && shm_info_.shmaddr != reinterpret_cast<char*>(-1)) {
      shmdt(shm_info_.shmaddr);
      shm_info_.shmaddr = nullptr;
    }
    if (shm_info_.shmid >= 0) {
      shmctl(shm_info_.shmid, IPC_RMID, nullptr);
      shm_info_.shmid = -1;
    }
    if (blit_gc_ && dpy) {
      XFreeGC(dpy, blit_gc_);
      blit_gc_ = nullptr;
    }
    if (copy_gc_ && dpy) {
      XFreeGC(dpy, copy_gc_);
      copy_gc_ = nullptr;
    }
    width_ = 0;
    height_ = 0;
    win_initialized_ = false;
  }

  void sync_before_draw(Display* dpy) override {
    if (shm_busy_ && dpy) {
      XSync(dpy, False);
      shm_busy_ = false;
    }
  }

  void present(Display* dpy, Window win, const ui::FrameUpdate& update, double scale,
               uint64_t& blit_count, uint64_t& upload_pixels, ui::Rect& last_rect) override {
    if (!dpy || !win || !blit_gc_ || !shm_attached_ || !ximg_) return;
    // 窗口已初始化且为滚动增量帧时，用服务端 XCopyArea 平移已有像素，
    // 仅对 dirty_rects 走 XShmPutImage，把 XWayland / 合成器 damage 面积压到最小。
    if (win_initialized_ && update.has_scroll && !update.scroll_rect.empty() &&
        !update.dirty_rects.empty() && copy_gc_) {
      int sx = 0, sy = 0, sw = 0, sh = 0;
      clamp_ui_rect(width_, height_, update.scroll_rect, scale, sx, sy, sw, sh);
      const int idy = static_cast<int>(std::lround(update.scroll_dy * std::max(1.0, scale)));
      if (sw > 0 && sh > std::abs(idy)) {
        if (idy < 0) {
          const int shift = -idy;
          XCopyArea(dpy, win, win, copy_gc_, sx, sy + shift, static_cast<unsigned>(sw),
                    static_cast<unsigned>(sh - shift), sx, sy);
        } else if (idy > 0) {
          const int shift = idy;
          XCopyArea(dpy, win, win, copy_gc_, sx, sy, static_cast<unsigned>(sw),
                    static_cast<unsigned>(sh - shift), sx, sy + shift);
        }
        bool any = false;
        for (const ui::Rect& dr : update.dirty_rects) {
          int rx = 0, ry = 0, rw = 0, rh = 0;
          clamp_ui_rect(width_, height_, dr, scale, rx, ry, rw, rh);
          if (rw <= 0 || rh <= 0) continue;
          XShmPutImage(dpy, win, blit_gc_, ximg_, rx, ry, rx, ry, static_cast<unsigned>(rw),
                       static_cast<unsigned>(rh), False);
          upload_pixels += static_cast<uint64_t>(rw) * static_cast<uint64_t>(rh);
          any = true;
        }
        if (any || idy != 0) {
          XFlush(dpy);
          shm_busy_ = true;
          ++blit_count;
          int bx = 0, by = 0, bw = 0, bh = 0;
          clamp_ui_rect(width_, height_, update.bounds, scale, bx, by, bw, bh);
          last_rect = ui::Rect{static_cast<double>(bx), static_cast<double>(by),
                               static_cast<double>(bw), static_cast<double>(bh)};
        }
        return;
      }
    }
    // 首帧未初始化且含滚动（scroll_copy 未移窗口像素）、或整屏平移/无脏矩形列表时回落提交 update.bounds。
    if ((update.has_scroll && !win_initialized_) || update.has_scroll ||
        update.dirty_rects.empty()) {
      int bx = 0, by = 0, bw = 0, bh = 0;
      clamp_ui_rect(width_, height_, update.bounds, scale, bx, by, bw, bh);
      blit_rect(dpy, win, bx, by, bw, bh, blit_count, upload_pixels, last_rect);
      return;
    }
    // 按实际脏矩形逐块提交 XShmPutImage，避免对角两块小区域更新把外接框里的整窗像素都推给合成器。
    bool any = false;
    for (const ui::Rect& dr : update.dirty_rects) {
      int rx = 0, ry = 0, rw = 0, rh = 0;
      clamp_ui_rect(width_, height_, dr, scale, rx, ry, rw, rh);
      if (rw <= 0 || rh <= 0) continue;
      XShmPutImage(dpy, win, blit_gc_, ximg_, rx, ry, rx, ry, static_cast<unsigned>(rw),
                   static_cast<unsigned>(rh), False);
      upload_pixels += static_cast<uint64_t>(rw) * static_cast<uint64_t>(rh);
      any = true;
    }
    if (any) {
      XFlush(dpy);
      shm_busy_ = true;
      ++blit_count;
      int bx = 0, by = 0, bw = 0, bh = 0;
      clamp_ui_rect(width_, height_, update.bounds, scale, bx, by, bw, bh);
      last_rect = ui::Rect{static_cast<double>(bx), static_cast<double>(by),
                           static_cast<double>(bw), static_cast<double>(bh)};
    }
  }

  void blit_rect(Display* dpy, Window win, int x, int y, int w, int h, uint64_t& blit_count,
                 uint64_t& upload_pixels, ui::Rect& last_rect) override {
    if (!dpy || !win || !blit_gc_ || !shm_attached_ || !ximg_) return;
    int bx = 0, by = 0, bw = 0, bh = 0;
    clamp_rect_bounds(width_, height_, x, y, w, h, bx, by, bw, bh);
    if (bw <= 0 || bh <= 0) return;
    XShmPutImage(dpy, win, blit_gc_, ximg_, bx, by, bx, by, static_cast<unsigned>(bw),
                 static_cast<unsigned>(bh), False);
    // 异步冲出后让合成器在 poll 休眠期并行读取，下一帧写入 SHM 前再 XSync 防撕裂。
    XFlush(dpy);
    shm_busy_ = true;
    ++blit_count;
    upload_pixels += static_cast<uint64_t>(bw) * static_cast<uint64_t>(bh);
    last_rect = ui::Rect{static_cast<double>(bx), static_cast<double>(by),
                         static_cast<double>(bw), static_cast<double>(bh)};
    if (bx == 0 && by == 0 && bw == width_ && bh == height_) win_initialized_ = true;
  }

 private:
  XImage* ximg_ = nullptr;
  XShmSegmentInfo shm_info_{};
  GC blit_gc_ = nullptr;
  GC copy_gc_ = nullptr;
  bool shm_attached_ = false;
  bool shm_busy_ = false;
  bool win_initialized_ = false;
  int width_ = 0;
  int height_ = 0;
};

/// VNC / 远程 X11 增量呈现后端：
/// 在服务端用 XCopyArea(win -> win) 触发 VNC CopyRect 复用已存在像素，
/// 只通过 XPutImage 上传新露出的最小脏条带与滚动条/缩略图区，避免整区 ~80KB 像素重编码。
class RemoteCopyPresentBackend final : public X11PresentBackend {
 public:
  const char* name() const override { return "copy"; }

  bool create(Display* dpy, Window win, int width, int height,
              cairo_surface_t*& out_surface) override {
    Visual* vis = nullptr;
    int depth = 0;
    if (!truecolor_lsb_24_32(dpy, vis, depth)) return false;

    out_surface = cairo_image_surface_create(CAIRO_FORMAT_RGB24, width, height);
    if (!out_surface || cairo_surface_status(out_surface) != CAIRO_STATUS_SUCCESS) {
      if (out_surface) cairo_surface_destroy(out_surface);
      out_surface = nullptr;
      return false;
    }
    ximg_ = XCreateImage(dpy, vis, static_cast<unsigned>(depth), ZPixmap, 0,
                         reinterpret_cast<char*>(cairo_image_surface_get_data(out_surface)),
                         static_cast<unsigned>(width), static_cast<unsigned>(height), 32,
                         cairo_image_surface_get_stride(out_surface));
    if (!ximg_) {
      cairo_surface_destroy(out_surface);
      out_surface = nullptr;
      return false;
    }

    XGCValues blit_gcv{};
    blit_gcv.graphics_exposures = False;
    blit_gc_ = XCreateGC(dpy, win, GCGraphicsExposures, &blit_gcv);
    // CopyArea 开启 GraphicsExposures：若窗口局部曾被其它浮窗遮挡，X11 会回传遮挡矩形，
    // 由事件循环用本地完好 ximg_ 精确补画，未遮挡时零额外开销。
    XGCValues copy_gcv{};
    copy_gcv.graphics_exposures = True;
    copy_gc_ = XCreateGC(dpy, win, GCGraphicsExposures, &copy_gcv);
    width_ = width;
    height_ = height;
    win_initialized_ = false;
    return true;
  }

  void destroy(Display* dpy) override {
    if (ximg_) {
      ximg_->data = nullptr;
      XDestroyImage(ximg_);
      ximg_ = nullptr;
    }
    if (blit_gc_ && dpy) {
      XFreeGC(dpy, blit_gc_);
      blit_gc_ = nullptr;
    }
    if (copy_gc_ && dpy) {
      XFreeGC(dpy, copy_gc_);
      copy_gc_ = nullptr;
    }
    width_ = 0;
    height_ = 0;
    win_initialized_ = false;
  }

  void present(Display* dpy, Window win, const ui::FrameUpdate& update, double scale,
               uint64_t& blit_count, uint64_t& upload_pixels, ui::Rect& last_rect) override {
    if (!dpy || !win || !blit_gc_ || !ximg_) return;

    if (win_initialized_ && update.has_scroll && !update.scroll_rect.empty()) {
      int sx = 0, sy = 0, sw = 0, sh = 0;
      clamp_ui_rect(width_, height_, update.scroll_rect, scale, sx, sy, sw, sh);
      const int idy = static_cast<int>(std::lround(update.scroll_dy * std::max(1.0, scale)));
      if (idy != 0 && sw > 0 && sh > std::abs(idy) && copy_gc_) {
        if (idy < 0) {
          const int shift = -idy;
          XCopyArea(dpy, win, win, copy_gc_, sx, sy + shift, static_cast<unsigned>(sw),
                    static_cast<unsigned>(sh - shift), sx, sy);
        } else {
          const int shift = idy;
          XCopyArea(dpy, win, win, copy_gc_, sx, sy, static_cast<unsigned>(sw),
                    static_cast<unsigned>(sh - shift), sx, sy + shift);
        }
      }
      int uploaded = 0;
      for (const ui::Rect& dr : update.dirty_rects) {
        int rx = 0, ry = 0, rw = 0, rh = 0;
        clamp_ui_rect(width_, height_, dr, scale, rx, ry, rw, rh);
        if (rw <= 0 || rh <= 0) continue;
        XPutImage(dpy, win, blit_gc_, ximg_, rx, ry, rx, ry, static_cast<unsigned>(rw),
                  static_cast<unsigned>(rh));
        upload_pixels += static_cast<uint64_t>(rw) * static_cast<uint64_t>(rh);
        ++uploaded;
      }
      if (uploaded > 0 || idy != 0) {
        XFlush(dpy);
        ++blit_count;
        int bx = 0, by = 0, bw = 0, bh = 0;
        clamp_ui_rect(width_, height_, update.bounds, scale, bx, by, bw, bh);
        last_rect = ui::Rect{static_cast<double>(bx), static_cast<double>(by),
                             static_cast<double>(bw), static_cast<double>(bh)};
      }
      return;
    }

    if (!win_initialized_ || update.dirty_rects.empty()) {
      int bx = 0, by = 0, bw = 0, bh = 0;
      clamp_ui_rect(width_, height_, update.bounds, scale, bx, by, bw, bh);
      blit_rect(dpy, win, bx, by, bw, bh, blit_count, upload_pixels, last_rect);
      win_initialized_ = true;
      return;
    }

    bool any = false;
    for (const ui::Rect& dr : update.dirty_rects) {
      int rx = 0, ry = 0, rw = 0, rh = 0;
      clamp_ui_rect(width_, height_, dr, scale, rx, ry, rw, rh);
      if (rw <= 0 || rh <= 0) continue;
      XPutImage(dpy, win, blit_gc_, ximg_, rx, ry, rx, ry, static_cast<unsigned>(rw),
                static_cast<unsigned>(rh));
      upload_pixels += static_cast<uint64_t>(rw) * static_cast<uint64_t>(rh);
      any = true;
    }
    if (any) {
      XFlush(dpy);
      ++blit_count;
      int bx = 0, by = 0, bw = 0, bh = 0;
      clamp_ui_rect(width_, height_, update.bounds, scale, bx, by, bw, bh);
      last_rect = ui::Rect{static_cast<double>(bx), static_cast<double>(by),
                           static_cast<double>(bw), static_cast<double>(bh)};
      win_initialized_ = true;
    }
  }

  void blit_rect(Display* dpy, Window win, int x, int y, int w, int h, uint64_t& blit_count,
                 uint64_t& upload_pixels, ui::Rect& last_rect) override {
    if (!dpy || !win || !blit_gc_ || !ximg_) return;
    int bx = 0, by = 0, bw = 0, bh = 0;
    clamp_rect_bounds(width_, height_, x, y, w, h, bx, by, bw, bh);
    if (bw <= 0 || bh <= 0) return;
    XPutImage(dpy, win, blit_gc_, ximg_, bx, by, bx, by, static_cast<unsigned>(bw),
              static_cast<unsigned>(bh));
    XFlush(dpy);
    ++blit_count;
    upload_pixels += static_cast<uint64_t>(bw) * static_cast<uint64_t>(bh);
    last_rect = ui::Rect{static_cast<double>(bx), static_cast<double>(by),
                         static_cast<double>(bw), static_cast<double>(bh)};
    if (bx == 0 && by == 0 && bw == width_ && bh == height_) win_initialized_ = true;
  }

 private:
  XImage* ximg_ = nullptr;
  GC blit_gc_ = nullptr;
  GC copy_gc_ = nullptr;
  int width_ = 0;
  int height_ = 0;
  bool win_initialized_ = false;
};

/// 服务端 Pixmap + Xlib 兜底后端：兼容非 24/32-bit LSBFirst TrueColor 的罕见 X11 视觉。
class PixmapXlibBackend final : public X11PresentBackend {
 public:
  const char* name() const override { return "xlib"; }

  bool create(Display* dpy, Window win, int width, int height,
              cairo_surface_t*& out_surface) override {
    const int screen = DefaultScreen(dpy);
    Visual* vis = DefaultVisual(dpy, screen);
    const int depth = DefaultDepth(dpy, screen);
    back_pix_ = XCreatePixmap(dpy, win, static_cast<unsigned>(width),
                              static_cast<unsigned>(height), static_cast<unsigned>(depth));
    if (!back_pix_) return false;
    out_surface = cairo_xlib_surface_create(dpy, back_pix_, vis, width, height);
    XGCValues gcv{};
    gcv.graphics_exposures = False;
    blit_gc_ = XCreateGC(dpy, win, GCGraphicsExposures, &gcv);
    width_ = width;
    height_ = height;
    return true;
  }

  void destroy(Display* dpy) override {
    if (back_pix_ && dpy) {
      XFreePixmap(dpy, back_pix_);
      back_pix_ = 0;
    }
    if (blit_gc_ && dpy) {
      XFreeGC(dpy, blit_gc_);
      blit_gc_ = nullptr;
    }
    width_ = 0;
    height_ = 0;
  }

  void present(Display* dpy, Window win, const ui::FrameUpdate& update, double scale,
               uint64_t& blit_count, uint64_t& upload_pixels, ui::Rect& last_rect) override {
    int bx = 0, by = 0, bw = 0, bh = 0;
    clamp_ui_rect(width_, height_, update.bounds, scale, bx, by, bw, bh);
    blit_rect(dpy, win, bx, by, bw, bh, blit_count, upload_pixels, last_rect);
  }

  void blit_rect(Display* dpy, Window win, int x, int y, int w, int h, uint64_t& blit_count,
                 uint64_t& upload_pixels, ui::Rect& last_rect) override {
    if (!dpy || !win || !blit_gc_ || !back_pix_) return;
    int bx = 0, by = 0, bw = 0, bh = 0;
    clamp_rect_bounds(width_, height_, x, y, w, h, bx, by, bw, bh);
    if (bw <= 0 || bh <= 0) return;
    XCopyArea(dpy, back_pix_, win, blit_gc_, bx, by, static_cast<unsigned>(bw),
              static_cast<unsigned>(bh), bx, by);
    XFlush(dpy);
    ++blit_count;
    upload_pixels += static_cast<uint64_t>(bw) * static_cast<uint64_t>(bh);
    last_rect = ui::Rect{static_cast<double>(bx), static_cast<double>(by),
                         static_cast<double>(bw), static_cast<double>(bh)};
  }

 private:
  Pixmap back_pix_ = 0;
  GC blit_gc_ = nullptr;
  int width_ = 0;
  int height_ = 0;
};

}  // namespace

std::unique_ptr<X11PresentBackend> create_x11_shm_backend() {
  return std::make_unique<ShmPresentBackend>();
}

std::unique_ptr<X11PresentBackend> create_x11_remote_copy_backend() {
  return std::make_unique<RemoteCopyPresentBackend>();
}

std::unique_ptr<X11PresentBackend> create_x11_pixmap_backend() {
  return std::make_unique<PixmapXlibBackend>();
}

std::unique_ptr<X11PresentBackend> create_x11_present_backend(Display* dpy) {
  if (const char* ov = std::getenv("QUANTA_X11_PRESENT"); ov && *ov) {
    if (std::strcmp(ov, "shm") == 0) return create_x11_shm_backend();
    if (std::strcmp(ov, "copy") == 0) return create_x11_remote_copy_backend();
    if (std::strcmp(ov, "xlib") == 0) return create_x11_pixmap_backend();
  }
  Visual* vis = nullptr;
  int depth = 0;
  if (!dpy || !truecolor_lsb_24_32(dpy, vis, depth)) return create_x11_pixmap_backend();
  // 本地 Xtigervnc 同样支持 MIT-SHM，必须保留零拷贝 ShmPresentBackend 才能把应用 CPU 压在 ~0.06s；
  // 仅当无法走共享内存（如纯远程 TCP X11）时再切到 RemoteCopyPresentBackend。
  if (is_remote_tcp_display(dpy)) return create_x11_remote_copy_backend();
  return create_x11_shm_backend();
}

class X11RenderBackend final : public RenderSurfaceBackend {
 public:
  X11RenderBackend(Display* dpy, Window win, X11SurfacePresenter::BackendFactory factory)
      : dpy_(dpy), win_(win), factory_(std::move(factory)) {}
  ~X11RenderBackend() override { teardown_buffers(); }

  const char* name() const override { return impl_ ? impl_->name() : "none"; }
  int max_slots() const override { return 1; }
  bool using_shm() const { return impl_ && impl_->using_shm(); }
  bool ready() const { return surface_ != nullptr && impl_ != nullptr; }

  void set_target_pixels(int px_w, int px_h) {
    target_px_w_ = std::max(1, px_w);
    target_px_h_ = std::max(1, px_h);
  }

  bool ensure_buffers(int width, int height, double scale) override {
    teardown_buffers();
    scale_ = std::max(1.0, scale);
    const int px_w = std::max(target_px_w_, static_cast<int>(std::lround(width * scale_)));
    const int px_h = std::max(target_px_h_, static_cast<int>(std::lround(height * scale_)));
    std::unique_ptr<X11PresentBackend> chosen =
        factory_ ? factory_(dpy_) : create_x11_present_backend(dpy_);
    if (!chosen || !chosen->create(dpy_, win_, px_w, px_h, surface_)) {
      if (chosen) chosen->destroy(dpy_);
      chosen = create_x11_remote_copy_backend();
      if (!chosen->create(dpy_, win_, px_w, px_h, surface_)) {
        chosen->destroy(dpy_);
        chosen = create_x11_pixmap_backend();
        if (!chosen->create(dpy_, win_, px_w, px_h, surface_)) {
          chosen->destroy(dpy_);
          return false;
        }
      }
    }
    if (surface_) cairo_surface_set_device_scale(surface_, scale_, scale_);
    impl_ = std::move(chosen);
    return surface_ != nullptr;
  }

  void teardown_buffers() override {
    if (impl_) {
      impl_->destroy(dpy_);
      impl_.reset();
    }
    if (surface_) {
      cairo_surface_destroy(surface_);
      surface_ = nullptr;
    }
  }

  int acquire_back_slot(int front_idx) override {
    (void)front_idx;
    return 0;
  }

  cairo_surface_t* slot_surface(int idx) override { return idx == 0 ? surface_ : nullptr; }

  void begin_write(int idx) override {
    (void)idx;
    if (impl_) impl_->sync_before_draw(dpy_);
  }

  void present(int slot_idx, const ui::FrameUpdate& update, uint64_t& blit_count,
               uint64_t& upload_pixels, ui::Rect& last_rect) override {
    (void)slot_idx;
    if (impl_) impl_->present(dpy_, win_, update, scale_, blit_count, upload_pixels, last_rect);
  }

  void blit_rect(int x, int y, int w, int h, uint64_t& blit_count, uint64_t& upload_pixels,
                 ui::Rect& last_rect) {
    if (impl_) impl_->blit_rect(dpy_, win_, x, y, w, h, blit_count, upload_pixels, last_rect);
  }

 private:
  Display* dpy_ = nullptr;
  Window win_ = 0;
  X11SurfacePresenter::BackendFactory factory_;
  std::unique_ptr<X11PresentBackend> impl_;
  cairo_surface_t* surface_ = nullptr;
  double scale_ = 1.0;
  int target_px_w_ = 0;
  int target_px_h_ = 0;
};

void X11SurfacePresenter::teardown_device() {
  host_.set_backend(nullptr);
  raw_backend_ = nullptr;
  pixel_width_ = 0;
  pixel_height_ = 0;
}

void X11SurfacePresenter::make_device(Display* dpy, Window win, ui::Workspace& ws, int width,
                                      int height, double scale) {
  dpy_ = dpy;
  win_ = win;
  pixel_width_ = std::max(1, width);
  pixel_height_ = std::max(1, height);
  scale = std::max(1.0, scale);
  const int logical_w = std::max(1, static_cast<int>(std::lround(pixel_width_ / scale)));
  const int logical_h = std::max(1, static_cast<int>(std::lround(pixel_height_ / scale)));
  if (!raw_backend_) {
    auto b = std::make_unique<X11RenderBackend>(dpy_, win_, backend_factory_);
    raw_backend_ = b.get();
    host_.set_backend(std::move(b));
  } else {
    host_.teardown();
  }
  raw_backend_->set_target_pixels(pixel_width_, pixel_height_);
  bool recreated = false;
  host_.ensure_device(&ws, logical_w, logical_h, scale, recreated);
}

bool X11SurfacePresenter::has_backbuffer() const {
  return raw_backend_ && raw_backend_->ready() && host_.has_surface();
}

bool X11SurfacePresenter::using_shm() const {
  return raw_backend_ && raw_backend_->using_shm();
}

const char* X11SurfacePresenter::backend_name() const {
  return raw_backend_ ? raw_backend_->name() : "none";
}

void X11SurfacePresenter::blit(int x, int y, int w, int h) {
  if (!raw_backend_ || !dpy_ || !win_) return;
  raw_backend_->blit_rect(x, y, w, h, blit_count_, upload_pixels_, last_blit_rect_);
  has_manual_blit_ = true;
}

bool X11SurfacePresenter::render(ui::Workspace& ws) {
  if (!has_backbuffer()) return false;
  has_manual_blit_ = false;
  return host_.render_current(ws);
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

X11DisplayCaps probe_x11_display_caps(Display* dpy) {
  X11DisplayCaps caps;
  caps.env_remote_desktop =
      std::getenv("VNCDESKTOP") || std::getenv("X2GO_SESSION") ||
      std::getenv("NXSESSIONID") || std::getenv("XRDP_SESSION");
  caps.ssh_connection = std::getenv("SSH_CONNECTION") != nullptr;
  caps.remote_tcp = is_remote_tcp_display(dpy);
  if (dpy) {
    int n_ext = 0;
    if (char** exts = XListExtensions(dpy, &n_ext)) {
      for (int i = 0; i < n_ext; ++i) {
        if (std::strcmp(exts[i], "VNC-EXTENSION") == 0) caps.vnc_extension = true;
        if (std::strcmp(exts[i], "DRI3") == 0) caps.dri3 = true;
        if (std::strcmp(exts[i], "XWAYLAND") == 0) caps.xwayland = true;
      }
      XFreeExtensionList(exts);
    }
  }
  return caps;
}

X11DisplayProfile resolve_x11_display_profile(const X11DisplayCaps& caps) {
  X11DisplayProfile prof;
  const bool remote = is_remote_caps(caps);
  prof.smooth_scroll = !remote;
  prof.wheel_rows = remote ? 6 : 3;
  prof.glyph_mode =
      remote ? ui::GlyphRasterMode::SubpixelQuantized : ui::GlyphRasterMode::Default;
  return prof;
}

X11DisplayProfile detect_x11_display_profile(Display* dpy) {
  X11DisplayProfile prof = resolve_x11_display_profile(probe_x11_display_caps(dpy));

  if (const char* ov = std::getenv("QUANTA_SMOOTH_SCROLL"); ov && *ov) {
    prof.smooth_scroll = std::strcmp(ov, "0") != 0 && std::strcmp(ov, "false") != 0;
  }
  if (const char* ov = std::getenv("QUANTA_WHEEL_ROWS"); ov && *ov) {
    const int n = std::atoi(ov);
    if (n >= 1 && n <= 24) prof.wheel_rows = n;
  }
  const char* gm_ov = std::getenv("QUANTA_GLYPH_MODE");
  if (!gm_ov || !*gm_ov) gm_ov = std::getenv("QUANTA_VNC_GLYPH_MODE");
  if (gm_ov && *gm_ov) {
    if (std::strcmp(gm_ov, "subpixel_quantized") == 0 || std::strcmp(gm_ov, "quantized") == 0) {
      prof.glyph_mode = ui::GlyphRasterMode::SubpixelQuantized;
    } else if (std::strcmp(gm_ov, "aliased") == 0) {
      prof.glyph_mode = ui::GlyphRasterMode::Aliased;
    } else if (std::strcmp(gm_ov, "default") == 0) {
      prof.glyph_mode = ui::GlyphRasterMode::Default;
    }
  }
  return prof;
}

bool detect_x11_smooth_scroll(Display* dpy) {
  return detect_x11_display_profile(dpy).smooth_scroll;
}

double detect_x11_scale(Display* dpy) {
  if (const double s = parse_scale_env("QUANTA_SCALE"); s > 0.0) return s;
  if (const double s = parse_scale_env("GDK_SCALE"); s > 0.0) return s;
  if (const double s = parse_scale_env("QT_SCALE_FACTOR"); s > 0.0) return s;
  if (const double s = parse_xft_dpi_scale(dpy); s > 0.0) return s;
  return 1.0;
}

double resolve_x11_scale(Display* dpy, double configured_scale) {
  if (configured_scale > 0.0) return std::clamp(configured_scale, 1.0, 3.0);
  return detect_x11_scale(dpy);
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

double detect_x11_refresh_hz(Display* dpy, Window win) {
#ifdef QUANTA_HAVE_XRANDR
  if (!dpy) return 60.0;
  int ev_base = 0, err_base = 0;
  if (!XRRQueryExtension(dpy, &ev_base, &err_base)) return 60.0;
  const Window root = DefaultRootWindow(dpy);
  int cx = 0, cy = 0;
  bool have_center = false;
  if (win) {
    XWindowAttributes wa{};
    if (XGetWindowAttributes(dpy, win, &wa)) {
      int rx = 0, ry = 0;
      Window child = 0;
      if (XTranslateCoordinates(dpy, win, root, wa.width / 2, wa.height / 2, &rx, &ry, &child)) {
        cx = rx;
        cy = ry;
        have_center = true;
      }
    }
  }
  double best_hz = 0.0;
  if (XRRScreenResources* res = XRRGetScreenResourcesCurrent(dpy, root)) {
    for (int i = 0; i < res->ncrtc; ++i) {
      XRRCrtcInfo* ci = XRRGetCrtcInfo(dpy, res, res->crtcs[i]);
      if (!ci) continue;
      const bool inside_crtc = have_center && ci->mode != None && cx >= ci->x &&
                               cx < ci->x + static_cast<int>(ci->width) && cy >= ci->y &&
                               cy < ci->y + static_cast<int>(ci->height);
      if (ci->mode != None && (inside_crtc || best_hz <= 0.0)) {
        for (int m = 0; m < res->nmode; ++m) {
          if (res->modes[m].id != ci->mode) continue;
          const XRRModeInfo& mi = res->modes[m];
          const double denom = static_cast<double>(mi.hTotal) * static_cast<double>(mi.vTotal);
          if (denom > 0.0 && mi.dotClock > 0) {
            best_hz = static_cast<double>(mi.dotClock) / denom;
          }
          break;
        }
      }
      XRRFreeCrtcInfo(ci);
      if (inside_crtc && best_hz > 0.0) break;
    }
    XRRFreeScreenResources(res);
  }
  if (best_hz <= 0.0) {
    if (XRRScreenConfiguration* sc = XRRGetScreenInfo(dpy, root)) {
      const short rate = XRRConfigCurrentRate(sc);
      if (rate > 0) best_hz = static_cast<double>(rate);
      XRRFreeScreenConfigInfo(sc);
    }
  }
  if (best_hz > 0.0 && std::isfinite(best_hz)) {
    return std::clamp(best_hz, 30.0, 360.0);
  }
#else
  (void)dpy;
  (void)win;
#endif
  return 60.0;
}

long long refresh_hz_to_interval_us(double hz, bool using_shm) {
  const double clamped = std::isfinite(hz) ? std::clamp(hz, 30.0, 360.0) : 60.0;
  const long long interval_us = static_cast<long long>(std::llround(1000000.0 / clamped));
  // 非 SHM（如纯远程 TCP X11）维持 >=16ms 下限，避免网络带宽被高刷动画打满。
  return using_shm ? std::max(2700LL, interval_us) : std::max(16000LL, interval_us);
}

}  // namespace platform
