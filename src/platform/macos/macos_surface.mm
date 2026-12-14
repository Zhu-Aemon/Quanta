#include "platform/macos/macos_surface.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace platform {

namespace {

constexpr int kDefaultFontPx = 15;

void unite_rect(ui::Rect& dst, const ui::Rect& src) {
  if (src.empty()) return;
  if (dst.empty()) {
    dst = src;
    return;
  }
  const double nx0 = std::min(dst.x, src.x);
  const double ny0 = std::min(dst.y, src.y);
  const double nx1 = std::max(dst.right(), src.right());
  const double ny1 = std::max(dst.bottom(), src.bottom());
  dst = ui::Rect{nx0, ny0, nx1 - nx0, ny1 - ny0};
}

void append_dirty(std::vector<ui::Rect>& list, const ui::Rect& r) {
  if (r.empty()) return;
  if (list.size() >= 8) {
    ui::Rect merged = r;
    for (const ui::Rect& existing : list) unite_rect(merged, existing);
    list.assign(1, merged);
    return;
  }
  list.push_back(r);
}

}  // namespace

void MacSurfacePresenter::teardown_surfaces() {
  for (int i = 0; i < kMaxSurfs; ++i) io_painters_[i].reset();
  for (int i = 0; i < kMaxSurfs; ++i) {
    if (io_cr_[i]) {
      cairo_destroy(io_cr_[i]);
      io_cr_[i] = nullptr;
    }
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
    surf_dirty_[i].clear();
  }
  front_idx_ = 0;
  has_presented_ = false;
}

void MacSurfacePresenter::teardown_device(NSView* view) {
  if (view && view.layer) {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    view.layer.contents = nil;
    [CATransaction commit];
    [CATransaction flush];
  }
  teardown_surfaces();
}

bool MacSurfacePresenter::init_slot(int idx) {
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
  cairo_surface_set_device_scale(io_cairo_[idx], scale_, scale_);
  io_cr_[idx] = cairo_create(io_cairo_[idx]);
  io_painters_[idx] = std::make_unique<ui::CairoPainter>(io_cr_[idx], width_, height_,
                                                         painter_font_px_, painter_glyph_mode_);
  surf_dirty_[idx] = {
      ui::Rect{0, 0, static_cast<double>(width_), static_cast<double>(height_)}};
  return true;
}

bool MacSurfacePresenter::ensure_device(NSView* view, ui::Workspace* ws, int width, int height,
                                        double scale, bool& recreated) {
  recreated = false;
  width = std::max(1, width);
  height = std::max(1, height);
  scale = std::max(1.0, scale);
  const int pw = std::max(1, static_cast<int>(std::lround(width * scale)));
  const int ph = std::max(1, static_cast<int>(std::lround(height * scale)));
  const int want_px = ws ? ws->font_px() : kDefaultFontPx;
  const ui::GlyphRasterMode want_gm = ws ? ws->glyph_mode() : ui::GlyphRasterMode::Default;
  if (io_surfs_[0] && io_surfs_[1] && width_ == width && height_ == height && px_width_ == pw &&
      px_height_ == ph && painter_font_px_ == want_px && painter_glyph_mode_ == want_gm) {
    return true;
  }
  // 缩放字体或改窗口大小时保留旧 layer.contents 直至新帧提交，不在中间刷出空白帧。
  (void)view;
  teardown_surfaces();
  width_ = width;
  height_ = height;
  px_width_ = pw;
  px_height_ = ph;
  scale_ = scale;
  painter_font_px_ = want_px;
  painter_glyph_mode_ = want_gm;
  if (!init_slot(0) || !init_slot(1)) {
    teardown_surfaces();
    return false;
  }
  if (ws && io_painters_[0]) {
    ws->set_metrics(io_painters_[0]->advance(), io_painters_[0]->advance_wide(),
                    io_painters_[0]->line_height(), io_painters_[0]->ascent());
    ws->resize(width, height);
  }
  recreated = true;
  return true;
}

void MacSurfacePresenter::copy_surface_rect(int src_idx, int dst_idx, const ui::Rect& r) {
  if (r.empty() || !io_surfs_[src_idx] || !io_surfs_[dst_idx]) return;
  const int x0 = std::clamp(static_cast<int>(std::floor(r.x * scale_)), 0, px_width_);
  const int y0 = std::clamp(static_cast<int>(std::floor(r.y * scale_)), 0, px_height_);
  const int x1 = std::clamp(static_cast<int>(std::ceil(r.right() * scale_)), 0, px_width_);
  const int y1 = std::clamp(static_cast<int>(std::ceil(r.bottom() * scale_)), 0, px_height_);
  if (x1 <= x0 || y1 <= y0) return;

  IOSurfaceLock(io_surfs_[src_idx], kIOSurfaceLockReadOnly, nullptr);
  const auto* src =
      static_cast<const unsigned char*>(IOSurfaceGetBaseAddress(io_surfs_[src_idx]));
  auto* dst = static_cast<unsigned char*>(io_base_[dst_idx]);
  const int s_stride = static_cast<int>(IOSurfaceGetBytesPerRow(io_surfs_[src_idx]));
  const int d_stride = io_stride_[dst_idx];
  const size_t row_bytes = static_cast<size_t>(x1 - x0) * 4;
  const size_t x_off = static_cast<size_t>(x0) * 4;
  if (src && dst) {
    for (int y = y0; y < y1; ++y) {
      std::memcpy(dst + static_cast<size_t>(y) * d_stride + x_off,
                  src + static_cast<size_t>(y) * s_stride + x_off, row_bytes);
    }
  }
  IOSurfaceUnlock(io_surfs_[src_idx], kIOSurfaceLockReadOnly, nullptr);
}

bool MacSurfacePresenter::render_and_present(NSView* view, ui::Workspace& ws, double scale,
                                             bool& presented) {
  presented = false;
  if (!view) return true;
  const NSRect bounds = view.bounds;
  bool dummy = false;
  if (!ensure_device(view, &ws, static_cast<int>(bounds.size.width),
                     static_cast<int>(bounds.size.height), scale, dummy)) {
    return true;
  }

  int back_idx = -1;
  for (int i = 0; i < kMaxSurfs; ++i) {
    if (i != front_idx_ && io_surfs_[i] && !IOSurfaceIsInUse(io_surfs_[i])) {
      back_idx = i;
      break;
    }
  }
  if (back_idx < 0) {
    for (int i = 0; i < kMaxSurfs; ++i) {
      if (!io_surfs_[i] && init_slot(i)) {
        back_idx = i;
        break;
      }
    }
  }
  if (back_idx < 0) return false;
  if (!io_surfs_[back_idx] || !io_painters_[back_idx] || !io_cairo_[back_idx]) return true;

  IOSurfaceLock(io_surfs_[back_idx], 0, nullptr);
  io_base_[back_idx] = IOSurfaceGetBaseAddress(io_surfs_[back_idx]);
  if (ws.needs_full_repaint() || !has_presented_) {
    ws.invalidate_all();
  } else if (!surf_dirty_[back_idx].empty()) {
    for (const ui::Rect& sr : surf_dirty_[back_idx]) copy_surface_rect(front_idx_, back_idx, sr);
  }

  ui::FrameUpdate upd;
  const bool drew = ws.draw_retained(*io_painters_[back_idx], upd);
  if (!drew || upd.empty()) {
    IOSurfaceUnlock(io_surfs_[back_idx], 0, nullptr);
    surf_dirty_[back_idx].clear();
    return true;
  }
  cairo_surface_flush(io_cairo_[back_idx]);
  IOSurfaceUnlock(io_surfs_[back_idx], 0, nullptr);

  surf_dirty_[back_idx].clear();
  for (int i = 0; i < kMaxSurfs; ++i) {
    if (i == back_idx || !io_surfs_[i]) continue;
    if (!upd.has_scroll && !upd.dirty_rects.empty()) {
      for (const ui::Rect& dr : upd.dirty_rects) append_dirty(surf_dirty_[i], dr);
    } else {
      append_dirty(surf_dirty_[i], upd.bounds);
    }
  }
  front_idx_ = back_idx;
  has_presented_ = true;
  presented = true;

  if (view.layer) {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    view.layer.contentsScale = scale_;
    view.layer.contents = (__bridge id)io_surfs_[back_idx];
    [CATransaction commit];
  } else {
    [view setNeedsDisplay:YES];
  }
  return true;
}

double MacSurfacePresenter::current_line_height() const {
  const auto* p = io_painters_[front_idx_].get();
  return p ? std::max(12.0, p->line_height()) : 20.0;
}

}  // namespace platform
