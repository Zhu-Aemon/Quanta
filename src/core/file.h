#pragma once

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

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
  std::wstring wide = path.native();
  // io_path 可能给超长路径加了 \\?\ 前缀，转回内部字符串时必须去掉。
  if (wide.rfind(L"\\\\?\\UNC\\", 0) == 0) {
    wide = L"\\\\" + wide.substr(8);
  } else if (wide.rfind(L"\\\\?\\", 0) == 0) {
    wide = wide.substr(4);
  }
  const std::u8string utf8 = std::filesystem::path(wide).u8string();
  return std::string(utf8.begin(), utf8.end());
#else
  return path.string();
#endif
}

/// 真正传给文件 API 的路径：Windows 上绝对路径超过 240 字符时加 \\?\ 前缀，
/// 避免 LongPathsEnabled=0 时 MAX_PATH 限制。只用于单文件/单目录句柄操作；
/// 目录枚举请走 list_dir（libstdc++ 的 directory_iterator 对 \\?\ 有 bug）。
inline std::filesystem::path io_path(const std::string& utf8) {
#ifdef _WIN32
  std::filesystem::path p = to_path(utf8);
  std::wstring wide = p.native();
  if (wide.size() < 240 || wide.rfind(L"\\\\?\\", 0) == 0) return p;
  std::filesystem::path normalized = std::filesystem::path(wide).lexically_normal();
  wide = normalized.native();
  std::replace(wide.begin(), wide.end(), L'/', L'\\');
  while (wide.size() > 3 && wide.back() == L'\\') wide.pop_back();
  if (wide.size() >= 2 && wide[0] == L'\\' && wide[1] == L'\\')
    return std::filesystem::path(L"\\\\?\\UNC\\" + wide.substr(2));
  if (wide.size() >= 3 && wide[1] == L':' && wide[2] == L'\\')
    return std::filesystem::path(L"\\\\?\\" + wide);
  return p;
#else
  return std::filesystem::path(utf8);
#endif
}

struct DirEntry {
  std::string name;
  bool dir = false;
};

/// 目录枚举由平台入口注入（FindFirstFileW / opendir）。未注入时退回 std::filesystem，
/// 但后者对 \\?\ 长路径不可靠，桌面版一定会注入。
using DirLister = std::function<std::vector<DirEntry>(const std::string& path)>;
inline DirLister& dir_lister_slot() {
  static DirLister slot;
  return slot;
}
inline void set_dir_lister(DirLister lister) { dir_lister_slot() = std::move(lister); }

inline std::string join_path(const std::string& dir, const std::string& name) {
  if (dir.empty()) return name;
  if (dir.back() == '/' || dir.back() == '\\') return dir + name;
#ifdef _WIN32
  return dir + "\\" + name;
#else
  return dir + "/" + name;
#endif
}

inline std::vector<DirEntry> list_dir(const std::string& utf8_path) {
  if (dir_lister_slot()) return dir_lister_slot()(utf8_path);
  std::vector<DirEntry> out;
  std::error_code ec;
  std::filesystem::directory_iterator it(to_path(utf8_path), ec);
  if (ec) return out;
  for (; it != std::filesystem::directory_iterator(); it.increment(ec)) {
    if (ec) {
      ec.clear();
      continue;
    }
    DirEntry entry;
    entry.name = from_path(it->path().filename());
    entry.dir = it->is_directory(ec);
    ec.clear();
    if (!entry.name.empty()) out.push_back(std::move(entry));
  }
  return out;
}

/// 读整个文件；读不到返回空串。调用方靠「空 == 没有」判断，和原来的 ifstream 语义一致。
inline std::string read_all(const std::string& utf8_path) {
  std::ifstream in(io_path(utf8_path), std::ios::binary);
  if (!in) return {};
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

/// 写整个文件（截断）；写不了返回 false。
inline bool write_all(const std::string& utf8_path, std::string_view bytes) {
  std::ofstream out(io_path(utf8_path), std::ios::binary | std::ios::trunc);
  if (!out) return false;
  out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  out.flush();
  return static_cast<bool>(out);
}

/// 保存前的纯文本规整：删行尾空格/制表符（保留 CRLF）、按需补最终换行。
inline std::string normalize_save_text(std::string text, bool trim_trailing, bool final_newline) {
  if (trim_trailing) {
    std::string out;
    out.reserve(text.size());
    size_t begin = 0;
    while (begin < text.size()) {
      const size_t newline = text.find('\n', begin);
      const size_t end = newline == std::string::npos ? text.size() : newline;
      const bool crlf = end > begin && text[end - 1] == '\r';
      size_t content_end = crlf ? end - 1 : end;
      while (content_end > begin && (text[content_end - 1] == ' ' || text[content_end - 1] == '\t'))
        --content_end;
      out.append(text, begin, content_end - begin);
      if (crlf) out.push_back('\r');
      if (newline != std::string::npos) out.push_back('\n');
      begin = newline == std::string::npos ? text.size() : newline + 1;
    }
    text = std::move(out);
  }
  if (final_newline && !text.empty() && text.back() != '\n') text.push_back('\n');
  return text;
}

}  // namespace core
