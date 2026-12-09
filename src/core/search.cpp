#include "core/search.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <regex>
#include <sstream>
#include <system_error>
#include <unordered_map>
#include <unordered_set>

#include "core/file.h"

namespace core {

namespace {

std::string_view trim_ascii(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r'))
    text.remove_suffix(1);
  return text;
}

std::string_view basename_of(std::string_view path) {
  const size_t slash = path.find_last_of('/');
  return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

/// 递归回溯匹配；`**` 可以吞掉 `/`，`*` 和 `?` 只在同一段内匹配。
/// 多个 `**` 会带来指数回溯，用 (模式位置, 文本位置) 的记忆表压到多项式。
bool glob_match_impl(std::string_view pattern, std::string_view text, size_t pi, size_t ti,
                     std::vector<unsigned char>& memo) {
  const size_t stride = text.size() + 1;
  const auto remember = [&memo, pi, ti, stride](bool value) {
    memo[pi * stride + ti] = value ? 2 : 1;
    return value;
  };
  if (memo[pi * stride + ti] != 0) return memo[pi * stride + ti] == 2;
  while (pi < pattern.size()) {
    const char c = pattern[pi];
    if (c == '*') {
      const bool crossing = pi + 1 < pattern.size() && pattern[pi + 1] == '*';
      const size_t next = pi + (crossing ? 2 : 1);
      if (crossing) {
        // "**/" 允许一个目录段都不吃，`**/build` 才能命中根目录的 build。
        if (next < pattern.size() && pattern[next] == '/' &&
            glob_match_impl(pattern, text, next + 1, ti, memo))
          return remember(true);
        for (size_t k = ti;; ++k) {
          if (glob_match_impl(pattern, text, next, k, memo)) return remember(true);
          if (k >= text.size()) break;
        }
        return remember(false);
      }
      for (size_t k = ti;; ++k) {
        if (glob_match_impl(pattern, text, next, k, memo)) return remember(true);
        if (k >= text.size() || text[k] == '/') break;
      }
      return remember(false);
    }
    if (ti >= text.size()) return remember(false);
    if (c == '?') {
      if (text[ti] == '/') return remember(false);
    } else if (c != text[ti]) {
      return remember(false);
    }
    ++pi;
    ++ti;
  }
  return remember(ti == text.size());
}

std::string relative_name(const std::filesystem::path& full, const std::filesystem::path& base) {
  std::error_code ec;
  std::filesystem::path rel = full.lexically_relative(base);
  if (rel.empty()) return from_path(full.filename());
  std::string text = from_path(rel);
  if (text.rfind("..", 0) == 0) return from_path(full.filename());
  return text;
}

}  // namespace

bool glob_match(std::string_view pattern, std::string_view rel_path) {
  if (pattern.empty()) return false;
  if (pattern.rfind("./", 0) == 0) pattern.remove_prefix(2);
  if (!pattern.empty() && pattern.front() == '/') pattern.remove_prefix(1);
  if (pattern.empty()) return false;
  std::string normalized(rel_path);
  std::replace(normalized.begin(), normalized.end(), '\\', '/');
  while (!normalized.empty() && normalized.front() == '/') normalized.erase(0, 1);
  const std::string_view path = normalized;
  const std::string_view text =
      pattern.find('/') == std::string_view::npos ? basename_of(path) : path;
  // 只写名字（build、*.log）时对任意层的同名文件/目录生效，和 VS Code 的直觉一致。
  if (pattern.size() > 1024 || text.size() > 8192) return false;  // 异常模式不排除任何文件
  std::vector<unsigned char> memo((pattern.size() + 1) * (text.size() + 1), 0);
  return glob_match_impl(pattern, text, 0, 0, memo);
}

bool path_excluded(std::string_view rel_path, bool is_dir,
                   const std::vector<std::string>& globs) {
  bool excluded = false;
  for (const std::string& raw : globs) {
    std::string_view pattern = trim_ascii(raw);
    if (pattern.empty()) continue;
    bool negate = false;
    if (pattern.front() == '!') {
      negate = true;
      pattern.remove_prefix(1);
    }
    bool dir_only = false;
    if (!pattern.empty() && pattern.back() == '/') {
      dir_only = true;
      pattern.remove_suffix(1);
    }
    if (pattern.empty() || (dir_only && !is_dir)) continue;
    if (glob_match(pattern, rel_path)) excluded = !negate;
  }
  return excluded;
}

bool path_included(std::string_view rel_path, const std::vector<std::string>& globs) {
  bool included = globs.empty();
  for (const std::string& raw : globs) {
    std::string_view pattern = trim_ascii(raw);
    if (pattern.empty()) continue;
    bool negate = false;
    if (pattern.front() == '!') {
      negate = true;
      pattern.remove_prefix(1);
    }
    // 末尾斜杠表示整棵子树：用户写 `src/` 是想搜这个目录下的所有文件。
    std::string subtree;
    if (!pattern.empty() && pattern.back() == '/') {
      subtree.assign(pattern);
      subtree += "**";
      pattern = subtree;
    }
    if (pattern.empty()) continue;
    if (glob_match(pattern, rel_path)) included = !negate;
  }
  return included;
}

std::vector<std::string> list_search_files(const std::vector<std::string>& roots,
                                           size_t file_budget,
                                           const SearchCancel& cancelled,
                                           const std::vector<std::string>& excludes,
                                           const std::vector<std::string>& includes) {
  namespace fs = std::filesystem;
  static const std::unordered_set<std::string> kSkip{
      "node_modules", "__pycache__", ".git", ".svn", ".hg", ".cache", "venv", ".venv"};
  std::vector<std::string> out;
  std::error_code ec;
  std::vector<std::string> actual_roots = roots;
  if (actual_roots.empty()) actual_roots.push_back(from_path(fs::current_path(ec)));
  if (actual_roots.empty()) return out;
  const size_t budget = file_budget / actual_roots.size();
  for (const std::string& root : actual_roots) {
    if (cancelled && cancelled()) break;
    // 用绝对根算相对路径：目录遍历返回的 entry 路径形态随调用方传参变化。
    std::error_code root_ec;
    const std::filesystem::path root_abs = std::filesystem::absolute(to_path(root), root_ec);
    const std::filesystem::path base = root_ec ? to_path(root) : root_abs;
    fs::recursive_directory_iterator it(to_path(root), fs::directory_options::skip_permission_denied,
                                        ec),
        end;
    size_t left = budget;
    for (; it != end && left > 0; it.increment(ec)) {
      if (cancelled && cancelled()) break;
      if (ec) {
        ec.clear();
        continue;
      }
      const fs::directory_entry& entry = *it;
      if (entry.is_directory(ec)) {
        const std::string rel = relative_name(entry.path(), base);
        if (kSkip.count(from_path(entry.path().filename())) != 0 ||
            path_excluded(rel, true, excludes))
          it.disable_recursion_pending();
        continue;
      }
      if (!entry.is_regular_file(ec)) continue;
      const std::string rel_name = relative_name(entry.path(), base);
      if (path_excluded(rel_name, false, excludes)) continue;
      // 包含规则只过滤文件，不剪枝目录：命中的文件可能在任意深度的子目录里。
      if (!path_included(rel_name, includes)) continue;
      out.push_back(from_path(entry.path()));
      --left;
    }
    ec.clear();
  }
  std::sort(out.begin(), out.end());
  return out;
}

namespace {

bool identifier_byte(unsigned char c) {
  // 非 ASCII 按词字符保守处理，避免全词匹配从中文词语中间截一段。
  return c >= 0x80 || std::isalnum(c) != 0 || c == '_';
}

size_t find_hit(const std::string& line, const std::string& query,
                const SearchOptions& options, const std::regex* pattern,
                size_t from, size_t& match_length, std::vector<std::string>& groups) {
  groups.clear();
  if (pattern) {
    std::smatch match;
    auto flags = std::regex_constants::match_default;
    // 子区间不是新行：^ 和词边界必须参考前一个字符，不能每次从头误判。
    if (from > 0) flags |= std::regex_constants::match_prev_avail;
    if (!std::regex_search(line.cbegin() + static_cast<std::ptrdiff_t>(from), line.cend(), match,
                           *pattern, flags))
      return std::string::npos;
    match_length = static_cast<size_t>(match.length());
    groups.reserve(match.size());
    for (const auto& group : match) groups.push_back(group.str());
    return from + static_cast<size_t>(match.position());
  }
  if (options.case_sensitive && !options.whole_word) {
    const size_t hit = line.find(query, from);
    if (hit != std::string::npos) match_length = query.size();
    return hit;
  }
  for (size_t at = from; at + query.size() <= line.size(); ++at) {
    bool equal = true;
    for (size_t i = 0; i < query.size(); ++i) {
      unsigned char a = static_cast<unsigned char>(line[at + i]);
      unsigned char b = static_cast<unsigned char>(query[i]);
      // 与查找框一致：忽略大小写只折叠 ASCII，不破坏 UTF-8 字节序列。
      if (!options.case_sensitive) {
        a = static_cast<unsigned char>(std::tolower(a));
        b = static_cast<unsigned char>(std::tolower(b));
      }
      if (a != b) {
        equal = false;
        break;
      }
    }
    if (!equal) continue;
    if (!options.whole_word) {
      match_length = query.size();
      return at;
    }
    const bool left = at > 0 && identifier_byte(static_cast<unsigned char>(line[at - 1]));
    const bool right = at + query.size() < line.size() &&
                       identifier_byte(static_cast<unsigned char>(line[at + query.size()]));
    if (!left && !right) {
      match_length = query.size();
      return at;
    }
  }
  return std::string::npos;
}

}  // namespace

std::string regex_safety_error(std::string_view pattern) {
  struct Group {
    bool variable_repeat = false;
    bool literal_prefix = true;
    std::string prefix;
    std::vector<std::string> branches;
  };
  std::vector<Group> groups;
  Group root;
  const auto unbounded = [&pattern](size_t at) {
    if (at >= pattern.size()) return false;
    if (pattern[at] == '*' || pattern[at] == '+') return true;
    if (pattern[at] != '{') return false;
    const size_t close = pattern.find('}', at + 1);
    if (close == std::string_view::npos) return false;
    const size_t comma = pattern.find(',', at + 1);
    if (comma == std::string_view::npos || comma >= close) return false;
    if (comma + 1 == close) return true;
    for (size_t i = comma + 1; i < close; ++i)
      if (pattern[i] < '0' || pattern[i] > '9') return false;
    return false;
  };
  const auto variable = [&pattern](size_t at) {
    if (at >= pattern.size()) return false;
    if (pattern[at] == '*' || pattern[at] == '+' || pattern[at] == '?') return true;
    if (pattern[at] != '{') return false;
    const size_t close = pattern.find('}', at + 1);
    if (close == std::string_view::npos) return false;
    const size_t comma = pattern.find(',', at + 1);
    return comma != std::string_view::npos && comma < close;
  };
  const auto finish_branch = [](Group& group) {
    if (group.literal_prefix && !group.prefix.empty()) group.branches.push_back(group.prefix);
    group.literal_prefix = true;
    group.prefix.clear();
  };
  bool escaped = false;
  bool in_class = false;
  for (size_t i = 0; i < pattern.size(); ++i) {
    const char ch = pattern[i];
    if (escaped) {
      escaped = false;
      continue;
    }
    if (ch == '\\') {
      escaped = true;
      continue;
    }
    if (in_class) {
      if (ch == ']') in_class = false;
      continue;
    }
    if (ch == '[') {
      in_class = true;
      continue;
    }
    Group& current = groups.empty() ? root : groups.back();
    if (ch == '(') {
      groups.push_back(Group{});
      continue;
    }
    if (ch == ')' && !groups.empty()) {
      Group child = std::move(groups.back());
      groups.pop_back();
      finish_branch(child);
      if (unbounded(i + 1)) {
        if (child.variable_repeat)
          return "嵌套可变重复可能导致指数级回溯，请简化表达式";
        for (size_t a = 0; a < child.branches.size(); ++a)
          for (size_t b = a + 1; b < child.branches.size(); ++b) {
            const std::string& left = child.branches[a];
            const std::string& right = child.branches[b];
            if (left.rfind(right, 0) == 0 || right.rfind(left, 0) == 0)
              return "可重叠分支的无限重复可能导致指数级回溯，请简化表达式";
          }
      }
      Group& parent = groups.empty() ? root : groups.back();
      parent.variable_repeat = parent.variable_repeat || child.variable_repeat;
      parent.literal_prefix = false;
      parent.prefix.clear();
      continue;
    }
    if (ch == '|') {
      finish_branch(current);
      continue;
    }
    if (ch == '?' && i > 0 && pattern[i - 1] == '(') {
      current.literal_prefix = false;
      current.prefix.clear();
      continue;
    }
    if (ch == ':' && i > 1 && pattern[i - 1] == '?' && pattern[i - 2] == '(') continue;
    if (variable(i)) {
      current.variable_repeat = true;
      current.literal_prefix = false;
      current.prefix.clear();
      continue;
    }
    if (ch == '.' || ch == '^' || ch == '$') {
      current.literal_prefix = false;
      current.prefix.clear();
      continue;
    }
    if (current.literal_prefix) current.prefix.push_back(ch);
  }
  return {};
}

SearchResult search_files(const std::vector<std::string>& paths, const std::string& query,
                          const SearchRoot& root_for, size_t max_results,
                          size_t preview_bytes, const SearchCancel& cancelled,
                          const std::vector<SearchDocument>& documents,
                          const SearchOptions& options) {
  SearchResult result;
  if (query.empty() || max_results == 0) return result;
  std::optional<std::regex> pattern;
  if (options.regex) {
    result.error = regex_safety_error(query);
    if (!result.error.empty()) return result;
    const std::string expression = options.whole_word ? "\\b(?:" + query + ")\\b" : query;
    auto flags = std::regex_constants::ECMAScript;
    if (!options.case_sensitive) flags |= std::regex_constants::icase;
    try {
      pattern.emplace(expression, flags);
    } catch (const std::regex_error& error) {
      result.error = error.what();
      return result;
    }
  }
  std::unordered_map<std::string, const SearchDocument*> memory_documents;
  for (const SearchDocument& document : documents) memory_documents[document.path] = &document;
  result.hits.reserve(std::min(max_results, paths.size()));
  for (const std::string& path : paths) {
    if (cancelled && cancelled()) {
      result.cancelled = true;
      return result;
    }
    if (result.hits.size() >= max_results) break;
    std::ifstream file;
    std::istringstream memory;
    std::istream* input = nullptr;
    if (const auto document = memory_documents.find(path); document != memory_documents.end()) {
      memory.str(document->second->text);
      input = &memory;
    } else {
      file.open(to_path(path), std::ios::binary);
      if (!file) continue;
      char probe[1024];
      file.read(probe, sizeof(probe));
      if (std::memchr(probe, '\0', static_cast<size_t>(file.gcount())) != nullptr) continue;
      file.clear();
      file.seekg(0);
      input = &file;
    }
    std::string line;
    int row = 0;
    while (std::getline(*input, line)) {
      ++row;
      if ((row & 63) == 0 && cancelled && cancelled()) {
        result.cancelled = true;
        return result;
      }
      size_t preview_end = std::min(preview_bytes, line.size());
      // 预览按字节限量，但边界必须退回码点起点，不能向界面传半个 UTF-8 字符。
      while (preview_end > 0 && preview_end < line.size() &&
             (static_cast<unsigned char>(line[preview_end]) & 0xC0) == 0x80)
        --preview_end;
      std::string shown = line.substr(0, preview_end);
      const size_t lead = shown.find_first_not_of(" \t");
      if (lead != std::string::npos && lead > 0) shown.erase(0, lead);
      std::error_code ec;
      const std::string root = root_for ? root_for(path) : std::string();
      std::string rel = root.empty()
                            ? path
                            : from_path(std::filesystem::relative(to_path(path), to_path(root), ec));
      if (ec || rel.empty()) rel = path;
      size_t from = 0;
      while (from <= line.size() && result.hits.size() < max_results) {
        size_t match_length = 0;
        std::vector<std::string> groups;
        const size_t hit = find_hit(line, query, options, pattern ? &*pattern : nullptr, from,
                                    match_length, groups);
        if (hit == std::string::npos) break;
        SearchHit item{path, rel, row, static_cast<int>(hit), shown, match_length,
                       std::string::npos, line.substr(hit, match_length), std::move(groups)};
        const size_t trimmed = lead == std::string::npos ? 0 : lead;
        if (match_length > 0 && hit >= trimmed &&
            hit + match_length <= trimmed + shown.size())
          item.preview_col = hit - trimmed;
        result.hits.push_back(std::move(item));
        if (match_length == 0) {
          // x*、^|$ 可以匹配空串；每轮至少前进一个字节，且行尾只接受一次。
          if (hit >= line.size()) break;
          from = hit + 1;
        } else {
          from = hit + match_length;
        }
      }
    }
  }
  result.truncated = result.hits.size() >= max_results;
  return result;
}

std::string expand_search_replacement(std::string_view replacement, const SearchHit& hit) {
  if (hit.groups.empty()) return std::string(replacement);
  std::string out;
  for (size_t i = 0; i < replacement.size();) {
    if (replacement[i] == '\\' && i + 1 < replacement.size()) {
      const char escaped = replacement[i + 1];
      if (escaped == 'n' || escaped == 'r' || escaped == 't' || escaped == '\\' ||
          escaped == '$') {
        out.push_back(escaped == 'n' ? '\n'
                      : escaped == 'r' ? '\r'
                      : escaped == 't' ? '\t' : escaped);
        i += 2;
        continue;
      }
      out.push_back('\\');
      out.push_back(escaped);
      i += 2;
      continue;
    }
    if (replacement[i] != '$' || i + 1 >= replacement.size()) {
      out.push_back(replacement[i++]);
      continue;
    }
    if (replacement[i + 1] == '$') {
      out.push_back('$');
      i += 2;
      continue;
    }
    if (replacement[i + 1] == '&') {
      out += hit.groups[0];
      i += 2;
      continue;
    }
    size_t cursor = i + 1;
    size_t index = 0;
    bool braced = false;
    if (replacement[cursor] == '{') {
      braced = true;
      ++cursor;
    }
    const size_t digits = cursor;
    while (cursor < replacement.size() && replacement[cursor] >= '0' &&
           replacement[cursor] <= '9') {
      index = index * 10 + static_cast<size_t>(replacement[cursor] - '0');
      ++cursor;
    }
    if (cursor == digits || (braced && (cursor >= replacement.size() || replacement[cursor] != '}'))) {
      out.push_back('$');
      ++i;
      continue;
    }
    if (index < hit.groups.size()) out += hit.groups[index];
    i = braced ? cursor + 1 : cursor;
  }
  return out;
}

std::string apply_match_case(std::string_view replacement, std::string_view matched) {
  bool has_alpha = false;
  bool all_upper = true;
  bool all_lower = true;
  bool first_upper = true;
  bool rest_lower = true;
  bool seen_alpha = false;
  for (const char raw : matched) {
    const unsigned char c = static_cast<unsigned char>(raw);
    if (!std::isalpha(c)) continue;
    has_alpha = true;
    const bool upper = std::isupper(c) != 0;
    if (!upper) all_upper = false;
    if (upper) all_lower = false;
    if (!seen_alpha) {
      seen_alpha = true;
      first_upper = upper;
    } else if (upper) {
      rest_lower = false;
    }
  }
  if (!has_alpha) return std::string(replacement);
  std::string out(replacement);
  if (all_upper) {
    for (char& ch : out) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
  } else if (all_lower) {
    for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  } else if (first_upper && rest_lower) {
    for (char& ch : out) {
      if (std::isalpha(static_cast<unsigned char>(ch))) {
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        break;
      }
    }
  }
  return out;
}

ReplaceResult replace_search_hits(std::string text, const std::vector<SearchHit>& hits,
                                  std::string_view replacement, bool preserve_case) {
  std::vector<size_t> line_begin{0};
  for (size_t i = 0; i < text.size(); ++i)
    if (text[i] == '\n') line_begin.push_back(i + 1);
  struct Edit {
    size_t begin;
    size_t end;
    const SearchHit* hit;
  };
  std::vector<Edit> edits;
  for (const SearchHit& hit : hits) {
    if (hit.line <= 0 || static_cast<size_t>(hit.line) > line_begin.size() || hit.col < 0 ||
        hit.length != hit.matched.size())
      continue;
    const size_t begin = line_begin[static_cast<size_t>(hit.line - 1)] +
                         static_cast<size_t>(hit.col);
    if (begin > text.size() || hit.length > text.size() - begin) continue;
    if (std::string_view(text).substr(begin, hit.length) != hit.matched) continue;
    edits.push_back(Edit{begin, begin + hit.length, &hit});
  }
  std::sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) {
    if (a.begin != b.begin) return a.begin > b.begin;
    return a.end > b.end;
  });
  ReplaceResult result{std::move(text), 0};
  size_t previous_begin = std::string::npos;
  size_t previous_end = std::string::npos;
  for (const Edit& edit : edits) {
    if (edit.begin == previous_begin && edit.end == previous_end) continue;
    if (previous_begin != std::string::npos && edit.end > previous_begin) continue;
    const std::string expanded = expand_search_replacement(replacement, *edit.hit);
    const std::string with =
        preserve_case ? apply_match_case(expanded, edit.hit->matched) : expanded;
    result.text.replace(edit.begin, edit.end - edit.begin, with);
    ++result.replacements;
    previous_begin = edit.begin;
    previous_end = edit.end;
  }
  return result;
}

}  // namespace core
