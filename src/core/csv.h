#pragma once

#include <string>

namespace core {

/// 从 CSV/TSV 文本内容猜测分隔符：制表符、逗号、分号、竖线中取首行出现最多者。
/// 无法判断时返回 ','。
char detect_csv_delimiter(const std::string& text);

struct CsvEditResult {
  bool ok = true;
  bool changed = false;
  std::string text;
  std::string error;
};

/// Rainbow CSV 风格的列对齐：去掉字段两端多余空格，按列宽补空格（非最后一列额外补 1 个可读空格）；
/// 纯数字列按整数/小数部分分别对齐。双引号不成对时不做修改并返回错误。
CsvEditResult csv_align(const std::string& text, char delimiter);

/// Rainbow CSV 风格的缩回：去掉每个字段两端的空格，仅保留分隔符连接字段（不修改引号内内容）。
CsvEditResult csv_shrink(const std::string& text, char delimiter);

}  // namespace core
