#pragma once

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace core {

/// 路径统一用 UTF-8 的 std::string 在仓库里传递；打开文件时必须换成
/// std::filesystem::path 再交给流，否则 Windows 上窄字符按 ANSI 代码页解释，
/// 中文目录直接打不开（Linux 上等价于原样传字节，行为不变）。
inline std::filesystem::path to_path(const std::string& utf8) {
  return std::filesystem::path(utf8);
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
