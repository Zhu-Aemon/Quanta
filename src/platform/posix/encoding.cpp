#include "platform/posix/encoding.h"

#include <cerrno>
#include <iconv.h>

#include <vector>

namespace platform {
namespace {

std::string convert(const char* to, const char* from, const std::string& in) {
  iconv_t cd = iconv_open(to, from);
  if (cd == reinterpret_cast<iconv_t>(-1)) return {};
  std::string out;
  std::vector<char> buf(8192);
  char* src = const_cast<char*>(in.data());
  size_t left = in.size();
  while (left > 0) {
    char* dst = buf.data();
    size_t room = buf.size();
    const size_t rc = iconv(cd, &src, &left, &dst, &room);
    out.append(buf.data(), buf.size() - room);
    if (rc == static_cast<size_t>(-1)) {
      if (errno == E2BIG) continue;  // 输出缓冲满了，接着倒
      iconv_close(cd);
      return {};
    }
  }
  // 收尾：可能有未输出的移位状态
  char* dst = buf.data();
  size_t room = buf.size();
  const size_t rc = iconv(cd, nullptr, nullptr, &dst, &room);
  if (rc != static_cast<size_t>(-1)) out.append(buf.data(), buf.size() - room);
  iconv_close(cd);
  return out;
}

}  // namespace

std::string iconv_to_utf8(const std::string& enc, const std::string& bytes) {
  return convert("UTF-8", enc.c_str(), bytes);
}

std::string iconv_from_utf8(const std::string& enc, const std::string& utf8) {
  return convert(enc.c_str(), "UTF-8", utf8);
}

}  // namespace platform
