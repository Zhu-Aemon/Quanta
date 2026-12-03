#pragma once

#include <cstdlib>
#include <string>

namespace core {

/// 应用配置目录：state.json / keybindings.json 都放这里。
/// Windows 走 %APPDATA%，其余平台沿用 XDG（再退到 ~/.config）。
/// 只用标准 C++ 的环境变量与字符串拼接，core 不碰平台头文件。
inline std::string config_dir() {
#ifdef _WIN32
  if (const char* appdata = std::getenv("APPDATA"); appdata && *appdata)
    return std::string(appdata) + "/quanta";
#else
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) return std::string(xdg) + "/quanta";
  if (const char* home = std::getenv("HOME"); home && *home) return std::string(home) + "/.config/quanta";
#endif
  return ".quanta";
}

/// 应用缓存目录（IPython 历史、临时数据）。
inline std::string cache_dir() {
#ifdef _WIN32
  if (const char* local = std::getenv("LOCALAPPDATA"); local && *local)
    return std::string(local) + "/quanta";
#else
  if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg) return std::string(xdg) + "/quanta";
  if (const char* home = std::getenv("HOME"); home && *home)
    return std::string(home) + "/.cache/quanta";
#endif
  return "build/cache";
}

}  // namespace core
