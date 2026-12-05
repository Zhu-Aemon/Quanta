#pragma once

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>

#include <string>
#include <vector>

namespace platform {

/// Explorer 的 HDROP 使用原生 UTF-16；枚举与打开分开，避免窗口过程里混入路径编码转换。
inline std::vector<std::wstring> query_dropped_files(HDROP drop) {
  std::vector<std::wstring> out;
  if (!drop) return out;
  const UINT count = ::DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
  out.reserve(count);
  for (UINT i = 0; i < count; ++i) {
    const UINT length = ::DragQueryFileW(drop, i, nullptr, 0);
    if (length == 0) continue;
    std::wstring path(length, L'\0');
    if (::DragQueryFileW(drop, i, path.data(), length + 1) == length) out.push_back(std::move(path));
  }
  return out;
}

}  // namespace platform
