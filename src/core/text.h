#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace core {

inline size_t utf8_len(unsigned char lead) {
  if (lead < 0x80) return 1;
  if ((lead & 0xE0) == 0xC0) return 2;
  if ((lead & 0xF0) == 0xE0) return 3;
  if ((lead & 0xF8) == 0xF0) return 4;
  return 1;
}

/// 东亚全角/宽字符占两列；PUA（Nerd Font 图标）、箭头、符号都是一列。
/// 曾按「非 ASCII」一刀切算宽，图标被当成汉字走了 CJK 字体，全渲染成豆腐块。
inline bool wide_codepoint(char32_t cp) {
  return (cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0x303E) ||
         (cp >= 0x3041 && cp <= 0x33FF) || (cp >= 0x3400 && cp <= 0x4DBF) ||
         (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0xA000 && cp <= 0xA4CF) ||
         (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) ||
         (cp >= 0xFE30 && cp <= 0xFE4F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
         (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x1F300 && cp <= 0x1F9FF) ||
         (cp >= 0x20000 && cp <= 0x3FFFD);
}

/// 解码 s[pos] 起始的码点；被截断的残缺字节按单字节处理。
inline char32_t codepoint_at(std::string_view s, size_t pos) {
  const unsigned char lead = static_cast<unsigned char>(s[pos]);
  const size_t n = std::min(utf8_len(lead), s.size() - pos);
  const char32_t mask = lead < 0x80 ? 0x7F : lead < 0xE0 ? 0x1F : lead < 0xF0 ? 0x0F : 0x07;
  char32_t cp = lead & mask;
  for (size_t k = 1; k < n; ++k) {
    cp = (cp << 6) | (static_cast<unsigned char>(s[pos + k]) & 0x3F);
  }
  return cp;
}

inline bool utf8_wide(std::string_view s, size_t pos) { return wide_codepoint(codepoint_at(s, pos)); }

/// 私有区码点由图标字体提供（界面图标都是这一段的单色图形，不是文字）。
inline bool icon_codepoint(char32_t cp) { return cp >= 0xE000 && cp <= 0xF8FF; }

inline size_t prev_codepoint(const std::string& t, size_t i) {
  if (i == 0) return 0;
  --i;
  while (i > 0 && (static_cast<unsigned char>(t[i]) & 0xC0) == 0x80) --i;
  return i;
}

inline size_t next_codepoint(const std::string& t, size_t i) {
  if (i >= t.size()) return t.size();
  const size_t n = utf8_len(static_cast<unsigned char>(t[i]));
  return i + n > t.size() ? t.size() : i + n;
}

inline size_t codepoint_count(const std::string& t, size_t begin, size_t end) {
  size_t n = 0;
  for (size_t i = begin; i < end; i += utf8_len(static_cast<unsigned char>(t[i]))) ++n;
  return n;
}

}  // namespace core
