#pragma once

#include <cairo.h>

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "ui/painter.h"

namespace ui {

/// cairo 后端：同一个绘制代码既能画到 X11 窗口，也能画到内存 image surface（截图验证用）。
/// 文本只有一种等宽字体，非 ASCII 字符自动切到 CJK 等宽字形。
class CairoPainter : public Painter {
 public:
  CairoPainter(cairo_t* cr, int width, int height, double font_size,
               GlyphMode glyph_mode = GlyphMode::Default);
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
  void fill_rounded(Rect r, double radius, Color c) override;
  void frame_rounded(Rect r, double radius, Color c, double line_width) override;
  void line(double x1, double y1, double x2, double y2, double width, Color c) override;
  void curve(double x1, double y1, double cx1, double cy1, double cx2, double cy2,
             double x2, double y2, double width, Color c) override;
  void fill_powerline(Rect r, char32_t cp, Color c) override;
  bool scroll_copy(Rect r, double dy) override;
  void image(Rect dst, const unsigned char* argb32, int src_w, int src_h) override;

  void text(double x, double baseline, std::string_view utf8, Color c) override;
  void text_styled(double x, double baseline, std::string_view utf8, Color c, bool bold,
                   bool italic) override;
  double text_width(std::string_view utf8) const override;

  void begin_text_batch() override;
  void end_text_batch() override;

  void icon(double x, double baseline, std::string_view glyph, double size, Color c) override;
  double icon_width(std::string_view glyph, double size) const override;

  double advance() const override { return adv_; }
  double advance_wide() const { return adv_wide_; }
  double line_height() const override { return lh_; }
  double ascent() const override { return asc_; }
  void set_ui_font(bool ui) override { ui_font_ = ui; }
  bool ui_font() const override { return ui_font_; }
  void set_ui_compact(bool compact) override { ui_compact_ = compact; }
  bool ui_compact() const override { return ui_compact_; }
  double compact_line_height() const override { return small_lh_; }
  double compact_ascent() const override { return small_asc_; }

 private:
  enum class RunKind { Latin, Wide, Emoji, Icon };
  struct TextCmd {
    uint32_t offset = 0;
    uint32_t len = 0;
    double x = 0;
    double baseline = 0;
    Color color;
    RunKind kind = RunKind::Latin;
    uint8_t style = 0;
    bool ui_font = false;
    bool ui_compact = false;
  };
  struct AsciiCache {
    unsigned long index = 0;
    bool valid = false;
  };
  struct GlyphInfo {
    unsigned long index = 0;
    double advance = 0;
    uint8_t font_slot = 0;  // 0=主字体, 1=nerd_scaled_, 2=sym_scaled_, 3=emoji_scaled_
  };
  struct QuantKey {
    cairo_scaled_font_t* sf = nullptr;
    unsigned long index = 0;
    uint8_t phase = 0;  // 0..3 对应 0.00 / 0.25 / 0.50 / 0.75 px 子像素水平相位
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
    std::vector<uint8_t> levels;
  };
  void draw_text(double x, double baseline, std::string_view utf8, Color c, uint8_t style);
  cairo_scaled_font_t* styled_mono_font(RunKind kind, uint8_t style);
  cairo_scaled_font_t* fallback_sym_font();
  bool prefer_nerd_icon(char32_t cp, bool ui_font) const;
  GlyphInfo glyph_info(cairo_scaled_font_t* sf, RunKind kind, bool ui_font, bool ui_compact,
                       const char* s, size_t len, char32_t cp) const;
  double run_width(const char* s, size_t bytes, RunKind kind, bool ui_font, bool ui_compact,
                   size_t chars) const;
  void emit_run(const char* s, size_t bytes, RunKind kind, uint8_t style, bool ui_font,
                bool ui_compact, double x, double baseline, Color color);
  const QuantGlyph& ensure_quant_glyph(cairo_scaled_font_t* sf, unsigned long index,
                                       uint8_t phase);
  void show_glyphs_quantized(cairo_scaled_font_t* sf, const cairo_glyph_t* glyphs, int count,
                             Color color, bool batched);

  cairo_t* cr_;
  int w_;
  int h_;
  std::string latin_family_;
  std::string cjk_family_;
  cairo_font_face_t* latin_;
  cairo_font_face_t* cjk_;
  cairo_font_face_t* ui_latin_ = nullptr;
  cairo_font_face_t* ui_cjk_ = nullptr;
  cairo_font_face_t* emoji_;
  cairo_font_face_t* icon_;
  cairo_font_face_t* nerd_ = nullptr;
  cairo_font_face_t* sym_ = nullptr;
  /// 长期持有的 scaled font：字形缓存挂在它身上，切 face 时不会丢掉缓存。
  cairo_scaled_font_t* latin_scaled_ = nullptr;
  cairo_scaled_font_t* latin_styled_[4]{};
  cairo_scaled_font_t* cjk_scaled_ = nullptr;
  cairo_scaled_font_t* cjk_bold_scaled_ = nullptr;
  cairo_scaled_font_t* ui_latin_scaled_ = nullptr;
  cairo_scaled_font_t* ui_cjk_scaled_ = nullptr;
  cairo_scaled_font_t* ui_latin_small_ = nullptr;
  cairo_scaled_font_t* ui_cjk_small_ = nullptr;
  cairo_scaled_font_t* icon_small_ = nullptr;
  cairo_scaled_font_t* emoji_scaled_ = nullptr;
  cairo_scaled_font_t* icon_scaled_ = nullptr;
  cairo_scaled_font_t* nerd_scaled_ = nullptr;
  cairo_scaled_font_t* sym_scaled_ = nullptr;
  bool has_nerd_ = false;
  double font_size_ = 0;
  double small_font_size_ = 0;
  double adv_ = 0;
  double adv_wide_ = 0;
  double lh_ = 0;
  double asc_ = 0;
  double small_lh_ = 0;
  double small_asc_ = 0;
  std::vector<TextCmd> text_batch_;
  std::string batch_pool_;
  mutable std::vector<cairo_glyph_t> glyph_scratch_;
  mutable AsciiCache ascii_mono_cache_[4][128]{};
  bool batching_ = false;
  bool ui_font_ = false;
  bool ui_compact_ = false;
  GlyphMode glyph_mode_ = GlyphMode::Default;
  cairo_surface_t* quant_surf_ = nullptr;
  cairo_t* quant_cr_ = nullptr;
  mutable std::unordered_map<QuantKey, QuantGlyph, QuantKeyHash> quant_cache_;
  /// 码点 → (字形索引, 步进宽)。Windows 上 cairo 的 show_text 走 GDI 逐字回退时能慢到 1ms/次，
  /// 预先取一次 glyph index 后用 show_glyphs 画；UI 比例字体同步缓存字符真实步进宽。
  mutable std::unordered_map<uint64_t, GlyphInfo> glyph_cache_;
};

}  // namespace ui
