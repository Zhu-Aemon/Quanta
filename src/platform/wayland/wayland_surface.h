#pragma once

#include <wayland-client.h>

#include <cstddef>
#include <cstdint>
#include <functional>

#include "platform/surface_host.h"

struct wp_viewport;

namespace platform {

/// 原生 Wayland wl_shm 多槽交换链后端（接入 SurfaceHost 统一呈现主干）：
/// - 使用 memfd 共享内存缓冲 + wl_buffer.release 忙闲追踪，零拷贝直交合成器；
/// - 配合 wp_viewport 映射物理像素缓冲至逻辑尺寸，原生支持 1.25x/1.5x/1.75x/2x 分数缩放；
/// - 仅提交实际脏矩形的 wl_surface_damage_buffer，消除 XWayland 转发与整窗 damage。
class WaylandShmBackend final : public RenderSurfaceBackend {
 public:
  static constexpr int kSlotCount = 2;

  WaylandShmBackend(wl_shm* shm, wl_surface* surface, wp_viewport* viewport);
  ~WaylandShmBackend() override;

  const char* name() const override { return "wl_shm"; }
  int max_slots() const override { return kSlotCount; }

  bool ensure_buffers(int width, int height, double scale) override;
  void teardown_buffers() override;
  int acquire_back_slot(int front_idx) override;
  cairo_surface_t* slot_surface(int idx) override;
  void present(int slot_idx, const ui::FrameUpdate& update, uint64_t& blit_count,
               uint64_t& upload_pixels, ui::Rect& last_rect) override;

  void set_surface_handles(wl_shm* shm, wl_surface* surface, wp_viewport* viewport) {
    shm_ = shm;
    surface_ = surface;
    viewport_ = viewport;
  }
  /// 设置 compositor 逻辑窗口尺寸与物理像素尺寸（分离 ui_scale 与 compositor_scale，避免 viewport 抵消放大）。
  void set_window_geometry(int win_logical_w, int win_logical_h, int buf_px_w, int buf_px_h) {
    win_logical_w_ = win_logical_w;
    win_logical_h_ = win_logical_h;
    target_px_w_ = buf_px_w;
    target_px_h_ = buf_px_h;
  }

  /// 在 wl_surface.commit 前调用（例如注册 wl_surface.frame 回调）。
  std::function<void()> on_before_commit;

  int pixel_width() const { return px_w_; }
  int pixel_height() const { return px_h_; }
  bool has_buffers() const { return slots_[0].surface != nullptr; }

  static void handle_buffer_release(void* data, wl_buffer* buffer);

 private:
  struct Slot {
    int fd = -1;
    void* data = nullptr;
    size_t size = 0;
    int stride = 0;
    wl_shm_pool* pool = nullptr;
    wl_buffer* buffer = nullptr;
    cairo_surface_t* surface = nullptr;
    bool busy = false;
  };

  wl_shm* shm_ = nullptr;
  wl_surface* surface_ = nullptr;
  wp_viewport* viewport_ = nullptr;
  Slot slots_[kSlotCount]{};
  int logical_w_ = 0;
  int logical_h_ = 0;
  int win_logical_w_ = 0;
  int win_logical_h_ = 0;
  int target_px_w_ = 0;
  int target_px_h_ = 0;
  int px_w_ = 0;
  int px_h_ = 0;
  double scale_ = 1.0;
  bool committed_once_ = false;
};

}  // namespace platform
