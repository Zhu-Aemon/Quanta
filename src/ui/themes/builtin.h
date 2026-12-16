#pragma once

#include "ui/theme.h"

namespace ui {

/// 内置主题工厂。加主题：这里声明一个，写 themes/<名字>.cpp，再到 themes.cpp 登记。
const Theme& spyder();
const Theme& quanta_light();
const Theme& quanta_dark();
const Theme& monokai();
const Theme& solarized_light();
const Theme& solarized_dark();

}  // namespace ui
