#pragma once

#include <string_view>
#include <vector>

#include "ui/theme.h"

namespace ui {

/// 一条内置主题：配置文件和菜单里用 name 当稳定标识，make 负责构造颜色。
struct ThemeEntry {
  const char* name;
  const Theme& (*make)();
};

/// 全部内置主题，按菜单显示顺序排列，第一个是默认主题（亮色）。
/// 新增主题只需：themes/builtin.h 声明工厂 → 新建 themes/<名字>.cpp → 这里登记一行。
const std::vector<ThemeEntry>& all_themes();

/// 按名字找主题，找不到返回 nullptr。
const Theme* find_theme(std::string_view name);

/// 默认主题名（亮色）。
const char* default_theme_name();

/// 名字 → 主题；名字不认识时回落到默认主题，保证界面永远有配色。
const Theme& resolve_theme(std::string_view name);

}  // namespace ui
