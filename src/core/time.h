#pragma once

#include <ctime>

namespace core {

/// `localtime_r` 的跨平台替身：MSVC/UCRT 只有 `localtime_s`，参数顺序还反过来。
/// 返回是否成功（时间戳越界时两者都会失败）。
inline bool localtime_of(std::time_t when, std::tm& out) {
#ifdef _WIN32
  return localtime_s(&out, &when) == 0;
#else
  return localtime_r(&when, &out) != nullptr;
#endif
}

}  // namespace core
