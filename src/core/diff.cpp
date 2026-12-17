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

/// Myers O((N+M)D)：大文件只有少量改动时（比如 5000 行里加一段）比 N*M 的 LCS 表省得多，
/// 也不会因为表超上限就退化成整篇错位配对。超过 D 上限返回 false，调用方再走兜底。
constexpr int kMyersMaxD = 1500;

bool myers_rows(const std::vector<std::string>& a, size_t a0, size_t an,
                const std::vector<std::string>& b, size_t b0, size_t bn,
                std::vector<DiffLine>& out) {
  const int n = static_cast<int>(an - a0);
  const int m = static_cast<int>(bn - b0);
  const int max_d = std::min(kMyersMaxD, n + m);
  const int offset = max_d + 1;
  std::vector<int> v(static_cast<size_t>(2 * offset + 1), 0);
  std::vector<std::vector<int>> trace;
  int found = -1;
  for (int d = 0; d <= max_d && found < 0; ++d) {
    for (int k = -d; k <= d; k += 2) {
      int x = 0;
      if (k == -d || (k != d && v[offset + k - 1] < v[offset + k + 1]))
        x = v[offset + k + 1];
      else
        x = v[offset + k - 1] + 1;
      int y = x - k;
      while (x < n && y < m && a[a0 + static_cast<size_t>(x)] == b[b0 + static_cast<size_t>(y)]) {
        ++x;
        ++y;
      }
      v[offset + k] = x;
      if (x >= n && y >= m) {
        found = d;
        break;
      }
    }
    // 存当前 d 的 [-d, d] 切片供回溯
    std::vector<int> slice(static_cast<size_t>(2 * d + 1));
    for (int k = -d; k <= d; ++k) slice[static_cast<size_t>(k + d)] = v[offset + k];
    trace.push_back(std::move(slice));
  }
  if (found < 0) return false;
  struct Op {
    char kind;  // 'S' same / 'D' del(a) / 'A' add(b)
    int a;
    int b;
  };
  std::vector<Op> ops;
  int x = n;
  int y = m;
  for (int d = found; d > 0; --d) {
    const std::vector<int> prev = trace[static_cast<size_t>(d - 1)];
    const auto at = [&](int k) {
      const int idx = k + (d - 1);
      return idx >= 0 && idx < static_cast<int>(prev.size()) ? prev[static_cast<size_t>(idx)]
                                                              : -1000000;
    };
    const int k = x - y;
    int prev_k = 0;
    if (k == -d || (k != d && at(k - 1) < at(k + 1)))
      prev_k = k + 1;
    else
      prev_k = k - 1;
    const int prev_x = at(prev_k);
    const int prev_y = prev_x - prev_k;
    while (x > prev_x && y > prev_y) {
      --x;
      --y;
      ops.push_back({'S', static_cast<int>(a0) + x, static_cast<int>(b0) + y});
    }
    if (x == prev_x) {
      // 从上方插入一行 b
      ops.push_back({'A', -1, static_cast<int>(b0) + prev_y});
    } else {
      // 从左侧删除一行 a
      ops.push_back({'D', static_cast<int>(a0) + prev_x, -1});
    }
    x = prev_x;
    y = prev_y;
  }
  while (x > 0 && y > 0) {
    --x;
    --y;
    ops.push_back({'S', static_cast<int>(a0) + x, static_cast<int>(b0) + y});
  }
  std::reverse(ops.begin(), ops.end());
  std::vector<int> dels;
  std::vector<int> adds;
  const auto flush = [&] {
    if (dels.empty() && adds.empty()) return;
    emit_pair_rows(out, dels, adds);
    dels.clear();
    adds.clear();
  };
  for (const Op& op : ops) {
    if (op.kind == 'S') {
      flush();
      DiffLine line;
      line.kind = DiffLineKind::Same;
      line.a = op.a;
      line.b = op.b;
      out.push_back(line);
    } else if (op.kind == 'D') {
      dels.push_back(op.a);
    } else {
      adds.push_back(op.b);
    }
  }
  flush();
  return true;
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

  if (n > 0 && m > 0 && n * m > kMaxCells) {
    if (myers_rows(old_lines, a0, an, new_lines, b0, bn, out)) {
      for (size_t i = 0; i < tail; ++i) {
        DiffLine line;
        line.kind = DiffLineKind::Same;
        line.a = static_cast<int>(na - tail + i);
        line.b = static_cast<int>(nb - tail + i);
        out.push_back(line);
      }
      return out;
    }
  }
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
