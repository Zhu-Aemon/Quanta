#include "platform/font_provider.h"

#include <cairo-ft.h>
#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H

#include <string>
#include <string_view>

#include "ui/embedded_assets.h"

namespace platform {
namespace {

constexpr const char* kLatinFamilies[] = {
    "JetBrains Mono", "Menlo", "SF Mono", "Monaco", "monospace"};
constexpr const char* kCjkFamilies[] = {
    "PingFang SC", "Hiragino Sans GB", "Noto Sans Mono CJK SC", "STHeiti", "sans-serif"};
constexpr const char* kUiLatinFamilies[] = {"Allo", "SF Pro Text", "Helvetica Neue", "sans-serif"};
constexpr const char* kUiCjkFamilies[] = {
    "PingFang SC", "Hiragino Sans GB", "Noto Sans Mono CJK SC", "STHeiti", "sans-serif"};
constexpr const char* kEmojiFamilies[] = {"Apple Color Emoji", "Noto Color Emoji"};
constexpr const char* kNerdFamilies[] = {
    "Symbols Nerd Font", "FiraCode Nerd Font Mono", "JetBrainsMono Nerd Font Mono", "Menlo"};
constexpr const char* kSymFamilies[] = {
    "Adwaita Mono", "Apple Symbols", "Menlo", "DejaVu Sans Mono"};
constexpr const char* kIconFamily = "Quanta Icons";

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
    for (int idx = 0; FcPatternGetString(match, FC_FAMILY, idx, &found) == FcResultMatch; ++idx) {
      if (std::string_view(reinterpret_cast<char*>(found)) == name) {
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
    auto load = [&](ui::assets::Blob blob) -> cairo_font_face_t* {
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
    f.quanta_icons = load(ui::assets::font_quanta_icons());
    f.allo = load(ui::assets::font_allo());
    f.jb_regular = load(ui::assets::font_jb_regular());
    f.jb_bold = load(ui::assets::font_jb_bold());
    f.jb_italic = load(ui::assets::font_jb_italic());
    f.jb_bold_italic = load(ui::assets::font_jb_bold_italic());
    f.adwaita_mono = load(ui::assets::font_adwaita_mono());
    f.nerd_symbols = load(ui::assets::font_nerd_symbols());
    return f;
  }();
  return ef;
}

class MacFontProvider final : public ui::FontProvider {
 public:
  ui::ResolvedFont resolve(ui::FontRole role, cairo_t* cr, double font_size) override {
    const EmbeddedFaces& ef = embedded_faces();
    auto ref_or_family = [](cairo_font_face_t* f, const char* fam, bool bold = false,
                            bool italic = false, bool has_nerd = false) -> ui::ResolvedFont {
      ui::ResolvedFont r;
      if (f) r.face = cairo_font_face_reference(f);
      r.family = fam;
      r.bold = bold;
      r.italic = italic;
      r.has_nerd = has_nerd;
      return r;
    };

    switch (role) {
      case ui::FontRole::MonoRegular:
        return ref_or_family(ef.jb_regular, ef.jb_regular ? "JetBrains Mono"
                                                         : pick_family(kLatinFamilies));
      case ui::FontRole::MonoBold:
        return ref_or_family(ef.jb_bold, ef.jb_regular ? "JetBrains Mono"
                                                       : pick_family(kLatinFamilies),
                             true, false);
      case ui::FontRole::MonoItalic:
        return ref_or_family(ef.jb_italic, ef.jb_regular ? "JetBrains Mono"
                                                         : pick_family(kLatinFamilies),
                             false, true);
      case ui::FontRole::MonoBoldItalic:
        return ref_or_family(ef.jb_bold_italic, ef.jb_regular ? "JetBrains Mono"
                                                              : pick_family(kLatinFamilies),
                             true, true);
      case ui::FontRole::UiLatin:
        return ref_or_family(ef.allo, ef.allo ? "Allo" : pick_family(kUiLatinFamilies));
      case ui::FontRole::CjkMono:
        return ref_or_family(nullptr, pick_apple_cjk_family(cr, font_size, kCjkFamilies));
      case ui::FontRole::CjkUi:
        return ref_or_family(nullptr, pick_apple_cjk_family(cr, font_size, kUiCjkFamilies));
      case ui::FontRole::Emoji:
        return ref_or_family(nullptr, pick_family(kEmojiFamilies));
      case ui::FontRole::Nerd: {
        if (ef.nerd_symbols) return ref_or_family(ef.nerd_symbols, "Symbols Nerd Font", false, false, true);
        const char* nerd_name = pick_family(kNerdFamilies);
        const bool ok = family_exists(nerd_name) && std::string_view(nerd_name) != "Menlo";
        return ref_or_family(nullptr, nerd_name, false, false, ok);
      }
      case ui::FontRole::Sym:
        return ref_or_family(ef.adwaita_mono, ef.adwaita_mono ? "Adwaita Mono"
                                                              : pick_family(kSymFamilies));
      case ui::FontRole::Icon:
        return ref_or_family(ef.quanta_icons, kIconFamily);
    }
    return {};
  }
};

}  // namespace

std::shared_ptr<ui::FontProvider> make_platform_font_provider() {
  return std::make_shared<MacFontProvider>();
}

}  // namespace platform
