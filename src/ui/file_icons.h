#pragma once

#include <cctype>
#include <cstdint>
#include <string>

namespace ui {

struct IconStyle {
  const char* glyph;
  uint32_t color;
};

/// 只按扩展名挑一个图标和颜色，够用就行。文件树和标签栏共用。
inline IconStyle icon_for(const std::string& name) {
  const size_t dot = name.rfind('.');
  std::string ext;
  if (dot != std::string::npos) {
    ext = name.substr(dot + 1);
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  if (ext == "c" || ext == "cc" || ext == "cpp" || ext == "cxx" || ext == "h" || ext == "hh" ||
      ext == "hpp" || ext == "hxx")
    return {"\ue61e", 0x519ABA};
  if (ext == "py" || ext == "pyw") return {"\ue606", 0xFFBC03};
  if (ext == "js" || ext == "mjs" || ext == "cjs") return {"\ue74e", 0xCBCB41};
  if (ext == "ts" || ext == "tsx") return {"\ue628", 0x519ABA};
  if (ext == "json" || ext == "jsonc") return {"\ue60b", 0xCBCB41};
  if (ext == "md" || ext == "markdown") return {"\ue609", 0x519ABA};
  if (ext == "html" || ext == "htm") return {"\ue736", 0xE37933};
  if (ext == "css" || ext == "scss") return {"\ue749", 0x519ABA};
  if (ext == "sh" || ext == "bash" || ext == "zsh") return {"\ue795", 0x89E051};
  if (ext == "txt" || ext == "log") return {"\uf15c", 0x93A1A1};
  if (ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "gif" || ext == "svg" ||
      ext == "webp")
    return {"\uf1c5", 0xA074C4};
  if (ext == "cmake" || name == "CMakeLists.txt") return {"\ue61e", 0x93A1A1};
  return {"\uf15b", 0x839496};
}

}  // namespace ui
