#pragma once

#include <string>

namespace platform {

/// 用系统 iconv 把字节串从 enc 转成 UTF-8；转换失败返回空串。
std::string iconv_to_utf8(const std::string& enc, const std::string& bytes);
/// 反向：把 UTF-8 文本转成 enc 编码的字节串；失败返回空串。
std::string iconv_from_utf8(const std::string& enc, const std::string& utf8);

}  // namespace platform
