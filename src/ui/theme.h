#pragma once

#include "ui/painter.h"

namespace ui {

/// 一套配色。取色照抄 DiffCode 的 Theme.swift：Solarized 由 Ethan Schoonover 定义，
/// 这里只保留编辑器要用的部分。
struct Theme {
  const char* name;

  Color window;
  Color sidebar;
  Color panel;
  Color elevated;
  Color border;
  Color hairline;

  Color text_primary;
  Color text_secondary;
  Color text_tertiary;
  Color accent;

  Color selection;
  Color hover;

  // 语法着色
  Color syntax_plain;
  Color syntax_keyword;
  Color syntax_type;
  Color syntax_string;
  Color syntax_comment;
  Color syntax_number;
  Color syntax_preproc;
  Color syntax_function;
  Color syntax_error;
  // 括号按嵌套深度轮换的三种颜色（0/1/2 层循环）
  Color syntax_bracket1;
  Color syntax_bracket2;
  Color syntax_bracket3;
};

// 具体主题都在 ui/themes/ 下：themes/builtin.h 声明工厂，themes/themes.cpp 登记。

inline bool is_light_theme(const Theme& t) {
  return (t.window.r + t.window.g + t.window.b) > 1.5;
}

/// 柔和中性悬停底色：浅色主题用极淡灰黑，深色主题用极淡白，避免出现刺眼的饱和色块。
inline Color ui_hover(const Theme& t) {
  return is_light_theme(t) ? Color::hex(0x000000, 0.055) : Color::hex(0xFFFFFF, 0.075);
}

/// 激活/选中行底色：克制的低饱和强调色，保持文字与彩色文件图标清晰可读。
inline Color ui_active_row(const Theme& t) {
  return t.accent.with_alpha(is_light_theme(t) ? 0.11 : 0.18);
}

inline Color ui_focus_row(const Theme& t) {
  return t.accent.with_alpha(is_light_theme(t) ? 0.15 : 0.24);
}

}  // namespace ui
