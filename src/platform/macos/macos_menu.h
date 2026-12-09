#pragma once

#import <AppKit/AppKit.h>

#include <functional>

#include "ui/workspace.h"

namespace platform {

/// 根据 Workspace::menus() 构建 macOS 顶部原生系统菜单，并返回需随应用生命周期持有的 Target 对象。
id build_native_macos_menu(ui::Workspace& ws, std::function<void()> on_invoked);

}  // namespace platform
