#include "ui/cairo_painter.h"

#include <fontconfig/fontconfig.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "core/text.h"
#include "ui/embedded_assets.h"

#ifndef _WIN32
#include <cairo-ft.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#endif

namespace ui {
namespace {

#ifdef _WIN32
// Windows 上通常没有 Nerd Font / Noto CJK，先试它们，再退到系统自带等宽字体。
// 只要一项能用就行：等宽是 Paint 接口的硬假设，比例字体（Segoe UI）只能兜底。
constexpr const char* kLatinFamilies[] = {"JetBrainsMono Nerd Font Mono", "Consolas", "Courier New"};
constexpr const char* kCjkFamilies[] = {"Noto Sans Mono CJK SC", "Microsoft YaHei", "SimHei"};
constexpr const char* kUiLatinFamilies[] = {"Allo", "Segoe UI", "Arial"};
constexpr const char* kUiCjkFamilies[] = {"Noto Sans CJK SC", "Microsoft YaHei", "SimHei"};
constexpr const char* kEmojiFamilies[] = {"Segoe UI Emoji", "Segoe UI Symbol"};
constexpr const char* kNerdFamilies[] = {"Symbols Nerd Font", "FiraCode Nerd Font Mono",
                                         "JetBrainsMono Nerd Font Mono", "Consolas"};
constexpr const char* kSymFamilies[] = {"Adwaita Mono", "Segoe UI Symbol", "DejaVu Sans Mono",
                                        "Consolas"};
#elif defined(__APPLE__)
constexpr const char* kLatinFamilies[] = {
    "JetBrains Mono", "Menlo", "SF Mono", "Monaco", "monospace"};
constexpr const char* kCjkFamilies[] = {
    "PingFang SC", "Hiragino Sans GB", "Noto Sans Mono CJK SC", "STHeiti", "sans-serif"};
constexpr const char* kUiLatinFamilies[] = {"Allo", "SF Pro Text", "Helvetica Neue", "sans-serif"};
constexpr const char* kUiCjkFamilies[] = {
    "PingFang SC", "Hiragino Sans GB", "Noto Sans CJK SC", "STHeiti", "sans-serif"};
constexpr const char* kEmojiFamilies[] = {"Apple Color Emoji", "Noto Color Emoji"};
constexpr const char* kNerdFamilies[] = {
    "Symbols Nerd Font", "FiraCode Nerd Font Mono", "JetBrainsMono Nerd Font Mono", "Menlo"};
constexpr const char* kSymFamilies[] = {
    "Adwaita Mono", "Apple Symbols", "Menlo", "DejaVu Sans Mono"};
#else
constexpr const char* kLatinFamilies[] = {
    "JetBrainsMono Nerd Font Mono", "JetBrains Mono", "Fira Code",
    "Adwaita Mono",                 "DejaVu Sans Mono", "Liberation Mono",
    "Noto Sans Mono",               "monospace"};
constexpr const char* kCjkFamilies[] = {
    "Noto Sans Mono CJK SC", "Noto Sans CJK SC", "WenQuanYi Micro Hei Mono",
    "Source Han Sans SC",    "sans-serif"};
constexpr const char* kUiLatinFamilies[] = {"Allo", "Inter", "Noto Sans", "sans-serif"};
constexpr const char* kUiCjkFamilies[] = {
    "Noto Sans CJK SC", "Source Han Sans SC", "WenQuanYi Micro Hei", "Noto Sans Mono CJK SC",
    "sans-serif"};
constexpr const char* kEmojiFamilies[] = {"Noto Color Emoji", "Noto Emoji"};
constexpr const char* kNerdFamilies[] = {
    "Symbols Nerd Font", "FiraCode Nerd Font Mono", "JetBrainsMono Nerd Font Mono",
    "Noto Sans Mono"};
constexpr const char* kSymFamilies[] = {
    "Adwaita Mono", "Noto Sans Symbols 2", "DejaVu Sans Mono", "FreeMono", "Noto Sans Mono"};
#endif
constexpr const char* kIconFamily = "Quanta Icons";

/// fontconfig 里能不能解析到这个族名（解析不到时 cairo 会悄悄退回别的字体，字宽就对不上了）。
bool family_exists(const char* name) {
  FcPattern* pat = FcPatternCreate();
  FcPatternAddString(pat, FC_FAMILY, reinterpret_cast<const FcChar8*>(name));
  FcConfigSubstitute(nullptr, pat, FcMatchPattern);
  FcDefaultSubstitute(pat);
  FcResult result = FcResultNoMatch;
  FcPattern* match = FcFontMatch(nullptr, pat, &result);
  bool ok = false;
  if (match) {
    FcChar8* found = nullptr;
    // 中文/日文系统语言下，FcFontMatch 第 0 项常返回本地化族名（如「冬青黑体简体中文」），
    // 需要遍历全部别名，不能只比第 0 项否则直接退回 sans-serif (Verdana) 导致全屏豆腐块。
    for (int idx = 0; FcPatternGetString(match, FC_FAMILY, idx, &found) == FcResultMatch; ++idx) {
      if (std::string(reinterpret_cast<char*>(found)) == name) {
        ok = true;
        break;
      }
    }
    FcPatternDestroy(match);
  }
  FcPatternDestroy(pat);
  return ok;
}

template <size_t N>
const char* pick_family(const char* const (&candidates)[N]) {
  for (const char* name : candidates)
    if (family_exists(name)) return name;
  return candidates[N - 1];
}

#ifdef __APPLE__
// macOS 上 cairo_select_font_face 走 Quartz/CoreText，不经过 Fontconfig；
// 用 Cairo 自己实测是否能映射出「中」字形，确保 PingFang SC / Hiragino Sans GB 永不退化成 Verdana。
template <size_t N>
const char* pick_apple_cjk_family(cairo_t* cr, double size, const char* const (&candidates)[N]) {
  cairo_save(cr);
  for (size_t i = 0; i + 1 < N; ++i) {
    cairo_select_font_face(cr, candidates[i], CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, size);
    cairo_scaled_font_t* sf = cairo_get_scaled_font(cr);
    cairo_glyph_t* glyphs = nullptr;
    int count = 0;
    cairo_scaled_font_text_to_glyphs(sf, 0, 0, "中", 3, &glyphs, &count, nullptr, nullptr, nullptr);
    const bool ok = count > 0 && glyphs[0].index != 0;
    if (glyphs) cairo_glyph_free(glyphs);
    if (ok) {
      cairo_restore(cr);
      return candidates[i];
    }
  }
  cairo_restore(cr);
  return pick_family(candidates);
}
#endif

bool emoji_at(std::string_view text, size_t pos) {
  const char32_t cp = core::codepoint_at(text, pos);
  // 只匹配 Unicode Plane 1 Emoji 区段与组合控制码，避免误伤 CJK 扩展与 Nerd Font Plane 15/16 PUA。
  if (cp == 0xFE0F || cp == 0x200D || cp == 0x20E3 || (cp >= 0x1F000 && cp <= 0x1FAFF)) {
    return true;
  }
  const size_t next =
      std::min(text.size(), pos + core::utf8_len(static_cast<unsigned char>(text[pos])));
  if (next < text.size()) {
    const char32_t ncp = core::codepoint_at(text, next);
    if (ncp == 0x20E3 || (ncp == 0xFE0F && cp >= 0x2600 && cp <= 0x27BF)) return true;
  }
  return false;
}

bool emoji_needs_fallback(std::string_view text) {
  for (size_t i = 0; i < text.size();) {
    const char32_t cp = core::codepoint_at(text, i);
    if (cp == 0x200D || cp == 0x20E3 || (cp >= 0x1F1E6 && cp <= 0x1F1FF)) return true;
    i += core::utf8_len(static_cast<unsigned char>(text[i]));
  }
  return false;
}

int emoji_fallback_cells(std::string_view text) {
  int cells = 0;
  for (size_t i = 0; i < text.size();) {
    const char32_t cp = core::codepoint_at(text, i);
    if (cp != 0x200D && cp != 0xFE0F && cp != 0x20E3) ++cells;
    i += core::utf8_len(static_cast<unsigned char>(text[i]));
  }
  return cells;
}

#ifndef _WIN32
struct EmbeddedFaces {
  FT_Library ft = nullptr;
  cairo_font_face_t* quanta_icons = nullptr;
  cairo_font_face_t* allo = nullptr;
  cairo_font_face_t* jb_regular = nullptr;
  cairo_font_face_t* jb_bold = nullptr;
  cairo_font_face_t* jb_italic = nullptr;
  cairo_font_face_t* jb_bold_italic = nullptr;
  cairo_font_face_t* adwaita_mono = nullptr;
  cairo_font_face_t* nerd_symbols = nullptr;
};

const EmbeddedFaces& embedded_faces() {
  static const EmbeddedFaces ef = [] {
    EmbeddedFaces f;
    if (FT_Init_FreeType(&f.ft) != 0) return f;
    auto load = [&](assets::Blob blob) -> cairo_font_face_t* {
      if (!blob.data || blob.size == 0) return nullptr;
      FT_Face ft_face = nullptr;
      if (FT_New_Memory_Face(f.ft, blob.data, static_cast<FT_Long>(blob.size), 0, &ft_face) != 0)
        return nullptr;
      cairo_font_face_t* cf = cairo_ft_font_face_create_for_ft_face(ft_face, 0);
      static cairo_user_data_key_t kFtKey;
      cairo_font_face_set_user_data(
          cf, &kFtKey, ft_face,
          [](void* p) { FT_Done_Face(static_cast<FT_Face>(p)); });
      return cf;
    };
    f.quanta_icons = load(assets::font_quanta_icons());
    f.allo = load(assets::font_allo());
    f.jb_regular = load(assets::font_jb_regular());
    f.jb_bold = load(assets::font_jb_bold());
    f.jb_italic = load(assets::font_jb_italic());
    f.jb_bold_italic = load(assets::font_jb_bold_italic());
    f.adwaita_mono = load(assets::font_adwaita_mono());
    f.nerd_symbols = load(assets::font_nerd_symbols());
    return f;
  }();
  return ef;
}
#endif

}  // namespace

CairoPainter::CairoPainter(cairo_t* cr, int width, int height, double font_size,
                           GlyphMode glyph_mode)
    : cr_(cr), w_(width), h_(height), font_size_(font_size), glyph_mode_(glyph_mode) {
  if (glyph_mode_ != GlyphMode::Default) {
    // 必须在创建任意 scaled_font 与测量字号前生效：
    // - Aliased：1 位硬边字形；
    // - Quantized4：保留原生 RGB 亚像素抗锯齿与 SLIGHT hinting 保证 1x 屏幕锐度与笔画均匀，
    //   再将各子像素覆盖率量化为 4 级（0/85/170/255），兼顾原生观感与 Tight 256 色调色板压缩。
    cairo_font_options_t* opts = cairo_font_options_create();
    cairo_get_font_options(cr_, opts);
    cairo_font_options_set_antialias(
        opts, glyph_mode_ == GlyphMode::Aliased ? CAIRO_ANTIALIAS_NONE : CAIRO_ANTIALIAS_SUBPIXEL);
    cairo_font_options_set_subpixel_order(opts, glyph_mode_ == GlyphMode::Aliased
                                                    ? CAIRO_SUBPIXEL_ORDER_DEFAULT
                                                    : CAIRO_SUBPIXEL_ORDER_RGB);
    cairo_font_options_set_hint_style(opts, glyph_mode_ == GlyphMode::Aliased
                                                ? CAIRO_HINT_STYLE_FULL
                                                : CAIRO_HINT_STYLE_SLIGHT);
    cairo_font_options_set_hint_metrics(opts, CAIRO_HINT_METRICS_ON);
    cairo_set_font_options(cr_, opts);
    cairo_font_options_destroy(opts);
  }
#ifdef _WIN32
  const char* latin_name = pick_family(kLatinFamilies);
  const char* ui_latin_name = pick_family(kUiLatinFamilies);
#else
  const EmbeddedFaces& ef = embedded_faces();
  const char* latin_name = "JetBrains Mono";
#endif
#ifdef __APPLE__
  const char* cjk_name = pick_apple_cjk_family(cr_, font_size, kCjkFamilies);
#else
  const char* cjk_name = pick_family(kCjkFamilies);
#endif
  latin_family_ = latin_name;
  cjk_family_ = cjk_name;
#ifdef __APPLE__
  const char* ui_cjk_name = pick_apple_cjk_family(cr_, font_size, kUiCjkFamilies);
#else
  const char* ui_cjk_name = pick_family(kUiCjkFamilies);
#endif
  const char* emoji_name = pick_family(kEmojiFamilies);
  auto make_scaled = [this] {
    cairo_matrix_t fm{};
    cairo_matrix_t ctm{};
    cairo_get_font_matrix(cr_, &fm);
    cairo_get_matrix(cr_, &ctm);
    cairo_font_options_t* opts = cairo_font_options_create();
    cairo_get_font_options(cr_, opts);
    cairo_scaled_font_t* sf = cairo_scaled_font_create(cairo_get_font_face(cr_), &fm, &ctm, opts);
    cairo_font_options_destroy(opts);
    return sf;
  };
#ifdef _WIN32
  cairo_select_font_face(cr_, latin_name, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
  cairo_set_font_size(cr_, font_size);
  latin_ = cairo_font_face_reference(cairo_get_font_face(cr_));
#else
  if (ef.jb_regular) {
    latin_ = cairo_font_face_reference(ef.jb_regular);
    cairo_set_font_face(cr_, latin_);
  } else {
    cairo_select_font_face(cr_, pick_family(kLatinFamilies), CAIRO_FONT_SLANT_NORMAL,
                           CAIRO_FONT_WEIGHT_NORMAL);
    latin_ = cairo_font_face_reference(cairo_get_font_face(cr_));
  }
  cairo_set_font_size(cr_, font_size);
#endif
  latin_scaled_ = make_scaled();
  latin_styled_[0] = latin_scaled_;

  cairo_font_extents_t fe{};
  cairo_font_extents(cr_, &fe);
  asc_ = fe.ascent;
  lh_ = fe.height;

  cairo_text_extents_t te{};
  cairo_text_extents(cr_, "M", &te);
  adv_ = te.x_advance;

#ifdef _WIN32
  cairo_select_font_face(cr_, kIconFamily, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
  icon_ = cairo_font_face_reference(cairo_get_font_face(cr_));
#else
  if (ef.quanta_icons) {
    icon_ = cairo_font_face_reference(ef.quanta_icons);
  } else {
    cairo_select_font_face(cr_, kIconFamily, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    icon_ = cairo_font_face_reference(cairo_get_font_face(cr_));
  }
#endif
  cairo_set_font_face(cr_, icon_);
  cairo_set_font_size(cr_, font_size);
  icon_scaled_ = make_scaled();
  small_font_size_ = std::max(10.0, std::round(font_size * 0.85));
  cairo_set_font_size(cr_, small_font_size_);
  icon_small_ = make_scaled();
  cairo_set_font_size(cr_, font_size);

  // 宽字符按同样的字号量一次，避免全角字符错位。放在图标字体注册之后：
  // Windows 上 AddFontResourceEx 会让 fontconfig 缓存失效，先建的 CJK face 会走
  // 逐字回退，show_text 从 0.02ms 涨到 1ms 以上。
  cairo_select_font_face(cr_, cjk_name, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
  cairo_set_font_size(cr_, font_size);
  cjk_ = cairo_font_face_reference(cairo_get_font_face(cr_));
  cjk_scaled_ = make_scaled();
  cairo_text_extents_t tw{};
  cairo_text_extents(cr_, "中", &tw);
  adv_wide_ = tw.x_advance;
  if (adv_wide_ <= 0) adv_wide_ = adv_ * 2;

#ifdef _WIN32
  cairo_select_font_face(cr_, ui_latin_name, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
  ui_latin_ = cairo_font_face_reference(cairo_get_font_face(cr_));
#else
  if (ef.allo) {
    ui_latin_ = cairo_font_face_reference(ef.allo);
    cairo_set_font_face(cr_, ui_latin_);
  } else {
    cairo_select_font_face(cr_, pick_family(kUiLatinFamilies), CAIRO_FONT_SLANT_NORMAL,
                           CAIRO_FONT_WEIGHT_NORMAL);
    ui_latin_ = cairo_font_face_reference(cairo_get_font_face(cr_));
  }
#endif
  cairo_set_font_size(cr_, font_size);
  ui_latin_scaled_ = make_scaled();
  cairo_set_font_size(cr_, small_font_size_);
  ui_latin_small_ = make_scaled();
  {
    cairo_font_extents_t sfe{};
    cairo_scaled_font_extents(ui_latin_small_, &sfe);
    small_asc_ = sfe.ascent;
    small_lh_ = sfe.height;
  }

  cairo_select_font_face(cr_, ui_cjk_name, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
  cairo_set_font_size(cr_, font_size);
  ui_cjk_ = cairo_font_face_reference(cairo_get_font_face(cr_));
  ui_cjk_scaled_ = make_scaled();
  cairo_set_font_size(cr_, small_font_size_);
  ui_cjk_small_ = make_scaled();
  cairo_set_font_size(cr_, font_size);

  cairo_select_font_face(cr_, emoji_name, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
  cairo_set_font_size(cr_, font_size);
  emoji_ = cairo_font_face_reference(cairo_get_font_face(cr_));
  emoji_scaled_ = make_scaled();

#ifdef _WIN32
  const char* nerd_name = pick_family(kNerdFamilies);
  has_nerd_ = std::string_view(nerd_name) != "Consolas";
  cairo_select_font_face(cr_, nerd_name, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
  nerd_ = cairo_font_face_reference(cairo_get_font_face(cr_));
  cairo_set_font_size(cr_, font_size);
  nerd_scaled_ = make_scaled();

  const char* sym_name = pick_family(kSymFamilies);
  cairo_select_font_face(cr_, sym_name, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
  sym_ = cairo_font_face_reference(cairo_get_font_face(cr_));
  cairo_set_font_size(cr_, font_size);
  sym_scaled_ = make_scaled();
#else
  if (ef.nerd_symbols) {
    has_nerd_ = true;
    nerd_ = cairo_font_face_reference(ef.nerd_symbols);
    cairo_set_font_face(cr_, nerd_);
  } else {
    const char* nerd_name = pick_family(kNerdFamilies);
    has_nerd_ = family_exists(nerd_name) && std::string_view(nerd_name) != "Noto Sans Mono";
    cairo_select_font_face(cr_, nerd_name, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    nerd_ = cairo_font_face_reference(cairo_get_font_face(cr_));
  }
  cairo_set_font_size(cr_, font_size);
  nerd_scaled_ = make_scaled();

  if (ef.adwaita_mono) {
    sym_ = cairo_font_face_reference(ef.adwaita_mono);
    cairo_set_font_face(cr_, sym_);
  } else {
    cairo_select_font_face(cr_, pick_family(kSymFamilies), CAIRO_FONT_SLANT_NORMAL,
                           CAIRO_FONT_WEIGHT_NORMAL);
    sym_ = cairo_font_face_reference(cairo_get_font_face(cr_));
  }
  cairo_set_font_size(cr_, font_size);
  sym_scaled_ = make_scaled();
#endif

  cairo_set_scaled_font(cr_, latin_scaled_);
  text_batch_.reserve(256);
  batch_pool_.reserve(8192);
  glyph_scratch_.reserve(256);
}

CairoPainter::~CairoPainter() {
  if (quant_cr_) cairo_destroy(quant_cr_);
  if (quant_surf_) cairo_surface_destroy(quant_surf_);
  for (int i = 1; i < 4; ++i) {
    if (latin_styled_[i]) cairo_scaled_font_destroy(latin_styled_[i]);
  }
  if (latin_scaled_) cairo_scaled_font_destroy(latin_scaled_);
  if (cjk_bold_scaled_) cairo_scaled_font_destroy(cjk_bold_scaled_);
  if (cjk_scaled_) cairo_scaled_font_destroy(cjk_scaled_);
  if (ui_latin_small_) cairo_scaled_font_destroy(ui_latin_small_);
  if (ui_cjk_small_) cairo_scaled_font_destroy(ui_cjk_small_);
  if (icon_small_) cairo_scaled_font_destroy(icon_small_);
  if (ui_latin_scaled_) cairo_scaled_font_destroy(ui_latin_scaled_);
  if (ui_cjk_scaled_) cairo_scaled_font_destroy(ui_cjk_scaled_);
  if (emoji_scaled_) cairo_scaled_font_destroy(emoji_scaled_);
  if (icon_scaled_) cairo_scaled_font_destroy(icon_scaled_);
  if (nerd_scaled_) cairo_scaled_font_destroy(nerd_scaled_);
  if (sym_scaled_) cairo_scaled_font_destroy(sym_scaled_);
  if (sym_) cairo_font_face_destroy(sym_);
  if (nerd_) cairo_font_face_destroy(nerd_);
  if (icon_) cairo_font_face_destroy(icon_);
  if (emoji_) cairo_font_face_destroy(emoji_);
  if (ui_cjk_) cairo_font_face_destroy(ui_cjk_);
  if (ui_latin_) cairo_font_face_destroy(ui_latin_);
  if (cjk_) cairo_font_face_destroy(cjk_);
  if (latin_) cairo_font_face_destroy(latin_);
}

void CairoPainter::save() { cairo_save(cr_); }
void CairoPainter::restore() { cairo_restore(cr_); }

void CairoPainter::clip(Rect r) {
  cairo_new_path(cr_);
  cairo_rectangle(cr_, r.x, r.y, r.w, r.h);
  cairo_clip(cr_);
}

void CairoPainter::fill(Rect r, Color c) {
  if (r.empty()) return;
  const bool opaque = c.a >= 1.0 - 1e-6;
  if (opaque) cairo_set_operator(cr_, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_rgba(cr_, c.r, c.g, c.b, c.a);
  cairo_new_path(cr_);
  cairo_rectangle(cr_, r.x, r.y, r.w, r.h);
  cairo_fill(cr_);
  if (opaque) cairo_set_operator(cr_, CAIRO_OPERATOR_OVER);
}

void CairoPainter::frame(Rect r, Color c, double line_width) {
  if (r.empty()) return;
  const double inset = line_width / 2.0;
  cairo_set_source_rgba(cr_, c.r, c.g, c.b, c.a);
  cairo_set_line_width(cr_, line_width);
  cairo_new_path(cr_);
  cairo_rectangle(cr_, r.x + inset, r.y + inset, r.w - line_width, r.h - line_width);
  cairo_stroke(cr_);
}

namespace {

void rounded_rect_path(cairo_t* cr, double x, double y, double w, double h, double radius) {
  const double r = std::min({std::max(0.0, radius), w * 0.5, h * 0.5});
  if (r <= 0.1) {
    cairo_new_path(cr);
    cairo_rectangle(cr, x, y, w, h);
    return;
  }
  constexpr double kPi = 3.14159265358979323846;
  cairo_new_sub_path(cr);
  cairo_arc(cr, x + w - r, y + r, r, -kPi * 0.5, 0.0);
  cairo_arc(cr, x + w - r, y + h - r, r, 0.0, kPi * 0.5);
  cairo_arc(cr, x + r, y + h - r, r, kPi * 0.5, kPi);
  cairo_arc(cr, x + r, y + r, r, kPi, kPi * 1.5);
  cairo_close_path(cr);
}

}  // namespace

void CairoPainter::fill_rounded(Rect r, double radius, Color c) {
  if (r.empty()) return;
  cairo_set_source_rgba(cr_, c.r, c.g, c.b, c.a);
  rounded_rect_path(cr_, r.x, r.y, r.w, r.h, radius);
  cairo_fill(cr_);
}

void CairoPainter::frame_rounded(Rect r, double radius, Color c, double line_width) {
  if (r.empty() || r.w <= line_width || r.h <= line_width) return;
  const double inset = line_width / 2.0;
  cairo_set_source_rgba(cr_, c.r, c.g, c.b, c.a);
  cairo_set_line_width(cr_, line_width);
  rounded_rect_path(cr_, r.x + inset, r.y + inset, r.w - line_width, r.h - line_width,
                    std::max(0.0, radius - inset));
  cairo_stroke(cr_);
}

void CairoPainter::line(double x1, double y1, double x2, double y2, double width, Color c) {
  cairo_save(cr_);
  cairo_set_source_rgba(cr_, c.r, c.g, c.b, c.a);
  cairo_set_line_width(cr_, width);
  cairo_set_line_cap(cr_, CAIRO_LINE_CAP_ROUND);
  cairo_move_to(cr_, x1, y1);
  cairo_line_to(cr_, x2, y2);
  cairo_stroke(cr_);
  cairo_restore(cr_);
}

void CairoPainter::curve(double x1, double y1, double cx1, double cy1, double cx2, double cy2,
                         double x2, double y2, double width, Color c) {
  cairo_save(cr_);
  cairo_set_source_rgba(cr_, c.r, c.g, c.b, c.a);
  cairo_set_line_width(cr_, width);
  cairo_set_line_cap(cr_, CAIRO_LINE_CAP_ROUND);
  cairo_move_to(cr_, x1, y1);
  cairo_curve_to(cr_, cx1, cy1, cx2, cy2, x2, y2);
  cairo_stroke(cr_);
  cairo_restore(cr_);
}

void CairoPainter::fill_powerline(Rect r, char32_t cp, Color c) {
  if (r.empty()) return;
  constexpr double kPi = 3.14159265358979323846;
  const double x = r.x;
  const double y = r.y;
  const double w = r.w;
  const double h = r.h;
  const double cy = y + h * 0.5;
  const double stroke_w = std::max(1.0, std::min(w, h) * 0.11);
  cairo_set_source_rgba(cr_, c.r, c.g, c.b, c.a);
  cairo_new_path(cr_);
  switch (cp) {
    case 0xE0B0:  //  右实心三角
      cairo_move_to(cr_, x, y);
      cairo_line_to(cr_, x + w, cy);
      cairo_line_to(cr_, x, y + h);
      cairo_close_path(cr_);
      cairo_fill(cr_);
      break;
    case 0xE0B1:  //  右折线
      cairo_set_line_width(cr_, stroke_w);
      cairo_move_to(cr_, x + stroke_w * 0.5, y);
      cairo_line_to(cr_, x + w - stroke_w * 0.5, cy);
      cairo_line_to(cr_, x + stroke_w * 0.5, y + h);
      cairo_stroke(cr_);
      break;
    case 0xE0B2:  //  左实心三角
      cairo_move_to(cr_, x + w, y);
      cairo_line_to(cr_, x, cy);
      cairo_line_to(cr_, x + w, y + h);
      cairo_close_path(cr_);
      cairo_fill(cr_);
      break;
    case 0xE0B3:  //  左折线
      cairo_set_line_width(cr_, stroke_w);
      cairo_move_to(cr_, x + w - stroke_w * 0.5, y);
      cairo_line_to(cr_, x + stroke_w * 0.5, cy);
      cairo_line_to(cr_, x + w - stroke_w * 0.5, y + h);
      cairo_stroke(cr_);
      break;
    case 0xE0B4:  //  右实心半圆胶囊头
      cairo_save(cr_);
      cairo_translate(cr_, x, cy);
      cairo_scale(cr_, w, h * 0.5);
      cairo_move_to(cr_, 0.0, -1.0);
      cairo_arc(cr_, 0.0, 0.0, 1.0, -kPi * 0.5, kPi * 0.5);
      cairo_close_path(cr_);
      cairo_restore(cr_);
      cairo_fill(cr_);
      break;
    case 0xE0B5:  //  右半圆描边
      cairo_save(cr_);
      cairo_translate(cr_, x, cy);
      cairo_scale(cr_, std::max(1.0, w - stroke_w * 0.5), std::max(1.0, h * 0.5 - stroke_w * 0.5));
      cairo_arc(cr_, 0.0, 0.0, 1.0, -kPi * 0.5, kPi * 0.5);
      cairo_restore(cr_);
      cairo_set_line_width(cr_, stroke_w);
      cairo_stroke(cr_);
      break;
    case 0xE0B6:  //  左实心半圆胶囊头
      cairo_save(cr_);
      cairo_translate(cr_, x + w, cy);
      cairo_scale(cr_, w, h * 0.5);
      cairo_move_to(cr_, 0.0, 1.0);
      cairo_arc(cr_, 0.0, 0.0, 1.0, kPi * 0.5, kPi * 1.5);
      cairo_close_path(cr_);
      cairo_restore(cr_);
      cairo_fill(cr_);
      break;
    case 0xE0B7:  //  左半圆描边
      cairo_save(cr_);
      cairo_translate(cr_, x + w, cy);
      cairo_scale(cr_, std::max(1.0, w - stroke_w * 0.5), std::max(1.0, h * 0.5 - stroke_w * 0.5));
      cairo_arc(cr_, 0.0, 0.0, 1.0, kPi * 0.5, kPi * 1.5);
      cairo_restore(cr_);
      cairo_set_line_width(cr_, stroke_w);
      cairo_stroke(cr_);
      break;
    case 0xE0B8:  //  左下斜切实心
      cairo_move_to(cr_, x, y);
      cairo_line_to(cr_, x + w, y + h);
      cairo_line_to(cr_, x, y + h);
      cairo_close_path(cr_);
      cairo_fill(cr_);
      break;
    case 0xE0B9:  //  左下斜线
      cairo_set_line_width(cr_, stroke_w);
      cairo_move_to(cr_, x, y);
      cairo_line_to(cr_, x + w, y + h);
      cairo_stroke(cr_);
      break;
    case 0xE0BA:  //  右下斜切实心
      cairo_move_to(cr_, x + w, y);
      cairo_line_to(cr_, x + w, y + h);
      cairo_line_to(cr_, x, y + h);
      cairo_close_path(cr_);
      cairo_fill(cr_);
      break;
    case 0xE0BB:  //  右下斜线
      cairo_set_line_width(cr_, stroke_w);
      cairo_move_to(cr_, x + w, y);
      cairo_line_to(cr_, x, y + h);
      cairo_stroke(cr_);
      break;
    case 0xE0BC:  //  左上斜切实心
      cairo_move_to(cr_, x, y);
      cairo_line_to(cr_, x + w, y);
      cairo_line_to(cr_, x, y + h);
      cairo_close_path(cr_);
      cairo_fill(cr_);
      break;
    case 0xE0BD:  //  左上斜线
      cairo_set_line_width(cr_, stroke_w);
      cairo_move_to(cr_, x, y + h);
      cairo_line_to(cr_, x + w, y);
      cairo_stroke(cr_);
      break;
    case 0xE0BE:  //  右上斜切实心
      cairo_move_to(cr_, x, y);
      cairo_line_to(cr_, x + w, y);
      cairo_line_to(cr_, x + w, y + h);
      cairo_close_path(cr_);
      cairo_fill(cr_);
      break;
    case 0xE0BF:  //  右上斜线
      cairo_set_line_width(cr_, stroke_w);
      cairo_move_to(cr_, x, y);
      cairo_line_to(cr_, x + w, y + h);
      cairo_stroke(cr_);
      break;
    default:
      cairo_rectangle(cr_, x, y, w, h);
      cairo_fill(cr_);
      break;
  }
}

bool CairoPainter::scroll_copy(Rect r, double dy) {
  cairo_surface_t* surf = cairo_get_target(cr_);
  if (!surf || cairo_surface_get_type(surf) != CAIRO_SURFACE_TYPE_IMAGE) return false;
  const cairo_format_t fmt = cairo_image_surface_get_format(surf);
  if (fmt != CAIRO_FORMAT_RGB24 && fmt != CAIRO_FORMAT_ARGB32) return false;

  double sx = 1.0, sy = 1.0;
  cairo_surface_get_device_scale(surf, &sx, &sy);
  const int surf_w = cairo_image_surface_get_width(surf);
  const int surf_h = cairo_image_surface_get_height(surf);
  const int ix = std::max(0, static_cast<int>(std::floor(r.x * sx)));
  const int iy = std::max(0, static_cast<int>(std::floor(r.y * sy)));
  const int ix1 = std::min(surf_w, static_cast<int>(std::ceil(r.right() * sx)));
  const int iy1 = std::min(surf_h, static_cast<int>(std::ceil(r.bottom() * sy)));
  const int iw = ix1 - ix;
  const int ih = iy1 - iy;
  const int idy = static_cast<int>(std::lround(dy * sy));
  if (idy == 0) return true;
  if (iw <= 0 || ih <= 0 || std::abs(idy) >= ih) return false;

  cairo_surface_flush(surf);
  unsigned char* base = cairo_image_surface_get_data(surf);
  const int stride = cairo_image_surface_get_stride(surf);
  const size_t row_bytes = static_cast<size_t>(iw) * 4;
  if (idy < 0) {
    const int shift = -idy;
    for (int y = 0; y < ih - shift; ++y) {
      std::memmove(base + static_cast<size_t>(iy + y) * stride + ix * 4,
                   base + static_cast<size_t>(iy + y + shift) * stride + ix * 4, row_bytes);
    }
  } else {
    const int shift = idy;
    for (int y = ih - 1; y >= shift; --y) {
      std::memmove(base + static_cast<size_t>(iy + y) * stride + ix * 4,
                   base + static_cast<size_t>(iy + y - shift) * stride + ix * 4, row_bytes);
    }
  }
  cairo_surface_mark_dirty_rectangle(surf, ix, iy, iw, ih);
  return true;
}

void CairoPainter::image(Rect dst, const unsigned char* argb32, int src_w, int src_h) {
  if (!argb32 || src_w <= 0 || src_h <= 0 || dst.empty()) return;
  cairo_surface_t* src = cairo_image_surface_create_for_data(
      const_cast<unsigned char*>(argb32), CAIRO_FORMAT_ARGB32, src_w, src_h, src_w * 4);
  if (cairo_surface_status(src) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy(src);
    return;
  }
  cairo_save(cr_);
  cairo_rectangle(cr_, dst.x, dst.y, dst.w, dst.h);
  cairo_clip(cr_);
  if (std::abs(dst.w - src_w) < 0.5 && std::abs(dst.h - src_h) < 0.5) {
    cairo_set_source_surface(cr_, src, std::round(dst.x), std::round(dst.y));
  } else {
    cairo_translate(cr_, dst.x, dst.y);
    cairo_scale(cr_, dst.w / src_w, dst.h / src_h);
    cairo_set_source_surface(cr_, src, 0, 0);
  }
  cairo_paint(cr_);
  cairo_restore(cr_);
  cairo_surface_destroy(src);
}

CairoPainter::GlyphInfo CairoPainter::glyph_info(cairo_scaled_font_t* sf, RunKind kind,
                                                  bool ui_font, bool ui_compact, const char* s,
                                                  size_t len, char32_t cp) const {
  const uint64_t key = (static_cast<uint64_t>(ui_font ? 1 : 0) << 40) |
                       (static_cast<uint64_t>(ui_compact ? 1 : 0) << 43) |
                       (static_cast<uint64_t>(kind) << 32) | cp;
  auto it = glyph_cache_.find(key);
  if (it != glyph_cache_.end()) return it->second;

  GlyphInfo info{};
  cairo_glyph_t* raw = nullptr;
  int count = 0;
  cairo_scaled_font_text_to_glyphs(sf, 0, 0, s, static_cast<int>(len), &raw, &count, nullptr,
                                   nullptr, nullptr);
  if (count > 0) {
    info.index = raw[0].index;
    cairo_text_extents_t ge{};
    cairo_scaled_font_glyph_extents(sf, &raw[0], 1, &ge);
    info.advance = ge.x_advance;
  }
  if (raw) cairo_glyph_free(raw);
  glyph_cache_.emplace(key, info);
  return info;
}

double CairoPainter::run_width(const char* s, size_t bytes, RunKind kind, bool ui_font,
                               bool ui_compact, size_t chars) const {
  const bool compact = ui_font && ui_compact;
  if (kind == RunKind::Icon) {
    if (!ui_font && has_nerd_) {
      // 终端/代码区里的 Nerd Font/Powerline 图标按等宽单元格推进，否则提示符箭头会错位。
      return adv_ * static_cast<double>(chars);
    }
    return icon_width(std::string_view(s, bytes), compact ? small_font_size_ : font_size_);
  }
  if (!ui_font || kind == RunKind::Emoji) {
    return (kind == RunKind::Latin ? adv_ : adv_wide_) * static_cast<double>(chars);
  }
  cairo_scaled_font_t* lat_sf = compact ? ui_latin_small_ : ui_latin_scaled_;
  cairo_scaled_font_t* cjk_sf = compact ? ui_cjk_small_ : ui_cjk_scaled_;
  if (kind == RunKind::Latin) {
    const bool pure_ascii =
        std::all_of(s, s + bytes, [](unsigned char ch) { return ch < 0x80; });
    if (pure_ascii) {
      cairo_text_extents_t te{};
      if (bytes < 256) {
        char buf[256];
        std::copy_n(s, bytes, buf);
        buf[bytes] = '\0';
        cairo_scaled_font_text_extents(lat_sf, buf, &te);
      } else {
        const std::string tmp(s, bytes);
        cairo_scaled_font_text_extents(lat_sf, tmp.c_str(), &te);
      }
      return te.x_advance;
    }
    double w = 0;
    for (size_t i = 0; i < bytes;) {
      const size_t len = std::min(core::utf8_len(static_cast<unsigned char>(s[i])), bytes - i);
      const char32_t cp = core::codepoint_at(std::string_view(s, bytes), i);
      GlyphInfo gi = glyph_info(lat_sf, RunKind::Latin, true, compact, s + i, len, cp);
      if (gi.index == 0 && sym_scaled_) {
        cairo_glyph_t* raw = nullptr;
        int count = 0;
        cairo_scaled_font_text_to_glyphs(sym_scaled_, 0, 0, s + i, static_cast<int>(len), &raw,
                                         &count, nullptr, nullptr, nullptr);
        if (count > 0 && raw[0].index != 0) {
          cairo_text_extents_t ge{};
          cairo_scaled_font_glyph_extents(sym_scaled_, &raw[0], 1, &ge);
          gi.advance = ge.x_advance;
        }
        if (raw) cairo_glyph_free(raw);
      }
      w += gi.advance;
      i += len;
    }
    return w;
  }
  double w = 0;
  for (size_t i = 0; i < bytes;) {
    const size_t len = std::min(core::utf8_len(static_cast<unsigned char>(s[i])), bytes - i);
    const char32_t cp = core::codepoint_at(std::string_view(s, bytes), i);
    if (cp != 0xFE0F) {
      w += glyph_info(cjk_sf, RunKind::Wide, true, compact, s + i, len, cp).advance;
    }
    i += len;
  }
  return w;
}

bool CairoPainter::prefer_nerd_icon(char32_t cp, bool ui_font) const {
  if (!has_nerd_) return false;
  char utf8[4];
  size_t len = 0;
  if (cp < 0x800) {
    utf8[0] = static_cast<char>(0xC0 | (cp >> 6));
    utf8[1] = static_cast<char>(0x80 | (cp & 0x3F));
    len = 2;
  } else if (cp < 0x10000) {
    utf8[0] = static_cast<char>(0xE0 | (cp >> 12));
    utf8[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    utf8[2] = static_cast<char>(0x80 | (cp & 0x3F));
    len = 3;
  } else {
    utf8[0] = static_cast<char>(0xF0 | (cp >> 18));
    utf8[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    utf8[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    utf8[3] = static_cast<char>(0x80 | (cp & 0x3F));
    len = 4;
  }
  if (!ui_font) {
    return glyph_info(nerd_scaled_, RunKind::Icon, false, false, utf8, len, cp).index != 0;
  }
  return glyph_info(icon_scaled_, RunKind::Icon, true, false, utf8, len, cp).index == 0 &&
         glyph_info(nerd_scaled_, RunKind::Icon, false, false, utf8, len, cp).index != 0;
}

cairo_scaled_font_t* CairoPainter::styled_mono_font(RunKind kind, uint8_t style) {
  if (style == 0) return kind == RunKind::Wide ? cjk_scaled_ : latin_scaled_;
  if (kind == RunKind::Wide) {
    if ((style & 1) == 0) return cjk_scaled_;
    if (!cjk_bold_scaled_) {
      cairo_save(cr_);
      cairo_select_font_face(cr_, cjk_family_.c_str(), CAIRO_FONT_SLANT_NORMAL,
                             CAIRO_FONT_WEIGHT_BOLD);
      cairo_set_font_size(cr_, font_size_);
      cairo_matrix_t fm{}, ctm{};
      cairo_get_font_matrix(cr_, &fm);
      cairo_get_matrix(cr_, &ctm);
      cairo_font_options_t* opts = cairo_font_options_create();
      cairo_get_font_options(cr_, opts);
      cjk_bold_scaled_ = cairo_scaled_font_create(cairo_get_font_face(cr_), &fm, &ctm, opts);
      cairo_font_options_destroy(opts);
      cairo_restore(cr_);
    }
    return cjk_bold_scaled_;
  }
  const uint8_t s = style & 3;
  if (!latin_styled_[s]) {
    cairo_save(cr_);
#ifndef _WIN32
    const EmbeddedFaces& ef = embedded_faces();
    cairo_font_face_t* custom =
        s == 1 ? ef.jb_bold : s == 2 ? ef.jb_italic : s == 3 ? ef.jb_bold_italic : ef.jb_regular;
    if (custom) {
      cairo_set_font_face(cr_, custom);
    } else {
      cairo_select_font_face(
          cr_, latin_family_.c_str(),
          (s & 2) ? CAIRO_FONT_SLANT_ITALIC : CAIRO_FONT_SLANT_NORMAL,
          (s & 1) ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
    }
#else
    cairo_select_font_face(
        cr_, latin_family_.c_str(),
        (s & 2) ? CAIRO_FONT_SLANT_ITALIC : CAIRO_FONT_SLANT_NORMAL,
        (s & 1) ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
#endif
    cairo_set_font_size(cr_, font_size_);
    cairo_matrix_t fm{}, ctm{};
    cairo_get_font_matrix(cr_, &fm);
    cairo_get_matrix(cr_, &ctm);
    cairo_font_options_t* opts = cairo_font_options_create();
    cairo_get_font_options(cr_, opts);
    latin_styled_[s] = cairo_scaled_font_create(cairo_get_font_face(cr_), &fm, &ctm, opts);
    cairo_font_options_destroy(opts);
    cairo_restore(cr_);
  }
  return latin_styled_[s];
}

cairo_scaled_font_t* CairoPainter::fallback_sym_font() { return sym_scaled_; }

const CairoPainter::QuantGlyph& CairoPainter::ensure_quant_glyph(cairo_scaled_font_t* sf,
                                                                  unsigned long index,
                                                                  uint8_t phase) {
  const QuantKey key{sf, index, phase};
  auto it = quant_cache_.find(key);
  if (it != quant_cache_.end()) return it->second;

  QuantGlyph qg;
  cairo_glyph_t ext_g{index, 0.0, 0.0};
  cairo_text_extents_t ext{};
  cairo_scaled_font_glyph_extents(sf, &ext_g, 1, &ext);
  // 左右留足余量（含 +0.75px 子像素相位偏移与 FreeType LCD 5-tap 滤波器边缘）。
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
      if (!quant_surf_) {
        quant_surf_ = cairo_image_surface_create(CAIRO_FORMAT_RGB24, kScratch, kScratch);
        quant_cr_ = cairo_create(quant_surf_);
        cairo_set_source_rgb(quant_cr_, 0, 0, 0);
      }
      surf = quant_surf_;
      gcr = quant_cr_;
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
    cairo_glyph_t dg{index, static_cast<double>(-x0) + static_cast<double>(phase) * 0.25,
                     static_cast<double>(-y0)};
    cairo_show_glyphs(gcr, &dg, 1);
    cairo_surface_flush(surf);
    const unsigned char* src = cairo_image_surface_get_data(surf);
    const int stride = cairo_image_surface_get_stride(surf);
    qg.left = x0;
    qg.top = y0;
    qg.w = gw;
    qg.h = gh;
    qg.levels.resize(static_cast<size_t>(gw) * static_cast<size_t>(gh));
    for (int py = 0; py < gh; ++py) {
      const uint32_t* row = reinterpret_cast<const uint32_t*>(src + py * stride);
      uint8_t* dst = qg.levels.data() + static_cast<size_t>(py) * static_cast<size_t>(gw);
      for (int px = 0; px < gw; ++px) {
        const uint32_t p = row[px];
        // 5 级子像素覆盖率（0/64/128/192/255），打包成 0..124 单字节掩膜。
        const unsigned cr = ((255u - ((p >> 16) & 0xFFu)) * 4u + 127u) / 255u;
        const unsigned cg = ((255u - ((p >> 8) & 0xFFu)) * 4u + 127u) / 255u;
        const unsigned cb = ((255u - (p & 0xFFu)) * 4u + 127u) / 255u;
        dst[px] = static_cast<uint8_t>(cr * 25u + cg * 5u + cb);
      }
    }
    if (!use_scratch) {
      cairo_destroy(gcr);
      cairo_surface_destroy(surf);
    }
  }
  return quant_cache_.emplace(key, std::move(qg)).first->second;
}

void CairoPainter::show_glyphs_quantized(cairo_scaled_font_t* sf, const cairo_glyph_t* glyphs,
                                         int count, Color color, bool batched) {
  if (count <= 0) return;
  if (glyph_mode_ != GlyphMode::Quantized4) {
    cairo_show_glyphs(cr_, glyphs, count);
    return;
  }
  cairo_surface_t* dst_surf = cairo_get_target(cr_);
  double sx = 1.0, sy = 1.0;
  cairo_surface_get_device_scale(dst_surf, &sx, &sy);
  cairo_matrix_t ctm{};
  cairo_get_matrix(cr_, &ctm);
  const cairo_format_t fmt = cairo_image_surface_get_format(dst_surf);
  if (cairo_surface_get_type(dst_surf) != CAIRO_SURFACE_TYPE_IMAGE ||
      (fmt != CAIRO_FORMAT_RGB24 && fmt != CAIRO_FORMAT_ARGB32) || std::abs(sx - 1.0) > 1e-3 ||
      std::abs(sy - 1.0) > 1e-3 || std::abs(ctm.xx - 1.0) > 1e-3 ||
      std::abs(ctm.yy - 1.0) > 1e-3 || std::abs(ctm.xy) > 1e-3 || std::abs(ctm.yx) > 1e-3) {
    cairo_show_glyphs(cr_, glyphs, count);
    return;
  }

  const int dst_w = cairo_image_surface_get_width(dst_surf);
  const int dst_h = cairo_image_surface_get_height(dst_surf);
  const int dst_stride = cairo_image_surface_get_stride(dst_surf);
  double cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;
  cairo_clip_extents(cr_, &cx0, &cy0, &cx1, &cy1);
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
  const uint32_t a_lvl[5] = {0u, (fa * 64u + 127u) / 255u, (fa * 128u + 127u) / 255u,
                             (fa * 192u + 127u) / 255u, fa};
  const uint32_t fg_solid = (0xFFu << 24) | (fr << 16) | (fg << 8) | fb;
  bool last_bg_valid = false;
  uint32_t last_bg = 0;
  uint64_t lut_mask[2]{};
  uint32_t lut[125]{};

  for (int i = 0; i < count; ++i) {
    // 保留 1/4 像素水平相位，避免比例 UI 字体（尤其 13px 面包屑 Allo）被整像素取整拉扯字距。
    const double fx = glyphs[i].x + ctm.x0;
    int base_x = static_cast<int>(std::floor(fx));
    int q = static_cast<int>(std::floor((fx - base_x) * 4.0 + 0.5));
    if (q >= 4) {
      ++base_x;
      q = 0;
    }
    const QuantGlyph& qg = ensure_quant_glyph(sf, glyphs[i].index, static_cast<uint8_t>(q & 3));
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
          qg.levels.data() + static_cast<size_t>(py - gy) * static_cast<size_t>(qg.w) + (rx0 - gx);
      const int span = rx1 - rx0;
      for (int dx = 0; dx < span; ++dx) {
        const uint8_t code = mrow[dx];
        if (code == 0) continue;
        if (code == 124u && fa == 255u) {
          row[rx0 + dx] = fg_solid;
          continue;
        }
        const uint32_t bg = row[rx0 + dx] & 0xFFFFFFu;
        if (!last_bg_valid || bg != last_bg) {
          last_bg = bg;
          last_bg_valid = true;
          lut_mask[0] = 0;
          lut_mask[1] = 0;
        }
        const uint32_t word = code >> 6;
        const uint64_t bit = 1ULL << (code & 63u);
        if ((lut_mask[word] & bit) == 0) {
          const uint32_t ar = a_lvl[code / 25u];
          const uint32_t rem = code % 25u;
          const uint32_t ag = a_lvl[rem / 5u];
          const uint32_t ab = a_lvl[rem % 5u];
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

void CairoPainter::emit_run(const char* s, size_t bytes, RunKind kind, uint8_t style, bool ui_font,
                            bool ui_compact, double x, double baseline, Color color) {
  const bool compact = ui_font && ui_compact;
  if (kind == RunKind::Icon) {
    const std::string_view utf8(s, bytes);
    const char32_t first_cp = core::codepoint_at(utf8, 0);
    if (prefer_nerd_icon(first_cp, ui_font)) {
      if (cairo_get_scaled_font(cr_) != nerd_scaled_) cairo_set_scaled_font(cr_, nerd_scaled_);
      if (!ui_font) {
        // 等宽单元格内的 Nerd Font 图标逐字定位，过宽图标适度居中/缩放到 <= 1.45×adv_ 避免紧贴后字。
        double pen = x;
        const double base_y = std::round(baseline);
        for (size_t i = 0; i < utf8.size();) {
          const size_t len =
              std::min(core::utf8_len(static_cast<unsigned char>(utf8[i])), utf8.size() - i);
          const char32_t cp = core::codepoint_at(utf8, i);
          const GlyphInfo gi =
              glyph_info(nerd_scaled_, RunKind::Icon, false, false, s + i, len, cp);
          if (gi.index != 0) {
            cairo_glyph_t g{gi.index, 0.0, 0.0};
            cairo_text_extents_t ge{};
            cairo_scaled_font_glyph_extents(nerd_scaled_, &g, 1, &ge);
            const double max_w = adv_ * 1.45;
            const double gw = ge.width > 0 ? ge.width : gi.advance;
            const double scale = gw > max_w ? max_w / gw : 1.0;
            const double drawn_w = gw * scale;
            const double shift_x =
                drawn_w > adv_ ? -std::min(adv_ * 0.30, (drawn_w - adv_) * 0.5)
                               : (adv_ - drawn_w) * 0.5;
            const double gx = std::round(pen + shift_x - ge.x_bearing * scale);
            if (scale < 0.999) {
              const double cy = base_y - font_size_ * 0.36;
              cairo_save(cr_);
              cairo_translate(cr_, gx, cy);
              cairo_scale(cr_, scale, scale);
              g.x = 0.0;
              g.y = base_y - cy;
              cairo_show_glyphs(cr_, &g, 1);
              cairo_restore(cr_);
            } else {
              g.x = gx;
              g.y = base_y;
              cairo_show_glyphs(cr_, &g, 1);
            }
          }
          i += len;
          pen += adv_;
        }
        return;
      }
      cairo_new_path(cr_);
      cairo_move_to(cr_, std::round(x), std::round(baseline));
      if (bytes < 256) {
        char buf[256];
        std::copy_n(s, bytes, buf);
        buf[bytes] = '\0';
        cairo_show_text(cr_, buf);
      } else {
        cairo_show_text(cr_, std::string(s, bytes).c_str());
      }
      return;
    }
    cairo_scaled_font_t* isf = compact ? icon_small_ : icon_scaled_;
    if (cairo_get_scaled_font(cr_) != isf) cairo_set_scaled_font(cr_, isf);
    // 图标字形整体画在基线上方 0.13–0.94 em，略微下移以对齐正文视觉中心。
    const double ibase = baseline + (compact ? small_font_size_ : font_size_) * 0.13;
    if (glyph_mode_ == GlyphMode::Quantized4) {
      cairo_glyph_t* raw = nullptr;
      int count = 0;
      cairo_scaled_font_text_to_glyphs(isf, x, ibase, s, static_cast<int>(bytes), &raw, &count,
                                       nullptr, nullptr, nullptr);
      if (raw && count > 0) show_glyphs_quantized(isf, raw, count, color, batching_);
      if (raw) cairo_glyph_free(raw);
      return;
    }
    cairo_new_path(cr_);
    cairo_move_to(cr_, x, ibase);
    cairo_show_text(cr_, std::string(s, bytes).c_str());
    return;
  }

  cairo_scaled_font_t* scaled =
      kind == RunKind::Wide
          ? (ui_font ? (compact ? ui_cjk_small_ : ui_cjk_scaled_) : styled_mono_font(kind, style))
      : kind == RunKind::Emoji
          ? emoji_scaled_
          : (ui_font ? (compact ? ui_latin_small_ : ui_latin_scaled_)
                     : styled_mono_font(kind, style));
  // 长期持有 scaled font，字形缓存不会因为 Latin/CJK 来回切换而清空。
  if (cairo_get_scaled_font(cr_) != scaled) cairo_set_scaled_font(cr_, scaled);
  if (ui_font && kind == RunKind::Latin) {
    const bool pure_ascii =
        std::all_of(s, s + bytes, [](unsigned char ch) { return ch < 0x80; });
    if (pure_ascii) {
      if (glyph_mode_ == GlyphMode::Quantized4) {
        cairo_glyph_t* raw = nullptr;
        int count = 0;
        cairo_scaled_font_text_to_glyphs(scaled, x, std::round(baseline), s,
                                         static_cast<int>(bytes), &raw, &count, nullptr, nullptr,
                                         nullptr);
        if (raw && count > 0) show_glyphs_quantized(scaled, raw, count, color, batching_);
        if (raw) cairo_glyph_free(raw);
        return;
      }
      // 纯 ASCII UI 比例字体走 show_text 保留字偶距；含 ↑/↓/● 等符号时走逐码点回退避免豆腐块。
      cairo_new_path(cr_);
      cairo_move_to(cr_, x, std::round(baseline));
      if (bytes < 256) {
        char buf[256];
        std::copy_n(s, bytes, buf);
        buf[bytes] = '\0';
        cairo_show_text(cr_, buf);
      } else {
        cairo_show_text(cr_, std::string(s, bytes).c_str());
      }
      return;
    }
  }
  auto lookup_glyph = [&](cairo_scaled_font_t* sf, size_t offset, size_t len,
                          GlyphInfo& out_info) -> bool {
    cairo_glyph_t* raw = nullptr;
    int count = 0;
    cairo_scaled_font_text_to_glyphs(sf, 0, 0, s + offset, static_cast<int>(len), &raw, &count,
                                     nullptr, nullptr, nullptr);
    bool ok = false;
    if (count > 0 && raw[0].index != 0) {
      out_info.index = raw[0].index;
      cairo_text_extents_t ge{};
      cairo_scaled_font_glyph_extents(sf, &raw[0], 1, &ge);
      out_info.advance = ge.x_advance;
      ok = true;
    }
    if (raw) cairo_glyph_free(raw);
    return ok;
  };
  if (kind == RunKind::Emoji && !emoji_needs_fallback(std::string_view(s, bytes))) {
    GlyphInfo check{};
    if (lookup_glyph(emoji_scaled_, 0, bytes, check)) {
      // 简单字素一次 show_text；emoji 字体缺字形时走下方逐码点完整回退。
      cairo_new_path(cr_);
      cairo_move_to(cr_, std::round(x), std::round(baseline));
      cairo_show_text(cr_, std::string(s, bytes).c_str());
      return;
    }
  }

  const double fixed_adv = kind == RunKind::Latin ? adv_ : adv_wide_;
  const std::string_view utf8(s, bytes);
  glyph_scratch_.clear();
  size_t i = 0;
  double pen = x;
  const double base_y = std::round(baseline);
  const uint8_t s_idx = static_cast<uint8_t>(style & 3);
  while (i < utf8.size()) {
    const unsigned char b0 = static_cast<unsigned char>(utf8[i]);
    if (!ui_font && kind == RunKind::Latin && b0 < 0x80) {
      AsciiCache& ac = ascii_mono_cache_[s_idx][b0];
      if (!ac.valid) {
        GlyphInfo info{};
        if (lookup_glyph(scaled, i, 1, info)) {
          ac.index = info.index;
          ac.valid = true;
        }
      }
      if (ac.valid) {
        glyph_scratch_.push_back(cairo_glyph_t{ac.index, std::round(pen), base_y});
        pen += fixed_adv;
        ++i;
        continue;
      }
    }
    const size_t len = std::min(core::utf8_len(b0), utf8.size() - i);
    const char32_t cp = core::codepoint_at(utf8, i);
    const uint64_t style_key =
        (ui_font ? (1ULL << 40) : (static_cast<uint64_t>(s_idx) << 41)) |
        (compact ? (1ULL << 43) : 0ULL);
    const uint64_t key = style_key | (static_cast<uint64_t>(kind) << 32) | cp;
    auto it = glyph_cache_.find(key);
    GlyphInfo info{};
    if (it == glyph_cache_.end()) {
      if (lookup_glyph(scaled, i, len, info)) {
        info.font_slot = 0;
      } else if (has_nerd_ && lookup_glyph(nerd_scaled_, i, len, info)) {
        info.font_slot = 1;
      } else if (sym_scaled_ && lookup_glyph(sym_scaled_, i, len, info)) {
        info.font_slot = 2;
      } else if (emoji_scaled_ && lookup_glyph(emoji_scaled_, i, len, info)) {
        info.font_slot = 3;
      }
      glyph_cache_.emplace(key, info);
    } else {
      info = it->second;
    }
    cairo_glyph_t glyph{};
    glyph.index = info.index;
    // 整数像素定位：小数坐标会让 GDI 后端逐字重新栅格化，中文一屏能差 10 倍。
    glyph.x = ui_font ? pen : std::round(pen);
    glyph.y = base_y;
    if (info.font_slot == 0) {
      glyph_scratch_.push_back(glyph);
    } else {
      if (!glyph_scratch_.empty()) {
        show_glyphs_quantized(scaled, glyph_scratch_.data(),
                              static_cast<int>(glyph_scratch_.size()), color, batching_);
        glyph_scratch_.clear();
      }
      cairo_scaled_font_t* fb = info.font_slot == 1 ? nerd_scaled_
                                : info.font_slot == 2 ? fallback_sym_font()
                                                      : emoji_scaled_;
      if (info.font_slot == 3) {
        cairo_set_scaled_font(cr_, fb);
        cairo_show_glyphs(cr_, &glyph, 1);
      } else {
        show_glyphs_quantized(fb, &glyph, 1, color, batching_);
      }
      cairo_set_scaled_font(cr_, scaled);
    }
    i += len;
    if (cp != 0xFE0F && cp != 0x200D && cp != 0x20E3) {
      pen += ui_font ? info.advance : fixed_adv;  // 连接/变体码点不占步进
    }
  }
  if (!glyph_scratch_.empty()) {
    if (kind == RunKind::Emoji) {
      cairo_show_glyphs(cr_, glyph_scratch_.data(), static_cast<int>(glyph_scratch_.size()));
    } else {
      show_glyphs_quantized(scaled, glyph_scratch_.data(),
                            static_cast<int>(glyph_scratch_.size()), color, batching_);
    }
  }
}

void CairoPainter::icon(double x, double baseline, std::string_view glyph, double size, Color c) {
  if (glyph.empty()) return;
  cairo_set_source_rgba(cr_, c.r, c.g, c.b, c.a);
  cairo_set_font_face(cr_, icon_);
  cairo_set_font_size(cr_, size);
  cairo_new_path(cr_);
  cairo_move_to(cr_, x, baseline);
  cairo_show_text(cr_, std::string(glyph).c_str());
}

double CairoPainter::icon_width(std::string_view glyph, double size) const {
  if (glyph.empty()) return 0;
  cairo_save(cr_);
  cairo_set_font_face(cr_, icon_);
  cairo_set_font_size(cr_, size);
  cairo_text_extents_t te{};
  cairo_text_extents(cr_, std::string(glyph).c_str(), &te);
  cairo_restore(cr_);
  return te.x_advance;
}

void CairoPainter::text(double x, double baseline, std::string_view utf8, Color c) {
  draw_text(x, baseline, utf8, c, 0);
}

void CairoPainter::text_styled(double x, double baseline, std::string_view utf8, Color c, bool bold,
                               bool italic) {
  const uint8_t style = static_cast<uint8_t>((bold ? 1 : 0) | (italic ? 2 : 0));
  draw_text(x, baseline, utf8, c, style);
}

void CairoPainter::draw_text(double x, double baseline, std::string_view utf8, Color c,
                             uint8_t style) {
  if (utf8.empty()) return;
  if (!batching_) cairo_set_source_rgba(cr_, c.r, c.g, c.b, c.a);

  auto kind_at = [&](size_t pos) {
    const char32_t cp = core::codepoint_at(utf8, pos);
    if (core::icon_codepoint(cp)) return RunKind::Icon;
    if (emoji_at(utf8, pos)) return RunKind::Emoji;
    return core::utf8_wide(utf8, pos) ? RunKind::Wide : RunKind::Latin;
  };

  const char* base = utf8.data();
  size_t i = 0;
  double pen = x;
  while (i < utf8.size()) {
    const RunKind kind = kind_at(i);
    size_t run = i;
    size_t chars = 0;
    if (kind == RunKind::Emoji) {
      run = core::emoji_grapheme_end(utf8, run);
      const std::string_view sequence = utf8.substr(i, run - i);
      chars = emoji_needs_fallback(sequence) ? emoji_fallback_cells(sequence) : 1;
    } else {
      while (run < utf8.size() && kind_at(run) == kind) {
        if (core::codepoint_at(utf8, run) != 0xFE0F) ++chars;
        run += core::utf8_len(static_cast<unsigned char>(base[run]));
      }
    }
    if (batching_) {
      const uint32_t off = static_cast<uint32_t>(batch_pool_.size());
      const uint32_t len = static_cast<uint32_t>(run - i);
      batch_pool_.append(base + i, len);
      text_batch_.push_back(
          TextCmd{off, len, pen, baseline, c, kind, style, ui_font_, ui_compact_});
    } else {
      emit_run(base + i, run - i, kind, style, ui_font_, ui_compact_, pen, baseline, c);
    }
    pen += run_width(base + i, run - i, kind, ui_font_, ui_compact_, chars);
    i = run;
  }
}

void CairoPainter::begin_text_batch() {
  text_batch_.clear();
  batch_pool_.clear();
  batching_ = true;
}

void CairoPainter::end_text_batch() {
  if (!batching_) return;
  batching_ = false;
  // 同族连续绘制只让 cairo realize 一次字体面；同族内保持原绘制顺序。
  std::stable_sort(text_batch_.begin(), text_batch_.end(), [](const TextCmd& a, const TextCmd& b) {
    if (a.ui_font != b.ui_font) return !a.ui_font && b.ui_font;
    if (a.ui_compact != b.ui_compact) return !a.ui_compact && b.ui_compact;
    if (a.kind != b.kind) return static_cast<int>(a.kind) < static_cast<int>(b.kind);
    return a.style < b.style;
  });
  cairo_surface_t* dst_surf = cairo_get_target(cr_);
  if (glyph_mode_ == GlyphMode::Quantized4) cairo_surface_flush(dst_surf);
  for (const TextCmd& cmd : text_batch_) {
    cairo_set_source_rgba(cr_, cmd.color.r, cmd.color.g, cmd.color.b, cmd.color.a);
    if (glyph_mode_ == GlyphMode::Quantized4 && cmd.kind == RunKind::Emoji) {
      cairo_surface_mark_dirty(dst_surf);
      emit_run(batch_pool_.data() + cmd.offset, cmd.len, cmd.kind, cmd.style, cmd.ui_font,
               cmd.ui_compact, cmd.x, cmd.baseline, cmd.color);
      cairo_surface_flush(dst_surf);
      continue;
    }
    emit_run(batch_pool_.data() + cmd.offset, cmd.len, cmd.kind, cmd.style, cmd.ui_font,
             cmd.ui_compact, cmd.x, cmd.baseline, cmd.color);
  }
  if (glyph_mode_ == GlyphMode::Quantized4) cairo_surface_mark_dirty(dst_surf);
  text_batch_.clear();
  batch_pool_.clear();
}

double CairoPainter::text_width(std::string_view utf8) const {
  if (utf8.empty()) return 0;
  auto kind_at = [&](size_t pos) {
    const char32_t cp = core::codepoint_at(utf8, pos);
    if (core::icon_codepoint(cp)) return RunKind::Icon;
    if (emoji_at(utf8, pos)) return RunKind::Emoji;
    return core::utf8_wide(utf8, pos) ? RunKind::Wide : RunKind::Latin;
  };
  double w = 0;
  size_t i = 0;
  while (i < utf8.size()) {
    const RunKind kind = kind_at(i);
    size_t run = i;
    size_t chars = 0;
    if (kind == RunKind::Emoji) {
      run = core::emoji_grapheme_end(utf8, run);
      const std::string_view sequence = utf8.substr(i, run - i);
      chars = emoji_needs_fallback(sequence) ? emoji_fallback_cells(sequence) : 1;
    } else {
      while (run < utf8.size() && kind_at(run) == kind) {
        if (core::codepoint_at(utf8, run) != 0xFE0F) ++chars;
        run += core::utf8_len(static_cast<unsigned char>(utf8[run]));
      }
    }
    w += run_width(utf8.data() + i, run - i, kind, ui_font_, ui_compact_, chars);
    i = run;
  }
  return w;
}

}  // namespace ui
