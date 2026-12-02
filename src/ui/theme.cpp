#include "ui/theme.h"

namespace ui {
namespace {
// Solarized 十六进制原值，取自 DiffCode 的 Theme.swift（第 124–145 行）。
// base03 base02 base01 base00 base0 base1 base2 base3 yellow orange red magenta violet blue cyan green
}  // namespace

const Theme& solarized_dark() {
  static const Theme t{
      .name = "Solarized Dark",
      .window = Color::hex(0x002B36),
      .sidebar = Color::hex(0x03303B),
      .panel = Color::hex(0x073642),
      .elevated = Color::hex(0x0A3A46),
      .border = Color::hex(0x00212B),
      .hairline = Color::hex(0x1C454F),
      .text_primary = Color::hex(0xEEE8D5),
      .text_secondary = Color::hex(0x93A1A1),
      .text_tertiary = Color::hex(0x657B83),
      .accent = Color::hex(0x268BD2),
      .selection = Color::hex(0x268BD2, 0.30),
      .hover = Color::hex(0x93A1A1, 0.08),
      .syntax_plain = Color::hex(0x839496),
      .syntax_keyword = Color::hex(0x859900),
      .syntax_type = Color::hex(0xB58900),
      .syntax_string = Color::hex(0x2AA198),
      .syntax_comment = Color::hex(0x586E75),
      .syntax_number = Color::hex(0xD33682),
      .syntax_preproc = Color::hex(0xCB4B16),
      .syntax_function = Color::hex(0x268BD2),
      .syntax_error = Color::hex(0xDC322F),
      .syntax_bracket1 = Color::hex(0xE5C07B),
      .syntax_bracket2 = Color::hex(0xC678DD),
      .syntax_bracket3 = Color::hex(0x56B6C2),
  };
  return t;
}

const Theme& solarized_light() {
  static const Theme t{
      .name = "Solarized Light",
      .window = Color::hex(0xFDF6E3),
      .sidebar = Color::hex(0xEEE8D5),
      .panel = Color::hex(0xF5EFDC),
      .elevated = Color::hex(0xEEE8D5),
      .border = Color::hex(0xDDD6C1),
      .hairline = Color::hex(0xE6DFCB),
      .text_primary = Color::hex(0x073642),
      .text_secondary = Color::hex(0x657B83),
      .text_tertiary = Color::hex(0x93A1A1),
      .accent = Color::hex(0x268BD2),
      .selection = Color::hex(0x268BD2, 0.18),
      .hover = Color::hex(0x586E75, 0.08),
      .syntax_plain = Color::hex(0x657B83),
      .syntax_keyword = Color::hex(0x859900),
      .syntax_type = Color::hex(0xB58900),
      .syntax_string = Color::hex(0x2AA198),
      .syntax_comment = Color::hex(0x93A1A1),
      .syntax_number = Color::hex(0xD33682),
      .syntax_preproc = Color::hex(0xCB4B16),
      .syntax_function = Color::hex(0x268BD2),
      .syntax_error = Color::hex(0xDC322F),
      .syntax_bracket1 = Color::hex(0xB07C00),
      .syntax_bracket2 = Color::hex(0xA626A4),
      .syntax_bracket3 = Color::hex(0x1D6FB8),
  };
  return t;
}

}  // namespace ui
