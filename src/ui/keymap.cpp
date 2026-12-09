#include "ui/keymap.h"

#include <cctype>

#include "core/json.h"
#include "core/paths.h"

namespace ui {
namespace {

const char* key_name(Key k) {
  switch (k) {
    case Key::Left: return "left";
    case Key::Right: return "right";
    case Key::Up: return "up";
    case Key::Down: return "down";
    case Key::Home: return "home";
    case Key::End: return "end";
    case Key::PageUp: return "pageup";
    case Key::PageDown: return "pagedown";
    case Key::Backspace: return "backspace";
    case Key::Delete: return "delete";
    case Key::Enter: return "enter";
    case Key::Tab: return "tab";
    case Key::Escape: return "escape";
    case Key::F1: return "f1";
    case Key::F2: return "f2";
    case Key::F3: return "f3";
    case Key::F5: return "f5";
    case Key::F6: return "f6";
    case Key::F7: return "f7";
    case Key::F8: return "f8";
    case Key::F9: return "f9";
    case Key::F10: return "f10";
    case Key::F11: return "f11";
    case Key::F12: return "f12";
    case Key::Unknown: break;
  }
  return "";
}

std::string trim_lower(std::string s) {
  size_t b = 0;
  while (b < s.size() && (s[b] == ' ' || s[b] == '\t')) ++b;
  size_t e = s.size();
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
  s = s.substr(b, e - b);
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

}  // namespace

std::string key_spec(const KeyEvent& ev) {
  std::string s;
  if (ev.ctrl) s += "ctrl+";
  if (ev.alt) s += "alt+";
  if (ev.shift) s += "shift+";
  if (ev.code != 0) {
    s += ev.code;
    return s;
  }
  s += key_name(ev.key);
  return s;
}

bool Keymap::load_text(const std::string& text, std::string* error) {
  entries_.clear();
  std::string err;
  const core::Json root = core::Json::parse(text, &err);
  if (!err.empty()) {
    if (error) *error = err;
    return false;
  }
  const core::Json* bindings = root.find("bindings");
  if (!bindings || !bindings->is_object()) {
    if (error) *error = "缺少 \"bindings\" 对象";
    return false;
  }
  for (const auto& [command, value] : *bindings->object_items()) {
    if (!value.is_string()) {
      if (error) *error = "命令 " + command + " 的值不是字符串";
      return false;
    }
    const std::string spec = trim_lower(value.str());
    if (spec.empty()) continue;
    entries_.emplace_back(command, spec);
  }
  return true;
}

const std::string* Keymap::lookup(const KeyEvent& ev) const { return lookup_spec(key_spec(ev)); }

const std::string* Keymap::lookup_spec(const std::string& spec) const {
  for (const auto& [command, keys] : entries_)
    if (keys == spec) return &command;
  return nullptr;
}

bool Keymap::has_prefix(const std::string& spec) const {
  const std::string prefix = spec + " ";
  for (const auto& [command, keys] : entries_)
    if (keys.starts_with(prefix)) return true;
  return false;
}

std::string keybindings_path() { return core::config_dir() + "/keybindings.json"; }

}  // namespace ui
