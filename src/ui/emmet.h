#pragma once

#include <string>

namespace ui {

/// 把 Emmet 缩写展开成标签结构（HTML）或声明块（CSS）。
/// 认不出来就返回 false，上层继续按普通 Tab 缩进处理。
bool expand_emmet(const std::string& abbr, const std::string& ext, int indent, std::string* out);

}  // namespace ui
