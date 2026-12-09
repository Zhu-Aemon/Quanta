#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace core {

struct SearchHit {
  std::string path;
  std::string rel;
  int line = 0;  // 1 基
  int col = 0;   // 行内 UTF-8 字节列
  std::string text;
  size_t length = 0;                         // 匹配本身的 UTF-8 字节长度
  size_t preview_col = std::string::npos;    // 在 text 内的列；被预览裁掉时为 npos
  std::string matched;                       // 替换前用于校验内容是否已变化
  std::vector<std::string> groups;           // 正则完整匹配与捕获组；普通搜索为空
};

struct SearchResult {
  std::vector<SearchHit> hits;
  bool truncated = false;
  bool cancelled = false;
  std::string error;
};

struct SearchDocument {
  std::string path;
  std::string text;
};

struct SearchOptions {
  /// 默认不区分大小写：和 VS Code、和编辑器内查找栏（FindBar）保持一致。
  bool case_sensitive = false;
  bool whole_word = false;
  bool regex = false;
  /// 替换时按命中文本的大小写形态改写替换串（全大写/全小写/首字母大写）。
  bool preserve_case = false;
};

using SearchCancel = std::function<bool()>;
using SearchRoot = std::function<std::string(const std::string& path)>;

/// VS Code 风格 glob：`**` 跨目录、`*` 段内任意字符、`?` 段内单字符；
/// 模式里没有 `/` 时按文件名匹配（build 能命中 a/build）；
/// 末尾 `/` 表示只排除目录，`!` 前缀表示重新包含。路径分隔符统一按 `/` 处理。
bool glob_match(std::string_view pattern, std::string_view rel_path);

/// 按 settings.json 里的 search.exclude / files.exclude 规则判断路径是否排除。
bool path_excluded(std::string_view rel_path, bool is_dir,
                   const std::vector<std::string>& globs);

/// 「包含的文件」规则：非空时只有命中至少一条的路径才参与搜索，`!` 前缀表示重新排除，
/// 末尾 `/` 表示整棵子树（`src/` 等价于 `src/**`）。空列表表示不限制。
bool path_included(std::string_view rel_path, const std::vector<std::string>& globs);

/// 目录遍历也放在调用方指定的线程里；取消回调用于新查询作废旧任务。
std::vector<std::string> list_search_files(const std::vector<std::string>& roots,
                                           size_t file_budget = 5000,
                                           const SearchCancel& cancelled = {},
                                           const std::vector<std::string>& excludes = {},
                                           const std::vector<std::string>& includes = {});

/// 纯文件搜索：不读编辑器状态、不碰 UI，可在后台线程运行。
SearchResult search_files(const std::vector<std::string>& paths, const std::string& query,
                          const SearchRoot& root_for, size_t max_results = 200,
                          size_t preview_bytes = 120, const SearchCancel& cancelled = {},
                          const std::vector<SearchDocument>& documents = {},
                          const SearchOptions& options = {});

/// 返回常见指数回溯结构的说明；空串表示未发现这类静态风险。
std::string regex_safety_error(std::string_view pattern);

struct ReplaceResult {
  std::string text;
  size_t replacements = 0;
};

/// 正则替换展开：$0/$& 为完整匹配，$1/${1} 为捕获组，$$ 为字面美元符。
std::string expand_search_replacement(std::string_view replacement, const SearchHit& hit);

/// 按命中文本的大小写形态改写替换串：全大写 → 全大写，全小写 → 全小写，
/// 首字母大写 → 只把替换串的第一个字母大写。命中里没有 ASCII 字母时原样返回。
std::string apply_match_case(std::string_view replacement, std::string_view matched);

/// 单文档替换：重新校验每个命中，倒序修改并跳过过期或重叠范围。
ReplaceResult replace_search_hits(std::string text, const std::vector<SearchHit>& hits,
                                  std::string_view replacement, bool preserve_case = false);

}  // namespace core
