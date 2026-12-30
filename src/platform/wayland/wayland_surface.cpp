#include "platform/wayland/wayland_surface.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "viewporter-client-protocol.h"

namespace platform {

namespace {

int create_shm_file(size_t size) {
  int fd = -1;
#ifdef __linux__
  fd = ::memfd_create("quanta-wl-shm", MFD_CLOEXEC);
#endif
  if (fd < 0) {
    char tpl[] = "/tmp/quanta-wl-shm-XXXXXX";
    fd = ::mkstemp(tpl);
    if (fd >= 0) {
      ::unlink(tpl);
      ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
  }
  if (fd < 0) return -1;
  if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

void clamp_ui_rect(int px_w, int px_h, const ui::Rect& r, double scale, int& bx, int& by, int& bw,
                   int& bh) {
  const double sc = std::max(1.0, scale);
  int x0 = static_cast<int>(std::floor(r.x * sc));
  int y0 = static_cast<int>(std::floor(r.y * sc));
  int x1 = static_cast<int>(std::ceil(r.right() * sc));
  int y1 = static_cast<int>(std::ceil(r.bottom() * sc));
  x0 = std::clamp(x0, 0, px_w);
  y0 = std::clamp(y0, 0, px_h);
  x1 = std::clamp(x1, x0, px_w);
  y1 = std::clamp(y1, y0, px_h);
  bx = x0;
  by = y0;
  bw = x1 - x0;
  bh = y1 - y0;
}

const wl_buffer_listener kBufferListener = {
    &WaylandShmBackend::handle_buffer_release,
};

}  // namespace

WaylandShmBackend::WaylandShmBackend(wl_shm* shm, wl_surface* surface, wp_viewport* viewport)
    : shm_(shm), surface_(surface), viewport_(viewport) {}

WaylandShmBackend::~WaylandShmBackend() { teardown_buffers(); }

void WaylandShmBackend::handle_buffer_release(void* data, wl_buffer*) {
  auto* slot = static_cast<Slot*>(data);
  if (slot) slot->busy = false;
}

bool WaylandShmBackend::ensure_buffers(int width, int height, double scale) {
  teardown_buffers();
  if (!shm_ || !surface_) return false;
  logical_w_ = std::max(1, width);
  logical_h_ = std::max(1, height);
  scale_ = std::clamp(scale, 1.0, 3.0);
  px_w_ = target_px_w_ > 0 ? target_px_w_
                           : std::max(1, static_cast<int>(std::lround(logical_w_ * scale_)));
  px_h_ = target_px_h_ > 0 ? target_px_h_
                           : std::max(1, static_cast<int>(std::lround(logical_h_ * scale_)));
  const int stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, px_w_);
  if (stride <= 0) return false;
  const size_t size = static_cast<size_t>(stride) * static_cast<size_t>(px_h_);

  for (int i = 0; i < kSlotCount; ++i) {
    Slot& s = slots_[i];
    s.fd = create_shm_file(size);
    if (s.fd < 0) {
      std::fprintf(stderr, "wayland: 创建 wl_shm 共享内存失败\n");
      teardown_buffers();
      return false;
    }
    s.data = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, s.fd, 0);
    if (s.data == MAP_FAILED) {
      s.data = nullptr;
      std::fprintf(stderr, "wayland: mmap wl_shm 失败\n");
      teardown_buffers();
      return false;
    }
    s.size = size;
    s.stride = stride;
    // 预触每页 4KB，避免首次滚动或全屏重绘时触发内核 memfd 缺页风暴造成 >20ms 卡顿。
    for (size_t off = 0; off < size; off += 4096) {
      static_cast<volatile unsigned char*>(s.data)[off] = 0;
    }
    s.pool = wl_shm_create_pool(shm_, s.fd, static_cast<int32_t>(size));
    if (!s.pool) {
      teardown_buffers();
      return false;
    }
    s.buffer = wl_shm_pool_create_buffer(s.pool, 0, px_w_, px_h_, stride, WL_SHM_FORMAT_XRGB8888);
    if (!s.buffer) {
      teardown_buffers();
      return false;
    }
    wl_buffer_add_listener(s.buffer, &kBufferListener, &s);
    s.surface = cairo_image_surface_create_for_data(static_cast<unsigned char*>(s.data),
                                                    CAIRO_FORMAT_RGB24, px_w_, px_h_, stride);
    if (!s.surface || cairo_surface_status(s.surface) != CAIRO_STATUS_SUCCESS) {
      teardown_buffers();
      return false;
    }
    cairo_surface_set_device_scale(s.surface, scale_, scale_);
    s.busy = false;
  }
  committed_once_ = false;
  return true;
}

void WaylandShmBackend::teardown_buffers() {
  for (int i = 0; i < kSlotCount; ++i) {
    Slot& s = slots_[i];
    if (s.surface) {
      cairo_surface_destroy(s.surface);
      s.surface = nullptr;
    }
    if (s.buffer) {
      wl_buffer_destroy(s.buffer);
      s.buffer = nullptr;
    }
    if (s.pool) {
      wl_shm_pool_destroy(s.pool);
      s.pool = nullptr;
    }
    if (s.data) {
      ::munmap(s.data, s.size);
      s.data = nullptr;
    }
    if (s.fd >= 0) {
      ::close(s.fd);
      s.fd = -1;
    }
    s.size = 0;
    s.stride = 0;
    s.busy = false;
  }
  committed_once_ = false;
}

int WaylandShmBackend::acquire_back_slot(int front_idx) {
  // 合成器若已通过 wl_buffer.release 释放当前前槽，优先原地复用：
  // 非滚动局部更新零拷贝，滚动 scroll_copy 单槽 memmove 命中 L3 缓存（~1.5ms vs 双槽跨缓冲 ~3.5ms）。
  if (front_idx >= 0 && front_idx < kSlotCount && !slots_[front_idx].busy) return front_idx;
  const int other = (front_idx + 1) % kSlotCount;
  if (!slots_[other].busy) return other;
  return other;
}

cairo_surface_t* WaylandShmBackend::slot_surface(int idx) {
  if (idx < 0 || idx >= kSlotCount) return nullptr;
  return slots_[idx].surface;
}

void WaylandShmBackend::present(int slot_idx, const ui::FrameUpdate& update, uint64_t& blit_count,
                                uint64_t& upload_pixels, ui::Rect& last_rect) {
  if (!surface_ || slot_idx < 0 || slot_idx >= kSlotCount) return;
  Slot& s = slots_[slot_idx];
  if (!s.buffer || !s.surface) return;

  cairo_surface_flush(s.surface);
  wl_surface_attach(surface_, s.buffer, 0, 0);
  if (viewport_) {
    const int dst_w = win_logical_w_ > 0 ? win_logical_w_ : logical_w_;
    const int dst_h = win_logical_h_ > 0 ? win_logical_h_ : logical_h_;
    wp_viewport_set_destination(viewport_, dst_w, dst_h);
  } else {
    wl_surface_set_buffer_scale(surface_, std::max(1, static_cast<int>(std::lround(scale_))));
  }

  // 2 槽交换链下，合成器需要本帧所有实际变化区域的 damage（含 scroll_rect 平移区）；
  // 首帧或整窗更新则直接 damage 整块物理缓冲。
  if (!committed_once_ || (update.dirty_rects.empty() && !update.has_scroll)) {
    wl_surface_damage_buffer(surface_, 0, 0, px_w_, px_h_);
    upload_pixels += static_cast<uint64_t>(px_w_) * static_cast<uint64_t>(px_h_);
    last_rect = ui::Rect{0, 0, static_cast<double>(px_w_), static_cast<double>(px_h_)};
  } else {
    if (update.has_scroll && !update.scroll_rect.empty()) {
      int sx = 0, sy = 0, sw = 0, sh = 0;
      clamp_ui_rect(px_w_, px_h_, update.scroll_rect, scale_, sx, sy, sw, sh);
      if (sw > 0 && sh > 0) {
        wl_surface_damage_buffer(surface_, sx, sy, sw, sh);
        upload_pixels += static_cast<uint64_t>(sw) * static_cast<uint64_t>(sh);
      }
    }
    for (const ui::Rect& dr : update.dirty_rects) {
      int rx = 0, ry = 0, rw = 0, rh = 0;
      clamp_ui_rect(px_w_, px_h_, dr, scale_, rx, ry, rw, rh);
      if (rw <= 0 || rh <= 0) continue;
      wl_surface_damage_buffer(surface_, rx, ry, rw, rh);
      upload_pixels += static_cast<uint64_t>(rw) * static_cast<uint64_t>(rh);
    }
    int bx = 0, by = 0, bw = 0, bh = 0;
    clamp_ui_rect(px_w_, px_h_, update.bounds, scale_, bx, by, bw, bh);
    last_rect = ui::Rect{static_cast<double>(bx), static_cast<double>(by),
                         static_cast<double>(bw), static_cast<double>(bh)};
  }

  s.busy = true;
  if (on_before_commit) on_before_commit();
  wl_surface_commit(surface_);
  committed_once_ = true;
  ++blit_count;
}

}  // namespace platform
