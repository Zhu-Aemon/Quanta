#include "ui/cairo_painter.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "core/text.h"

namespace ui {
namespace {

ResolvedFont fallback_resolve(FontRole role) {
  auto fam = [](const char* f, bool bold = false, bool italic = false) {
    return ResolvedFont{nullptr, f, bold, italic, false};
  };
  switch (role) {
    case FontRole::MonoRegular: return fam("monospace");
    case FontRole::MonoBold: return fam("monospace", true, false);
    case FontRole::MonoItalic: return fam("monospace", false, true);
    case FontRole::MonoBoldItalic: return fam("monospace", true, true);
    case FontRole::UiLatin: return fam("sans-serif");
    case FontRole::CjkMono: return fam("sans-serif");
    case FontRole::CjkUi: return fam("sans-serif");
    case FontRole::Emoji: return fam("Noto Color Emoji");
    case FontRole::Nerd: return fam("monospace");
    case FontRole::Sym: return fam("monospace");
    case FontRole::Icon: return fam("Quanta Icons");
  }
  return fam("sans-serif");
}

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

}  // namespace

CairoPainter::CairoPainter(cairo_t* cr, int width, int height, double font_size,
                           GlyphRasterMode glyph_mode)
    : CairoPainter(cr, width, height, font_size, create_glyph_sink(glyph_mode)) {}

CairoPainter::CairoPainter(cairo_t* cr, int width, int height, double font_size,
                           std::unique_ptr<GlyphSink> glyph_sink)
    : cr_(cr),
      w_(width),
      h_(height),
      font_size_(font_size),
      glyph_sink_(glyph_sink ? std::move(glyph_sink) : create_native_glyph_sink()),
      fp_(font_provider()) {
  // 必须在创建任意 scaled_font 与测量字号前让可插拔字形后端配置好字体选项。
  glyph_sink_->configure_font_options(cr_);
  auto resolve = [&](FontRole role) -> ResolvedFont {
    return fp_ ? fp_->resolve(role, cr_, font_size) : fallback_resolve(role);
  };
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
  auto acquire_face = [&](const ResolvedFont& rf, double size) -> cairo_font_face_t* {
    if (rf.face) {
      cairo_set_font_face(cr_, rf.face);
      cairo_set_font_size(cr_, size);
      return rf.face;  // 拥有一次引用，由 ~CairoPainter 销毁。
    }
    cairo_select_font_face(
        cr_, rf.family.c_str(),
        rf.italic ? CAIRO_FONT_SLANT_ITALIC : CAIRO_FONT_SLANT_NORMAL,
        rf.bold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr_, size);
    return cairo_font_face_reference(cairo_get_font_face(cr_));
  };

  const ResolvedFont mono_rf = resolve(FontRole::MonoRegular);
  if (cairo_surface_t* surf = cairo_get_target(cr_)) {
    double sx = 1.0, sy = 1.0;
    cairo_surface_get_device_scale(surf, &sx, &sy);
    if (sy > 0.0) dpr_ = sy;
  }
  latin_family_ = mono_rf.family;
  latin_ = acquire_face(mono_rf, font_size);
  latin_scaled_ = make_scaled();
  latin_styled_[0] = latin_scaled_;

  cairo_font_extents_t fe{};
  cairo_font_extents(cr_, &fe);
  asc_ = fe.ascent;
  // Windows GDI / macOS Quartz 会返回带小数像素的 fe.height；向上取整让每行落在确定像素边界，
  // 消除滚动帧与整帧重绘的亚像素舍入差与线框虚影（Linux FreeType 本身即整数，无影响）。
  lh_ = std::ceil(fe.height);

  cairo_text_extents_t te{};
  cairo_text_extents(cr_, "M", &te);
  adv_ = te.x_advance;

  // 图标字体先于 CJK 初始化：Windows 上首次注册内嵌字体会让 fontconfig 缓存重建，
  // 放在 CJK 之前可避免 CJK face 走逐字 GDI 回退。
  icon_ = acquire_face(resolve(FontRole::Icon), font_size);
  icon_scaled_ = make_scaled();
  small_font_size_ = std::max(10.0, std::round(font_size * 0.85));
  cairo_set_font_size(cr_, small_font_size_);
  icon_small_ = make_scaled();
  cairo_set_font_size(cr_, font_size);

  const ResolvedFont cjk_rf = resolve(FontRole::CjkMono);
  cjk_family_ = cjk_rf.family;
  cjk_ = acquire_face(cjk_rf, font_size);
  cjk_scaled_ = make_scaled();
  cairo_text_extents_t tw{};
  cairo_text_extents(cr_, "中", &tw);
  adv_wide_ = tw.x_advance;
  if (adv_wide_ <= 0) adv_wide_ = adv_ * 2;

  ui_latin_ = acquire_face(resolve(FontRole::UiLatin), font_size);
  ui_latin_scaled_ = make_scaled();
  cairo_set_font_size(cr_, small_font_size_);
  ui_latin_small_ = make_scaled();
  {
    cairo_font_extents_t sfe{};
    cairo_scaled_font_extents(ui_latin_small_, &sfe);
    small_asc_ = sfe.ascent;
    small_lh_ = std::ceil(sfe.height);
  }

  ui_cjk_ = acquire_face(resolve(FontRole::CjkUi), font_size);
  ui_cjk_scaled_ = make_scaled();
  cairo_set_font_size(cr_, small_font_size_);
  ui_cjk_small_ = make_scaled();
  cairo_set_font_size(cr_, font_size);

  emoji_ = acquire_face(resolve(FontRole::Emoji), font_size);
  emoji_scaled_ = make_scaled();

  const ResolvedFont nerd_rf = resolve(FontRole::Nerd);
  has_nerd_ = nerd_rf.has_nerd;
  nerd_ = acquire_face(nerd_rf, font_size);
  nerd_scaled_ = make_scaled();

  sym_ = acquire_face(resolve(FontRole::Sym), font_size);
  sym_scaled_ = make_scaled();

  cairo_set_scaled_font(cr_, latin_scaled_);
  text_batch_.reserve(256);
  batch_pool_.reserve(8192);
  glyph_scratch_.reserve(256);
}

CairoPainter::~CairoPainter() {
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
  if (iw <= 0 || ih <= 0 || std::abs(idy) >= ih) return false;

  cairo_surface_t* ext = scroll_src_;
  const bool use_ext = ext && ext != surf && cairo_surface_get_type(ext) == CAIRO_SURFACE_TYPE_IMAGE &&
                       cairo_image_surface_get_format(ext) == fmt &&
                       cairo_image_surface_get_width(ext) >= ix1 &&
                       cairo_image_surface_get_height(ext) >= iy1;
  if (idy == 0 && !use_ext) return true;

  cairo_surface_flush(surf);
  unsigned char* base = cairo_image_surface_get_data(surf);
  const int stride = cairo_image_surface_get_stride(surf);
  const size_t row_bytes = static_cast<size_t>(iw) * 4;
  const bool full_row = (ix == 0 && row_bytes == static_cast<size_t>(stride));
  if (use_ext) {
    cairo_surface_flush(ext);
    const unsigned char* sbase = cairo_image_surface_get_data(ext);
    const int sstride = cairo_image_surface_get_stride(ext);
    if (!base || !sbase) return false;
    if (full_row && sstride == stride) {
      const size_t shift = static_cast<size_t>(std::abs(idy));
      const size_t rows = static_cast<size_t>(ih) - shift;
      const size_t bytes = rows * static_cast<size_t>(stride);
      if (idy == 0) {
        std::memcpy(base + static_cast<size_t>(iy) * stride,
                    sbase + static_cast<size_t>(iy) * stride, bytes);
      } else if (idy < 0) {
        std::memcpy(base + static_cast<size_t>(iy) * stride,
                    sbase + static_cast<size_t>(iy + shift) * stride, bytes);
      } else {
        std::memcpy(base + static_cast<size_t>(iy + shift) * stride,
                    sbase + static_cast<size_t>(iy) * stride, bytes);
      }
    } else if (idy == 0) {
      for (int y = 0; y < ih; ++y) {
        std::memcpy(base + static_cast<size_t>(iy + y) * stride + ix * 4,
                    sbase + static_cast<size_t>(iy + y) * sstride + ix * 4, row_bytes);
      }
    } else if (idy < 0) {
      const int shift = -idy;
      for (int y = 0; y < ih - shift; ++y) {
        std::memcpy(base + static_cast<size_t>(iy + y) * stride + ix * 4,
                    sbase + static_cast<size_t>(iy + y + shift) * sstride + ix * 4, row_bytes);
      }
    } else {
      const int shift = idy;
      for (int y = shift; y < ih; ++y) {
        std::memcpy(base + static_cast<size_t>(iy + y) * stride + ix * 4,
                    sbase + static_cast<size_t>(iy + y - shift) * sstride + ix * 4, row_bytes);
      }
    }
  } else {
    if (!base) return false;
    if (full_row) {
      const size_t shift = static_cast<size_t>(std::abs(idy));
      const size_t bytes = (static_cast<size_t>(ih) - shift) * static_cast<size_t>(stride);
      if (idy < 0) {
        std::memmove(base + static_cast<size_t>(iy) * stride,
                     base + static_cast<size_t>(iy + shift) * stride, bytes);
      } else {
        std::memmove(base + static_cast<size_t>(iy + shift) * stride,
                     base + static_cast<size_t>(iy) * stride, bytes);
      }
    } else if (idy < 0) {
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
  }
  cairo_surface_mark_dirty_rectangle(surf, ix, iy, iw, ih);
  return true;
}

double CairoPainter::pixel_scale() const {
  if (!cr_) return 1.0;
  cairo_surface_t* surf = cairo_get_target(cr_);
  if (!surf) return 1.0;
  double sx = 1.0, sy = 1.0;
  cairo_surface_get_device_scale(surf, &sx, &sy);
  return sx > 0.5 ? sx : 1.0;
}

void CairoPainter::image(Rect dst, const unsigned char* argb32, int src_w, int src_h) {
  if (!argb32 || src_w <= 0 || src_h <= 0 || dst.empty()) return;
  cairo_surface_t* src = cairo_image_surface_create_for_data(
      const_cast<unsigned char*>(argb32), CAIRO_FORMAT_ARGB32, src_w, src_h, src_w * 4);
  if (cairo_surface_status(src) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy(src);
    return;
  }
  const double dpr = pixel_scale();
  const bool exact_phys =
      std::abs(dst.w * dpr - src_w) <= 1.5 && std::abs(dst.h * dpr - src_h) <= 1.5;
  cairo_save(cr_);
  cairo_rectangle(cr_, dst.x, dst.y, dst.w, dst.h);
  cairo_clip(cr_);
  if (std::abs(dst.w - src_w) < 0.5 && std::abs(dst.h - src_h) < 0.5 && dpr <= 1.05) {
    cairo_set_source_surface(cr_, src, std::round(dst.x), std::round(dst.y));
  } else {
    const double ax = exact_phys ? std::round(dst.x * dpr) / dpr : dst.x;
    const double ay = exact_phys ? std::round(dst.y * dpr) / dpr : dst.y;
    cairo_translate(cr_, ax, ay);
    cairo_scale(cr_, dst.w / src_w, dst.h / src_h);
    cairo_set_source_surface(cr_, src, 0, 0);
    if (cairo_pattern_t* pat = cairo_get_source(cr_)) {
      cairo_pattern_set_filter(pat, exact_phys ? CAIRO_FILTER_NEAREST : CAIRO_FILTER_GOOD);
    }
  }
  cairo_paint(cr_);
  cairo_restore(cr_);
  cairo_surface_destroy(src);
}

void CairoPainter::image_opaque(Rect dst, const unsigned char* argb32, int src_w, int src_h) {
  if (!argb32 || src_w <= 0 || src_h <= 0 || dst.empty()) return;
  cairo_surface_t* src = cairo_image_surface_create_for_data(
      const_cast<unsigned char*>(argb32), CAIRO_FORMAT_ARGB32, src_w, src_h, src_w * 4);
  if (cairo_surface_status(src) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy(src);
    return;
  }
  const double dpr = pixel_scale();
  const bool exact_phys =
      std::abs(dst.w * dpr - src_w) <= 1.5 && std::abs(dst.h * dpr - src_h) <= 1.5;
  cairo_save(cr_);
  cairo_rectangle(cr_, dst.x, dst.y, dst.w, dst.h);
  cairo_clip(cr_);
  cairo_set_operator(cr_, CAIRO_OPERATOR_SOURCE);
  if (std::abs(dst.w - src_w) < 0.5 && std::abs(dst.h - src_h) < 0.5 && dpr <= 1.05) {
    cairo_set_source_surface(cr_, src, std::round(dst.x), std::round(dst.y));
  } else {
    const double ax = exact_phys ? std::round(dst.x * dpr) / dpr : dst.x;
    const double ay = exact_phys ? std::round(dst.y * dpr) / dpr : dst.y;
    cairo_translate(cr_, ax, ay);
    cairo_scale(cr_, dst.w / src_w, dst.h / src_h);
    cairo_set_source_surface(cr_, src, 0, 0);
    if (cairo_pattern_t* pat = cairo_get_source(cr_)) {
      cairo_pattern_set_filter(pat, exact_phys ? CAIRO_FILTER_NEAREST : CAIRO_FILTER_GOOD);
    }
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

  auto try_font = [&](cairo_scaled_font_t* target, uint8_t slot, GlyphInfo& out) -> bool {
    if (!target) return false;
    cairo_glyph_t* raw = nullptr;
    int count = 0;
    cairo_scaled_font_text_to_glyphs(target, 0, 0, s, static_cast<int>(len), &raw, &count, nullptr,
                                     nullptr, nullptr);
    bool ok = false;
    if (count > 0 && raw[0].index != 0) {
      out.index = raw[0].index;
      out.font_slot = slot;
      cairo_text_extents_t ge{};
      cairo_scaled_font_glyph_extents(target, &raw[0], 1, &ge);
      out.advance = ge.x_advance;
      ok = true;
    }
    if (raw) cairo_glyph_free(raw);
    return ok;
  };

  GlyphInfo info{};
  // 必须与 emit_run() 使用同一条回退链；否则 text_width() 先查到缺字形的 index=0
  // 会污染 glyph_cache_，导致后续 emit_run() 跳过 sym/nerd/emoji 回退而画出 [NO GLYPH]。
  if (!try_font(sf, 0, info) &&
      !(has_nerd_ && try_font(nerd_scaled_, 1, info)) &&
      !try_font(sym_scaled_, 2, info) &&
      !try_font(emoji_scaled_, 3, info)) {
    // 全部字体都缺字形时不写入槽位 0 命中缓存，只返回兜底宽度。
    return info;
  }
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
    const std::string_view glyph(s, bytes);
    const char32_t cp = core::codepoint_at(glyph, 0);
    if (prefer_nerd_icon(cp, ui_font)) {
      // UI 字体里 QuantaIcons 没这个字形、实际会落到 Nerd Symbols 上，宽度也得按那边量。
      return glyph_info(nerd_scaled_, RunKind::Icon, false, false, s, bytes, cp).advance;
    }
    return icon_width(glyph, compact ? small_font_size_ : font_size_);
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
    const FontRole role = s == 1 ? FontRole::MonoBold
                          : s == 2 ? FontRole::MonoItalic
                          : s == 3 ? FontRole::MonoBoldItalic
                                   : FontRole::MonoRegular;
    ResolvedFont rf = fp_ ? fp_->resolve(role, cr_, font_size_) : fallback_resolve(role);
    if (rf.face) {
      cairo_set_font_face(cr_, rf.face);
      cairo_font_face_destroy(rf.face);
    } else {
      cairo_select_font_face(
          cr_, rf.family.empty() ? latin_family_.c_str() : rf.family.c_str(),
          (s & 2) ? CAIRO_FONT_SLANT_ITALIC : CAIRO_FONT_SLANT_NORMAL,
          (s & 1) ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
    }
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
        const double base_y = snap_px(baseline);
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
              glyph_sink_->draw_glyphs(cr_, nerd_scaled_, &g, 1, color, batching_);
            }
          }
          i += len;
          pen += adv_;
        }
        return;
      }
      if (glyph_sink_->prefers_glyph_array()) {
        cairo_glyph_t* raw = nullptr;
        int count = 0;
        cairo_scaled_font_text_to_glyphs(nerd_scaled_, std::round(x), snap_px(baseline), s,
                                         static_cast<int>(bytes), &raw, &count, nullptr, nullptr,
                                         nullptr);
        if (raw && count > 0) {
          glyph_sink_->draw_glyphs(cr_, nerd_scaled_, raw, count, color, batching_);
        }
        if (raw) cairo_glyph_free(raw);
        return;
      }
      cairo_new_path(cr_);
      cairo_move_to(cr_, std::round(x), snap_px(baseline));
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
    if (glyph_sink_->prefers_glyph_array()) {
      cairo_glyph_t* raw = nullptr;
      int count = 0;
      cairo_scaled_font_text_to_glyphs(isf, x, ibase, s, static_cast<int>(bytes), &raw, &count,
                                       nullptr, nullptr, nullptr);
      if (raw && count > 0) glyph_sink_->draw_glyphs(cr_, isf, raw, count, color, batching_);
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
      // Allo 只有 Regular 一个字重；UI 粗体用横向 0.75px 二次绘制模拟，文件树里
      // 当前构建目标的 CMakeLists.txt 才能明显比其它文件更粗更黑。
      const bool fake_bold = (style & 1) != 0;
      const double bold_dx = 0.75;
      if (glyph_sink_->prefers_glyph_array()) {
        cairo_glyph_t* raw = nullptr;
        int count = 0;
        cairo_scaled_font_text_to_glyphs(scaled, x, snap_px(baseline), s,
                                         static_cast<int>(bytes), &raw, &count, nullptr, nullptr,
                                         nullptr);
        if (raw && count > 0) {
          glyph_sink_->draw_glyphs(cr_, scaled, raw, count, color, batching_);
          if (fake_bold) {
            for (int g = 0; g < count; ++g) raw[g].x += bold_dx;
            glyph_sink_->draw_glyphs(cr_, scaled, raw, count, color, batching_);
          }
        }
        if (raw) cairo_glyph_free(raw);
        return;
      }
      // 纯 ASCII UI 比例字体走 show_text 保留字偶距；含 ↑/↓/● 等符号时走逐码点回退避免豆腐块。
      const auto show_ascii = [&](double at_x) {
        cairo_new_path(cr_);
        cairo_move_to(cr_, at_x, snap_px(baseline));
        if (bytes < 256) {
          char buf[256];
          std::copy_n(s, bytes, buf);
          buf[bytes] = '\0';
          cairo_show_text(cr_, buf);
        } else {
          cairo_show_text(cr_, std::string(s, bytes).c_str());
        }
      };
      show_ascii(x);
      if (fake_bold) show_ascii(x + bold_dx);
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
      cairo_move_to(cr_, std::round(x), snap_px(baseline));
      cairo_show_text(cr_, std::string(s, bytes).c_str());
      return;
    }
  }

  const double fixed_adv = kind == RunKind::Latin ? adv_ : adv_wide_;
  const std::string_view utf8(s, bytes);
  glyph_scratch_.clear();
  size_t i = 0;
  double pen = x;
  const double base_y = snap_px(baseline);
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
        glyph_sink_->draw_glyphs(cr_, scaled, glyph_scratch_.data(),
                                 static_cast<int>(glyph_scratch_.size()), color, batching_);
        glyph_scratch_.clear();
      }
      cairo_scaled_font_t* fb = info.font_slot == 1 ? nerd_scaled_
                                : info.font_slot == 2 ? fallback_sym_font()
                                                      : emoji_scaled_;
      if (info.font_slot == 3) {
        if (batching_) glyph_sink_->suspend_batch(cr_);
        cairo_set_scaled_font(cr_, fb);
        cairo_show_glyphs(cr_, &glyph, 1);
        if (batching_) glyph_sink_->resume_batch(cr_);
      } else {
        glyph_sink_->draw_glyphs(cr_, fb, &glyph, 1, color, batching_);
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
      if (batching_) glyph_sink_->suspend_batch(cr_);
      cairo_show_glyphs(cr_, glyph_scratch_.data(), static_cast<int>(glyph_scratch_.size()));
      if (batching_) glyph_sink_->resume_batch(cr_);
    } else {
      glyph_sink_->draw_glyphs(cr_, scaled, glyph_scratch_.data(),
                               static_cast<int>(glyph_scratch_.size()), color, batching_);
    }
  }
}

void CairoPainter::icon(double x, double baseline, std::string_view glyph, double size, Color c) {
  if (glyph.empty()) return;
  const char32_t cp = core::codepoint_at(glyph, 0);
  cairo_font_face_t* face =
      (nerd_ && prefer_nerd_icon(cp, true)) ? nerd_ : icon_;
  cairo_set_source_rgba(cr_, c.r, c.g, c.b, c.a);
  cairo_set_font_face(cr_, face);
  cairo_set_font_size(cr_, size);
  cairo_new_path(cr_);
  cairo_move_to(cr_, x, baseline);
  cairo_show_text(cr_, std::string(glyph).c_str());
}

double CairoPainter::icon_width(std::string_view glyph, double size) const {
  if (glyph.empty()) return 0;
  const char32_t cp = core::codepoint_at(glyph, 0);
  cairo_font_face_t* face =
      (nerd_ && prefer_nerd_icon(cp, true)) ? nerd_ : icon_;
  cairo_save(cr_);
  cairo_set_font_face(cr_, face);
  cairo_set_font_size(cr_, size);
  cairo_text_extents_t te{};
  cairo_text_extents(cr_, std::string(glyph).c_str(), &te);
  cairo_restore(cr_);
  return te.x_advance;
}

void CairoPainter::ui_text_sized(double x, double baseline, std::string_view utf8, double size,
                                 Color c) {
  if (utf8.empty()) return;
  cairo_save(cr_);
  cairo_set_source_rgba(cr_, c.r, c.g, c.b, c.a);
  cairo_set_font_face(cr_, ui_latin_ ? ui_latin_ : latin_);
  cairo_set_font_size(cr_, size);
  cairo_new_path(cr_);
  cairo_move_to(cr_, x, baseline);
  cairo_show_text(cr_, std::string(utf8).c_str());
  cairo_restore(cr_);
}

double CairoPainter::ui_text_sized_width(std::string_view utf8, double size) const {
  if (utf8.empty()) return 0;
  cairo_save(cr_);
  cairo_set_font_face(cr_, ui_latin_ ? ui_latin_ : latin_);
  cairo_set_font_size(cr_, size);
  cairo_text_extents_t te{};
  cairo_text_extents(cr_, std::string(utf8).c_str(), &te);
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
  glyph_sink_->begin_batch(cr_);
  for (const TextCmd& cmd : text_batch_) {
    cairo_set_source_rgba(cr_, cmd.color.r, cmd.color.g, cmd.color.b, cmd.color.a);
    emit_run(batch_pool_.data() + cmd.offset, cmd.len, cmd.kind, cmd.style, cmd.ui_font,
             cmd.ui_compact, cmd.x, cmd.baseline, cmd.color);
  }
  glyph_sink_->end_batch(cr_);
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
