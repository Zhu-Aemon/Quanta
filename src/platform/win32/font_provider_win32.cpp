#include "platform/font_provider.h"

#include <fontconfig/fontconfig.h>
#include <windows.h>

#include <cstdio>
#include <string>
#include <string_view>

#include "ui/embedded_assets.h"

namespace platform {
namespace {

constexpr const char* kLatinFamilies[] = {"JetBrainsMono Nerd Font Mono", "Consolas", "Courier New"};
constexpr const char* kCjkFamilies[] = {"Noto Sans Mono CJK SC", "Microsoft YaHei", "SimHei"};
constexpr const char* kUiLatinFamilies[] = {"Allo", "Segoe UI", "Arial"};
constexpr const char* kUiCjkFamilies[] = {"Noto Sans CJK SC", "Microsoft YaHei", "SimHei"};
constexpr const char* kEmojiFamilies[] = {"Segoe UI Emoji", "Segoe UI Symbol"};
constexpr const char* kNerdFamilies[] = {"Symbols Nerd Font", "FiraCode Nerd Font Mono",
                                         "JetBrainsMono Nerd Font Mono", "Consolas"};
constexpr const char* kSymFamilies[] = {"Adwaita Mono", "Segoe UI Symbol", "DejaVu Sans Mono",
                                        "Consolas"};
constexpr const char* kIconFamily = "Quanta Icons";

void register_win32_embedded_fonts() {
  static bool done = false;
  if (done) return;
  done = true;
  auto add_mem = [](ui::assets::Blob b, const char* label) {
    if (!b.data || b.size == 0) return;
    DWORD count = 0;
    if (!::AddFontMemResourceEx(const_cast<void*>(static_cast<const void*>(b.data)),
                                static_cast<DWORD>(b.size), nullptr, &count)) {
      std::fprintf(stderr, "内嵌字体加载失败：%s\n", label);
    }
  };
  add_mem(ui::assets::font_quanta_icons(), "QuantaIcons");
  add_mem(ui::assets::font_allo(), "Allo");
  add_mem(ui::assets::font_jb_regular(), "JetBrainsMono-Regular");
  add_mem(ui::assets::font_jb_bold(), "JetBrainsMono-Bold");
  add_mem(ui::assets::font_jb_italic(), "JetBrainsMono-Italic");
  add_mem(ui::assets::font_jb_bold_italic(), "JetBrainsMono-BoldItalic");
  add_mem(ui::assets::font_adwaita_mono(), "AdwaitaMono");
  add_mem(ui::assets::font_nerd_symbols(), "SymbolsNerdFont");
}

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

class Win32FontProvider final : public ui::FontProvider {
 public:
  Win32FontProvider() { register_win32_embedded_fonts(); }

  ui::ResolvedFont resolve(ui::FontRole role, cairo_t*, double) override {
    auto fam = [](const char* name, bool bold = false, bool italic = false,
                  bool has_nerd = false) -> ui::ResolvedFont {
      return ui::ResolvedFont{nullptr, name, bold, italic, has_nerd};
    };
    switch (role) {
      case ui::FontRole::MonoRegular:
        return fam(pick_family(kLatinFamilies));
      case ui::FontRole::MonoBold:
        return fam(pick_family(kLatinFamilies), true, false);
      case ui::FontRole::MonoItalic:
        return fam(pick_family(kLatinFamilies), false, true);
      case ui::FontRole::MonoBoldItalic:
        return fam(pick_family(kLatinFamilies), true, true);
      case ui::FontRole::UiLatin:
        return fam(pick_family(kUiLatinFamilies));
      case ui::FontRole::CjkMono:
        return fam(pick_family(kCjkFamilies));
      case ui::FontRole::CjkUi:
        return fam(pick_family(kUiCjkFamilies));
      case ui::FontRole::Emoji:
        return fam(pick_family(kEmojiFamilies));
      case ui::FontRole::Nerd: {
        const char* nerd_name = pick_family(kNerdFamilies);
        return fam(nerd_name, false, false, std::string_view(nerd_name) != "Consolas");
      }
      case ui::FontRole::Sym:
        return fam(pick_family(kSymFamilies));
      case ui::FontRole::Icon:
        return fam(kIconFamily);
    }
    return {};
  }
};

}  // namespace

std::shared_ptr<ui::FontProvider> make_platform_font_provider() {
  return std::make_shared<Win32FontProvider>();
}

}  // namespace platform
