#include "ui/glyph_sink.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace ui {

namespace {

/// 宿主原生字形管线：完全保留 Cairo 与系统 fontconfig 的抗锯齿设置。
class NativeGlyphSink final : public GlyphSink {
 public:
  const char* name() const override { return "default"; }
  void configure_font_options(cairo_t*) const override {}
  bool prefers_glyph_array() const override { return false; }
  void draw_glyphs(cairo_t* cr, cairo_scaled_font_t* sf, const cairo_glyph_t* glyphs, int count,
                   Color, bool) override {
    if (count <= 0) return;
    if (sf && cairo_get_scaled_font(cr) != sf) cairo_set_scaled_font(cr, sf);
    cairo_show_glyphs(cr, glyphs, count);
  }
};

/// 1 位无抗锯齿字形管线：关闭平滑边缘以获得极小单色体积。
class AliasedGlyphSink final : public GlyphSink {
 public:
  const char* name() const override { return "aliased"; }
  void configure_font_options(cairo_t* cr) const override {
    cairo_font_options_t* opts = cairo_font_options_create();
    cairo_get_font_options(cr, opts);
    cairo_font_options_set_antialias(opts, CAIRO_ANTIALIAS_NONE);
    cairo_font_options_set_subpixel_order(opts, CAIRO_SUBPIXEL_ORDER_DEFAULT);
    cairo_font_options_set_hint_style(opts, CAIRO_HINT_STYLE_FULL);
    cairo_font_options_set_hint_metrics(opts, CAIRO_HINT_METRICS_ON);
    cairo_set_font_options(cr, opts);
    cairo_font_options_destroy(opts);
  }
  bool prefers_glyph_array() const override { return false; }
  void draw_glyphs(cairo_t* cr, cairo_scaled_font_t* sf, const cairo_glyph_t* glyphs, int count,
                   Color, bool) override {
    if (count <= 0) return;
    if (sf && cairo_get_scaled_font(cr) != sf) cairo_set_scaled_font(cr, sf);
    cairo_show_glyphs(cr, glyphs, count);
  }
};

/// 参数化子像素覆盖率量化管线：
/// 保留原生 RGB 亚像素分辨力与指定水平相位数，再将每通道覆盖率量化为有限档位打包缓存，
/// 兼顾 1x 屏幕锐度与远程桌面（TightVNC/ZRLE）高比例调色板压缩。
class QuantizedSubpixelGlyphSink final : public GlyphSink {
 public:
  explicit QuantizedSubpixelGlyphSink(QuantizedSubpixelConfig cfg)
      : levels_(std::clamp(cfg.levels, 2, 6)),
        phases_(std::clamp(cfg.phases, 1, 4)),
        subpixel_order_(cfg.subpixel_order),
        hint_style_(cfg.hint_style) {}

  ~QuantizedSubpixelGlyphSink() override {
    if (scratch_cr_) cairo_destroy(scratch_cr_);
    if (scratch_surf_) cairo_surface_destroy(scratch_surf_);
  }

  const char* name() const override { return "subpixel_quantized"; }

  void configure_font_options(cairo_t* cr) const override {
    cairo_font_options_t* opts = cairo_font_options_create();
    cairo_get_font_options(cr, opts);
    cairo_font_options_set_antialias(opts, CAIRO_ANTIALIAS_SUBPIXEL);
    cairo_font_options_set_subpixel_order(opts, subpixel_order_);
    cairo_font_options_set_hint_style(opts, hint_style_);
    cairo_font_options_set_hint_metrics(opts, CAIRO_HINT_METRICS_ON);
    cairo_set_font_options(cr, opts);
    cairo_font_options_destroy(opts);
  }

  bool prefers_glyph_array() const override { return true; }

  void begin_batch(cairo_t* cr) override { cairo_surface_flush(cairo_get_target(cr)); }
  void end_batch(cairo_t* cr) override { cairo_surface_mark_dirty(cairo_get_target(cr)); }
  void suspend_batch(cairo_t* cr) override { cairo_surface_mark_dirty(cairo_get_target(cr)); }
  void resume_batch(cairo_t* cr) override { cairo_surface_flush(cairo_get_target(cr)); }

  void draw_glyphs(cairo_t* cr, cairo_scaled_font_t* sf, const cairo_glyph_t* glyphs, int count,
                   Color color, bool batched) override {
    if (count <= 0) return;
    cairo_surface_t* dst_surf = cairo_get_target(cr);
    double sx = 1.0, sy = 1.0;
    cairo_surface_get_device_scale(dst_surf, &sx, &sy);
    cairo_matrix_t ctm{};
    cairo_get_matrix(cr, &ctm);
    const cairo_format_t fmt = cairo_image_surface_get_format(dst_surf);
    if (cairo_surface_get_type(dst_surf) != CAIRO_SURFACE_TYPE_IMAGE ||
        (fmt != CAIRO_FORMAT_RGB24 && fmt != CAIRO_FORMAT_ARGB32) || std::abs(sx - 1.0) > 1e-3 ||
        std::abs(sy - 1.0) > 1e-3 || std::abs(ctm.xx - 1.0) > 1e-3 ||
        std::abs(ctm.yy - 1.0) > 1e-3 || std::abs(ctm.xy) > 1e-3 || std::abs(ctm.yx) > 1e-3) {
      if (sf && cairo_get_scaled_font(cr) != sf) cairo_set_scaled_font(cr, sf);
      cairo_show_glyphs(cr, glyphs, count);
      return;
    }

    const int dst_w = cairo_image_surface_get_width(dst_surf);
    const int dst_h = cairo_image_surface_get_height(dst_surf);
    const int dst_stride = cairo_image_surface_get_stride(dst_surf);
    double cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;
    cairo_clip_extents(cr, &cx0, &cy0, &cx1, &cy1);
    const int clip_x0 = std::max(0, static_cast<int>(std::floor(cx0 + ctm.x0 + 1e-4)));
    const int clip_y0 = std::max(0, static_cast<int>(std::floor(cy0 + ctm.y0 + 1e-4)));
    const int clip_x1 = std::min(dst_w, static_cast<int>(std::ceil(cx1 + ctm.x0 - 1e-4)));
    const int clip_y1 = std::min(dst_h, static_cast<int>(std::ceil(cy1 + ctm.y0 - 1e-4)));
    if (clip_x0 >= clip_x1 || clip_y0 >= clip_y1) return;

    if (!batched) cairo_surface_flush(dst_surf);
    unsigned char* dst_data = cairo_image_surface_get_data(dst_surf);
    const uint32_t fr = static_cast<uint32_t>(std::clamp(std::lround(color.r * 255.0), 0L, 255L));
    const uint32_t fg = static_cast<uint32_t>(std::clamp(std::lround(color.g * 255.0), 0L, 255L));
    const uint32_t fb = static_cast<uint32_t>(std::clamp(std::lround(color.b * 255.0), 0L, 255L));
    const uint32_t fa = static_cast<uint32_t>(std::clamp(std::lround(color.a * 255.0), 0L, 255L));

    const uint32_t max_lvl = static_cast<uint32_t>(levels_ - 1);
    uint32_t a_lvl[6]{};
    for (uint32_t k = 0; k <= max_lvl; ++k) {
      a_lvl[k] = (fa * ((k * 255u + max_lvl / 2u) / max_lvl) + 127u) / 255u;
    }
    const uint32_t solid_code = static_cast<uint32_t>(levels_ * levels_ * levels_ - 1);
    const uint32_t fg_solid = (0xFFu << 24) | (fr << 16) | (fg << 8) | fb;
    const uint32_t l1 = static_cast<uint32_t>(levels_);
    const uint32_t l2 = l1 * l1;

    bool last_bg_valid = false;
    uint32_t last_bg = 0;
    uint64_t lut_mask[4]{};
    uint32_t lut[216]{};

    for (int i = 0; i < count; ++i) {
      const double fx = glyphs[i].x + ctm.x0;
      int base_x = static_cast<int>(std::floor(fx));
      int q = 0;
      if (phases_ > 1) {
        q = static_cast<int>(std::floor((fx - base_x) * phases_ + 0.5));
        if (q >= phases_) {
          ++base_x;
          q = 0;
        }
      } else {
        base_x = static_cast<int>(std::lround(fx));
      }
      const QuantGlyph& qg = ensure_glyph(sf, glyphs[i].index, static_cast<uint8_t>(q));
      if (qg.w <= 0 || qg.h <= 0) continue;
      const int gx = base_x + qg.left;
      const int gy = static_cast<int>(std::lround(glyphs[i].y + ctm.y0)) + qg.top;
      const int rx0 = std::max(clip_x0, gx);
      const int ry0 = std::max(clip_y0, gy);
      const int rx1 = std::min(clip_x1, gx + qg.w);
      const int ry1 = std::min(clip_y1, gy + qg.h);
      if (rx0 >= rx1 || ry0 >= ry1) continue;
      for (int py = ry0; py < ry1; ++py) {
        uint32_t* row = reinterpret_cast<uint32_t*>(dst_data + py * dst_stride);
        const uint8_t* mrow =
            qg.codes.data() + static_cast<size_t>(py - gy) * static_cast<size_t>(qg.w) + (rx0 - gx);
        const int span = rx1 - rx0;
        for (int dx = 0; dx < span; ++dx) {
          const uint8_t code = mrow[dx];
          if (code == 0) continue;
          if (code == solid_code && fa == 255u) {
            row[rx0 + dx] = fg_solid;
            continue;
          }
          const uint32_t bg = row[rx0 + dx] & 0xFFFFFFu;
          if (!last_bg_valid || bg != last_bg) {
            last_bg = bg;
            last_bg_valid = true;
            lut_mask[0] = lut_mask[1] = lut_mask[2] = lut_mask[3] = 0;
          }
          const uint32_t word = code >> 6;
          const uint64_t bit = 1ULL << (code & 63u);
          if ((lut_mask[word] & bit) == 0) {
            const uint32_t ar = a_lvl[code / l2];
            const uint32_t rem = code % l2;
            const uint32_t ag = a_lvl[rem / l1];
            const uint32_t ab = a_lvl[rem % l1];
            const uint32_t br = (bg >> 16) & 0xFFu;
            const uint32_t bg_g = (bg >> 8) & 0xFFu;
            const uint32_t bb = bg & 0xFFu;
            const uint32_t rr = (br * (255u - ar) + fr * ar + 127u) / 255u;
            const uint32_t rg = (bg_g * (255u - ag) + fg * ag + 127u) / 255u;
            const uint32_t rb = (bb * (255u - ab) + fb * ab + 127u) / 255u;
            lut[code] = (0xFFu << 24) | (rr << 16) | (rg << 8) | rb;
            lut_mask[word] |= bit;
          }
          row[rx0 + dx] = lut[code];
        }
      }
    }
    if (!batched) cairo_surface_mark_dirty(dst_surf);
  }

 private:
  struct QuantKey {
    cairo_scaled_font_t* sf = nullptr;
    unsigned long index = 0;
    uint8_t phase = 0;
    bool operator==(const QuantKey& o) const {
      return sf == o.sf && index == o.index && phase == o.phase;
    }
  };
  struct QuantKeyHash {
    size_t operator()(const QuantKey& k) const noexcept {
      return (reinterpret_cast<uintptr_t>(k.sf) * 11400714819323198485ULL) ^
             (static_cast<size_t>(k.index) << 2) ^ static_cast<size_t>(k.phase);
    }
  };
  struct QuantGlyph {
    int left = 0;
    int top = 0;
    int w = 0;
    int h = 0;
    std::vector<uint8_t> codes;
  };

  const QuantGlyph& ensure_glyph(cairo_scaled_font_t* sf, unsigned long index, uint8_t phase) {
    const QuantKey key{sf, index, phase};
    auto it = cache_.find(key);
    if (it != cache_.end()) return it->second;

    QuantGlyph qg;
    cairo_glyph_t ext_g{index, 0.0, 0.0};
    cairo_text_extents_t ext{};
    cairo_scaled_font_glyph_extents(sf, &ext_g, 1, &ext);
    const int x0 = static_cast<int>(std::floor(ext.x_bearing)) - 2;
    const int y0 = static_cast<int>(std::floor(ext.y_bearing)) - 1;
    const int x1 = static_cast<int>(std::ceil(ext.x_bearing + ext.width)) + 3;
    const int y1 = static_cast<int>(std::ceil(ext.y_bearing + ext.height)) + 1;
    const int gw = x1 - x0;
    const int gh = y1 - y0;
    if (gw > 0 && gh > 0) {
      constexpr int kScratch = 64;
      const bool use_scratch = (gw <= kScratch && gh <= kScratch);
      cairo_surface_t* surf = nullptr;
      cairo_t* gcr = nullptr;
      if (use_scratch) {
        if (!scratch_surf_) {
          scratch_surf_ = cairo_image_surface_create(CAIRO_FORMAT_RGB24, kScratch, kScratch);
          scratch_cr_ = cairo_create(scratch_surf_);
          cairo_set_source_rgb(scratch_cr_, 0, 0, 0);
        }
        surf = scratch_surf_;
        gcr = scratch_cr_;
        cairo_surface_flush(surf);
        const int stride = cairo_image_surface_get_stride(surf);
        std::memset(cairo_image_surface_get_data(surf), 0xFF,
                    static_cast<size_t>(stride) * static_cast<size_t>(gh));
        cairo_surface_mark_dirty(surf);
      } else {
        surf = cairo_image_surface_create(CAIRO_FORMAT_RGB24, gw, gh);
        gcr = cairo_create(surf);
        cairo_set_source_rgb(gcr, 1, 1, 1);
        cairo_paint(gcr);
        cairo_set_source_rgb(gcr, 0, 0, 0);
      }
      cairo_set_scaled_font(gcr, sf);
      const double phase_off =
          phases_ > 1 ? static_cast<double>(phase) / static_cast<double>(phases_) : 0.0;
      cairo_glyph_t dg{index, static_cast<double>(-x0) + phase_off, static_cast<double>(-y0)};
      cairo_show_glyphs(gcr, &dg, 1);
      cairo_surface_flush(surf);
      const unsigned char* src = cairo_image_surface_get_data(surf);
      const int stride = cairo_image_surface_get_stride(surf);
      qg.left = x0;
      qg.top = y0;
      qg.w = gw;
      qg.h = gh;
      qg.codes.resize(static_cast<size_t>(gw) * static_cast<size_t>(gh));
      const unsigned max_lvl = static_cast<unsigned>(levels_ - 1);
      const unsigned l1 = static_cast<unsigned>(levels_);
      const unsigned l2 = l1 * l1;
      for (int py = 0; py < gh; ++py) {
        const uint32_t* row = reinterpret_cast<const uint32_t*>(src + py * stride);
        uint8_t* dst = qg.codes.data() + static_cast<size_t>(py) * static_cast<size_t>(gw);
        for (int px = 0; px < gw; ++px) {
          const uint32_t p = row[px];
          const unsigned cr = ((255u - ((p >> 16) & 0xFFu)) * max_lvl + 127u) / 255u;
          const unsigned cg = ((255u - ((p >> 8) & 0xFFu)) * max_lvl + 127u) / 255u;
          const unsigned cb = ((255u - (p & 0xFFu)) * max_lvl + 127u) / 255u;
          dst[px] = static_cast<uint8_t>(cr * l2 + cg * l1 + cb);
        }
      }
      if (!use_scratch) {
        cairo_destroy(gcr);
        cairo_surface_destroy(surf);
      }
    }
    return cache_.emplace(key, std::move(qg)).first->second;
  }

  int levels_ = 5;
  int phases_ = 4;
  cairo_subpixel_order_t subpixel_order_ = CAIRO_SUBPIXEL_ORDER_RGB;
  cairo_hint_style_t hint_style_ = CAIRO_HINT_STYLE_SLIGHT;
  cairo_surface_t* scratch_surf_ = nullptr;
  cairo_t* scratch_cr_ = nullptr;
  std::unordered_map<QuantKey, QuantGlyph, QuantKeyHash> cache_;
};

}  // namespace

std::unique_ptr<GlyphSink> create_native_glyph_sink() {
  return std::make_unique<NativeGlyphSink>();
}

std::unique_ptr<GlyphSink> create_aliased_glyph_sink() {
  return std::make_unique<AliasedGlyphSink>();
}

std::unique_ptr<GlyphSink> create_quantized_subpixel_glyph_sink(QuantizedSubpixelConfig config) {
  return std::make_unique<QuantizedSubpixelGlyphSink>(config);
}

std::unique_ptr<GlyphSink> create_glyph_sink(GlyphRasterMode mode) {
  switch (mode) {
    case GlyphRasterMode::SubpixelQuantized:
      return create_quantized_subpixel_glyph_sink();
    case GlyphRasterMode::Aliased:
      return create_aliased_glyph_sink();
    case GlyphRasterMode::Default:
    default:
      return create_native_glyph_sink();
  }
}

}  // namespace ui
