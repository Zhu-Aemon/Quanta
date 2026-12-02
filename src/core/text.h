#pragma once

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

inline bool utf8_wide(unsigned char lead) { return lead >= 0x80; }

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
