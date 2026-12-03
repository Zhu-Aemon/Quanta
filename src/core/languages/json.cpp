#include "core/languages/builtin.h"

namespace core {
namespace {
const std::unordered_set<std::string_view> kKeywords{"true", "false", "null"};
}  // namespace

const LanguageDef& json_language() {
  static const LanguageDef d{Lang::Json, "JSON", {".json", ".jsonc", ".json5"}, {}, &kKeywords, nullptr};
  return d;
}

}  // namespace core
