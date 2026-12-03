#pragma once

#include <cairo.h>

#include "ui/painter.h"

namespace ui {

/// cairo 后端：同一个绘制代码既能画到 X11 窗口，也能画到内存 image surface（截图验证用）。
/// 文本只有一种等宽字体，非 ASCII 字符自动切到 CJK 等宽字形。
class CairoPainter : public Painter {
 public:
  CairoPainter(cairo_t* cr, int width, int height, double font_size);
  ~CairoPainter() override;

  CairoPainter(const CairoPainter&) = delete;
  CairoPainter& operator=(const CairoPainter&) = delete;

  int width() const override { return w_; }
  int height() const override { return h_; }

  void save() override;
  void restore() override;
  void clip(Rect r) override;

  void fill(Rect r, Color c) override;
  void frame(Rect r, Color c, double line_width) override;
  void image(Rect dst, const unsigned char* argb32, int src_w, int src_h) override;

  void text(double x, double baseline, std::string_view utf8, Color c) override;
  double text_width(std::string_view utf8) const override;

  void icon(double x, double baseline, std::string_view glyph, double size, Color c) override;
  double icon_width(std::string_view glyph, double size) const override;

  double advance() const override { return adv_; }
  double advance_wide() const { return adv_wide_; }
  double line_height() const override { return lh_; }
  double ascent() const override { return asc_; }

 private:
  enum class RunKind { Latin, Wide, Icon };
  void emit_run(const char* s, size_t bytes, RunKind kind, double x, double baseline);

  cairo_t* cr_;
  int w_;
  int h_;
  cairo_font_face_t* latin_;
  cairo_font_face_t* cjk_;
  cairo_font_face_t* icon_;
  double font_size_ = 0;
  double adv_ = 0;
  double adv_wide_ = 0;
  double lh_ = 0;
  double asc_ = 0;
};

}  // namespace ui
