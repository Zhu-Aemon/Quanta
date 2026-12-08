#include "ui/cairo_painter.h"

#include <fontconfig/fontconfig.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "core/text.h"

#ifdef _WIN32
#include <cairo-win32.h>
#include <windows.h>

#include <vector>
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
#else
constexpr const char* kLatinFamilies[] = {
    "JetBrainsMono Nerd Font Mono", "JetBrains Mono", "Fira Code",
    "DejaVu Sans Mono",           "Liberation Mono", "Noto Sans Mono",
    "monospace"};
constexpr const char* kCjkFamilies[] = {
    "Noto Sans Mono CJK SC", "Noto Sans CJK SC", "WenQuanYi Micro Hei Mono",
    "Source Han Sans SC",    "sans-serif"};
constexpr const char* kUiLatinFamilies[] = {"Allo", "Inter", "Noto Sans", "sans-serif"};
constexpr const char* kUiCjkFamilies[] = {
    "Noto Sans CJK SC", "Source Han Sans SC", "WenQuanYi Micro Hei", "Noto Sans Mono CJK SC",
    "sans-serif"};
constexpr const char* kEmojiFamilies[] = {"Noto Color Emoji", "Noto Emoji"};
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
    if (FcPatternGetString(match, FC_FAMILY, 0, &found) == FcResultMatch)
      ok = std::string(reinterpret_cast<char*>(found)) == name;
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

std::string asset_font_path(const char* filename) {
  const char* env = std::getenv("QUANTA_ASSET_DIR");
  const std::string dir = env && *env ? env : QUANTA_ASSET_DIR;
  return dir + "/fonts/" + filename;
}

bool emoji_at(std::string_view text, size_t pos) {
  const char32_t cp = core::codepoint_at(text, pos);
  if (cp == 0xFE0F || cp == 0x200D || cp == 0x20E3 || cp >= 0x1F000 ||
      (cp >= 0x2600 && cp <= 0x27BF))
    return true;
  const size_t next = std::min(text.size(), pos + core::utf8_len(
      static_cast<unsigned char>(text[pos])));
  return next < text.size() && core::codepoint_at(text, next) == 0x20E3;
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

#ifdef _WIN32
/// Windows 的 cairo 走 GDI 字体后端：`cairo_select_font_face` 的族名查询**不查 fontconfig**，
/// 所以 FcConfigAppFontAddFile 注册的图标字体在这里完全看不到（实测 5 个图标画出来是同一个
/// 豆腐块）。必须先用 AddFontResourceEx 挂进本进程，再按 LOGFONT 建 font face。
///
/// LOGFONT 把字号烘在 lfHeight 里，改字号就得重建；而 icon_width() 每帧被调用很多次，
/// 所以按字号缓存，避免反复 CreateFontIndirect。
cairo_font_face_t* make_icon_face(double size) {
  struct Entry {
    double size;
    cairo_font_face_t* face;
  };
  static bool registered = false;
  static bool available = false;
  static std::vector<Entry> cache;

  if (!registered) {
    registered = true;
    auto add_win_font = [](const std::string& path, const char* label) {
      const int n = ::MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
      if (n <= 0) return false;
      std::wstring wide(static_cast<size_t>(n), L'\0');
      ::MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wide.data(), n);
      const bool ok = ::AddFontResourceExW(wide.c_str(), FR_PRIVATE, nullptr) > 0;
      if (!ok) std::fprintf(stderr, "%s加载失败：%s\n", label, path.c_str());
      return ok;
    };
    available = add_win_font(asset_font_path("QuantaIcons.ttf"), "图标字体");
    add_win_font(asset_font_path("Allo-Regular.otf"), "UI 字体");
  }
  if (!available) return nullptr;

  for (const Entry& e : cache)
    if (e.size == size) return cairo_font_face_reference(e.face);

  LOGFONTW lf{};
  lf.lfHeight = -static_cast<LONG>(size * 0.5 + 0.5);  // 负值 = 字符高度
  lf.lfWeight = FW_NORMAL;
  lf.lfCharSet = DEFAULT_CHARSET;
  wcscpy_s(lf.lfFaceName, L"Quanta Icons");
  HFONT font = ::CreateFontIndirectW(&lf);
  if (font == nullptr) return nullptr;
  cairo_font_face_t* face = cairo_win32_font_face_create_for_hfont(font);
  ::DeleteObject(font);  // cairo 自己引用计数
  cache.push_back(Entry{size, face});
  return cairo_font_face_reference(face);
}
#else
void register_bundled_fonts() {
  static bool done = false;
  if (done) return;
  done = true;
  for (const auto& [file, label] :
       {std::pair{"QuantaIcons.ttf", "图标字体"}, std::pair{"Allo-Regular.otf", "UI 字体"}}) {
    const std::string path = asset_font_path(file);
    if (!FcConfigAppFontAddFile(FcConfigGetCurrent(),
                                reinterpret_cast<const FcChar8*>(path.c_str()))) {
      std::fprintf(stderr, "%s加载失败：%s\n", label, path.c_str());
    }
  }
}
#endif

}  // namespace

CairoPainter::CairoPainter(cairo_t* cr, int width, int height, double font_size)
    : cr_(cr), w_(width), h_(height), font_size_(font_size) {
#ifndef _WIN32
  // 先注册随仓字体（QuantaIcons + Allo），再做 pick_family 查询，否则 Allo 查不到
  register_bundled_fonts();
#endif
  const char* latin_name = pick_family(kLatinFamilies);
  const char* cjk_name = pick_family(kCjkFamilies);
  const char* ui_latin_name = pick_family(kUiLatinFamilies);
  const char* ui_cjk_name = pick_family(kUiCjkFamilies);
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
  cairo_select_font_face(cr_, latin_name, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
  cairo_set_font_size(cr_, font_size);
  latin_ = cairo_font_face_reference(cairo_get_font_face(cr_));
  latin_scaled_ = make_scaled();

  cairo_font_extents_t fe{};
  cairo_font_extents(cr_, &fe);
  asc_ = fe.ascent;
  lh_ = fe.height;

  cairo_text_extents_t te{};
  cairo_text_extents(cr_, "M", &te);
  adv_ = te.x_advance;

#ifdef _WIN32
  icon_ = make_icon_face(font_size);
  if (icon_ == nullptr) {  // 字体缺失：退回普通字体，图标会缺字形但界面还能用
    cairo_select_font_face(cr_, kIconFamily, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    icon_ = cairo_font_face_reference(cairo_get_font_face(cr_));
  }
#else
  cairo_select_font_face(cr_, kIconFamily, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
  icon_ = cairo_font_face_reference(cairo_get_font_face(cr_));
#endif
  cairo_set_font_face(cr_, icon_);
  cairo_set_font_size(cr_, font_size);
  icon_scaled_ = make_scaled();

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

  cairo_select_font_face(cr_, ui_latin_name, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
  cairo_set_font_size(cr_, font_size);
  ui_latin_ = cairo_font_face_reference(cairo_get_font_face(cr_));
  ui_latin_scaled_ = make_scaled();

  cairo_select_font_face(cr_, ui_cjk_name, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
  cairo_set_font_size(cr_, font_size);
  ui_cjk_ = cairo_font_face_reference(cairo_get_font_face(cr_));
  ui_cjk_scaled_ = make_scaled();

  cairo_select_font_face(cr_, emoji_name, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
  cairo_set_font_size(cr_, font_size);
  emoji_ = cairo_font_face_reference(cairo_get_font_face(cr_));
  emoji_scaled_ = make_scaled();

  cairo_set_scaled_font(cr_, latin_scaled_);
}

CairoPainter::~CairoPainter() {
  if (latin_scaled_) cairo_scaled_font_destroy(latin_scaled_);
  if (cjk_scaled_) cairo_scaled_font_destroy(cjk_scaled_);
  if (ui_latin_scaled_) cairo_scaled_font_destroy(ui_latin_scaled_);
  if (ui_cjk_scaled_) cairo_scaled_font_destroy(ui_cjk_scaled_);
  if (emoji_scaled_) cairo_scaled_font_destroy(emoji_scaled_);
  if (icon_scaled_) cairo_scaled_font_destroy(icon_scaled_);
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
  cairo_translate(cr_, dst.x, dst.y);
  cairo_scale(cr_, dst.w / src_w, dst.h / src_h);
  cairo_set_source_surface(cr_, src, 0, 0);
  cairo_paint(cr_);
  cairo_restore(cr_);
  cairo_surface_destroy(src);
}

CairoPainter::GlyphInfo CairoPainter::glyph_info(cairo_scaled_font_t* sf, RunKind kind,
                                                  bool ui_font, const char* s, size_t len,
                                                  char32_t cp) const {
  const uint64_t key =
      (static_cast<uint64_t>(ui_font ? 1 : 0) << 40) | (static_cast<uint64_t>(kind) << 32) | cp;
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
                               size_t chars) const {
  if (kind == RunKind::Icon) return icon_width(std::string_view(s, bytes), font_size_);
  if (!ui_font || kind == RunKind::Emoji) {
    return (kind == RunKind::Latin ? adv_ : adv_wide_) * static_cast<double>(chars);
  }
  if (kind == RunKind::Latin) {
    cairo_text_extents_t te{};
    if (bytes < 256) {
      char buf[256];
      std::copy_n(s, bytes, buf);
      buf[bytes] = '\0';
      cairo_scaled_font_text_extents(ui_latin_scaled_, buf, &te);
    } else {
      const std::string tmp(s, bytes);
      cairo_scaled_font_text_extents(ui_latin_scaled_, tmp.c_str(), &te);
    }
    return te.x_advance;
  }
  double w = 0;
  for (size_t i = 0; i < bytes;) {
    const size_t len = std::min(core::utf8_len(static_cast<unsigned char>(s[i])), bytes - i);
    const char32_t cp = core::codepoint_at(std::string_view(s, bytes), i);
    if (cp != 0xFE0F) {
      w += glyph_info(ui_cjk_scaled_, RunKind::Wide, true, s + i, len, cp).advance;
    }
    i += len;
  }
  return w;
}

void CairoPainter::emit_run(const char* s, size_t bytes, RunKind kind, bool ui_font, double x,
                            double baseline) {
  cairo_scaled_font_t* scaled = kind == RunKind::Icon    ? icon_scaled_
                                : kind == RunKind::Wide  ? (ui_font ? ui_cjk_scaled_ : cjk_scaled_)
                                : kind == RunKind::Emoji ? emoji_scaled_
                                                         : (ui_font ? ui_latin_scaled_ : latin_scaled_);
  // 长期持有 scaled font，字形缓存不会因为 Latin/CJK 来回切换而清空。
  if (cairo_get_scaled_font(cr_) != scaled) cairo_set_scaled_font(cr_, scaled);
  if (kind == RunKind::Icon) {
    // 图标字形整体画在基线上方 0.13–0.94 em，略微下移以对齐正文视觉中心。
    cairo_new_path(cr_);
    cairo_move_to(cr_, x, baseline + font_size_ * 0.13);
    cairo_show_text(cr_, std::string(s, bytes).c_str());
    return;
  }
  if (ui_font && kind == RunKind::Latin) {
    // UI 比例字体走 show_text 保留字偶距与连字特性。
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
  if (kind == RunKind::Emoji && !emoji_needs_fallback(std::string_view(s, bytes))) {
    // 简单字素一次 show_text；不支持整形的序列走下方逐码点完整回退。
    cairo_new_path(cr_);
    cairo_move_to(cr_, std::round(x), std::round(baseline));
    cairo_show_text(cr_, std::string(s, bytes).c_str());
    return;
  }

  const double fixed_adv = kind == RunKind::Latin ? adv_ : adv_wide_;
  const std::string_view utf8(s, bytes);
  std::vector<cairo_glyph_t> glyphs;
  glyphs.reserve(bytes);
  size_t i = 0;
  double pen = x;
  while (i < utf8.size()) {
    const size_t len = std::min(core::utf8_len(static_cast<unsigned char>(utf8[i])), utf8.size() - i);
    const char32_t cp = core::codepoint_at(utf8, i);
    const GlyphInfo info = glyph_info(scaled, kind, ui_font, s + i, len, cp);
    cairo_glyph_t glyph{};
    glyph.index = info.index;
    // 整数像素定位：小数坐标会让 GDI 后端逐字重新栅格化，中文一屏能差 10 倍。
    glyph.x = ui_font ? pen : std::round(pen);
    glyph.y = std::round(baseline);
    glyphs.push_back(glyph);
    i += len;
    if (cp != 0xFE0F && cp != 0x200D && cp != 0x20E3) {
      pen += ui_font ? info.advance : fixed_adv;  // 连接/变体码点不占步进
    }
  }
  if (!glyphs.empty()) cairo_show_glyphs(cr_, glyphs.data(), static_cast<int>(glyphs.size()));
}

void CairoPainter::icon(double x, double baseline, std::string_view glyph, double size, Color c) {
  if (glyph.empty()) return;
  cairo_set_source_rgba(cr_, c.r, c.g, c.b, c.a);
#ifdef _WIN32
  // GDI font face 的尺寸烘在 LOGFONT 里，改字号要重建一个 face
  cairo_font_face_t* face = make_icon_face(size);
  if (face == nullptr) face = icon_;
  cairo_set_font_face(cr_, face);
  if (face != icon_) cairo_font_face_destroy(face);
#else
  cairo_set_font_face(cr_, icon_);
  cairo_set_font_size(cr_, size);
#endif
  cairo_new_path(cr_);
  cairo_move_to(cr_, x, baseline);
  cairo_show_text(cr_, std::string(glyph).c_str());
}

double CairoPainter::icon_width(std::string_view glyph, double size) const {
  if (glyph.empty()) return 0;
  cairo_save(cr_);
#ifdef _WIN32
  cairo_font_face_t* face = make_icon_face(size);
  if (face == nullptr) face = icon_;
  cairo_set_font_face(cr_, face);
  if (face != icon_) cairo_font_face_destroy(face);
#else
  cairo_set_font_face(cr_, icon_);
  cairo_set_font_size(cr_, size);
#endif
  cairo_text_extents_t te{};
  cairo_text_extents(cr_, std::string(glyph).c_str(), &te);
  cairo_restore(cr_);
  return te.x_advance;
}

void CairoPainter::text(double x, double baseline, std::string_view utf8, Color c) {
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
      text_batch_.push_back(
          TextCmd{std::string(base + i, run - i), pen, baseline, c, kind, ui_font_});
    } else {
      emit_run(base + i, run - i, kind, ui_font_, pen, baseline);
    }
    pen += run_width(base + i, run - i, kind, ui_font_, chars);
    i = run;
  }
}

void CairoPainter::begin_text_batch() {
  text_batch_.clear();
  batching_ = true;
}

void CairoPainter::end_text_batch() {
  if (!batching_) return;
  batching_ = false;
  // 同族连续绘制只让 cairo realize 一次字体面；同族内保持原绘制顺序。
  std::stable_sort(text_batch_.begin(), text_batch_.end(), [](const TextCmd& a, const TextCmd& b) {
    if (a.ui_font != b.ui_font) return !a.ui_font && b.ui_font;
    return static_cast<int>(a.kind) < static_cast<int>(b.kind);
  });
  for (const TextCmd& cmd : text_batch_) {
    cairo_set_source_rgba(cr_, cmd.color.r, cmd.color.g, cmd.color.b, cmd.color.a);
    emit_run(cmd.text.data(), cmd.text.size(), cmd.kind, cmd.ui_font, cmd.x, cmd.baseline);
  }
  text_batch_.clear();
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
    w += run_width(utf8.data() + i, run - i, kind, ui_font_, chars);
    i = run;
  }
  return w;
}

}  // namespace ui
