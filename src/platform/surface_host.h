#pragma once

#include <cairo.h>

#include <cstdint>
#include <memory>
#include <vector>

#include "ui/cairo_painter.h"
#include "ui/painter.h"
#include "ui/workspace.h"

namespace platform {

/// 纯 CPU 渲染表面后端抽象：各平台（X11 / Win32 / macOS）只需实现缓冲分配与落屏提交，
/// 多缓冲脏区追踪、单趟 scroll_copy 源注入、CairoPainter 生命周期与度量同步统一由 SurfaceHost 承担。
class RenderSurfaceBackend {
 public:
  virtual ~RenderSurfaceBackend() = default;

  virtual const char* name() const = 0;
  /// 缓冲槽位上限：单缓冲就地修改（X11 / Win32）返回 1；交换链（macOS IOSurface）返回 <= 4。
  virtual int max_slots() const = 0;

  virtual bool ensure_buffers(int width, int height, double scale) = 0;
  virtual void teardown_buffers() = 0;

  /// 为下一帧挑一个可写槽位；所有槽位全忙时返回 -1（调用方稍后重试）。
  virtual int acquire_back_slot(int front_idx) = 0;
  /// 确保槽位已初始化且可直接创建/使用 Cairo image surface（允许惰性分配第 3/4 槽）。
  virtual cairo_surface_t* slot_surface(int idx) = 0;

  virtual void begin_write(int idx) { (void)idx; }
  virtual void end_write(int idx) { (void)idx; }
  virtual void present(int slot_idx, const ui::FrameUpdate& update, uint64_t& blit_count,
                       uint64_t& upload_pixels, ui::Rect& last_rect) = 0;
};

/// 跨平台纯 CPU 帧呈现主干（Backbone）：
/// - 单槽后端（X11 / Win32）：就地 scroll_copy + 最小脏区提交；
/// - 多槽交换链后端（macOS IOSurface）：通过 CairoPainter::set_scroll_source 把前帧直拷进新槽位，
///   消除「先整区拷前帧再原地 memmove」双倍拷贝，并在绘制后仅补拷未被本帧覆盖的残留脏矩形。
class SurfaceHost {
 public:
  SurfaceHost() = default;
  ~SurfaceHost() { teardown(); }

  SurfaceHost(const SurfaceHost&) = delete;
  SurfaceHost& operator=(const SurfaceHost&) = delete;

  void set_backend(std::unique_ptr<RenderSurfaceBackend> backend);
  RenderSurfaceBackend* backend() const { return backend_.get(); }

  void teardown();
  void teardown_surfaces();
  /// 顶部留给原生窗口自绘标题栏的像素高度（默认 0）；Win32 自定义标题栏用它把 Workspace 整体下移。
  void set_content_top(int top);
  int content_top() const { return content_top_; }

  bool ensure_device(ui::Workspace* ws, int width, int height, double scale, bool& recreated);
  bool render_and_present(ui::Workspace& ws, int width, int height, double scale, bool& presented);
  bool render_current(ui::Workspace& ws);

  bool has_surface() const;
  double current_line_height() const;
  ui::CairoPainter* painter() const;

  int width() const { return width_; }
  int height() const { return height_; }
  double scale() const { return scale_; }
  uint64_t blit_count() const { return blit_count_; }
  uint64_t upload_pixels() const { return upload_pixels_; }
  ui::Rect last_blit_rect() const { return last_blit_rect_; }

 private:
  static constexpr int kMaxSlots = 4;

  bool ensure_slot_painter(int idx);
  void sync_uncovered_dirty(int src_idx, int dst_idx, const std::vector<ui::Rect>& covered);

  std::unique_ptr<RenderSurfaceBackend> backend_;
  cairo_t* cr_[kMaxSlots]{};
  std::unique_ptr<ui::CairoPainter> painters_[kMaxSlots];
  std::vector<ui::Rect> slot_dirty_[kMaxSlots];
  int front_idx_ = 0;
  bool has_presented_ = false;
  int width_ = 0;
  int height_ = 0;
  int content_top_ = 0;
  double scale_ = 1.0;
  int font_px_ = 0;
  ui::GlyphRasterMode glyph_mode_ = ui::GlyphRasterMode::Default;
  uint64_t blit_count_ = 0;
  uint64_t upload_pixels_ = 0;
  ui::Rect last_blit_rect_{};
};

}  // namespace platform
