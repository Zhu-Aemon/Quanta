#include "platform/path_alias.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

namespace platform {
namespace {

std::mutex g_mutex;
// 影子路径 → 真实路径（UTF-8、统一正斜杠、已规范化绝对路径）
std::vector<std::pair<std::string, std::string>> g_aliases;

bool ascii_only(std::string_view text) {
  for (const char ch : text)
    if (static_cast<unsigned char>(ch) >= 0x80) return false;
  return true;
}

char lower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

bool equals_ignore_case(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i)
    if (lower(a[i]) != lower(b[i])) return false;
  return true;
}

std::wstring widen(const std::string& utf8) {
  if (utf8.empty()) return {};
  const int n = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  if (n <= 0) return {};
  std::wstring wide(static_cast<size_t>(n), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), n);
  return wide;
}

std::string narrow(const std::wstring& wide) {
  if (wide.empty()) return {};
  const int n = ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr,
                                      0, nullptr, nullptr);
  if (n <= 0) return {};
  std::string utf8(static_cast<size_t>(n), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(), n,
                        nullptr, nullptr);
  return utf8;
}

std::string normalize(const std::string& path) {
  const std::wstring wide = widen(path);
  if (wide.empty()) return {};
  std::wstring buffer(1024, L'\0');
  DWORD n = ::GetFullPathNameW(wide.c_str(), static_cast<DWORD>(buffer.size()), buffer.data(), nullptr);
  if (n == 0) return path;
  if (n >= buffer.size()) {
    buffer.resize(n);
    n = ::GetFullPathNameW(wide.c_str(), static_cast<DWORD>(buffer.size()), buffer.data(), nullptr);
    if (n == 0) return path;
  }
  buffer.resize(n);
  std::string text = narrow(buffer);
  std::replace(text.begin(), text.end(), '\\', '/');
  return text;
}

std::string temp_dir() {
  wchar_t buffer[MAX_PATH * 2];
  const DWORD n = ::GetTempPathW(static_cast<DWORD>(std::size(buffer)), buffer);
  if (n == 0 || n >= std::size(buffer)) return {};
  std::string text = narrow(std::wstring(buffer, n));
  while (!text.empty() && (text.back() == '\\' || text.back() == '/')) text.pop_back();
  return text;
}

bool directory_exists(const std::string& path) {
  const DWORD attributes = ::GetFileAttributesW(widen(path).c_str());
  return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool create_directories(const std::string& path) {
  if (path.empty()) return false;
  std::wstring wide = widen(path);
  std::replace(wide.begin(), wide.end(), L'/', L'\\');
  for (size_t i = 1; i <= wide.size(); ++i) {
    if (i != wide.size() && wide[i] != L'\\') continue;
    const std::wstring part = wide.substr(0, i);
    if (part.size() <= 2) continue;  // "C:" 这类盘符本身已存在
    if (!::CreateDirectoryW(part.c_str(), nullptr) && ::GetLastError() != ERROR_ALREADY_EXISTS)
      return false;
  }
  return directory_exists(path);
}

/// 选一个确实可写的影子根：TEMP 可能被调用方改成不存在/不可写路径，逐级退回。
std::string alias_base_dir() {
  std::vector<std::string> candidates;
  const std::string tmp = temp_dir();
  if (!tmp.empty()) candidates.push_back(tmp);
  wchar_t local[MAX_PATH];
  const DWORD n = ::GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
  if (n > 0 && n < MAX_PATH) candidates.push_back(narrow(std::wstring(local, n)));
  wchar_t cwd[MAX_PATH];
  const DWORD cwd_len = ::GetCurrentDirectoryW(MAX_PATH, cwd);
  if (cwd_len > 0 && cwd_len < MAX_PATH) candidates.push_back(narrow(std::wstring(cwd, cwd_len)));
  candidates.push_back("C:/Windows/Temp");
  for (const std::string& parent : candidates) {
    if (parent.empty() || !directory_exists(parent)) {
      std::fprintf(stderr, "alias base 跳过候选（不存在）: %s\n", parent.c_str());
      continue;
    }
    const std::string candidate = parent + "/quanta-aliases";
    if (directory_exists(candidate) || create_directories(candidate)) return candidate;
    std::fprintf(stderr, "alias base 无法创建: %s（错误 %lu）\n", candidate.c_str(),
                 ::GetLastError());
  }
  return {};
}

/// 用 cmd 的 mklink /J 建 junction：不需要管理员权限，也兼容没开开发者模式的机器。
bool make_junction(const std::string& link, const std::string& target) {
  // 目标可能是超长路径：mklink 也认 \\?\ 前缀。
  std::wstring target_wide = widen(target);
  std::replace(target_wide.begin(), target_wide.end(), L'/', L'\\');
  if (target_wide.size() >= 240 && target_wide.rfind(L"\\\\?\\", 0) != 0) {
    if (target_wide.rfind(L"\\\\", 0) == 0)
      target_wide = L"\\\\?\\UNC\\" + target_wide.substr(2);
    else
      target_wide = L"\\\\?\\" + target_wide;
  }
  const std::wstring command = L"cmd.exe /d /s /c mklink /J \"" + widen(link) + L"\" \"" +
                               target_wide + L"\"";
  std::wstring mutable_command = command;
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (!::CreateProcessW(nullptr, mutable_command.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
    std::fprintf(stderr, "创建 junction 失败：启动 cmd 失败（错误 %lu）\n", ::GetLastError());
    return false;
  }
  const DWORD waited = ::WaitForSingleObject(pi.hProcess, 5000);
  ::CloseHandle(pi.hThread);
  ::CloseHandle(pi.hProcess);
  if (waited != WAIT_OBJECT_0) {
    std::fprintf(stderr, "创建 junction 超时：%s\n", link.c_str());
    return false;
  }
  if (!directory_exists(link)) {
    std::fprintf(stderr, "创建 junction 失败：mklink 没有生成 %s\n", link.c_str());
    return false;
  }
  return true;
}

}  // namespace

std::string ascii_alias_dir(const std::string& dir) {
  if (dir.empty()) return {};
  const std::string real = normalize(dir);
  if (real.empty()) return {};
  // 短 ASCII 路径不需要影子；非 ASCII 或超长路径才建 junction。
  if (ascii_only(real) && real.size() < 235) return {};
  std::lock_guard<std::mutex> lock(g_mutex);
  for (const auto& [alias, target] : g_aliases)
    if (equals_ignore_case(target, real)) return alias;

  const std::string base = alias_base_dir();
  if (base.empty()) {
    std::fprintf(stderr, "ASCII 影子路径失败：找不到可写的临时目录（%s）\n", dir.c_str());
    return {};
  }
  // 稳定命名：同一目录反复调试复用同一个 junction，进程重启也能继续用。
  size_t hash = 1469598103934665603ull;
  for (const char ch : real) hash = (hash ^ static_cast<unsigned char>(ch)) * 1099511628211ull;
  char suffix[32];
  std::snprintf(suffix, sizeof(suffix), "%016llx", static_cast<unsigned long long>(hash));
  const std::string alias = base + "/quanta-alias-" + suffix;
  if (!directory_exists(alias) && !make_junction(alias, real)) {
    std::fprintf(stderr, "无法为非 ASCII/超长目录创建 ASCII 影子路径: %s -> %s（临时根 %s）\n",
                 dir.c_str(), alias.c_str(), base.c_str());
    return {};
  }
  g_aliases.emplace_back(alias, real);
  return alias;
}

std::string alias_to_real(const std::string& path) {
  std::lock_guard<std::mutex> lock(g_mutex);
  for (const auto& [alias, real] : g_aliases) {
    if (!equals_ignore_case(path.substr(0, alias.size()), alias)) continue;
    if (path.size() > alias.size() && path[alias.size()] != '/' && path[alias.size()] != '\\')
      continue;
    return real + path.substr(alias.size());
  }
  return path;
}

}  // namespace platform
