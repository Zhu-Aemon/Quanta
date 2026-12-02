#pragma once

#include <string>
#include <vector>

namespace ui {

/// 一条内置代码片段：输入 prefix 后按 Tab 展开成 body。
struct Snippet {
  std::string prefix;
  std::string body;
};

/// 按扩展名取片段表，未知扩展名返回空表。
const std::vector<Snippet>& snippets_for(const std::string& ext);

/// 展开片段正文：制表符按 indent 换成空格，去掉 ${1:默认值} 这类占位标记。
/// caret_offset 返回 $0 落点在展开结果里的字节偏移。
std::string expand_snippet(const std::string& body, int indent, size_t* caret_offset);

}  // namespace ui
