#include "core/search.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <regex>
#include <system_error>
#include <thread>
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
    size_t left = budget;
    // 自己 BFS：目录枚举走平台注入实现，Windows 长路径/\\?\ 也能递归。
    std::vector<std::string> pending{root};
    while (!pending.empty() && left > 0) {
      if (cancelled && cancelled()) break;
      const std::string dir = std::move(pending.back());
      pending.pop_back();
      for (const core::DirEntry& entry : core::list_dir(dir)) {
        if (cancelled && cancelled()) break;
        const std::string child = core::join_path(dir, entry.name);
        const std::string rel = relative_name(to_path(child), base);
        if (entry.dir) {
          if (kSkip.count(entry.name) != 0 || path_excluded(rel, true, excludes)) continue;
          pending.push_back(child);
          continue;
        }
        if (path_excluded(rel, false, excludes)) continue;
        // 包含规则只过滤文件，不剪枝目录：命中的文件可能在任意深度的子目录里。
        if (!path_included(rel, includes)) continue;
        out.push_back(child);
        --left;
      }
    }
  }
  std::sort(out.begin(), out.end());
  return out;
}

namespace {

bool identifier_byte(unsigned char c) {
  // 非 ASCII 按词字符保守处理，避免全词匹配从中文词语中间截一段。
  return c >= 0x80 || std::isalnum(c) != 0 || c == '_';
}

unsigned char ascii_lower(unsigned char c) {
  return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
}

bool word_boundary_ok(std::string_view line, size_t at, size_t len) {
  const bool left = at > 0 && identifier_byte(static_cast<unsigned char>(line[at - 1]));
  const bool right = at + len < line.size() &&
                     identifier_byte(static_cast<unsigned char>(line[at + len]));
  return !left && !right;
}

size_t find_literal(std::string_view line, std::string_view query, std::string_view lower_query,
                    bool case_sensitive, bool whole_word, size_t from, size_t& match_length) {
  const size_t m = query.size();
  if (m == 0 || from + m > line.size()) return std::string_view::npos;
  if (case_sensitive) {
    if (!whole_word) {
      const size_t hit = line.find(query, from);
      if (hit != std::string_view::npos) match_length = m;
      return hit;
    }
    for (size_t at = from; at + m <= line.size();) {
      const size_t hit = line.find(query, at);
      if (hit == std::string_view::npos) return hit;
      if (word_boundary_ok(line, hit, m)) {
        match_length = m;
        return hit;
      }
      at = hit + 1;
    }
    return std::string_view::npos;
  }
  // 忽略大小写只折叠 ASCII，不破坏 UTF-8 字节序列；先比对首字节再展开，
  // 命中稀疏时能省掉大部分内层循环。
  const unsigned char first = static_cast<unsigned char>(lower_query[0]);
  const size_t n = line.size();
  for (size_t at = from; at + m <= n; ++at) {
    if (ascii_lower(static_cast<unsigned char>(line[at])) != first) continue;
    size_t i = 1;
    for (; i < m; ++i) {
      if (ascii_lower(static_cast<unsigned char>(line[at + i])) !=
          static_cast<unsigned char>(lower_query[i]))
        break;
    }
    if (i != m) continue;
    if (whole_word && !word_boundary_ok(line, at, m)) continue;
    match_length = m;
    return at;
  }
  return std::string_view::npos;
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
  std::string expression;
  auto flags = std::regex_constants::ECMAScript;
  if (options.regex) {
    result.error = regex_safety_error(query);
    if (!result.error.empty()) return result;
    expression = options.whole_word ? "\\b(?:" + query + ")\\b" : query;
    if (!options.case_sensitive) flags |= std::regex_constants::icase;
    try {
      std::regex probe(expression, flags);
      (void)probe;
    } catch (const std::regex_error& error) {
      result.error = error.what();
      return result;
    }
  }
  std::string lower_query;
  if (!options.regex && !options.case_sensitive) {
    lower_query = query;
    for (char& ch : lower_query)
      ch = static_cast<char>(ascii_lower(static_cast<unsigned char>(ch)));
  }
  std::unordered_map<std::string, const SearchDocument*> memory_documents;
  for (const SearchDocument& document : documents) memory_documents[document.path] = &document;
  // 相对路径按文件只算一次：以前每行都做一次 filesystem::relative，是主要热点之一。
  std::vector<std::string> rels(paths.size());
  for (size_t i = 0; i < paths.size(); ++i) {
    if (root_for) {
      const std::string root = root_for(paths[i]);
      if (!root.empty()) {
        std::error_code ec;
        std::string rel =
            from_path(std::filesystem::relative(to_path(paths[i]), to_path(root), ec));
        if (!ec && !rel.empty()) {
          rels[i] = std::move(rel);
          continue;
        }
      }
    }
    rels[i] = paths[i];
  }

  unsigned hw = std::thread::hardware_concurrency();
  if (hw == 0) hw = 1;
  const size_t workers =
      std::min<size_t>({paths.size(), static_cast<size_t>(hw), static_cast<size_t>(8)});
  std::vector<std::vector<SearchHit>> per_file(paths.size());
  std::atomic<size_t> next_index{0};
  std::atomic<bool> was_cancelled{false};
  const auto is_cancelled = [&] {
    if (was_cancelled.load(std::memory_order_relaxed)) return true;
    if (cancelled && cancelled()) {
      was_cancelled.store(true, std::memory_order_relaxed);
      return true;
    }
    return false;
  };
  const auto worker = [&] {
    std::optional<std::regex> pattern;
    if (options.regex) {
      try {
        pattern.emplace(expression, flags);
      } catch (const std::regex_error&) {
        was_cancelled.store(true, std::memory_order_relaxed);
        return;
      }
    }
    std::string content;
    for (;;) {
      if (is_cancelled()) return;
      const size_t index = next_index.fetch_add(1, std::memory_order_relaxed);
      if (index >= paths.size()) return;
      const std::string& path = paths[index];
      std::vector<SearchHit>& out = per_file[index];
      const char* data = nullptr;
      size_t size = 0;
      if (const auto it = memory_documents.find(path); it != memory_documents.end()) {
        data = it->second->text.data();
        size = it->second->text.size();
      } else {
        std::ifstream file(io_path(path), std::ios::binary);
        if (!file) continue;
        file.seekg(0, std::ios::end);
        const std::streamoff length = file.tellg();
        if (length <= 0) continue;
        file.seekg(0, std::ios::beg);
        content.resize(static_cast<size_t>(length));
        if (!file.read(content.data(), static_cast<std::streamsize>(length))) {
          const std::streamoff got = file.gcount();
          content.resize(static_cast<size_t>(std::max<std::streamoff>(0, got)));
        }
        if (content.empty()) continue;
        if (std::memchr(content.data(), '\0', std::min<size_t>(1024, content.size())) != nullptr)
          continue;
        data = content.data();
        size = content.size();
      }
      if (size == 0) continue;
      const std::string& rel = rels[index];
      int row = 0;
      size_t pos = 0;
      while (pos < size) {
        const char* nl = static_cast<const char*>(std::memchr(data + pos, '\n', size - pos));
        const size_t line_end = nl ? static_cast<size_t>(nl - data) : size;
        ++row;
        if ((row & 63) == 0 && is_cancelled()) return;
        const std::string_view line(data + pos, line_end - pos);
        std::string shown;
        size_t trimmed = 0;
        bool preview_ready = false;
        const auto prepare_preview = [&] {
          if (preview_ready) return;
          preview_ready = true;
          size_t preview_end = std::min(preview_bytes, line.size());
          // 预览按字节限量，但边界必须退回码点起点，不能向界面传半个 UTF-8 字符。
          while (preview_end > 0 && preview_end < line.size() &&
                 (static_cast<unsigned char>(line[preview_end]) & 0xC0) == 0x80)
            --preview_end;
          shown.assign(line.data(), preview_end);
          const size_t lead = shown.find_first_not_of(" \t");
          if (lead != std::string::npos && lead > 0) shown.erase(0, lead);
          trimmed = lead == std::string::npos ? 0 : lead;
        };
        const auto push_hit = [&](size_t hit, size_t match_length, std::vector<std::string> groups) {
          prepare_preview();
          SearchHit item{path, rel, row, static_cast<int>(hit), shown, match_length,
                         std::string::npos, std::string(line.substr(hit, match_length)),
                         std::move(groups)};
          if (match_length > 0 && hit >= trimmed && hit + match_length <= trimmed + shown.size())
            item.preview_col = hit - trimmed;
          out.push_back(std::move(item));
        };
        if (pattern) {
          // 用 sregex_iterator 一次扫整行：避免子区间查找在 libc++ 上把 match_prev_avail 误当行首。
          const char* begin = data + pos;
          const char* end = data + line_end;
          for (std::regex_iterator<const char*> it(begin, end, *pattern), finish;
               it != finish && out.size() < max_results; ++it) {
            const auto& match = *it;
            std::vector<std::string> groups;
            groups.reserve(match.size());
            for (const auto& group : match) groups.push_back(group.str());
            push_hit(static_cast<size_t>(match.position()), static_cast<size_t>(match.length()),
                     std::move(groups));
          }
        } else {
          size_t from = 0;
          while (from <= line.size() && out.size() < max_results) {
            size_t match_length = 0;
            const size_t hit = find_literal(line, query, lower_query, options.case_sensitive,
                                            options.whole_word, from, match_length);
            if (hit == std::string_view::npos) break;
            push_hit(hit, match_length, {});
            if (match_length == 0) {
              if (hit >= line.size()) break;
              from = hit + 1;
            } else {
              from = hit + match_length;
            }
          }
        }
        if (line_end >= size) break;
        pos = line_end + 1;
      }
    }
  };
  if (workers <= 1) {
    worker();
  } else {
    std::vector<std::thread> pool;
    pool.reserve(workers - 1);
    for (size_t i = 0; i + 1 < workers; ++i) pool.emplace_back(worker);
    worker();
    for (std::thread& thread : pool) thread.join();
  }
  if (was_cancelled.load(std::memory_order_relaxed)) {
    result.cancelled = true;
    return result;
  }
  result.hits.reserve(std::min(max_results, paths.size()));
  for (std::vector<SearchHit>& file_hits : per_file) {
    for (SearchHit& hit : file_hits) {
      if (result.hits.size() >= max_results) break;
      result.hits.push_back(std::move(hit));
    }
    if (result.hits.size() >= max_results) break;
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
