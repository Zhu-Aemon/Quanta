#pragma once

#include <cctype>
#include <cstdint>
#include <string>

namespace ui {

struct IconStyle {
  const char* glyph;  // 图标字体码位（assets/fonts/QuantaIcons.ttf，Bootstrap Icons 子集）
  uint32_t color;
};

/// 文件树和标签栏共用：先按特殊文件名匹配（Makefile、Dockerfile…），再按扩展名。
/// 图标全部来自图标字体（Bootstrap Icons 子集，MIT），不额外带图片资源；加一种文件类型就是表里加一行。
inline IconStyle icon_for(const std::string& name) {
  struct Entry {
    const char* key;
    IconStyle style;
  };

  // 精确文件名，小写比较
  static const Entry kByName[] = {
      {"cmakelists.txt", {"\uf362", 0x93A1A1}},
      {"makefile", {"\uf5c3", 0x6D8086}},
      {"gnumakefile", {"\uf5c3", 0x6D8086}},
      {"dockerfile", {"\uf1c8", 0x2496ED}},
      {".dockerignore", {"\uf1c8", 0x2496ED}},
      {".gitignore", {"\uf69d", 0xF14C28}},
      {".gitattributes", {"\uf69d", 0xF14C28}},
      {".gitmodules", {"\uf69d", 0xF14C28}},
      {"package.json", {"\uf791", 0xCB3837}},
      {"package-lock.json", {"\uf791", 0xCB3837}},
      {"tsconfig.json", {"\uf362", 0x519ABA}},
      {"cargo.toml", {"\uf362", 0xDEA584}},
      {"cargo.lock", {"\uf362", 0xDEA584}},
      {"go.mod", {"\uf362", 0x00ADD8}},
      {"go.sum", {"\uf362", 0x00ADD8}},
      {"pyproject.toml", {"\uf75c", 0xFFBC03}},
      {"setup.py", {"\uf75c", 0xFFBC03}},
      {"requirements.txt", {"\uf75c", 0xFFBC03}},
      {"cmakepresets.json", {"\uf362", 0x93A1A1}},
      {".env", {"\uf3e5", 0xE3B341}},
      {".editorconfig", {"\uf3e5", 0x93A1A1}},
      {"license", {"\uf38b", 0x93A1A1}},
      {"license.md", {"\uf38b", 0x93A1A1}},
      {"copying", {"\uf38b", 0x93A1A1}},
      {"readme.md", {"\uf750", 0x519ABA}},
  };

  // 扩展名（不带点），小写
  static const Entry kByExt[] = {
      // 编程语言
      {"c", {"\uf362", 0x519ABA}},
      {"cc", {"\uf362", 0x519ABA}},
      {"cpp", {"\uf362", 0x519ABA}},
      {"cxx", {"\uf362", 0x519ABA}},
      {"h", {"\uf362", 0x519ABA}},
      {"hh", {"\uf362", 0x519ABA}},
      {"hpp", {"\uf362", 0x519ABA}},
      {"hxx", {"\uf362", 0x519ABA}},
      {"inl", {"\uf362", 0x519ABA}},
      {"ipp", {"\uf362", 0x519ABA}},
      {"m", {"\uf362", 0x519ABA}},
      {"mm", {"\uf362", 0x519ABA}},
      {"py", {"\uf75c", 0xFFBC03}},
      {"pyw", {"\uf75c", 0xFFBC03}},
      {"pyi", {"\uf75c", 0xFFBC03}},
      {"ipynb", {"\uf362", 0xF3776A}},
      {"js", {"\uf74c", 0xCBCB41}},
      {"mjs", {"\uf74c", 0xCBCB41}},
      {"cjs", {"\uf74c", 0xCBCB41}},
      {"jsx", {"\uf74d", 0x61DAFB}},
      {"ts", {"\uf764", 0x519ABA}},
      {"mts", {"\uf764", 0x519ABA}},
      {"cts", {"\uf764", 0x519ABA}},
      {"tsx", {"\uf764", 0x61DAFB}},
      {"java", {"\uf74a", 0xE76F00}},
      {"kt", {"\uf362", 0xA97BFF}},
      {"kts", {"\uf362", 0xA97BFF}},
      {"go", {"\uf362", 0x00ADD8}},
      {"rs", {"\uf362", 0xDEA584}},
      {"rb", {"\uf75e", 0xCC342D}},
      {"rake", {"\uf75e", 0xCC342D}},
      {"php", {"\uf757", 0x777BB4}},
      {"swift", {"\uf362", 0xF05138}},
      {"cs", {"\uf741", 0x68217A}},
      {"lua", {"\uf362", 0x51A0CF}},
      {"dart", {"\uf362", 0x0175C2}},
      {"r", {"\uf362", 0x276DC3}},
      {"scala", {"\uf362", 0xC22D40}},
      {"ex", {"\uf362", 0x6E4A7E}},
      {"exs", {"\uf362", 0x6E4A7E}},
      {"hs", {"\uf362", 0x5D4F85}},
      {"clj", {"\uf362", 0x63B132}},
      {"cljs", {"\uf362", 0x63B132}},
      {"pl", {"\uf362", 0x0298C3}},
      // 脚本
      {"sh", {"\uf761", 0x89E051}},
      {"bash", {"\uf761", 0x89E051}},
      {"zsh", {"\uf761", 0x89E051}},
      {"fish", {"\uf761", 0x89E051}},
      {"bat", {"\uf5c3", 0xCBCB41}},
      {"cmd", {"\uf5c3", 0xCBCB41}},
      {"ps1", {"\uf5c3", 0x5391FE}},
      // 数据 / 配置
      {"json", {"\uf791", 0xCBCB41}},
      {"jsonc", {"\uf791", 0xCBCB41}},
      {"json5", {"\uf791", 0xCBCB41}},
      {"yaml", {"\uf76c", 0xCB171E}},
      {"yml", {"\uf76c", 0xCB171E}},
      {"toml", {"\uf3e5", 0x93A1A1}},
      {"ini", {"\uf3e5", 0x93A1A1}},
      {"cfg", {"\uf3e5", 0x93A1A1}},
      {"conf", {"\uf3e5", 0x93A1A1}},
      {"cmake", {"\uf362", 0x93A1A1}},
      {"gradle", {"\uf362", 0x02303A}},
      {"sql", {"\uf7f5", 0xE38C00}},
      {"csv", {"\uf743", 0x217346}},
      {"tsv", {"\uf743", 0x217346}},
      {"diff", {"\uf364", 0x89E051}},
      {"patch", {"\uf364", 0x89E051}},
      {"lock", {"\uf47b", 0xE3B341}},
      // 标记 / 文档
      {"md", {"\uf750", 0x519ABA}},
      {"markdown", {"\uf750", 0x519ABA}},
      {"mdx", {"\uf751", 0x519ABA}},
      {"html", {"\uf749", 0xE37933}},
      {"htm", {"\uf749", 0xE37933}},
      {"xhtml", {"\uf749", 0xE37933}},
      {"xml", {"\uf76b", 0xE37933}},
      {"svg", {"\uf762", 0xE37933}},
      {"vue", {"\uf362", 0x41B883}},
      {"svelte", {"\uf362", 0xFF3E00}},
      {"css", {"\uf742", 0x519ABA}},
      {"scss", {"\uf760", 0xCF649A}},
      {"sass", {"\uf75f", 0xCF649A}},
      {"less", {"\uf742", 0xCF649A}},
      {"tex", {"\uf38b", 0x3D6117}},
      {"txt", {"\uf38b", 0x93A1A1}},
      {"log", {"\uf38b", 0x93A1A1}},
      // 二进制 / 资源
      {"png", {"\uf36d", 0xA074C4}},
      {"jpg", {"\uf36d", 0xA074C4}},
      {"jpeg", {"\uf36d", 0xA074C4}},
      {"gif", {"\uf36d", 0xA074C4}},
      {"webp", {"\uf36d", 0xA074C4}},
      {"bmp", {"\uf36d", 0xA074C4}},
      {"ico", {"\uf36d", 0xA074C4}},
      {"pdf", {"\uf63e", 0xB30B00}},
      {"doc", {"\uf744", 0x2B579A}},
      {"docx", {"\uf745", 0x2B579A}},
      {"xls", {"\uf76a", 0x217346}},
      {"xlsx", {"\uf76a", 0x217346}},
      {"ppt", {"\uf75a", 0xD24726}},
      {"pptx", {"\uf75a", 0xD24726}},
      {"zip", {"\uf391", 0xAFB6BC}},
      {"tar", {"\uf391", 0xAFB6BC}},
      {"gz", {"\uf391", 0xAFB6BC}},
      {"xz", {"\uf391", 0xAFB6BC}},
      {"bz2", {"\uf391", 0xAFB6BC}},
      {"7z", {"\uf391", 0xAFB6BC}},
      {"rar", {"\uf391", 0xAFB6BC}},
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
  return {"\uf392", 0x839496};
}

}  // namespace ui
