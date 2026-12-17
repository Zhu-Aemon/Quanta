#include "ui/themes/builtin.h"

namespace ui {

/// Quanta 深色主题：取色对齐 DiffCode 的 Default(dark) 调色板——深灰蓝底、柔和强调蓝、
/// 暖橙关键字 / 草绿字符串 / 亮蓝函数 / 青色数字。
const Theme& quanta_dark() {
  static const Theme t{
      .name = "Quanta Dark",
      .window = Color::hex(0x1E1F22),
      .sidebar = Color::hex(0x232428),
      .panel = Color::hex(0x2B2D30),
      .elevated = Color::hex(0x2F3136),
      .border = Color::hex(0x14151A),
      .hairline = Color::hex(0x393B40),
      .text_primary = Color::hex(0xDFE1E5),
      .text_secondary = Color::hex(0x9DA0A8),
      .text_tertiary = Color::hex(0x868A91),
      .accent = Color::hex(0x548AF7),
      .selection = Color::hex(0x548AF7, 0.28),
      .hover = Color::hex(0xFFFFFF, 0.06),
      .syntax_plain = Color::hex(0xBCBEC4),
      .syntax_keyword = Color::hex(0xCF8E6D),
      .syntax_type = Color::hex(0xC77DBB),
      .syntax_string = Color::hex(0x6AAB73),
      .syntax_comment = Color::hex(0x7A7E85),
      .syntax_number = Color::hex(0x2AACB8),
      .syntax_preproc = Color::hex(0xB3AE60),
      .syntax_function = Color::hex(0x56A8F5),
      .syntax_error = Color::hex(0xE5736B),
      .syntax_bracket1 = Color::hex(0x5C92F7),
      .syntax_bracket2 = Color::hex(0xB57BEE),
      .syntax_bracket3 = Color::hex(0x57B46F),
  };
  return t;
}

}  // namespace ui
