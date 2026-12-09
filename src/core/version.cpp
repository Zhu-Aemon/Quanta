#include "core/version.h"

// CMake/CI 会注入 QUANTA_VERSION；直接用单文件编译探测时退回开发版号。
#ifndef QUANTA_VERSION
#define QUANTA_VERSION "0.2.1-dev"
#endif

namespace core {

const char* app_version() { return QUANTA_VERSION; }

}  // namespace core
