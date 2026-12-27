#include "core/languages/language.h"

#include <algorithm>
#include <cctype>

#include "core/languages/builtin.h"

namespace core {

const std::vector<const LanguageDef*>& all_languages() {
  // 顺序就是语言切换菜单的顺序；Plain Text 永远兜底，放最后。
  static const std::vector<const LanguageDef*> table{
      &cpp_language(),      &python_language(),  &javascript_language(), &json_language(),
      &csv_language(),      &shell_language(),   &cmake_language(),      &html_language(),
      &css_language(),      &markdown_language(), &plain_language(),
  };
  return table;
}

const LanguageDef* language_by_id(Lang id) {
  for (const LanguageDef* d : all_languages())
    if (d->id == id) return d;
  return nullptr;
}

const LanguageDef* language_by_path(const std::string& path) {
  const size_t slash = path.find_last_of("/\\");
  const std::string base = slash == std::string::npos ? path : path.substr(slash + 1);
  std::string lower = base;
  for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  for (const LanguageDef* d : all_languages()) {
    for (const char* f : d->filenames)
      if (lower == f) return d;
    for (const char* e : d->extensions) {
      const size_t n = std::char_traits<char>::length(e);
      if (lower.size() >= n && lower.compare(lower.size() - n, n, e) == 0) return d;
    }
  }
  return nullptr;
}

Lang lang_of(const std::string& path) {
  if (const LanguageDef* d = language_by_path(path)) return d->id;
  return Lang::Plain;
}

const char* language_name(Lang id) {
  if (const LanguageDef* d = language_by_id(id)) return d->name;
  return "Plain Text";
}

}  // namespace core
