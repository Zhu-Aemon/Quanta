#pragma once

#include <cctype>
#include <cstdint>
#include <string>

namespace ui {

struct IconStyle {
  const char* glyph;  // Nerd Font 码位（JetBrainsMono Nerd Font Mono 里都有）
  uint32_t color;
};

/// 文件树和标签栏共用：先按特殊文件名匹配（Makefile、Dockerfile…），再按扩展名。
/// 图标全部来自 Nerd Font，不额外带图片资源；加一种文件类型就是表里加一行。
inline IconStyle icon_for(const std::string& name) {
  struct Entry {
    const char* key;
    IconStyle style;
  };

  // 精确文件名，小写比较
  static const Entry kByName[] = {
      {"cmakelists.txt", {"\ue61e", 0x93A1A1}},
      {"makefile", {"\ue615", 0x6D8086}},
      {"gnumakefile", {"\ue615", 0x6D8086}},
      {"dockerfile", {"\ue7b0", 0x2496ED}},
      {".dockerignore", {"\ue7b0", 0x2496ED}},
      {".gitignore", {"\ue702", 0xF14C28}},
      {".gitattributes", {"\ue702", 0xF14C28}},
      {".gitmodules", {"\ue702", 0xF14C28}},
      {"package.json", {"\ue718", 0xCB3837}},
      {"package-lock.json", {"\ue718", 0xCB3837}},
      {"tsconfig.json", {"\ue628", 0x519ABA}},
      {"cargo.toml", {"\ue7a8", 0xDEA584}},
      {"cargo.lock", {"\ue7a8", 0xDEA584}},
      {"go.mod", {"\ue627", 0x00ADD8}},
      {"go.sum", {"\ue627", 0x00ADD8}},
      {"pyproject.toml", {"\ue606", 0xFFBC03}},
      {"setup.py", {"\ue606", 0xFFBC03}},
      {"requirements.txt", {"\ue606", 0xFFBC03}},
      {"cmakepresets.json", {"\ue61e", 0x93A1A1}},
      {".env", {"\ue615", 0xE3B341}},
      {".editorconfig", {"\ue615", 0x93A1A1}},
      {"license", {"\uf02d", 0x93A1A1}},
      {"license.md", {"\uf02d", 0x93A1A1}},
      {"copying", {"\uf02d", 0x93A1A1}},
      {"readme.md", {"\ue609", 0x519ABA}},
  };

  // 扩展名（不带点），小写
  static const Entry kByExt[] = {
      // 编程语言
      {"c", {"\ue61e", 0x519ABA}},
      {"cc", {"\ue61e", 0x519ABA}},
      {"cpp", {"\ue61e", 0x519ABA}},
      {"cxx", {"\ue61e", 0x519ABA}},
      {"h", {"\ue61e", 0x519ABA}},
      {"hh", {"\ue61e", 0x519ABA}},
      {"hpp", {"\ue61e", 0x519ABA}},
      {"hxx", {"\ue61e", 0x519ABA}},
      {"inl", {"\ue61e", 0x519ABA}},
      {"ipp", {"\ue61e", 0x519ABA}},
      {"m", {"\ue61e", 0x519ABA}},
      {"mm", {"\ue61e", 0x519ABA}},
      {"py", {"\ue606", 0xFFBC03}},
      {"pyw", {"\ue606", 0xFFBC03}},
      {"pyi", {"\ue606", 0xFFBC03}},
      {"ipynb", {"\ue606", 0xF3776A}},
      {"js", {"\ue74e", 0xCBCB41}},
      {"mjs", {"\ue74e", 0xCBCB41}},
      {"cjs", {"\ue74e", 0xCBCB41}},
      {"jsx", {"\ue7ba", 0x61DAFB}},
      {"ts", {"\ue628", 0x519ABA}},
      {"mts", {"\ue628", 0x519ABA}},
      {"cts", {"\ue628", 0x519ABA}},
      {"tsx", {"\ue7ba", 0x61DAFB}},
      {"java", {"\ue738", 0xE76F00}},
      {"kt", {"\ue634", 0xA97BFF}},
      {"kts", {"\ue634", 0xA97BFF}},
      {"go", {"\ue627", 0x00ADD8}},
      {"rs", {"\ue7a8", 0xDEA584}},
      {"rb", {"\ue739", 0xCC342D}},
      {"rake", {"\ue739", 0xCC342D}},
      {"php", {"\ue73d", 0x777BB4}},
      {"swift", {"\ue755", 0xF05138}},
      {"cs", {"\ue648", 0x68217A}},
      {"lua", {"\ue620", 0x51A0CF}},
      {"dart", {"\ue798", 0x0175C2}},
      {"r", {"\uf25d", 0x276DC3}},
      {"scala", {"\ue737", 0xC22D40}},
      {"ex", {"\ue62d", 0x6E4A7E}},
      {"exs", {"\ue62d", 0x6E4A7E}},
      {"hs", {"\ue777", 0x5D4F85}},
      {"clj", {"\ue768", 0x63B132}},
      {"cljs", {"\ue768", 0x63B132}},
      {"pl", {"\ue769", 0x0298C3}},
      // 脚本
      {"sh", {"\ue795", 0x89E051}},
      {"bash", {"\ue795", 0x89E051}},
      {"zsh", {"\ue795", 0x89E051}},
      {"fish", {"\ue795", 0x89E051}},
      {"bat", {"\ue70f", 0xCBCB41}},
      {"cmd", {"\ue70f", 0xCBCB41}},
      {"ps1", {"\ue795", 0x5391FE}},
      // 数据 / 配置
      {"json", {"\ue60b", 0xCBCB41}},
      {"jsonc", {"\ue60b", 0xCBCB41}},
      {"json5", {"\ue60b", 0xCBCB41}},
      {"yaml", {"\uf481", 0xCB171E}},
      {"yml", {"\uf481", 0xCB171E}},
      {"toml", {"\ue615", 0x93A1A1}},
      {"ini", {"\ue615", 0x93A1A1}},
      {"cfg", {"\ue615", 0x93A1A1}},
      {"conf", {"\ue615", 0x93A1A1}},
      {"cmake", {"\ue61e", 0x93A1A1}},
      {"gradle", {"\ue738", 0x02303A}},
      {"sql", {"\uf1c0", 0xE38C00}},
      {"csv", {"\uf1c3", 0x217346}},
      {"tsv", {"\uf1c3", 0x217346}},
      {"diff", {"\uf440", 0x89E051}},
      {"patch", {"\uf440", 0x89E051}},
      {"lock", {"\uf023", 0xE3B341}},
      // 标记 / 文档
      {"md", {"\ue609", 0x519ABA}},
      {"markdown", {"\ue609", 0x519ABA}},
      {"mdx", {"\ue609", 0x519ABA}},
      {"html", {"\ue736", 0xE37933}},
      {"htm", {"\ue736", 0xE37933}},
      {"xhtml", {"\ue736", 0xE37933}},
      {"xml", {"\uf121", 0xE37933}},
      {"svg", {"\uf121", 0xE37933}},
      {"vue", {"\ue6a0", 0x41B883}},
      {"svelte", {"\ue697", 0xFF3E00}},
      {"css", {"\ue749", 0x519ABA}},
      {"scss", {"\ue749", 0xCF649A}},
      {"sass", {"\ue749", 0xCF649A}},
      {"less", {"\ue749", 0xCF649A}},
      {"tex", {"\uf034", 0x3D6117}},
      {"txt", {"\uf15c", 0x93A1A1}},
      {"log", {"\uf15c", 0x93A1A1}},
      // 二进制 / 资源
      {"png", {"\uf1c5", 0xA074C4}},
      {"jpg", {"\uf1c5", 0xA074C4}},
      {"jpeg", {"\uf1c5", 0xA074C4}},
      {"gif", {"\uf1c5", 0xA074C4}},
      {"webp", {"\uf1c5", 0xA074C4}},
      {"bmp", {"\uf1c5", 0xA074C4}},
      {"ico", {"\uf1c5", 0xA074C4}},
      {"pdf", {"\uf1c1", 0xB30B00}},
      {"doc", {"\uf1c2", 0x2B579A}},
      {"docx", {"\uf1c2", 0x2B579A}},
      {"xls", {"\uf1c3", 0x217346}},
      {"xlsx", {"\uf1c3", 0x217346}},
      {"ppt", {"\uf1c4", 0xD24726}},
      {"pptx", {"\uf1c4", 0xD24726}},
      {"zip", {"\uf410", 0xAFB6BC}},
      {"tar", {"\uf410", 0xAFB6BC}},
      {"gz", {"\uf410", 0xAFB6BC}},
      {"xz", {"\uf410", 0xAFB6BC}},
      {"bz2", {"\uf410", 0xAFB6BC}},
      {"7z", {"\uf410", 0xAFB6BC}},
      {"rar", {"\uf410", 0xAFB6BC}},
  };

  std::string lower = name;
  for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

  for (const Entry& e : kByName)
    if (lower == e.key) return e.style;

  const size_t dot = lower.rfind('.');
  if (dot != std::string::npos) {
    const std::string ext = lower.substr(dot + 1);
    for (const Entry& e : kByExt)
      if (ext == e.key) return e.style;
  }
  return {"\uf15b", 0x839496};
}

}  // namespace ui
