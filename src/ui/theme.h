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

}  // namespace ui
