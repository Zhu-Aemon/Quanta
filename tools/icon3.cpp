// 最小复现：cairo 在 Windows 上选图标签名的三条路，看哪条能出真字形。
// 1) fontconfig 族名（cairo_painter.cpp 现在的做法）
// 2) Win32 GDI 按族名（AddFontResourceEx + cairo_win32_font_face_create_for_logfontw）
// 3) freetype 后端强制按族名
#include <cairo.h>
#include <cairo-ft.h>
#include <cairo-win32.h>
#include <fontconfig/fontconfig.h>
#include <windows.h>

#include <cstdio>
#include <string>

static int count_ink(cairo_surface_t* s) {
  cairo_surface_flush(s);
  auto* d = cairo_image_surface_get_data(s);
  const int stride = cairo_image_surface_get_stride(s);
  const int w = cairo_image_surface_get_width(s);
  const int h = cairo_image_surface_get_height(s);
  int n = 0;
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x)
      if (d[y * stride + x * 4] > 30) ++n;
  return n;
}

/// 画一个字形，返回 (墨量, 墨水包围盒宽高)
static void render(const char* glyph, double size, void (*select)(cairo_t*), const char* label) {
  cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 48, 48);
  cairo_t* cr = cairo_create(s);
  select(cr);
  cairo_set_font_size(cr, size);
  cairo_text_extents_t te{};
  cairo_text_extents(cr, glyph, &te);
  cairo_set_source_rgb(cr, 0, 0, 0);
  cairo_paint(cr);
  cairo_set_source_rgb(cr, 1, 1, 1);
  cairo_move_to(cr, 6, 32);
  cairo_show_text(cr, glyph);
  cairo_surface_flush(s);
  auto* d = cairo_image_surface_get_data(s);
  const int stride = cairo_image_surface_get_stride(s);
  int ink = 0, x0 = 999, x1 = -1, y0 = 999, y1 = -1;
  for (int y = 0; y < 48; ++y)
    for (int x = 0; x < 48; ++x)
      if (d[y * stride + x * 4] > 30) {
        ++ink;
        if (x < x0) x0 = x;
        if (x > x1) x1 = x;
        if (y < y0) y0 = y;
        if (y > y1) y1 = y;
      }
  std::printf("  %-22s adv=%5.2f ink=%3d box=%dx%d\n", label, te.x_advance, ink,
              x1 >= 0 ? x1 - x0 + 1 : 0, y1 >= 0 ? y1 - y0 + 1 : 0);
  cairo_destroy(cr);
  cairo_surface_destroy(s);
}

static void sel_fc(cairo_t* cr) {
  cairo_select_font_face(cr, "Quanta Icons", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
}
static void sel_fc_consolas(cairo_t* cr) {
  cairo_select_font_face(cr, "Consolas", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
}

static HFONT g_font = nullptr;
static void sel_gdi(cairo_t* cr) {
  // GDI 路线：先 AddFontResourceEx 把 ttf 挂进本进程，再按面名建 LOGFONT
  LOGFONTW lf{};
  lf.lfHeight = -22;
  lf.lfWeight = FW_NORMAL;
  wcscpy_s(lf.lfFaceName, L"Quanta Icons");
  if (g_font) DeleteObject(g_font);
  g_font = CreateFontIndirectW(&lf);
  cairo_font_face_t* ff = cairo_win32_font_face_create_for_hfont(g_font);
  cairo_set_font_face(cr, ff);
  cairo_font_face_destroy(ff);
}

int main() {
  std::printf("FcInit=%d\n", FcInit());
  const char* font = "D:/Quanta/assets/fonts/QuantaIcons.ttf";
  std::printf("FcConfigAppFontAddFile = %d\n",
              FcConfigAppFontAddFile(FcConfigGetCurrent(), reinterpret_cast<const FcChar8*>(font)));
  const int gdi_add = AddFontResourceExW(L"D:\\Quanta\\assets\\fonts\\QuantaIcons.ttf", FR_PRIVATE, nullptr);
  std::printf("AddFontResourceExW = %d\n\n", gdi_add);

  const char* glyphs[] = {"\uf3d8", "\uf52a", "\uf69d", "\uf1dc", "\uf3e5"};
  std::printf("[1] fontconfig 族名（现有实现）:\n");
  for (const char* g : glyphs) render(g, 22, sel_fc, "Quanta Icons");
  std::printf("\n[2] GDI 面名:\n");
  for (const char* g : glyphs) render(g, 22, sel_gdi, "GDI Quanta Icons");
  std::printf("\n[3] 对照组 Consolas（预期是豆腐块）:\n");
  for (const char* g : glyphs) render(g, 22, sel_fc_consolas, "Consolas");
  return 0;
}
