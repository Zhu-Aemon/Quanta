#pragma once

namespace platform {

/// 运行原生 Wayland 客户端主循环。
/// 返回 >= 0 表示已走原生 Wayland 并正常退出；返回 -1 表示无法连接或缺少必需协议，调用方可回落 X11。
int run_wayland_app(int argc, char** argv);

}  // namespace platform
