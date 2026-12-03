#include "ui/cairo_painter.h"

#include <fontconfig/fontconfig.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "core/text.h"

namespace ui {
namespace {

constexpr const char* kLatinFamily = "JetBrainsMono Nerd Font Mono";
constexpr const char* kCjkFamily = "Noto Sans Mono CJK SC";
constexpr const char* kIconFamily = "Quanta Icons";

/// 图标字体随仓库发（assets/fonts/QuantaIcons.ttf，MIT，Bootstrap Icons 子集）。
/// cairo 只认 fontconfig 里的族名，所以进程起来先把它挂进 fontconfig 的应用字体表。
void register_icon_font() {
  static bool done = false;
  if (done) return;
  done = true;
  // 发布包里 assets 跟着可执行文件走，平台层会用 QUANTA_ASSET_DIR 指过去；否则用编译期路径
  const char* env = std::getenv("QUANTA_ASSET_DIR");
  const std::string path = std::string(env && *env ? env : QUANTA_ASSET_DIR) + "/fonts/QuantaIcons.ttf";
  if (!FcConfigAppFontAddFile(FcConfigGetCurrent(), reinterpret_cast<const FcChar8*>(path.c_str()))) {
    std::fprintf(stderr, "图标字体加载失败：%s（界面图标会缺字形）\n", path.c_str());
  }
}

}  // namespace

CairoPainter::CairoPainter(cairo_t* cr, int width, int height, double font_size)
    : cr_(cr), w_(width), h_(height), font_size_(font_size) {
  register_icon_font();
  cairo_select_font_face(cr_, kLatinFamily, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
  cairo_set_font_size(cr_, font_size);
  latin_ = cairo_font_face_reference(cairo_get_font_face(cr_));

  cairo_font_extents_t fe{};
  cairo_font_extents(cr_, &fe);
  asc_ = fe.ascent;
  lh_ = fe.height;

  cairo_text_extents_t te{};
  cairo_text_extents(cr_, "M", &te);
  adv_ = te.x_advance;

  // 宽字符按同样的字号量一次，避免全角字符错位。
  cairo_select_font_face(cr_, kCjkFamily, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
  cairo_set_font_size(cr_, font_size);
  cjk_ = cairo_font_face_reference(cairo_get_font_face(cr_));
  cairo_text_extents_t tw{};
  cairo_text_extents(cr_, "中", &tw);
  adv_wide_ = tw.x_advance;
  if (adv_wide_ <= 0) adv_wide_ = adv_ * 2;

  cairo_select_font_face(cr_, kIconFamily, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
  cairo_set_font_size(cr_, font_size);
  icon_ = cairo_font_face_reference(cairo_get_font_face(cr_));

  cairo_set_font_face(cr_, latin_);
}

CairoPainter::~CairoPainter() {
  if (icon_) cairo_font_face_destroy(icon_);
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
  cairo_set_source_rgba(cr_, c.r, c.g, c.b, c.a);
  cairo_new_path(cr_);
  cairo_rectangle(cr_, r.x, r.y, r.w, r.h);
  cairo_fill(cr_);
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

void CairoPainter::image(Rect dst, const unsigned char* argb32, int src_w, int src_h) {
  if (!argb32 || src_w <= 0 || src_h <= 0 || dst.empty()) return;
  cairo_surface_t* src = cairo_image_surface_create_for_data(
      const_cast<unsigned char*>(argb32), CAIRO_FORMAT_ARGB32, src_w, src_h, src_w * 4);
  if (cairo_surface_status(src) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy(src);
    return;
  }
  cairo_save(cr_);
  cairo_translate(cr_, dst.x, dst.y);
  cairo_scale(cr_, dst.w / src_w, dst.h / src_h);
  cairo_set_source_surface(cr_, src, 0, 0);
  // 缩小看图时用双线性，否则缩略图全是锯齿
  cairo_pattern_set_filter(cairo_get_source(cr_), CAIRO_FILTER_BILINEAR);
  cairo_paint(cr_);
  cairo_restore(cr_);
  cairo_surface_destroy(src);
}

void CairoPainter::emit_run(const char* s, size_t bytes, RunKind kind, double x, double baseline) {
  cairo_set_font_face(cr_, kind == RunKind::Icon ? icon_ : kind == RunKind::Wide ? cjk_ : latin_);
  // 图标字形整体画在基线上方 0.13–0.94 em，直接共用文本基线会显得偏高。
  const double y = kind == RunKind::Icon ? baseline + font_size_ * 0.18 : baseline;
  cairo_new_path(cr_);
  cairo_move_to(cr_, x, y);
  cairo_show_text(cr_, std::string(s, bytes).c_str());
}

void CairoPainter::icon(double x, double baseline, std::string_view glyph, double size, Color c) {
  if (glyph.empty()) return;
  cairo_set_source_rgba(cr_, c.r, c.g, c.b, c.a);
  cairo_set_font_face(cr_, icon_);
  cairo_set_font_size(cr_, size);
  cairo_new_path(cr_);
  cairo_move_to(cr_, x, baseline);
  cairo_show_text(cr_, std::string(glyph).c_str());
  cairo_set_font_face(cr_, latin_);
  cairo_set_font_size(cr_, font_size_);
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
  if (utf8.empty()) return;
  cairo_set_source_rgba(cr_, c.r, c.g, c.b, c.a);

  auto kind_at = [&](size_t pos) {
    return core::icon_codepoint(core::codepoint_at(utf8, pos)) ? RunKind::Icon
           : core::utf8_wide(utf8, pos)                     ? RunKind::Wide
                                                            : RunKind::Latin;
  };

  const char* base = utf8.data();
  size_t i = 0;
  double pen = x;
  while (i < utf8.size()) {
    const RunKind kind = kind_at(i);
    size_t run = i;
    size_t chars = 0;
    while (run < utf8.size() && kind_at(run) == kind) {
      run += core::utf8_len(static_cast<unsigned char>(base[run]));
      ++chars;
    }
    emit_run(base + i, run - i, kind, pen, baseline);
    if (kind == RunKind::Icon) {
      pen += icon_width(std::string_view(base + i, run - i), font_size_);
    } else {
      pen += (kind == RunKind::Wide ? adv_wide_ : adv_) * static_cast<double>(chars);
    }
    i = run;
  }
  cairo_set_font_face(cr_, latin_);
}

double CairoPainter::text_width(std::string_view utf8) const {
  double w = 0;
  size_t i = 0;
  while (i < utf8.size()) {
    if (core::icon_codepoint(core::codepoint_at(utf8, i))) {
      const size_t start = i;
      while (i < utf8.size() && core::icon_codepoint(core::codepoint_at(utf8, i))) {
        i += core::utf8_len(static_cast<unsigned char>(utf8[i]));
      }
      w += icon_width(utf8.substr(start, i - start), font_size_);
      continue;
    }
    w += core::utf8_wide(utf8, i) ? adv_wide_ : adv_;
    i += core::utf8_len(static_cast<unsigned char>(utf8[i]));
  }
  return w;
}

}  // namespace ui
