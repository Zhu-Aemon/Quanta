#include "core/languages/builtin.h"

namespace core {
const LanguageDef& plain_language() {
  static const LanguageDef d{Lang::Plain, "Plain Text", {".txt", ".log"}, {}, nullptr, nullptr};
  return d;
}

}  // namespace core
