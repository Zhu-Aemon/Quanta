#include "core/csv.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "core/text.h"

namespace core {
namespace {

struct Line {
  std::string content;
  std::string eol;  // "\n" / "\r\n" / ""
};

std::vector<Line> split_lines(const std::string& text) {
  std::vector<Line> out;
  size_t start = 0;
  while (start < text.size()) {
    const size_t nl = text.find('\n', start);
    if (nl == std::string::npos) {
      out.push_back({text.substr(start), {}});
      break;
    }
    Line line;
    if (nl > start && text[nl - 1] == '\r') {
      line.content = text.substr(start, nl - 1 - start);
      line.eol = "\r\n";
    } else {
      line.content = text.substr(start, nl - start);
      line.eol = "\n";
    }
    out.push_back(std::move(line));
    start = nl + 1;
  }
  return out;
}

struct ParsedLine {
  std::vector<std::string> fields;
  bool ok = true;
};

/// 按 RFC 4180 常见 CSV 规则拆字段并保留原始字段（含引号/两端空格）。与 Rainbow CSV 的
/// preserving_quoted_split 一致：允许引号前有空格，闭合引号后只允许空格再跟分隔符；不一致时 ok=false。
ParsedLine split_preserving(const std::string& line, char delim) {
  ParsedLine out;
  const size_t n = line.size();
  if (line.find('"') == std::string::npos) {
    size_t start = 0;
    while (true) {
      const size_t pos = line.find(delim, start);
      if (pos == std::string::npos) {
        out.fields.push_back(line.substr(start));
        break;
      }
      out.fields.push_back(line.substr(start, pos - start));
      start = pos + 1;
    }
    return out;
  }
  size_t cidx = 0;
  bool any = false;
  while (cidx < n) {
    any = true;
    size_t uidx = cidx;
    while (uidx < n && line[uidx] == ' ') ++uidx;
    if (uidx < n && line[uidx] == '"') {
      ++uidx;
      bool closed = false;
      while (uidx < n) {
        const size_t q = line.find('"', uidx);
        if (q == std::string::npos) {
          out.ok = false;
          out.fields.push_back(line.substr(cidx));
          return out;
        }
        uidx = q + 1;
        if (uidx < n && line[uidx] == '"') {
          ++uidx;  // "" 转义
          continue;
        }
        while (uidx < n && line[uidx] == ' ') ++uidx;
        if (uidx >= n || line[uidx] == delim) {
          out.fields.push_back(line.substr(cidx, uidx - cidx));
          if (uidx < n) ++uidx;
          cidx = uidx;
          closed = true;
          break;
        }
        out.ok = false;
        out.fields.push_back(line.substr(cidx));
        return out;
      }
      if (!closed) {
        out.ok = false;
        out.fields.push_back(line.substr(cidx));
        return out;
      }
    } else {
      const size_t d = line.find(delim, uidx);
      const size_t end = d == std::string::npos ? n : d;
      std::string field = line.substr(cidx, end - cidx);
      // 非引号字段里出现孤立引号：Rainbow CSV 视为格式问题，不执行对齐/缩回。
      if (field.find('"') != std::string::npos) out.ok = false;
      out.fields.push_back(std::move(field));
      if (d == std::string::npos) {
        cidx = n;
        break;
      }
      cidx = d + 1;
    }
  }
  if (any && n > 0 && line[n - 1] == delim) out.fields.push_back("");
  if (out.fields.empty()) out.fields.push_back("");
  return out;
}

std::string strip_spaces(const std::string& s) {
  const size_t begin = s.find_first_not_of(' ');
  if (begin == std::string::npos) return {};
  const size_t end = s.find_last_not_of(' ');
  return s.substr(begin, end - begin + 1);
}

size_t display_width(const std::string& s) {
  size_t width = 0;
  for (size_t i = 0; i < s.size();) {
    const char32_t cp = codepoint_at(s, i);
    width += wide_codepoint(cp) ? 2 : 1;
    i += std::max<size_t>(1, utf8_len(static_cast<unsigned char>(s[i])));
  }
  return width;
}

bool is_number(const std::string& s) {
  if (s.empty()) return false;
  size_t i = 0;
  if (s[0] == '-') {
    i = 1;
    if (i == s.size()) return false;
  }
  const size_t int_begin = i;
  while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
  if (i == int_begin) return false;
  if (i < s.size() && s[i] == '.') {
    ++i;
    const size_t frac_begin = i;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
    if (i == frac_begin) return false;
  }
  return i == s.size();
}

struct ColStat {
  int max_total = 0;
  int max_int = 0;
  int max_frac = 0;
};

void update_stats(const std::string& clean, bool first_line, ColStat& st) {
  const int width = static_cast<int>(display_width(clean));
  st.max_total = std::max(st.max_total, width);
  if (st.max_int < 0) return;  // 已是普通文本列
  if (!is_number(clean)) {
    // 表头（首个非空行）允许非数字；后续出现非空非数字字段才把列降级为文本列。
    if (!first_line && width > 0) {
      st.max_int = -1;
      st.max_frac = -1;
    }
    return;
  }
  const size_t dot = clean.find('.');
  int int_len = 0;
  int frac_len = 0;
  if (dot == std::string::npos) {
    int_len = width;
  } else {
    int_len = static_cast<int>(display_width(clean.substr(0, dot)));
    frac_len = width - int_len;  // 含小数点
  }
  st.max_int = std::max(st.max_int, int_len);
  st.max_frac = std::max(st.max_frac, frac_len);
}

/// 对应 Rainbow CSV align_field：非数字列左对齐补空格；数字列按整数/小数部分右对齐。
std::string align_field(const std::string& raw, bool first_line, const ColStat& st, bool last) {
  std::string clean = strip_spaces(raw);
  const int width = static_cast<int>(display_width(clean));
  constexpr int kExtraGap = 1;
  if (st.max_int < 0 || (first_line && !is_number(clean))) {
    const int delta = std::max(0, st.max_total - width);
    return last ? clean : clean + std::string(static_cast<size_t>(delta + kExtraGap), ' ');
  }
  const size_t dot = clean.find('.');
  int int_len = 0;
  int frac_len = 0;
  if (dot == std::string::npos) {
    int_len = width;
  } else {
    int_len = static_cast<int>(display_width(clean.substr(0, dot)));
    frac_len = width - int_len;
  }
  const int int_delta = std::max(0, st.max_int - int_len);
  const int frac_delta = std::max(0, st.max_frac - frac_len);
  const std::string leading(static_cast<size_t>(int_delta), ' ');
  const std::string trailing =
      last ? std::string() : std::string(static_cast<size_t>(frac_delta + kExtraGap), ' ');
  return leading + clean + trailing;
}

std::string join_fields(const std::vector<std::string>& fields, char delim) {
  std::string out;
  for (size_t i = 0; i < fields.size(); ++i) {
    if (i) out.push_back(delim);
    out += fields[i];
  }
  return out;
}

std::string line_error(size_t line_no, bool align) {
  return "第 " + std::to_string(line_no) + " 行双引号不一致，无法" + (align ? "对齐" : "缩回") +
         "（未修改文件）";
}

}  // namespace

char detect_csv_delimiter(const std::string& text) {
  static constexpr char kCandidates[] = {'\t', ',', ';', '|'};
  size_t pos = 0;
  for (int line_idx = 0; line_idx < 20 && pos < text.size(); ++line_idx) {
    const size_t nl = text.find('\n', pos);
    const size_t end = nl == std::string::npos ? text.size() : nl;
    std::string_view line(text.data() + pos, end - pos);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    pos = nl == std::string::npos ? text.size() : nl + 1;
    if (line.empty()) continue;
    int best_count = 0;
    char best = 0;
    for (const char delim : kCandidates) {
      int count = 0;
      bool quoted = false;
      for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '"') {
          if (quoted && i + 1 < line.size() && line[i + 1] == '"') {
            ++i;
            continue;
          }
          quoted = !quoted;
        } else if (!quoted && c == delim) {
          ++count;
        }
      }
      if (count > best_count) {
        best_count = count;
        best = delim;
      }
    }
    if (best_count > 0) return best;
  }
  return ',';
}

CsvEditResult csv_align(const std::string& text, char delimiter) {
  CsvEditResult result;
  result.text = text;
  if (delimiter == '\0') delimiter = detect_csv_delimiter(text);
  const std::vector<Line> lines = split_lines(text);
  std::vector<ColStat> stats;
  bool first_line = true;
  for (size_t li = 0; li < lines.size(); ++li) {
    const std::string& line = lines[li].content;
    if (line.empty()) continue;
    const ParsedLine parsed = split_preserving(line, delimiter);
    if (!parsed.ok) {
      result.ok = false;
      result.error = line_error(li + 1, true);
      return result;
    }
    for (size_t fi = 0; fi < parsed.fields.size(); ++fi) {
      if (stats.size() <= fi) stats.emplace_back();
      update_stats(strip_spaces(parsed.fields[fi]), first_line, stats[fi]);
    }
    first_line = false;
  }
  for (ColStat& st : stats) {
    if (st.max_int <= 0) {
      st.max_int = -1;
      st.max_frac = -1;
      continue;
    }
    if (st.max_int + st.max_frac > st.max_total) st.max_total = st.max_int + st.max_frac;
    if (st.max_total - st.max_frac > st.max_int) st.max_int = st.max_total - st.max_frac;
  }

  std::string out;
  out.reserve(text.size() + text.size() / 4 + 64);
  bool any_changed = false;
  first_line = true;
  for (size_t li = 0; li < lines.size(); ++li) {
    const Line& line = lines[li];
    if (line.content.empty()) {
      out += line.eol;
      continue;
    }
    const ParsedLine parsed = split_preserving(line.content, delimiter);
    if (!parsed.ok) {
      result.ok = false;
      result.error = line_error(li + 1, true);
      result.text = text;
      return result;
    }
    std::vector<std::string> fields;
    fields.reserve(parsed.fields.size());
    for (size_t fi = 0; fi < parsed.fields.size(); ++fi) {
      const ColStat& st = fi < stats.size() ? stats[fi] : ColStat{};
      const bool last = fi + 1 == parsed.fields.size();
      fields.push_back(align_field(parsed.fields[fi], first_line, st, last));
    }
    const std::string rebuilt = join_fields(fields, delimiter);
    if (rebuilt != line.content) any_changed = true;
    out += rebuilt;
    out += line.eol;
    first_line = false;
  }
  result.changed = any_changed;
  result.text = any_changed ? std::move(out) : text;
  return result;
}

CsvEditResult csv_shrink(const std::string& text, char delimiter) {
  CsvEditResult result;
  result.text = text;
  if (delimiter == '\0') delimiter = detect_csv_delimiter(text);
  const std::vector<Line> lines = split_lines(text);
  std::string out;
  out.reserve(text.size());
  bool any_changed = false;
  for (size_t li = 0; li < lines.size(); ++li) {
    const Line& line = lines[li];
    if (line.content.empty()) {
      out += line.eol;
      continue;
    }
    const ParsedLine parsed = split_preserving(line.content, delimiter);
    if (!parsed.ok) {
      result.ok = false;
      result.error = line_error(li + 1, false);
      result.text = text;
      return result;
    }
    std::vector<std::string> fields;
    fields.reserve(parsed.fields.size());
    for (const std::string& field : parsed.fields) fields.push_back(strip_spaces(field));
    const std::string rebuilt = join_fields(fields, delimiter);
    if (rebuilt != line.content) any_changed = true;
    out += rebuilt;
    out += line.eol;
  }
  result.changed = any_changed;
  result.text = any_changed ? std::move(out) : text;
  return result;
}

}  // namespace core
