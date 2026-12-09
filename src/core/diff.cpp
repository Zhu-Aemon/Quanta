#include "core/diff.h"

#include <algorithm>
#include <cstdint>

namespace core {
namespace {

constexpr size_t kMaxCells = 1000000;  // LCS 表上限：约 4MB，超出退化为按位置配对

struct Op {
  char kind = 'S';  // S/D/A
  int a = -1;
  int b = -1;
};

void emit_pair_rows(std::vector<DiffLine>& out, const std::vector<int>& dels,
                    const std::vector<int>& adds) {
  const size_t count = std::max(dels.size(), adds.size());
  for (size_t i = 0; i < count; ++i) {
    DiffLine line;
    const bool has_a = i < dels.size();
    const bool has_b = i < adds.size();
    if (has_a && has_b) {
      line.kind = DiffLineKind::Change;
    } else if (has_a) {
      line.kind = DiffLineKind::Del;
    } else {
      line.kind = DiffLineKind::Add;
    }
    if (has_a) line.a = dels[i];
    if (has_b) line.b = adds[i];
    out.push_back(line);
  }
}

}  // namespace

std::vector<DiffLine> line_diff(const std::vector<std::string>& old_lines,
                                const std::vector<std::string>& new_lines) {
  std::vector<DiffLine> out;
  const size_t na = old_lines.size();
  const size_t nb = new_lines.size();
  // 先剪掉完全相同的头尾；大文件的小改动通常只剩很小一段中间区。
  size_t head = 0;
  while (head < na && head < nb && old_lines[head] == new_lines[head]) ++head;
  size_t tail = 0;
  while (tail < na - head && tail < nb - head &&
         old_lines[na - 1 - tail] == new_lines[nb - 1 - tail])
    ++tail;
  for (size_t i = 0; i < head; ++i) {
    DiffLine line;
    line.kind = DiffLineKind::Same;
    line.a = static_cast<int>(i);
    line.b = static_cast<int>(i);
    out.push_back(line);
  }
  const size_t a0 = head;
  const size_t b0 = head;
  const size_t an = na - tail;
  const size_t bn = nb - tail;
  const size_t n = an - a0;
  const size_t m = bn - b0;

  if (n > 0 && m > 0 && n * m <= kMaxCells) {
    const size_t stride = m + 1;
    std::vector<uint32_t> dp((n + 1) * stride, 0);
    for (size_t i = n; i-- > 0;) {
      for (size_t j = m; j-- > 0;) {
        dp[i * stride + j] = old_lines[a0 + i] == new_lines[b0 + j]
                                 ? dp[(i + 1) * stride + (j + 1)] + 1
                                 : std::max(dp[(i + 1) * stride + j], dp[i * stride + (j + 1)]);
      }
    }
    size_t i = 0;
    size_t j = 0;
    std::vector<int> dels;
    std::vector<int> adds;
    const auto flush = [&] {
      if (dels.empty() && adds.empty()) return;
      emit_pair_rows(out, dels, adds);
      dels.clear();
      adds.clear();
    };
    while (i < n && j < m) {
      if (old_lines[a0 + i] == new_lines[b0 + j]) {
        flush();
        DiffLine line;
        line.kind = DiffLineKind::Same;
        line.a = static_cast<int>(a0 + i);
        line.b = static_cast<int>(b0 + j);
        out.push_back(line);
        ++i;
        ++j;
        continue;
      }
      if (dp[(i + 1) * stride + j] >= dp[i * stride + (j + 1)]) {
        dels.push_back(static_cast<int>(a0 + i));
        ++i;
      } else {
        adds.push_back(static_cast<int>(b0 + j));
        ++j;
      }
    }
    while (i < n) dels.push_back(static_cast<int>(a0 + i++));
    while (j < m) adds.push_back(static_cast<int>(b0 + j++));
    flush();
  } else {
    // 退化路径：按位置配对（只跳过头尾后剩余部分），语义仍可读且不爆内存。
    const size_t count = std::max(n, m);
    for (size_t i = 0; i < count; ++i) {
      DiffLine line;
      const bool has_a = i < n;
      const bool has_b = i < m;
      if (has_a && has_b) {
        line.kind = DiffLineKind::Change;
      } else if (has_a) {
        line.kind = DiffLineKind::Del;
      } else {
        line.kind = DiffLineKind::Add;
      }
      if (has_a) line.a = static_cast<int>(a0 + i);
      if (has_b) line.b = static_cast<int>(b0 + i);
      out.push_back(line);
    }
  }

  for (size_t i = 0; i < tail; ++i) {
    DiffLine line;
    line.kind = DiffLineKind::Same;
    line.a = static_cast<int>(na - tail + i);
    line.b = static_cast<int>(nb - tail + i);
    out.push_back(line);
  }
  return out;
}

}  // namespace core
