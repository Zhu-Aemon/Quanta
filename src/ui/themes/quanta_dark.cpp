#include "ui/themes/builtin.h"

namespace ui {

/// Quanta 深色主题：接近 VS Code Dark+ 的观感，适合夜里盯盘写代码。
const Theme& quanta_dark() {
  static const Theme t{
      .name = "Quanta Dark",
      .window = Color::hex(0x1E1E1E),
      .sidebar = Color::hex(0x252526),
      .panel = Color::hex(0x2D2D30),
      .elevated = Color::hex(0x333337),
      .border = Color::hex(0x1B1B1C),
      .hairline = Color::hex(0x3C3C3C),
      .text_primary = Color::hex(0xD4D4D4),
      .text_secondary = Color::hex(0xA0A0A0),
      .text_tertiary = Color::hex(0x808080),
      .accent = Color::hex(0x007ACC),
      .selection = Color::hex(0x007ACC, 0.35),
      .hover = Color::hex(0xFFFFFF, 0.07),
      .syntax_plain = Color::hex(0xD4D4D4),
      .syntax_keyword = Color::hex(0x569CD6),
      .syntax_type = Color::hex(0x4EC9B0),
      .syntax_string = Color::hex(0xCE9178),
      .syntax_comment = Color::hex(0x6A9955),
      .syntax_number = Color::hex(0xB5CEA8),
      .syntax_preproc = Color::hex(0xC586C0),
      .syntax_function = Color::hex(0xDCDCAA),
      .syntax_error = Color::hex(0xF44747),
      .syntax_bracket1 = Color::hex(0xFFD700),
      .syntax_bracket2 = Color::hex(0xDA70D6),
      .syntax_bracket3 = Color::hex(0x179FFF),
  };
  return t;
}

}  // namespace ui
