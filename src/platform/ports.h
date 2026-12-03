#pragma once

#include <string>
#include <vector>

#include "core/ports.h"

namespace platform {

/// 列出本机正在监听的 TCP 端口（按端口号升序）。不支持的平台返回空。
std::vector<core::PortInfo> list_listen_ports();

}  // namespace platform
