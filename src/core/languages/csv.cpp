#include "core/languages/builtin.h"

namespace core {

// 分隔符由 CSV 扫描器按内容自动识别；.tsv/.tab 通常首行含制表符会被识别为 TSV 方言。
const LanguageDef& csv_language() {
  static const LanguageDef d{Lang::Csv, "CSV", {".csv", ".tsv", ".tab"}, {}, nullptr, nullptr};
  return d;
}

}  // namespace core
