#include "platform/surface_host.h"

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

bool rects_intersect(const ui::Rect& a, const ui::Rect& b) {
  return a.x < b.right() && a.right() > b.x && a.y < b.bottom() && a.bottom() > b.y;
}

/// 矩形集合差集：从 a 里剔除被 c 覆盖的区域，最多拆出 4 块四周条带。
void subtract_one(const ui::Rect& a, const ui::Rect& c, std::vector<ui::Rect>& out) {
  if (a.empty()) return;
  if (c.empty() || !rects_intersect(a, c)) {
    out.push_back(a);
    return;
  }
  const double ix0 = std::max(a.x, c.x);
  const double iy0 = std::max(a.y, c.y);
  const double ix1 = std::min(a.right(), c.right());
  const double iy1 = std::min(a.bottom(), c.bottom());
  if (iy0 > a.y) out.push_back(ui::Rect{a.x, a.y, a.w, iy0 - a.y});
  if (iy1 < a.bottom()) out.push_back(ui::Rect{a.x, iy1, a.w, a.bottom() - iy1});
  if (ix0 > a.x) out.push_back(ui::Rect{a.x, iy0, ix0 - a.x, iy1 - iy0});
  if (ix1 < a.right()) out.push_back(ui::Rect{ix1, iy0, a.right() - ix1, iy1 - iy0});
}

void subtract_covered(const std::vector<ui::Rect>& dirty, const std::vector<ui::Rect>& covered,
                      std::vector<ui::Rect>& out) {
  out = dirty;
  std::vector<ui::Rect> next;
  for (const ui::Rect& c : covered) {
    if (c.empty() || out.empty()) continue;
    next.clear();
    for (const ui::Rect& piece : out) subtract_one(piece, c, next);
    if (next.size() > 16) {
      ui::Rect merged;
      for (const ui::Rect& piece : next) unite_rect(merged, piece);
      out.assign(1, merged);
    } else {
      out.swap(next);
    }
  }
}

void copy_cairo_rect(cairo_surface_t* src_surf, cairo_surface_t* dst_surf, const ui::Rect& r,
                     double scale) {
  if (!src_surf || !dst_surf || src_surf == dst_surf || r.empty()) return;
  if (cairo_surface_get_type(src_surf) != CAIRO_SURFACE_TYPE_IMAGE ||
      cairo_surface_get_type(dst_surf) != CAIRO_SURFACE_TYPE_IMAGE) {
    return;
  }
  const int pw = cairo_image_surface_get_width(dst_surf);
  const int ph = cairo_image_surface_get_height(dst_surf);
  if (cairo_image_surface_get_width(src_surf) != pw ||
      cairo_image_surface_get_height(src_surf) != ph) {
    return;
  }
  const int x0 = std::clamp(static_cast<int>(std::floor(r.x * scale)), 0, pw);
  const int y0 = std::clamp(static_cast<int>(std::floor(r.y * scale)), 0, ph);
  const int x1 = std::clamp(static_cast<int>(std::ceil(r.right() * scale)), 0, pw);
  const int y1 = std::clamp(static_cast<int>(std::ceil(r.bottom() * scale)), 0, ph);
  if (x1 <= x0 || y1 <= y0) return;

  cairo_surface_flush(src_surf);
  cairo_surface_flush(dst_surf);
  const unsigned char* src = cairo_image_surface_get_data(src_surf);
  unsigned char* dst = cairo_image_surface_get_data(dst_surf);
  const int s_stride = cairo_image_surface_get_stride(src_surf);
  const int d_stride = cairo_image_surface_get_stride(dst_surf);
  if (!src || !dst) return;
  const size_t row_bytes = static_cast<size_t>(x1 - x0) * 4;
  const size_t x_off = static_cast<size_t>(x0) * 4;
  for (int y = y0; y < y1; ++y) {
    std::memcpy(dst + static_cast<size_t>(y) * d_stride + x_off,
                src + static_cast<size_t>(y) * s_stride + x_off, row_bytes);
  }
  cairo_surface_mark_dirty_rectangle(dst_surf, x0, y0, x1 - x0, y1 - y0);
}

}  // namespace

void SurfaceHost::set_backend(std::unique_ptr<RenderSurfaceBackend> backend) {
  teardown();
  backend_ = std::move(backend);
}

void SurfaceHost::teardown_surfaces() {
  for (int i = 0; i < kMaxSlots; ++i) {
    painters_[i].reset();
    if (cr_[i]) {
      cairo_destroy(cr_[i]);
      cr_[i] = nullptr;
    }
    slot_dirty_[i].clear();
  }
  if (backend_) backend_->teardown_buffers();
  front_idx_ = 0;
  has_presented_ = false;
}

void SurfaceHost::set_content_top(int top) {
  top = std::max(0, top);
  if (content_top_ == top) return;
  content_top_ = top;
  // 下一次 render 按新高度重建 DIB / Workspace 尺寸；宽度/高度保留供 render_current 取用。
  teardown_surfaces();
}

void SurfaceHost::teardown() {
  teardown_surfaces();
  width_ = 0;
  height_ = 0;
  content_top_ = 0;
  scale_ = 1.0;
  font_px_ = 0;
}

bool SurfaceHost::ensure_slot_painter(int idx) {
  if (!backend_ || idx < 0 || idx >= kMaxSlots) return false;
  if (painters_[idx]) return true;
  cairo_surface_t* surf = backend_->slot_surface(idx);
  if (!surf || cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) return false;
  cr_[idx] = cairo_create(surf);
  if (!cr_[idx]) return false;
  painters_[idx] = std::make_unique<ui::CairoPainter>(cr_[idx], width_, height_, font_px_,
                                                      glyph_mode_);
  slot_dirty_[idx] = {
      ui::Rect{0, 0, static_cast<double>(width_), static_cast<double>(height_)}};
  return true;
}

bool SurfaceHost::ensure_device(ui::Workspace* ws, int width, int height, double scale,
                                bool& recreated) {
  recreated = false;
  if (!backend_) return false;
  width = std::max(1, width);
  height = std::max(1, height);
  const int content_h = std::max(1, height - content_top_);
  scale = std::max(1.0, scale);
  const int want_px = ws ? ws->font_px() : kDefaultFontPx;
  const ui::GlyphRasterMode want_gm = ws ? ws->glyph_mode() : ui::GlyphRasterMode::Default;
  if (painters_[0] && width_ == width && height_ == height &&
      std::abs(scale_ - scale) < 1e-4 && font_px_ == want_px && glyph_mode_ == want_gm) {
    return true;
  }

  teardown_surfaces();
  width_ = width;
  height_ = height;
  scale_ = scale;
  font_px_ = want_px;
  glyph_mode_ = want_gm;
  if (!backend_->ensure_buffers(width, height, scale) || !ensure_slot_painter(0)) {
    teardown_surfaces();
    return false;
  }
  if (ws && painters_[0]) {
    ws->set_metrics(painters_[0]->advance(), painters_[0]->advance_wide(),
                    painters_[0]->line_height(), painters_[0]->ascent());
    ws->resize(width, content_h);
  }
  recreated = true;
  return true;
}

void SurfaceHost::sync_uncovered_dirty(int src_idx, int dst_idx,
                                       const std::vector<ui::Rect>& covered) {
  if (slot_dirty_[dst_idx].empty() || !backend_) return;
  cairo_surface_t* src_surf = backend_->slot_surface(src_idx);
  cairo_surface_t* dst_surf = backend_->slot_surface(dst_idx);
  if (!src_surf || !dst_surf || src_surf == dst_surf) return;

  std::vector<ui::Rect> remain;
  subtract_covered(slot_dirty_[dst_idx], covered, remain);
  for (const ui::Rect& r : remain) copy_cairo_rect(src_surf, dst_surf, r, scale_);
}

bool SurfaceHost::render_and_present(ui::Workspace& ws, int width, int height, double scale,
                                     bool& presented) {
  presented = false;
  if (!backend_) return true;
  bool dummy = false;
  if (!ensure_device(&ws, width, height, scale, dummy)) return true;

  const int max_slots = std::clamp(backend_->max_slots(), 1, kMaxSlots);
  const int back_idx = max_slots == 1 ? 0 : backend_->acquire_back_slot(front_idx_);
  if (back_idx < 0) return false;
  if (!ensure_slot_painter(back_idx)) return true;

  ui::CairoPainter* painter = painters_[back_idx].get();
  if (!painter) return true;

  backend_->begin_write(back_idx);
  if (ws.needs_full_repaint() || !has_presented_) ws.invalidate_all();

  cairo_surface_t* front_surf =
      (max_slots > 1 && has_presented_ && back_idx != front_idx_)
          ? backend_->slot_surface(front_idx_)
          : nullptr;
  painter->set_scroll_source(front_surf);

  ui::FrameUpdate upd;
  cairo_save(cr_[back_idx]);
  if (content_top_ > 0) {
    cairo_rectangle(cr_[back_idx], 0, content_top_, width_, height_ - content_top_);
    cairo_clip(cr_[back_idx]);
    cairo_translate(cr_[back_idx], 0, content_top_);
  }
  const bool drew = ws.draw_retained(*painter, upd);
  cairo_restore(cr_[back_idx]);
  painter->set_scroll_source(nullptr);
  if (!drew || upd.empty()) {
    backend_->end_write(back_idx);
    return true;
  }
  if (content_top_ > 0) {
    // Workspace 的脏区以内容区左上角为原点；提交给 DIB 前换算回窗口坐标。
    upd.bounds.y += content_top_;
    if (upd.has_scroll) upd.scroll_rect.y += content_top_;
    for (ui::Rect& r : upd.dirty_rects) r.y += content_top_;
  }

  if (max_slots > 1 && has_presented_ && back_idx != front_idx_ &&
      !slot_dirty_[back_idx].empty()) {
    std::vector<ui::Rect> covered = upd.dirty_rects;
    if (upd.has_scroll && !upd.scroll_rect.empty()) covered.push_back(upd.scroll_rect);
    if (covered.empty() && !upd.bounds.empty()) covered.push_back(upd.bounds);
    sync_uncovered_dirty(front_idx_, back_idx, covered);
  }

  if (cairo_surface_t* dst_surf = backend_->slot_surface(back_idx)) cairo_surface_flush(dst_surf);
  backend_->end_write(back_idx);

  if (max_slots > 1) {
    slot_dirty_[back_idx].clear();
    for (int i = 0; i < max_slots; ++i) {
      if (i == back_idx || !painters_[i]) continue;
      if (!upd.has_scroll && !upd.dirty_rects.empty()) {
        for (const ui::Rect& dr : upd.dirty_rects) append_dirty(slot_dirty_[i], dr);
      } else {
        append_dirty(slot_dirty_[i], upd.bounds);
      }
    }
  }

  front_idx_ = back_idx;
  has_presented_ = true;
  presented = true;
  backend_->present(back_idx, upd, blit_count_, upload_pixels_, last_blit_rect_);
  return true;
}

bool SurfaceHost::render_current(ui::Workspace& ws) {
  if (!backend_ || width_ <= 0 || height_ <= 0) return false;
  bool presented = false;
  render_and_present(ws, width_, height_, scale_, presented);
  return presented;
}

bool SurfaceHost::has_surface() const {
  return backend_ != nullptr && painters_[0] != nullptr;
}

double SurfaceHost::current_line_height() const {
  const auto* p = painters_[front_idx_].get();
  return p ? std::max(12.0, p->line_height()) : 20.0;
}

ui::CairoPainter* SurfaceHost::painter() const {
  return painters_[front_idx_].get();
}

}  // namespace platform
