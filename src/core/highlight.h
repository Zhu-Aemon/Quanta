#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace core {

enum class Lang { Cpp, Python, Js, Json, Html, Css, Markdown, Shell, Plain };

enum class Tok : unsigned char {
  Plain,
  Keyword,
  Type,
  String,
  Comment,
  Number,
  Preproc,
  Function,
};

/// 绝对偏移的着色片段，按 begin 升序。
struct Span {
  size_t begin;
  size_t end;
  Tok tok;
};

Lang lang_of(const std::string& path);

/// 全量重新词法扫描。M0 阶段每次编辑整篇重扫：几十万字符是毫秒级，不做增量。
void highlight(const std::string& text, Lang lang, std::vector<Span>& out);

}  // namespace core
