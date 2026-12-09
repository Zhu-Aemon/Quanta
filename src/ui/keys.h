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
  F1,   // 命令面板
  F2,   // 重命名符号
  F3,   // 查找下一个（Shift = 上一个）
  F5,   // 启动 / 继续调试
  F6,   // 焦点在编辑器 / 侧栏 / 终端之间循环
  F7,   // 构建项目
  F8,   // 跳到下一个问题
  F9,   // 切换断点
  F10,  // 单步跳过
  F11,  // 单步进入
  F12,  // 转到定义
};

struct KeyEvent {
  Key key = Key::Unknown;
  bool ctrl = false;
  bool shift = false;
  bool alt = false;
  bool super = false;  // macOS Command 键：终端下与物理 Ctrl 区分，避免 Cmd+C 误发 SIGINT
  char code = 0;       // 字母/数字键的小写形式，给 Ctrl+S 这类快捷键匹配用
  std::string text;    // 可打印字符，不含 Ctrl/Alt 组合键的产物
};

}  // namespace ui
