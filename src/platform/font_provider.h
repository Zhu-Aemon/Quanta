#pragma once

#include <memory>

#include "ui/font_provider.h"

namespace platform {

/// 创建当前操作系统的字体提供者（负责内嵌字体注册与系统字体回退匹配）。
std::shared_ptr<ui::FontProvider> make_platform_font_provider();

}  // namespace platform
