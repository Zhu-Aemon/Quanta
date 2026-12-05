#pragma once

#include <string>
#include <utility>
#include <vector>

#include "ui/keys.h"

namespace ui {

/// 把一次按键规范化成配置文件里的写法：修饰键顺序固定 ctrl+alt+shift，
/// 后面跟字母/功能键，例如 "ctrl+shift+p"、"shift+alt+a"、"f5"、"escape"。
std::string key_spec(const KeyEvent& ev);

/// 自定义键位，来自 ~/.config/quanta/keybindings.json：
/// {"bindings": {"file.save": "ctrl+s", "view.theme": "ctrl+k t"}}
/// 只有用户显式写了的键位才拦截，内置快捷键保持原样，改坏了也不至于没法用。
class Keymap {
 public:
  /// 解析 JSON 文本；格式错返回 false 并在 error 里写原因。
  bool load_text(const std::string& text, std::string* error);
  /// 事件 → 命令 id；没绑定返回 nullptr。
  const std::string* lookup(const KeyEvent& ev) const;
  /// 已规范化的完整键位（可含第二键）→ 命令 id。
  const std::string* lookup_spec(const std::string& spec) const;
  /// 是否存在以这次按键为第一键的两键绑定，例如 ctrl+k n。
  bool has_prefix(const std::string& spec) const;
  /// {命令 id, 键位}，给“键盘快捷方式”面板展示。
  const std::vector<std::pair<std::string, std::string>>& entries() const { return entries_; }
  bool empty() const { return entries_.empty(); }

 private:
  std::vector<std::pair<std::string, std::string>> entries_;
};

/// 自定义键位文件路径：$XDG_CONFIG_HOME/quanta/keybindings.json，否则 ~/.config/quanta/keybindings.json。
std::string keybindings_path();

}  // namespace ui
