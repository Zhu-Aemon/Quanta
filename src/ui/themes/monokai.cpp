#include "ui/themes/builtin.h"

namespace ui {

/// Monokai：Wimer Hazenberg 的经典配色，粉红关键字 + 黄绿函数 + 橄榄注释。
const Theme& monokai() {
  static const Theme t{
      .name = "Monokai",
      .window = Color::hex(0x272822),
      .sidebar = Color::hex(0x221F22),
      .panel = Color::hex(0x2E2D26),
      .elevated = Color::hex(0x3E3D32),
      .border = Color::hex(0x1E1F1C),
      .hairline = Color::hex(0x41433A),
      .text_primary = Color::hex(0xF8F8F2),
      .text_secondary = Color::hex(0xC5C3B8),
      .text_tertiary = Color::hex(0x90908A),
      .accent = Color::hex(0xF92672),
      .selection = Color::hex(0x49483E, 0.90),
      .hover = Color::hex(0xFFFFFF, 0.06),
      .syntax_plain = Color::hex(0xF8F8F2),
      .syntax_keyword = Color::hex(0xF92672),
      .syntax_type = Color::hex(0x66D9EF),
      .syntax_string = Color::hex(0xE6DB74),
      .syntax_comment = Color::hex(0x75715E),
      .syntax_number = Color::hex(0xAE81FF),
      .syntax_preproc = Color::hex(0xF92672),
      .syntax_function = Color::hex(0xA6E22E),
      .syntax_error = Color::hex(0xF92672),
      .syntax_bracket1 = Color::hex(0xF92672),
      .syntax_bracket2 = Color::hex(0x66D9EF),
      .syntax_bracket3 = Color::hex(0xE6DB74),
  };
  return t;
}

}  // namespace ui
