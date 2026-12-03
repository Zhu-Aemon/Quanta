#include "ui/themes/builtin.h"

namespace ui {

/// Quanta 默认主题：亮色、低对比、蓝色强调。取名照 GitHub Light 的克制感，
/// 长时间看量化行情表和 C++ 模板代码都不刺眼。
const Theme& quanta_light() {
  static const Theme t{
      .name = "Quanta Light",
      .window = Color::hex(0xFFFFFF),
      .sidebar = Color::hex(0xF6F8FA),
      .panel = Color::hex(0xFAFBFC),
      .elevated = Color::hex(0xFFFFFF),
      .border = Color::hex(0xD0D7DE),
      .hairline = Color::hex(0xEAEEF2),
      .text_primary = Color::hex(0x1F2328),
      .text_secondary = Color::hex(0x59636E),
      .text_tertiary = Color::hex(0x818B98),
      .accent = Color::hex(0x0969DA),
      .selection = Color::hex(0x0969DA, 0.16),
      .hover = Color::hex(0x59636E, 0.07),
      .syntax_plain = Color::hex(0x24292F),
      .syntax_keyword = Color::hex(0xCF222E),
      .syntax_type = Color::hex(0x953800),
      .syntax_string = Color::hex(0x0A3069),
      .syntax_comment = Color::hex(0x6E7781),
      .syntax_number = Color::hex(0x0550AE),
      .syntax_preproc = Color::hex(0x953800),
      .syntax_function = Color::hex(0x8250DF),
      .syntax_error = Color::hex(0xCF222E),
      .syntax_bracket1 = Color::hex(0x953800),
      .syntax_bracket2 = Color::hex(0x8250DF),
      .syntax_bracket3 = Color::hex(0x116329),
  };
  return t;
}

}  // namespace ui
