#pragma once

#include "ui/painter.h"

namespace ui {

/// 平移装饰器：把一个 Painter 整体挪到 (dx, dy)。
/// 这样 EditorView 这些「从 0,0 开始画」的视图不用为布局改一行代码，
/// 也能被嵌到菜单栏/标签栏下面。
class OffsetPainter : public Painter {
 public:
  OffsetPainter(Painter& inner, double dx, double dy) : inner_(inner), dx_(dx), dy_(dy) {}

  int width() const override { return inner_.width(); }
  int height() const override { return inner_.height(); }
  double pixel_scale() const override { return inner_.pixel_scale(); }

  void save() override { inner_.save(); }
  void restore() override { inner_.restore(); }
  void clip(Rect r) override { inner_.clip(shift(r)); }

  void fill(Rect r, Color c) override { inner_.fill(shift(r), c); }
  void frame(Rect r, Color c, double line_width) override { inner_.frame(shift(r), c, line_width); }
  void fill_rounded(Rect r, double radius, Color c) override {
    inner_.fill_rounded(shift(r), radius, c);
  }
  void frame_rounded(Rect r, double radius, Color c, double line_width) override {
    inner_.frame_rounded(shift(r), radius, c, line_width);
  }
  void line(double x1, double y1, double x2, double y2, double width, Color c) override {
    inner_.line(x1 + dx_, y1 + dy_, x2 + dx_, y2 + dy_, width, c);
  }
  void curve(double x1, double y1, double cx1, double cy1, double cx2, double cy2,
             double x2, double y2, double width, Color c) override {
    inner_.curve(x1 + dx_, y1 + dy_, cx1 + dx_, cy1 + dy_, cx2 + dx_, cy2 + dy_, x2 + dx_,
                 y2 + dy_, width, c);
  }
  void fill_powerline(Rect r, char32_t cp, Color c) override {
    inner_.fill_powerline(shift(r), cp, c);
  }
  bool scroll_copy(Rect r, double dy) override { return inner_.scroll_copy(shift(r), dy); }
  void image(Rect dst, const unsigned char* argb32, int src_w, int src_h) override {
    inner_.image(shift(dst), argb32, src_w, src_h);
  }

  void text(double x, double baseline, std::string_view utf8, Color c) override {
    inner_.text(x + dx_, baseline + dy_, utf8, c);
  }
  void text_styled(double x, double baseline, std::string_view utf8, Color c, bool bold,
                   bool italic) override {
    inner_.text_styled(x + dx_, baseline + dy_, utf8, c, bold, italic);
  }
  double text_width(std::string_view utf8) const override { return inner_.text_width(utf8); }

  // 批处理必须透传到真正的后端，否则编辑器视图拿到的只是一个空实现。
  void begin_text_batch() override { inner_.begin_text_batch(); }
  void end_text_batch() override { inner_.end_text_batch(); }

  void icon(double x, double baseline, std::string_view glyph, double size, Color c) override {
    inner_.icon(x + dx_, baseline + dy_, glyph, size, c);
  }
  double icon_width(std::string_view glyph, double size) const override {
    return inner_.icon_width(glyph, size);
  }
  void ui_text_sized(double x, double baseline, std::string_view utf8, double size,
                     Color c) override {
    inner_.ui_text_sized(x + dx_, baseline + dy_, utf8, size, c);
  }
  double ui_text_sized_width(std::string_view utf8, double size) const override {
    return inner_.ui_text_sized_width(utf8, size);
  }

  double advance() const override { return inner_.advance(); }
  double line_height() const override { return inner_.line_height(); }
  double ascent() const override { return inner_.ascent(); }
  void set_ui_font(bool ui) override { inner_.set_ui_font(ui); }
  bool ui_font() const override { return inner_.ui_font(); }
  void set_ui_compact(bool compact) override { inner_.set_ui_compact(compact); }
  bool ui_compact() const override { return inner_.ui_compact(); }
  double compact_line_height() const override { return inner_.compact_line_height(); }
  double compact_ascent() const override { return inner_.compact_ascent(); }

 private:
  Rect shift(Rect r) const { return Rect{r.x + dx_, r.y + dy_, r.w, r.h}; }

  Painter& inner_;
  double dx_;
  double dy_;
};

}  // namespace ui
