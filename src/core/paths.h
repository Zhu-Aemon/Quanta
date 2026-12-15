#pragma once

#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

namespace core {

/// 稳定的 16 位十六进制 FNV-1a 哈希，供工作区状态/缓存分桶目录使用。
inline std::string workspace_hash(std::string_view key) {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : key) {
    h ^= c;
    h *= 1099511628211ULL;
  }
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out(16, '0');
  for (int i = 15; i >= 0; --i) {
    out[static_cast<size_t>(i)] = kHex[h & 0xFu];
    h >>= 4;
  }
  return out;
}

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

/// 按工作区路径分桶的私有状态目录（~/.config/quanta/workspaces/<hash>）。
inline std::string workspace_data_dir(std::string_view normalized_root) {
  return config_dir() + "/workspaces/" + workspace_hash(normalized_root);
}

/// 按工作区路径分桶的缓存目录（~/.cache/quanta/<kind>/<hash>）。
inline std::string workspace_cache_dir(std::string_view kind, std::string_view normalized_root) {
  return cache_dir() + "/" + std::string(kind) + "/" + workspace_hash(normalized_root);
}

}  // namespace core
