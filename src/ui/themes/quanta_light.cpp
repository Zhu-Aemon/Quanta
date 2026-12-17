#include "ui/themes/builtin.h"

namespace ui {

/// Quanta 默认浅色主题：取色对齐 DiffCode 的 Default(light) 调色板——白底、冷灰分层、
/// IntelliJ 系语法色（蓝关键字 / 绿字符串 / 青函数 / 紫常量），长时间盯盘不刺眼。
const Theme& quanta_light() {
  static const Theme t{
      .name = "Quanta Light",
      .window = Color::hex(0xFFFFFF),
      .sidebar = Color::hex(0xF0F1F4),
      .panel = Color::hex(0xF7F8FA),
      .elevated = Color::hex(0xFFFFFF),
      .border = Color::hex(0xE1E3E8),
      .hairline = Color::hex(0xEBECF0),
      .text_primary = Color::hex(0x1F2329),
      .text_secondary = Color::hex(0x6C707E),
      .text_tertiary = Color::hex(0xA2A6B3),
      .accent = Color::hex(0x3574F0),
      .selection = Color::hex(0x3574F0, 0.28),
      .hover = Color::hex(0x000000, 0.05),
      .syntax_plain = Color::hex(0x1F2329),
      .syntax_keyword = Color::hex(0x0033B3),
      .syntax_type = Color::hex(0x871094),
      .syntax_string = Color::hex(0x067D17),
      .syntax_comment = Color::hex(0x8C8C8C),
      .syntax_number = Color::hex(0x1750EB),
      .syntax_preproc = Color::hex(0x9E880D),
      .syntax_function = Color::hex(0x00627A),
      .syntax_error = Color::hex(0xC7392F),
      .syntax_bracket1 = Color::hex(0x5C92F7),
      .syntax_bracket2 = Color::hex(0xB57BEE),
      .syntax_bracket3 = Color::hex(0x57B46F),
  };
  return t;
}

}  // namespace ui
