#pragma once

#include <string>

namespace ui {

/// 平台无关的按键：平台层把自家的 keysym / virtual key 翻译成这里。
enum class Key {
  Unknown,  // 不叫 None：X11 头文件里 None 是宏
  Left,
  Right,
  Up,
  Down,
  Home,
  End,
  PageUp,
  PageDown,
  Backspace,
  Delete,
  Enter,
  Tab,
  Escape,
  F12,  // 转到定义（后面加调试时再补 F5）
};

struct KeyEvent {
  Key key = Key::Unknown;
  bool ctrl = false;
  bool shift = false;
  bool alt = false;
  char code = 0;     // 字母/数字键的小写形式，给 Ctrl+S 这类快捷键匹配用
  std::string text;  // 可打印字符，不含 Ctrl/Alt 组合键的产物
};

}  // namespace ui
