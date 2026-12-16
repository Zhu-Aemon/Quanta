#include "ui/themes/themes.h"

#include "ui/themes/builtin.h"

namespace ui {

const std::vector<ThemeEntry>& all_themes() {
  // 顺序就是菜单顺序：第一个是默认主题（Spyder 亮色），其余是备选。
  static const std::vector<ThemeEntry> table{
      {"Spyder", &spyder},
      {"Quanta Light", &quanta_light},
      {"Quanta Dark", &quanta_dark},
      {"Monokai", &monokai},
      {"Solarized Light", &solarized_light},
      {"Solarized Dark", &solarized_dark},
  };
  return table;
}

const Theme* find_theme(std::string_view name) {
  for (const ThemeEntry& e : all_themes())
    if (name == e.name) return &e.make();
  return nullptr;
}

const char* default_theme_name() { return all_themes().front().name; }

const Theme& resolve_theme(std::string_view name) {
  if (const Theme* t = find_theme(name)) return *t;
  return all_themes().front().make();
}

}  // namespace ui
