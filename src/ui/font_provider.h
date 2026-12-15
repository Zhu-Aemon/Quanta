#pragma once

#include <cairo.h>

#include <memory>
#include <string>

namespace ui {

enum class FontRole {
  MonoRegular,
  MonoBold,
  MonoItalic,
  MonoBoldItalic,
  UiLatin,
  CjkMono,
  CjkUi,
  Emoji,
  Nerd,
  Sym,
  Icon,
};

struct ResolvedFont {
  // 拥有一次 cairo_font_face_reference() 引用；非空时优先于 family。
  cairo_font_face_t* face = nullptr;
  std::string family;
  bool bold = false;
  bool italic = false;
  bool has_nerd = false;
};

/// 平台字体提供者抽象：隔离 OS 字体发现、内存字体加载（FreeType / CoreText / GDI）与回退族选择。
class FontProvider {
 public:
  virtual ~FontProvider() = default;
  virtual ResolvedFont resolve(FontRole role, cairo_t* cr, double font_size) = 0;
};

void set_font_provider(std::shared_ptr<FontProvider> provider);
std::shared_ptr<FontProvider> font_provider();

}  // namespace ui
