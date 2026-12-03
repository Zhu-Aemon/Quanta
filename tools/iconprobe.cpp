// 复刻 cairo_painter.cpp 的字体选择流程，看图标族名能否解析、字形有没有墨。
#include <cairo.h>
#include <fontconfig/fontconfig.h>

#include <cstdio>
#include <cstdlib>
#include <string>

static void probe(const char* name) {
  FcPattern* pat = FcPatternCreate();
  FcPatternAddString(pat, FC_FAMILY, reinterpret_cast<const FcChar8*>(name));
  FcConfigSubstitute(nullptr, pat, FcMatchPattern);
  FcDefaultSubstitute(pat);
  FcResult res = FcResultNoMatch;
  FcPattern* m = FcFontMatch(nullptr, pat, &res);
  if (!m) {
    std::printf("  %-30s -> NO MATCH\n", name);
  } else {
    FcChar8* fam = nullptr;
    if (FcPatternGetString(m, FC_FAMILY, 0, &fam) == FcResultMatch) {
      const std::string got(reinterpret_cast<char*>(fam));
      std::printf("  %-30s -> %-24s %s\n", name, got.c_str(), got == name ? "OK" : "!! 被替换");
    }
    FcPatternDestroy(m);
  }
  FcPatternDestroy(pat);
}

static int ink(cairo_t* cr, const char* glyph, double size, bool use_icon) {
  if (use_icon) {
    cairo_select_font_face(cr, "Quanta Icons", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
  } else {
    cairo_select_font_face(cr, "Consolas", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
  }
  cairo_set_font_size(cr, size);
  cairo_set_source_rgb(cr, 0, 0, 0);
  cairo_paint(cr);
  cairo_set_source_rgb(cr, 1, 1, 1);
  cairo_move_to(cr, 4, 30);
  cairo_show_text(cr, glyph);
  cairo_surface_t* s = cairo_get_target(cr);
  cairo_surface_flush(s);
  auto* d = cairo_image_surface_get_data(s);
  const int stride = cairo_image_surface_get_stride(s);
  int n = 0;
  for (int y = 0; y < 40; ++y)
    for (int x = 0; x < 40; ++x)
      if (d[y * stride + x * 4] > 30) ++n;
  return n;
}

int main(int argc, char** argv) {
  std::printf("FcInit = %d\n", FcInit());
  // 模拟 main_win32.cpp 的 QUANTA_ASSET_DIR
  const char* dir = std::getenv("QUANTA_ASSET_DIR");
  std::printf("QUANTA_ASSET_DIR = %s\n", dir ? dir : "(未设置)");
  const std::string path = std::string(dir && *dir ? dir : "D:/Quanta/assets") + "/fonts/QuantaIcons.ttf";
  const FcBool added = FcConfigAppFontAddFile(FcConfigGetCurrent(),
                                             reinterpret_cast<const FcChar8*>(path.c_str()));
  std::printf("FcConfigAppFontAddFile(%s) = %d\n", path.c_str(), added);

  probe("Quanta Icons");
  probe("Consolas");
  probe("Microsoft YaHei");

  cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 40, 40);
  cairo_t* cr = cairo_create(s);
  const char* glyphs[] = {"\uf3d8", "\uf52a", "\uf69d", "\uf1dc", "\uf3e5"};
  for (const char* g : glyphs) {
    const int a = ink(cr, g, 22, true);
    const int b = ink(cr, g, 22, false);
    std::printf("  glyph ink: 图标字体=%3d  Consolas=%3d  %s\n", a, b,
                a > 0 && b == 0 ? "只有图标字体有 -> 正常" : (a == 0 ? "!! 图标字体也没有" : "两边都有"));
  }
  cairo_destroy(cr);
  cairo_surface_destroy(s);
  return 0;
}
