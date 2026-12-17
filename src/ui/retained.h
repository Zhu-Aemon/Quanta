#pragma once

#include <bit>
#include <cstdint>
#include <string_view>

namespace ui {

/// 极简 FNV-1a 混合与版本号工具：子控件自报版本号，供工作区按区做 O(1) 脏检查，
/// 避免在 Workspace 中手工枚举并同步各视图私有状态。
inline uint64_t rev_mix(uint64_t h, uint64_t v) {
  h ^= v;
  h *= 1099511628211ull;
  return h;
}

inline uint64_t rev_mix_double(uint64_t h, double v) {
  if (v == 0.0) v = 0.0;  // 规整 -0.0，保证静止状态比特一致
  return rev_mix(h, std::bit_cast<uint64_t>(v));
}

inline uint64_t rev_mix_str(uint64_t h, std::string_view s) {
  h = rev_mix(h, static_cast<uint64_t>(s.size()));
  for (unsigned char ch : s) h = rev_mix(h, ch);
  return h;
}

}  // namespace ui
