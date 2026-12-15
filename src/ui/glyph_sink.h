#pragma once

#include <cairo.h>

#include <memory>

#include "ui/painter.h"

namespace ui {

/// 量化亚像素光栅策略参数：可按显示器子像素排布与量化档数参数化配置。
struct QuantizedSubpixelConfig {
  int levels = 5;  // 每通道覆盖率档数（2..6，默认 5 级 => 0/64/128/192/255）
  int phases = 4;  // 水平子像素相位数（1..4）
  cairo_subpixel_order_t subpixel_order = CAIRO_SUBPIXEL_ORDER_RGB;
  cairo_hint_style_t hint_style = CAIRO_HINT_STYLE_SLIGHT;
};

/// 可插拔字形光栅化与提交后端：
/// 将「字体选项配置 / 批处理同步 / 字形数组落盘」从 CairoPainter 主体抽离，
/// 避免渲染管线里散布基于模式枚举的 if/else 分支。
class GlyphSink {
 public:
  virtual ~GlyphSink() = default;
  virtual const char* name() const = 0;
  virtual void configure_font_options(cairo_t* cr) const = 0;
  /// 为 true 时，CairoPainter 把纯 ASCII UI 文本与固定尺寸图标也统一转成 glyph array 经本 sink 提交。
  virtual bool prefers_glyph_array() const = 0;
  virtual void begin_batch(cairo_t* cr) { (void)cr; }
  virtual void end_batch(cairo_t* cr) { (void)cr; }
  virtual void suspend_batch(cairo_t* cr) { (void)cr; }
  virtual void resume_batch(cairo_t* cr) { (void)cr; }
  virtual void draw_glyphs(cairo_t* cr, cairo_scaled_font_t* sf, const cairo_glyph_t* glyphs,
                           int count, Color color, bool batched) = 0;
};

std::unique_ptr<GlyphSink> create_native_glyph_sink();
std::unique_ptr<GlyphSink> create_aliased_glyph_sink();
std::unique_ptr<GlyphSink> create_quantized_subpixel_glyph_sink(QuantizedSubpixelConfig config = {});
std::unique_ptr<GlyphSink> create_glyph_sink(GlyphRasterMode mode);

}  // namespace ui
