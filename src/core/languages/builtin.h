#pragma once

#include "core/languages/language.h"

namespace core {

/// 内置语言工厂。加语言：这里声明一个，写 languages/<名字>.cpp，再到 languages.cpp 登记。
const LanguageDef& cpp_language();
const LanguageDef& python_language();
const LanguageDef& javascript_language();
const LanguageDef& json_language();
const LanguageDef& csv_language();
const LanguageDef& shell_language();
const LanguageDef& cmake_language();
/// CMake 内置补全词表（命令 + 常用变量）。
const std::vector<std::string_view>& cmake_completion_words();
const LanguageDef& html_language();
const LanguageDef& css_language();
const LanguageDef& markdown_language();
const LanguageDef& plain_language();

}  // namespace core
