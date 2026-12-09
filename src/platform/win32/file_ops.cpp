#include "platform/file_ops.h"

#include <windows.h>

#include <algorithm>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>

namespace platform {
namespace {

std::wstring widen_path(const std::string& utf8) { return core::io_path(utf8).native(); }

std::string narrow(const std::wstring& wide) {
  if (wide.empty()) return {};
  const int n = ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                      nullptr, 0, nullptr, nullptr);
  if (n <= 0) return {};
  std::string out(static_cast<size_t>(n), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), n,
                        nullptr, nullptr);
  return out;
}

}  // namespace

void replace_file(const std::string& temp, const std::string& target) {
  const DWORD flags = MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH;
  const std::wstring wide_temp = widen_path(temp);
  const std::wstring wide_target = widen_path(target);
  if (::MoveFileExW(wide_temp.c_str(), wide_target.c_str(), flags)) return;
  const DWORD error = ::GetLastError();
  throw std::runtime_error("系统替换文件失败: " + target +
                           "（错误 " + std::to_string(error) + "）");
}

void sync_file(const std::string& path) {
  const std::wstring wide = widen_path(path);
  HANDLE file = ::CreateFileW(wide.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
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

std::vector<core::DirEntry> list_dir(const std::string& path) {
  std::vector<core::DirEntry> out;
  std::wstring pattern = core::io_path(path).native();
  if (pattern.empty()) return out;
  // 不要对 \\?\ 路径再做 lexically_normal（libstdc++ 会把它掰坏）。
  if (pattern.back() != L'\\' && pattern.back() != L'/') pattern += L'\\';
  pattern += L'*';
  WIN32_FIND_DATAW data{};
  HANDLE find = ::FindFirstFileW(pattern.c_str(), &data);
  if (find == INVALID_HANDLE_VALUE) return out;
  do {
    const std::wstring name(data.cFileName);
    if (name == L"." || name == L"..") continue;
    core::DirEntry entry;
    entry.name = narrow(name);
    entry.dir = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (!entry.name.empty()) out.push_back(std::move(entry));
  } while (::FindNextFileW(find, &data));
  ::FindClose(find);
  return out;
}

bool remove_tree(const std::string& path) {
  std::error_code ec;
  if (!std::filesystem::exists(core::io_path(path), ec)) return true;
  bool ok = true;
  for (const core::DirEntry& entry : list_dir(path)) {
    const std::string child = core::join_path(path, entry.name);
    std::wstring wide = widen_path(child);
    if (entry.dir) {
      const DWORD attributes = ::GetFileAttributesW(wide.c_str());
      // junction/符号链接只删链接本身，不能跟进去删目标内容。
      if (attributes != INVALID_FILE_ATTRIBUTES &&
          (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        if (!::RemoveDirectoryW(wide.c_str())) ok = false;
      } else if (!remove_tree(child)) {
        ok = false;
      }
    } else {
      const DWORD attributes = ::GetFileAttributesW(wide.c_str());
      if (attributes != INVALID_FILE_ATTRIBUTES &&
          (attributes & FILE_ATTRIBUTE_READONLY) != 0) {
        ::SetFileAttributesW(wide.c_str(), attributes & ~FILE_ATTRIBUTE_READONLY);
      }
      if (!::DeleteFileW(wide.c_str())) ok = false;
    }
  }
  if (!ok) return false;
  const std::wstring wide = widen_path(path);
  if (::RemoveDirectoryW(wide.c_str())) return true;
  return ::GetLastError() == ERROR_FILE_NOT_FOUND || ::GetLastError() == ERROR_PATH_NOT_FOUND;
}

bool copy_tree(const std::string& source, const std::string& target) {
  std::error_code ec;
  const DWORD attributes = ::GetFileAttributesW(widen_path(source).c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES) return false;
  if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
    return ::CopyFileW(widen_path(source).c_str(), widen_path(target).c_str(), FALSE) != 0;
  }
  if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return false;  // 不跟随 junction 防止递归
  std::filesystem::create_directories(core::io_path(target), ec);
  std::error_code dir_ec;
  if (!std::filesystem::is_directory(core::io_path(target), dir_ec)) return false;
  for (const core::DirEntry& entry : list_dir(source)) {
    if (!copy_tree(core::join_path(source, entry.name), core::join_path(target, entry.name)))
      return false;
  }
  return true;
}

}  // namespace platform
