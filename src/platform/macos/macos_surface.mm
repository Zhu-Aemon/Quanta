#include "platform/macos/macos_surface.h"

#import <CoreGraphics/CoreGraphics.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>
#include <cairo.h>

#include <algorithm>
#include <cmath>

namespace platform {

class MacIOSurfaceBackend final : public RenderSurfaceBackend {
 public:
  static constexpr int kMaxSurfs = 4;

  MacIOSurfaceBackend() = default;
  ~MacIOSurfaceBackend() override { teardown_buffers(); }

  void set_view(NSView* view) { view_ = view; }
  const char* name() const override { return "macos_iosurface"; }
  int max_slots() const override { return kMaxSurfs; }

  bool ensure_buffers(int width, int height, double scale) override {
    teardown_buffers();
    width_ = std::max(1, width);
    height_ = std::max(1, height);
    scale_ = std::max(1.0, scale);
    px_width_ = std::max(1, static_cast<int>(std::lround(width_ * scale_)));
    px_height_ = std::max(1, static_cast<int>(std::lround(height_ * scale_)));
    return init_slot(0) && init_slot(1);
  }

  void teardown_buffers() override {
    for (int i = 0; i < kMaxSurfs; ++i) {
      if (io_cairo_[i]) {
        cairo_surface_destroy(io_cairo_[i]);
        io_cairo_[i] = nullptr;
      }
      if (io_surfs_[i]) {
        CFRelease(io_surfs_[i]);
        io_surfs_[i] = nullptr;
      }
      io_base_[i] = nullptr;
      io_stride_[i] = 0;
    }
    px_width_ = 0;
    px_height_ = 0;
  }

  int acquire_back_slot(int front_idx) override {
    for (int i = 0; i < kMaxSurfs; ++i) {
      if (i != front_idx && io_surfs_[i] && !IOSurfaceIsInUse(io_surfs_[i])) return i;
    }
    for (int i = 0; i < kMaxSurfs; ++i) {
      if (!io_surfs_[i] && init_slot(i)) return i;
    }
    return -1;
  }

  cairo_surface_t* slot_surface(int idx) override {
    if (idx < 0 || idx >= kMaxSurfs) return nullptr;
    if (!io_cairo_[idx] && !init_slot(idx)) return nullptr;
    return io_cairo_[idx];
  }

  void begin_write(int idx) override {
    if (idx < 0 || idx >= kMaxSurfs || !io_surfs_[idx]) return;
    IOSurfaceLock(io_surfs_[idx], 0, nullptr);
    io_base_[idx] = IOSurfaceGetBaseAddress(io_surfs_[idx]);
  }

  void end_write(int idx) override {
    if (idx < 0 || idx >= kMaxSurfs || !io_surfs_[idx]) return;
    IOSurfaceUnlock(io_surfs_[idx], 0, nullptr);
  }

  void present(int slot_idx, const ui::FrameUpdate& update, uint64_t& blit_count,
               uint64_t& upload_pixels, ui::Rect& last_rect) override {
    if (slot_idx < 0 || slot_idx >= kMaxSurfs || !io_surfs_[slot_idx]) return;
    ++blit_count;
    last_rect = update.bounds;
    upload_pixels += static_cast<uint64_t>(std::max(0.0, update.bounds.w * scale_)) *
                     static_cast<uint64_t>(std::max(0.0, update.bounds.h * scale_));
    if (view_ && view_.layer) {
      [CATransaction begin];
      [CATransaction setDisableActions:YES];
      view_.layer.contentsScale = scale_;
      view_.layer.contents = (__bridge id)io_surfs_[slot_idx];
      [CATransaction commit];
    } else if (view_) {
      [view_ setNeedsDisplay:YES];
    }
  }

 private:
  bool init_slot(int idx) {
    if (idx < 0 || idx >= kMaxSurfs) return false;
    if (io_surfs_[idx]) return true;
    if (px_width_ <= 0 || px_height_ <= 0) return false;

    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CFDataRef icc = srgb ? CGColorSpaceCopyICCData(srgb) : nullptr;
    const int bytes_per_row = ((px_width_ * 4 + 63) / 64) * 64;
    const size_t alloc_size =
        static_cast<size_t>(bytes_per_row) * static_cast<size_t>(px_height_);
    NSDictionary* props = @{
      (id)kIOSurfaceWidth : @(px_width_),
      (id)kIOSurfaceHeight : @(px_height_),
      (id)kIOSurfaceBytesPerElement : @4,
      (id)kIOSurfaceBytesPerRow : @(bytes_per_row),
      (id)kIOSurfaceAllocSize : @(alloc_size),
      (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA'),
    };
    io_surfs_[idx] = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (!io_surfs_[idx]) {
      if (icc) CFRelease(icc);
      if (srgb) CGColorSpaceRelease(srgb);
      return false;
    }
    if (icc) IOSurfaceSetValue(io_surfs_[idx], CFSTR("IOSurfaceColorSpace"), icc);
    if (icc) CFRelease(icc);
    if (srgb) CGColorSpaceRelease(srgb);

    IOSurfaceLock(io_surfs_[idx], 0, nullptr);
    io_base_[idx] = IOSurfaceGetBaseAddress(io_surfs_[idx]);
    io_stride_[idx] = static_cast<int>(IOSurfaceGetBytesPerRow(io_surfs_[idx]));
    IOSurfaceUnlock(io_surfs_[idx], 0, nullptr);

    io_cairo_[idx] = cairo_image_surface_create_for_data(
        static_cast<unsigned char*>(io_base_[idx]), CAIRO_FORMAT_ARGB32, px_width_, px_height_,
        io_stride_[idx]);
    if (!io_cairo_[idx]) return false;
    cairo_surface_set_device_scale(io_cairo_[idx], scale_, scale_);
    return true;
  }

  NSView* view_ = nil;
  IOSurfaceRef io_surfs_[kMaxSurfs]{};
  void* io_base_[kMaxSurfs]{};
  int io_stride_[kMaxSurfs]{};
  cairo_surface_t* io_cairo_[kMaxSurfs]{};
  int width_ = 0;
  int height_ = 0;
  int px_width_ = 0;
  int px_height_ = 0;
  double scale_ = 1.0;
};

bool MacSurfacePresenter::ensure_device(NSView* view, ui::Workspace* ws, int width, int height,
                                        double scale, bool& recreated) {
  if (!raw_backend_) {
    auto b = std::make_unique<MacIOSurfaceBackend>();
    raw_backend_ = b.get();
    host_.set_backend(std::move(b));
  }
  raw_backend_->set_view(view);
  return host_.ensure_device(ws, width, height, scale, recreated);
}

void MacSurfacePresenter::teardown_surfaces() {
  host_.teardown_surfaces();
}

void MacSurfacePresenter::teardown_device(NSView* view) {
  if (view && view.layer) {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    view.layer.contents = nil;
    [CATransaction commit];
    [CATransaction flush];
  }
  host_.set_backend(nullptr);
  raw_backend_ = nullptr;
}

bool MacSurfacePresenter::render_and_present(NSView* view, ui::Workspace& ws, double scale,
                                             bool& presented) {
  presented = false;
  if (!view) return true;
  if (!raw_backend_) {
    auto b = std::make_unique<MacIOSurfaceBackend>();
    raw_backend_ = b.get();
    host_.set_backend(std::move(b));
  }
  raw_backend_->set_view(view);
  const NSRect bounds = view.bounds;
  return host_.render_and_present(ws, static_cast<int>(bounds.size.width),
                                  static_cast<int>(bounds.size.height), scale, presented);
}

}  // namespace platform
