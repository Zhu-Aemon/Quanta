#pragma once

#include <string>
#include <vector>

namespace core {

enum class DiffLineKind { Same, Del, Add, Change };

/// 并排差异视图的一行：a/b 是对应源行下标（0 基），-1 表示该侧没有行。
struct DiffLine {
  DiffLineKind kind = DiffLineKind::Same;
  int a = -1;
  int b = -1;
};

/// 行级差分：先剪掉相同头尾，中间段用 LCS 对齐；把连续的删除/新增按顺序配成 Change。
/// 中间段过大（> 100 万格）时退化为按位置配对，保证时间/内存可控。
std::vector<DiffLine> line_diff(const std::vector<std::string>& old_lines,
                                const std::vector<std::string>& new_lines);

}  // namespace core
