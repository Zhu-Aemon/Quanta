#include "ui/image_tab_content.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace ui {
namespace {

double steady_ms() {
  using Clock = std::chrono::steady_clock;
  return std::chrono::duration<double, std::milli>(Clock::now().time_since_epoch()).count();
}

void rescale_argb32_viewport(const unsigned char* src, int sw, int sh, double fx0, double fy0,
                             double scale, double vx0, double vy0, double dpr,
                             std::vector<unsigned char>& dst, int dw, int dh) {
  dst.resize(static_cast<size_t>(dw) * static_cast<size_t>(dh) * 4);
  const double eff_scale = scale * dpr;
  const double inv_eff = 1.0 / std::max(1e-6, eff_scale);
  if (eff_scale < 0.72) {
    // 大图缩小浏览（如论文/量化看板图）走盒式区域均值采样，保留 1px 细线与小字清晰度，避免 4 点双线性丢字。
    const double ox = (vx0 - fx0) * dpr;
    const double oy = (vy0 - fy0) * dpr;
    for (int y = 0; y < dh; ++y) {
      const int sy0 = std::clamp(static_cast<int>(std::floor((oy + y) * inv_eff)), 0, sh - 1);
      const int sy1 = std::clamp(static_cast<int>(std::ceil((oy + y + 1.0) * inv_eff)), sy0 + 1, sh);
      unsigned char* out = dst.data() + static_cast<size_t>(y) * dw * 4;
      for (int x = 0; x < dw; ++x) {
        const int sx0 = std::clamp(static_cast<int>(std::floor((ox + x) * inv_eff)), 0, sw - 1);
        const int sx1 = std::clamp(static_cast<int>(std::ceil((ox + x + 1.0) * inv_eff)), sx0 + 1, sw);
        uint32_t c0 = 0, c1 = 0, c2 = 0, c3 = 0;
        const uint32_t cnt = static_cast<uint32_t>((sx1 - sx0) * (sy1 - sy0));
        for (int sy = sy0; sy < sy1; ++sy) {
          const unsigned char* row = src + static_cast<size_t>(sy) * sw * 4 + sx0 * 4;
          for (int sx = sx0; sx < sx1; ++sx) {
            c0 += row[0];
            c1 += row[1];
            c2 += row[2];
            c3 += row[3];
            row += 4;
          }
        }
        const uint32_t half = cnt >> 1;
        out[x * 4 + 0] = static_cast<unsigned char>((c0 + half) / cnt);
        out[x * 4 + 1] = static_cast<unsigned char>((c1 + half) / cnt);
        out[x * 4 + 2] = static_cast<unsigned char>((c2 + half) / cnt);
        out[x * 4 + 3] = static_cast<unsigned char>((c3 + half) / cnt);
      }
    }
    return;
  }

  for (int y = 0; y < dh; ++y) {
    const double ly = vy0 + (y + 0.5) / dpr;
    const double sy = (ly - fy0) / scale - 0.5;
    const int y0 = std::clamp(static_cast<int>(std::floor(sy)), 0, sh - 1);
    const int y1 = std::min(sh - 1, y0 + 1);
    const int fy = static_cast<int>(std::clamp(sy - y0, 0.0, 1.0) * 256.0 + 0.5);
    const int iy = 256 - fy;
    const unsigned char* r0 = src + static_cast<size_t>(y0) * sw * 4;
    const unsigned char* r1 = src + static_cast<size_t>(y1) * sw * 4;
    unsigned char* out = dst.data() + static_cast<size_t>(y) * dw * 4;
    for (int x = 0; x < dw; ++x) {
      const double lx = vx0 + (x + 0.5) / dpr;
      const double sx = (lx - fx0) / scale - 0.5;
      const int x0 = std::clamp(static_cast<int>(std::floor(sx)), 0, sw - 1);
      const int x1 = std::min(sw - 1, x0 + 1);
      const int fx = static_cast<int>(std::clamp(sx - x0, 0.0, 1.0) * 256.0 + 0.5);
      const int ix = 256 - fx;
      const int w00 = ix * iy;
      const int w10 = fx * iy;
      const int w01 = ix * fy;
      const int w11 = fx * fy;
      const unsigned char* p00 = r0 + x0 * 4;
      const unsigned char* p10 = r0 + x1 * 4;
      const unsigned char* p01 = r1 + x0 * 4;
      const unsigned char* p11 = r1 + x1 * 4;
      for (int c = 0; c < 4; ++c) {
        out[x * 4 + c] = static_cast<unsigned char>(
            (p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11 + 32768) >> 16);
      }
    }
  }
}

}  // namespace

ImageTabContent::ImageTabContent(core::Document& doc, std::vector<unsigned char> argb32, int width,
                                 int height)
    : doc_(doc), pixels_(std::move(argb32)), width_(width), height_(height) {}

std::string ImageTabContent::title() const {
  return doc_.name().empty() ? "未命名" : doc_.name();
}

IconStyle ImageTabContent::tab_icon(const Theme&, const std::string&) const {
  return icon_for(title());
}

double ImageTabContent::fit_scale(const Rect& pane) const {
  constexpr double kPad = 16.0;
  return std::min(
      1.0, std::min(std::max(1.0, pane.w - kPad * 2.0) / std::max(1, width_),
                    std::max(1.0, pane.h - kPad * 2.0) / std::max(1, height_)));
}

double ImageTabContent::current_scale(const Rect& pane) const {
  return zoom_ > 0.0 ? zoom_ : fit_scale(pane);
}

void ImageTabContent::clamp_pan(const Rect& pane, double scale) {
  const double max_px = std::max(0.0, (width_ * scale - pane.w) * 0.5);
  const double max_py = std::max(0.0, (height_ * scale - pane.h) * 0.5);
  pan_x_ = std::clamp(pan_x_, -max_px, max_px);
  pan_y_ = std::clamp(pan_y_, -max_py, max_py);
}

void ImageTabContent::draw(Painter& p, const Theme& t, const Rect& pane, bool) {
  pane_ = pane;
  p.save();
  p.clip(pane);
  p.fill(pane, t.window);
  if (pixels_.empty() || width_ <= 0 || height_ <= 0 || pane.w <= 0 || pane.h <= 0) {
    p.restore();
    return;
  }
  const double scale = current_scale(pane);
  const double full_w = width_ * scale;
  const double full_h = height_ * scale;
  const double max_px = std::max(0.0, (full_w - pane.w) * 0.5);
  const double max_py = std::max(0.0, (full_h - pane.h) * 0.5);
  const double px = std::clamp(pan_x_, -max_px, max_px);
  const double py = std::clamp(pan_y_, -max_py, max_py);

  const double fx0 = std::round(pane.x + (pane.w - full_w) * 0.5 + px);
  const double fy0 = std::round(pane.y + (pane.h - full_h) * 0.5 + py);
  const double vx0 = std::max(pane.x, fx0);
  const double vy0 = std::max(pane.y, fy0);
  const double vx1 = std::min(pane.x + pane.w, fx0 + full_w);
  const double vy1 = std::min(pane.y + pane.h, fy0 + full_h);
  const int dw = static_cast<int>(std::ceil(vx1 - vx0));
  const int dh = static_cast<int>(std::ceil(vy1 - vy0));
  if (dw > 0 && dh > 0) {
    // 按物理像素密度（Retina 2x）重采样，避免先降到 1x 逻辑像素再被 Cairo 拉伸模糊。
    const double dpr = std::max(1.0, p.pixel_scale());
    const int phys_w = std::max(1, static_cast<int>(std::lround(dw * dpr)));
    const int phys_h = std::max(1, static_cast<int>(std::lround(dh * dpr)));
    const int off_x = static_cast<int>(std::lround((vx0 - fx0) * dpr));
    const int off_y = static_cast<int>(std::lround((vy0 - fy0) * dpr));
    if (scaled_w_ != phys_w || scaled_h_ != phys_h || cache_sx_ != off_x ||
        cache_sy_ != off_y || std::abs(cache_zoom_ - scale) > 1e-6 ||
        std::abs(cache_dpr_ - dpr) > 1e-3 || scaled_image_.empty()) {
      rescale_argb32_viewport(pixels_.data(), width_, height_, fx0, fy0, scale, vx0, vy0, dpr,
                              scaled_image_, phys_w, phys_h);
      scaled_w_ = phys_w;
      scaled_h_ = phys_h;
      cache_sx_ = off_x;
      cache_sy_ = off_y;
      cache_sw_ = dw;
      cache_sh_ = dh;
      cache_zoom_ = scale;
      cache_dpr_ = dpr;
    }
    p.frame({fx0 - 1, fy0 - 1, std::round(full_w) + 2, std::round(full_h) + 2}, t.hairline, 1.0);
    p.image(Rect{vx0, vy0, static_cast<double>(dw), static_cast<double>(dh)},
            scaled_image_.data(), scaled_w_, scaled_h_);
  }
  p.restore();
}

void ImageTabContent::toggle_fit_zoom(double anchor_x, double anchor_y) {
  if (pixels_.empty() || width_ <= 0 || height_ <= 0) return;
  const double fit = fit_scale(pane_);
  const bool is_fit = zoom_ <= 0.0 || std::abs(zoom_ - fit) < 0.02;
  if (is_fit) {
    const double target = fit < 0.98 ? 1.0 : 2.0;
    const double dx = anchor_x - (pane_.x + pane_.w * 0.5);
    const double dy = anchor_y - (pane_.y + pane_.h * 0.5);
    const double ratio = target / std::max(0.01, fit);
    zoom_ = target;
    pan_x_ = dx - dx * ratio;
    pan_y_ = dy - dy * ratio;
    clamp_pan(pane_, target);
  } else {
    zoom_ = 0.0;
    pan_x_ = 0.0;
    pan_y_ = 0.0;
  }
}

void ImageTabContent::zoom_at(double anchor_x, double anchor_y, int delta) {
  if (pixels_.empty() || width_ <= 0 || height_ <= 0) return;
  if (delta == 0) {
    zoom_ = 0.0;
    pan_x_ = 0.0;
    pan_y_ = 0.0;
    return;
  }
  const double old_scale = current_scale(pane_);
  const double factor = delta > 0 ? 1.15 : (1.0 / 1.15);
  const double new_scale = std::clamp(old_scale * factor, 0.05, 8.0);
  if (anchor_x >= pane_.x && anchor_x < pane_.right() && anchor_y >= pane_.y &&
      anchor_y < pane_.bottom() && old_scale > 0.0) {
    const double dx = anchor_x - (pane_.x + pane_.w * 0.5);
    const double dy = anchor_y - (pane_.y + pane_.h * 0.5);
    const double ratio = new_scale / old_scale;
    pan_x_ = dx - (dx - pan_x_) * ratio;
    pan_y_ = dy - (dy - pan_y_) * ratio;
  }
  clamp_pan(pane_, new_scale);
  zoom_ = new_scale;
}

void ImageTabContent::zoom_center(int delta) {
  zoom_at(pane_.x + pane_.w * 0.5, pane_.y + pane_.h * 0.5, delta);
}

bool ImageTabContent::mouse_down(int x, int y, bool double_click, bool, bool) {
  const double now = steady_ms();
  if (double_click || (now - last_click_ms_ < 500 && std::fabs(x - last_click_x_) < 6 &&
                       std::fabs(y - last_click_y_) < 6)) {
    toggle_fit_zoom(x, y);
    last_click_ms_ = 0;
    ++ui_rev_;
    return true;
  }
  last_click_ms_ = now;
  last_click_x_ = x;
  last_click_y_ = y;
  dragging_ = true;
  drag_x_ = x;
  drag_y_ = y;
  return true;
}

void ImageTabContent::mouse_move(int x, int y) {
  if (!dragging_) return;
  pan_x_ += x - drag_x_;
  pan_y_ += y - drag_y_;
  clamp_pan(pane_, current_scale(pane_));
  drag_x_ = x;
  drag_y_ = y;
}

bool ImageTabContent::scroll(double rows, bool horizontal, bool ctrl, int x, int y) {
  if (ctrl) {
    zoom_at(x, y, rows > 0 ? 1 : -1);
    return true;
  }
  const double step = rows * 30.0;
  if (horizontal)
    pan_x_ -= step;
  else
    pan_y_ -= step;
  clamp_pan(pane_, current_scale(pane_));
  return true;
}

std::string ImageTabContent::status_info() const {
  if (width_ <= 0 || height_ <= 0) return "";
  const double scale = current_scale(pane_);
  return std::to_string(width_) + " × " + std::to_string(height_) + "    " +
         std::to_string(static_cast<int>(scale * 100 + 0.5)) + "%";
}

bool ImageTabContent::click_status_info() {
  toggle_fit_zoom(pane_.x + pane_.w * 0.5, pane_.y + pane_.h * 0.5);
  ++ui_rev_;
  return true;
}

std::unique_ptr<TabContent> make_image_tab_content(core::Document& doc,
                                                   std::vector<unsigned char> argb32, int width,
                                                   int height) {
  return std::make_unique<ImageTabContent>(doc, std::move(argb32), width, height);
}

}  // namespace ui
