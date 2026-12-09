#include "platform/file_ops.h"

#include <windows.h>

#include <stdexcept>
#include <string>

namespace platform {
namespace {

std::wstring widen(const std::string& utf8) {
  if (utf8.empty()) return {};
  const int n = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(),
                                      static_cast<int>(utf8.size()), nullptr, 0);
  std::wstring out(static_cast<size_t>(n), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                        out.data(), n);
  return out;
}

}  // namespace

void replace_file(const std::string& temp, const std::string& target) {
  const DWORD flags = MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH;
  if (::MoveFileExW(widen(temp).c_str(), widen(target).c_str(), flags)) return;
  const DWORD error = ::GetLastError();
  throw std::runtime_error("系统替换文件失败: " + target +
                           "（错误 " + std::to_string(error) + "）");
}

void sync_file(const std::string& path) {
  HANDLE file = ::CreateFileW(widen(path).c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                              nullptr);
  if (file == INVALID_HANDLE_VALUE)
    throw std::runtime_error("打开文件做持久化失败: " + path + "（错误 " +
                             std::to_string(::GetLastError()) + "）");
  if (!::FlushFileBuffers(file)) {
    const DWORD error = ::GetLastError();
    ::CloseHandle(file);
    throw std::runtime_error("刷盘失败: " + path + "（错误 " + std::to_string(error) + "）");
  }
  ::CloseHandle(file);
}

}  // namespace platform
