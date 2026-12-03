#pragma once

#include <string_view>

namespace ui {

struct Color {
  double r = 0, g = 0, b = 0, a = 1;

  static constexpr Color hex(unsigned rgb, double alpha = 1) {
    return Color{((rgb >> 16) & 0xFF) / 255.0, ((rgb >> 8) & 0xFF) / 255.0, (rgb & 0xFF) / 255.0, alpha};
  }
  constexpr Color with_alpha(double alpha) const { return Color{r, g, b, alpha}; }
};

struct Rect {
  double x = 0, y = 0, w = 0, h = 0;
  constexpr bool empty() const { return w <= 0 || h <= 0; }
  constexpr double right() const { return x + w; }
  constexpr double bottom() const { return y + h; }
};

/// 平台无关的绘制接口：只有矩形、描边、单字体文本，够画一个编辑器。
/// 等宽字体假设：ASCII 每字 advance()，其他每字 advance_wide()。
class Painter {
 public:
  virtual ~Painter() = default;

  virtual int width() const = 0;
  virtual int height() const = 0;

  virtual void save() = 0;
  virtual void restore() = 0;
  virtual void clip(Rect r) = 0;

  virtual void fill(Rect r, Color c) = 0;
  virtual void frame(Rect r, Color c, double line_width) = 0;
  /// 把预乘 ARGB32 位图（cairo 的 BGRA 字节序）缩放到 dst 画上去，图片预览用。
  virtual void image(Rect dst, const unsigned char* argb32, int src_w, int src_h) = 0;

  /// baseline 是基线 y；文本若含非 ASCII 字符，自动切到宽字符字形绘制。
  /// 私有区码点（U+E000–U+F8FF）走图标字体，字号与正文相同。
  virtual void text(double x, double baseline, std::string_view utf8, Color c) = 0;
  virtual double text_width(std::string_view utf8) const = 0;

  /// 把一段区域内的文本先攒起来，最后按字形族分组绘制。
  /// Windows 的 cairo/GDI 每次切换字体面都要重新 realize 一次（中文可达数毫秒），
  /// 逐 run 切换会把一屏文本拖到 200ms 以上；分组后每帧只需切换两三次。
  /// 批处理期间不能改变 clip/transform，且批内文本会晚于其他图元绘制。
  virtual void begin_text_batch() {}
  virtual void end_text_batch() {}

  /// 单个图标字形，按 size 像素见方绘制；给需要比正文更大的地方（活动栏）用。
  virtual void icon(double x, double baseline, std::string_view glyph, double size, Color c) = 0;
  virtual double icon_width(std::string_view glyph, double size) const = 0;

  virtual double advance() const = 0;
  virtual double line_height() const = 0;
  virtual double ascent() const = 0;
};

}  // namespace ui
