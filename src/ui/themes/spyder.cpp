#include "ui/themes/builtin.h"

namespace ui {

/// Spyder：迁移自 VS Code 扩展 HilsianCapital.spyder-theme 的 spyder-theme-light
/// （Gruvbox 底 + Spyder Python 语法色：蓝关键字、绿字符串、暗红数字、灰注释、紫类型）。
const Theme& spyder() {
  static const Theme t{
      .name = "Spyder",
      .window = Color::hex(0xFDFDDF),    // editor.background
      .sidebar = Color::hex(0xF5F1D0),   // 暖奶油侧栏，与画布和弹窗统一成完整 Spyder 浅暖色调
      .panel = Color::hex(0xF2ECC8),     // 标签栏 / 底部面板 / 状态栏统一暖调
      .elevated = Color::hex(0xFAF7DE),  // editorSuggestWidget.background / dropdown
      .border = Color::hex(0xEBDBB2),    // editorWidget.border
      .hairline = Color::hex(0xE8DCC0),
      .text_primary = Color::hex(0x3C3836),    // editor.foreground
      .text_secondary = Color::hex(0x504945),
      .text_tertiary = Color::hex(0x7C6F64),
      .accent = Color::hex(0x458588),          // header / button blue
      .selection = Color::hex(0x9FCBFF, 0.68), // editor.selectionBackground
      .hover = Color::hex(0xEBDBB2, 0.50),     // list.hoverBackground
      .syntax_plain = Color::hex(0x3C3836),
      .syntax_keyword = Color::hex(0x0000FF),
      .syntax_type = Color::hex(0x900090),
      .syntax_string = Color::hex(0x00AA00),
      .syntax_comment = Color::hex(0xADADAD),
      .syntax_number = Color::hex(0x800000),
      .syntax_preproc = Color::hex(0xAF3A03),
      .syntax_function = Color::hex(0x427B58),
      .syntax_error = Color::hex(0xCC241D),
      .syntax_bracket1 = Color::hex(0xB16286),
      .syntax_bracket2 = Color::hex(0x458588),
      .syntax_bracket3 = Color::hex(0x689D6A),
  };
  return t;
}

}  // namespace ui
