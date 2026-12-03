#pragma once

#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "core/highlight.h"

namespace core {

/// 一门语言的静态描述：认得哪些扩展名、关键字和类型词表。
/// 新增一门前端语言（扫描方式和已有语言同族，比如 Rust/Go/Java）
/// 只需要：languages/builtin.h 声明一个工厂 → 新建 languages/<名字>.cpp → languages.cpp 里登记一行，
/// highlight.cpp 的扫描器不用动。新的“族”（标记语言、样式表…）才需要在 highlight.cpp 加扫描分支。
struct LanguageDef {
  Lang id;
  const char* name;                                    // 状态栏、语言切换菜单里显示
  std::vector<const char*> extensions;                 // 小写、带点：{".cpp", ".h"}
  std::vector<const char*> filenames;                  // 精确文件名：{"CMakeLists.txt"}
  const std::unordered_set<std::string_view>* keywords;  // 关键字
  const std::unordered_set<std::string_view>* types;     // 内置类型，可为 nullptr
};

/// 全部已注册语言，顺序即语言切换菜单顺序。
const std::vector<const LanguageDef*>& all_languages();

/// 按 Lang 取定义；未注册返回 nullptr。
const LanguageDef* language_by_id(Lang id);

/// 按路径猜语言（看扩展名和文件名）；认不出返回 nullptr。
const LanguageDef* language_by_path(const std::string& path);

/// 语言在界面上的名字（"C++"、"Plain Text"）。
const char* language_name(Lang id);

}  // namespace core
