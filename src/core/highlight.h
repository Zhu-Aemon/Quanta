#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace core {

enum class Lang { Cpp, Python, Js, Json, Html, Css, Markdown, Shell, Plain, CMake, Csv };

enum class Tok : unsigned char {
  Plain,
  Keyword,
  Type,
  String,
  Comment,
  Number,
  Preproc,
  Function,
  // CSV 彩虹列：按字段列号轮换的 8 种颜色（映射到主题现有语法色板）。
  Csv0,
  Csv1,
  Csv2,
  Csv3,
  Csv4,
  Csv5,
  Csv6,
  Csv7,
};

/// 绝对偏移的着色片段，按 begin 升序。
struct Span {
  size_t begin;
  size_t end;
  Tok tok;
};

inline bool operator==(const Span& a, const Span& b) {
  return a.begin == b.begin && a.end == b.end && a.tok == b.tok;
}

Lang lang_of(const std::string& path);

/// 全量重新词法扫描。
void highlight(const std::string& text, Lang lang, std::vector<Span>& out);

/// 行首扫描状态。增量高亮靠它从任意行首接着扫；css_block 供样式表使用。
struct HighlightState {
  bool block_comment = false;
  bool template_string = false;  // JS 反引号模板串
  bool fence = false;            // Markdown ``` 代码块
  bool preproc = false;          // C/C++ 预处理续行
  bool css_block = false;
  bool markup_comment = false;   // HTML/XML 注释
  char triple = 0;               // Python 三引号字符
  bool line_head = true;
  // CSV 多行引号字段需要跨行携带列号与分隔符；普通文件保持默认值。
  bool csv_quoted = false;
  int csv_col = 0;
  char csv_delim = 0;
};

inline bool operator==(const HighlightState& a, const HighlightState& b) {
  return a.block_comment == b.block_comment && a.template_string == b.template_string &&
         a.fence == b.fence && a.preproc == b.preproc && a.css_block == b.css_block &&
         a.markup_comment == b.markup_comment && a.triple == b.triple &&
         a.line_head == b.line_head && a.csv_quoted == b.csv_quoted && a.csv_col == b.csv_col &&
         a.csv_delim == b.csv_delim;
}

/// 从 from（必须是行首）开始扫描；每到一个行首回调 on_line(offset, state)。
/// 回调返回 false 时停止（停止点必须是干净行首，由调用方判断）。
/// out 追加 [from, 停止点) 的片段；不会清空 out。
void highlight_from(const std::string& text, Lang lang, size_t from, HighlightState state,
                    std::vector<Span>& out,
                    const std::function<bool(size_t, const HighlightState&)>& on_line);

}  // namespace core
