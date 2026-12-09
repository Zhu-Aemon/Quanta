#include "platform/encoding.h"

#include <windows.h>

#include <vector>

namespace platform {
namespace {

/// Document 用 "GBK" 这个名字；Windows 的代码页名是 "GB18030"，其余同名。
/// 不认识的编码返回 0：宁可转换失败，也不能悄悄按系统默认代码页解释。
UINT codepage_of(const std::string& enc) {
  if (enc == "GBK" || enc == "GB18030") return 54936;  // GB18030
  if (enc == "UTF-8" || enc == "UTF8") return CP_UTF8;
  if (enc == "BIG5") return 950;
  if (enc == "SHIFT_JIS" || enc == "SJIS") return 932;
  if (enc == "EUC-KR") return 949;
  return 0;
}

int to_wide(UINT cp, const std::string& bytes, std::wstring& out) {
  // MB_ERR_INVALID_CHARS 只在部分代码页受支持；不支持时退回默认行为。
  int n = ::MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, bytes.data(),
                                static_cast<int>(bytes.size()), nullptr, 0);
  if (n <= 0 && ::GetLastError() == ERROR_INVALID_FLAGS)
    n = ::MultiByteToWideChar(cp, 0, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
  if (n <= 0) return 0;
  out.assign(static_cast<size_t>(n), L'\0');
  n = ::MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, bytes.data(),
                            static_cast<int>(bytes.size()), out.data(), n);
  if (n <= 0 && ::GetLastError() == ERROR_INVALID_FLAGS) {
    out.assign(out.size(), L'\0');
    n = ::MultiByteToWideChar(cp, 0, bytes.data(), static_cast<int>(bytes.size()), out.data(),
                              static_cast<int>(out.size()));
  }
  if (n <= 0) return 0;
  out.resize(static_cast<size_t>(n));
  return n;
}

}  // namespace

std::string iconv_to_utf8(const std::string& enc, const std::string& bytes) {
  if (bytes.empty()) return {};
  const UINT cp = codepage_of(enc);
  if (cp == 0) return {};
  std::wstring wide;
  if (to_wide(cp, bytes, wide) <= 0) return {};
  const int m = ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr,
                                      0, nullptr, nullptr);
  if (m <= 0) return {};
  std::string out(static_cast<size_t>(m), '\0');
  if (::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), m,
                            nullptr, nullptr) <= 0)
    return {};
  return out;
}

std::string iconv_from_utf8(const std::string& enc, const std::string& utf8) {
  if (utf8.empty()) return {};
  const UINT cp = codepage_of(enc);
  if (cp == 0) return {};
  std::wstring wide;
  if (to_wide(CP_UTF8, utf8, wide) <= 0) return {};
  const int m = ::WideCharToMultiByte(cp, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0,
                                      nullptr, nullptr);
  if (m <= 0) return {};
  std::string out(static_cast<size_t>(m), '\0');
  if (::WideCharToMultiByte(cp, 0, wide.data(), static_cast<int>(wide.size()), out.data(), m, nullptr,
                            nullptr) <= 0)
    return {};
  // WideCharToMultiByte 会把目标代码页表示不了的字符换成 '?' 且不报错；
  // 反向解码一次并逐字符比较，保证「返回空串 = 转换失败」的约定在 Windows 上也成立。
  std::wstring roundtrip;
  if (to_wide(cp, out, roundtrip) <= 0 || roundtrip != wide) return {};
  return out;
}

}  // namespace platform
