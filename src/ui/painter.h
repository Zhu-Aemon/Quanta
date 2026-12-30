#pragma once

#include <cmath>
#include <string_view>
#include <vector>

namespace ui {

struct Color {
  double r = 0, g = 0, b = 0, a = 1;

  static constexpr Color hex(unsigned rgb, double alpha = 1) {
    return Color{((rgb >> 16) & 0xFF) / 255.0, ((rgb >> 8) & 0xFF) / 255.0, (rgb & 0xFF) / 255.0, alpha};
  }
  constexpr Color with_alpha(double alpha) const { return Color{r, g, b, alpha}; }
};

/// 字形光栅化策略：
/// - Default：沿用宿主机系统默认抗锯齿
/// - SubpixelQuantized：将 RGB 子像素覆盖率量化为有限档位，兼顾 1x 屏幕锐度与低色盘压缩
/// - Aliased：1 位硬边无抗锯齿（极端低带宽手工选项）
enum class GlyphRasterMode { Default, SubpixelQuantized, Aliased };

struct Rect {
  double x = 0, y = 0, w = 0, h = 0;
  constexpr bool empty() const { return w <= 0 || h <= 0; }
  constexpr double right() const { return x + w; }
  constexpr double bottom() const { return y + h; }
};

/// 局部刷新几何描述：UI 层只报告纯粹的像素平移与增量脏矩形，
/// 平台后端据此在 MIT-SHM 整区提交与 XCopyArea + 最小脏带提交之间自由切换。
struct FrameUpdate {
  Rect bounds;
  bool has_scroll = false;
  Rect scroll_rect;
  double scroll_dy = 0.0;
  std::vector<Rect> dirty_rects;

  bool empty() const { return bounds.empty() && dirty_rects.empty() && !has_scroll; }
};

/// 平台无关的绘制接口：只有矩形、描边、单字体文本，够画一个编辑器。
/// 等宽字体假设：ASCII 每字 advance()，其他每字 advance_wide()。
class Painter {
 public:
  virtual ~Painter() = default;

  virtual int width() const = 0;
  virtual int height() const = 0;
  /// 设备像素比（Retina 2x 下为 2.0，普通屏为 1.0），供高分图片重采样贴合物理像素。
  virtual double pixel_scale() const { return 1.0; }

  virtual void save() = 0;
  virtual void restore() = 0;
  virtual void clip(Rect r) = 0;

  virtual void fill(Rect r, Color c) = 0;
  virtual void frame(Rect r, Color c, double line_width) = 0;
  /// 圆角填充与描边：测试用假 Painter 不必重写，默认退回直角。
  virtual void fill_rounded(Rect r, double radius, Color c) {
    (void)radius;
    fill(r, c);
  }
  virtual void frame_rounded(Rect r, double radius, Color c, double line_width) {
    (void)radius;
    frame(r, c, line_width);
  }
  /// 矢量线段与三次贝塞尔曲线（用于 Git 提交图泳道等），默认空实现供极简测试 Painter 跳过。
  virtual void line(double x1, double y1, double x2, double y2, double width, Color c) {
    (void)x1;
    (void)y1;
    (void)x2;
    (void)y2;
    (void)width;
    (void)c;
  }
  virtual void curve(double x1, double y1, double cx1, double cy1, double cx2, double cy2,
                     double x2, double y2, double width, Color c) {
    (void)cx1;
    (void)cy1;
    (void)cx2;
    (void)cy2;
    line(x1, y1, x2, y2, width, c);
  }
  /// Powerline 分隔符（0xE0B0..0xE0BF）矢量绘制：满格对齐单元格高宽，避免字形偏矮留缝。
  virtual void fill_powerline(Rect r, char32_t cp, Color c) {
    (void)cp;
    fill(r, c);
  }
  /// 在支持像素自拷贝的离屏画布上把区域 r 里的像素垂直平移 dy（>0 向下、<0 向上）；
  /// 返回 true 表示已平移（调用方只需补绘新露出条带），false 表示不支持需整区重绘。
  virtual bool scroll_copy(Rect r, double dy) {
    (void)r;
    (void)dy;
    return false;
  }
  /// 把预乘 ARGB32 位图（cairo 的 BGRA 字节序）缩放到 dst 画上去，图片预览用。
  virtual void image(Rect dst, const unsigned char* argb32, int src_w, int src_h) = 0;
  /// 不透明位图直拷（如白底 PDF 页面）：跳过 alpha 混合以降低高分屏 CPU 合成开销。
  virtual void image_opaque(Rect dst, const unsigned char* argb32, int src_w, int src_h) {
    image(dst, argb32, src_w, src_h);
  }

  /// baseline 是基线 y；文本若含非 ASCII 字符，自动切到宽字符字形绘制。
  /// 私有区码点（U+E000–U+F8FF）走图标字体，字号与正文相同。
  virtual void text(double x, double baseline, std::string_view utf8, Color c) = 0;
  /// 带粗体/斜体样式的等宽文本（终端用）；测试用假 Painter 默认退回普通 text()。
  virtual void text_styled(double x, double baseline, std::string_view utf8, Color c, bool bold,
                           bool italic) {
    (void)bold;
    (void)italic;
    text(x, baseline, utf8, c);
  }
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
  /// 固定逻辑字号的 UI 文本（如活动栏角标数字），不随编辑器 font_size 畸变，仅随设备缩放比例放大。
  virtual void ui_text_sized(double x, double baseline, std::string_view utf8, double size,
                             Color c) {
    (void)size;
    text(x, baseline, utf8, c);
  }
  virtual double ui_text_sized_width(std::string_view utf8, double size) const {
    (void)size;
    return text_width(utf8);
  }

  virtual double advance() const = 0;
  virtual double line_height() const = 0;
  virtual double ascent() const = 0;

  /// 切换 UI 比例字体（Allo）与编辑器等宽字体（JetBrains Mono）；默认 false（等宽）。
  /// 测试用假 Painter 不必重写，保留原有行为。
  virtual void set_ui_font(bool ui) { (void)ui; }
  virtual bool ui_font() const { return false; }
  /// 紧凑型 UI 字体（约 0.85× 字号，用于面包屑、辅助元信息）；默认 false。
  virtual void set_ui_compact(bool compact) { (void)compact; }
  virtual bool ui_compact() const { return false; }
  virtual double compact_line_height() const { return line_height(); }
  virtual double compact_ascent() const { return ascent(); }
};

/// 作用域内切到指定字体模式，离开作用域恢复原状，避免跨控件污染。
struct UiFontScope {
  Painter& painter;
  bool prev;
  explicit UiFontScope(Painter& p, bool ui = true) : painter(p), prev(p.ui_font()) {
    painter.set_ui_font(ui);
  }
  ~UiFontScope() { painter.set_ui_font(prev); }
  UiFontScope(const UiFontScope&) = delete;
  UiFontScope& operator=(const UiFontScope&) = delete;
};

/// 作用域内切到紧凑型 UI 比例字体（面包屑等），离开时恢复原字号与字体模式。
struct UiCompactScope {
  Painter& painter;
  bool prev_ui;
  bool prev_compact;
  explicit UiCompactScope(Painter& p)
      : painter(p), prev_ui(p.ui_font()), prev_compact(p.ui_compact()) {
    painter.set_ui_font(true);
    painter.set_ui_compact(true);
  }
  ~UiCompactScope() {
    painter.set_ui_compact(prev_compact);
    painter.set_ui_font(prev_ui);
  }
  UiCompactScope(const UiCompactScope&) = delete;
  UiCompactScope& operator=(const UiCompactScope&) = delete;
};

/// 柔和多层圆角阴影：16 层连续衰减（单层增量 <= 3.7/255），消除低层数阶梯色带，
/// 在浅/深色主题及 HiDPI 缩放下接近真实高斯模糊的方向性投影。
inline void draw_soft_shadow(Painter& p, Rect r, double radius) {
  if (r.empty()) return;
  constexpr int kSteps = 16;
  for (int i = kSteps; i >= 1; --i) {
    const double t = static_cast<double>(i) / static_cast<double>(kSteps);
    const double spread = t * 12.0;
    const double oy = 0.5 + t * 5.0;
    const double alpha = 0.0045 + 0.0115 * std::pow(1.0 - t, 2.2);
    p.fill_rounded({r.x - spread, r.y + oy - spread, r.w + spread * 2.0, r.h + spread * 2.0},
                   radius + spread, Color::hex(0x000000, alpha));
  }
}

}  // namespace ui
