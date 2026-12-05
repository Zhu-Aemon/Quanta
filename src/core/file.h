#pragma once

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "core/text.h"

namespace core {

/// 路径统一用 UTF-8 的 std::string 在仓库里传递；打开文件时必须换成
/// std::filesystem::path 再交给流，否则 Windows 上窄字符按 ANSI 代码页解释，
/// 中文目录直接打不开（Linux 上等价于原样传字节，行为不变）。
inline std::filesystem::path to_path(const std::string& utf8) {
#ifdef _WIN32
  // 不经过系统代码页：显式把 Unicode 码点编码成 UTF-16，中文配置目录也能启动。
  std::wstring wide;
  for (size_t i = 0; i < utf8.size();) {
    const char32_t cp = core::codepoint_at(utf8, i);
    if (cp <= 0xFFFF) {
      wide.push_back(static_cast<wchar_t>(cp));
    } else {
      const char32_t value = cp - 0x10000;
      wide.push_back(static_cast<wchar_t>(0xD800 + (value >> 10)));
      wide.push_back(static_cast<wchar_t>(0xDC00 + (value & 0x3FF)));
    }
    i += std::max<size_t>(1, core::utf8_len(static_cast<unsigned char>(utf8[i])));
  }
  return std::filesystem::path(wide);
#else
  return std::filesystem::path(utf8);
#endif
}

/// path::string() 在 Windows 上使用本地代码页；内部字符串统一为 UTF-8，不能让它隐式转换。
inline std::string from_path(const std::filesystem::path& path) {
#ifdef _WIN32
  const std::u8string utf8 = path.u8string();
  return std::string(utf8.begin(), utf8.end());
#else
  return path.string();
#endif
}

/// 读整个文件；读不到返回空串。调用方靠「空 == 没有」判断，和原来的 ifstream 语义一致。
inline std::string read_all(const std::string& utf8_path) {
  std::ifstream in(to_path(utf8_path), std::ios::binary);
  if (!in) return {};
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

/// 写整个文件（截断）；写不了返回 false。
inline bool write_all(const std::string& utf8_path, std::string_view bytes) {
  std::ofstream out(to_path(utf8_path), std::ios::binary | std::ios::trunc);
  if (!out) return false;
  out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  out.flush();
  return static_cast<bool>(out);
}

}  // namespace core
