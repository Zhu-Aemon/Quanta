#include "platform/encoding.h"

#include <windows.h>

#include <vector>

namespace platform {
namespace {

/// Document 用 "GBK" 这个名字；Windows 的代码页名是 "GB18030"，其余同名。
UINT codepage_of(const std::string& enc) {
  if (enc == "GBK" || enc == "GB18030") return 54936;  // GB18030
  if (enc == "UTF-8" || enc == "UTF8") return CP_UTF8;
  if (enc == "BIG5") return 950;
  if (enc == "SHIFT_JIS" || enc == "SJIS") return 932;
  if (enc == "EUC-KR") return 949;
  return CP_ACP;
}

}  // namespace

std::string iconv_to_utf8(const std::string& enc, const std::string& bytes) {
  if (bytes.empty()) return {};
  const UINT cp = codepage_of(enc);
  const int n = ::MultiByteToWideChar(cp, 0, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
  if (n <= 0) return {};
  std::wstring wide(static_cast<size_t>(n), L'\0');
  if (::MultiByteToWideChar(cp, 0, bytes.data(), static_cast<int>(bytes.size()), wide.data(), n) <= 0)
    return {};
  const int m = ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), n, nullptr, 0, nullptr, nullptr);
  if (m <= 0) return {};
  std::string out(static_cast<size_t>(m), '\0');
  if (::WideCharToMultiByte(CP_UTF8, 0, wide.data(), n, out.data(), m, nullptr, nullptr) <= 0) return {};
  return out;
}

std::string iconv_from_utf8(const std::string& enc, const std::string& utf8) {
  if (utf8.empty()) return {};
  const int n = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  if (n <= 0) return {};
  std::wstring wide(static_cast<size_t>(n), L'\0');
  if (::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), n) <= 0)
    return {};
  const UINT cp = codepage_of(enc);
  const int m = ::WideCharToMultiByte(cp, 0, wide.data(), n, nullptr, 0, nullptr, nullptr);
  if (m <= 0) return {};
  std::string out(static_cast<size_t>(m), '\0');
  if (::WideCharToMultiByte(cp, 0, wide.data(), n, out.data(), m, nullptr, nullptr) <= 0) return {};
  return out;
}

}  // namespace platform
