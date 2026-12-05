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

std::vector<std::string> list_search_files(const std::vector<std::string>& roots,
                                           size_t file_budget,
                                           const SearchCancel& cancelled) {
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
        if (kSkip.count(from_path(entry.path().filename())) != 0)
          it.disable_recursion_pending();
        continue;
      }
      if (!entry.is_regular_file(ec)) continue;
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

ReplaceResult replace_search_hits(std::string text, const std::vector<SearchHit>& hits,
                                  std::string_view replacement) {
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
    result.text.replace(edit.begin, edit.end - edit.begin, expanded);
    ++result.replacements;
    previous_begin = edit.begin;
    previous_end = edit.end;
  }
  return result;
}

}  // namespace core
