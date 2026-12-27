#pragma once

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "core/highlight.h"
#include "core/text.h"
#include "ui/painter.h"
#include "ui/theme.h"

namespace ui {

/// 词法记号颜色映射：编辑器正文、差异视图及其他只读代码视口共用同一套配色规则。
inline Color syntax_tok_color(const Theme& t, core::Tok tok) {
  switch (tok) {
    case core::Tok::Keyword: return t.syntax_keyword;
    case core::Tok::Type: return t.syntax_type;
    case core::Tok::String: return t.syntax_string;
    case core::Tok::Comment: return t.syntax_comment;
    case core::Tok::Number: return t.syntax_number;
    case core::Tok::Preproc: return t.syntax_preproc;
    case core::Tok::Function: return t.syntax_function;
    // CSV 彩虹列：复用主题现有语法色板，保证浅色/深色主题下都有足够对比度。
    case core::Tok::Csv0: return t.syntax_keyword;
    case core::Tok::Csv1: return t.syntax_string;
    case core::Tok::Csv2: return t.syntax_number;
    case core::Tok::Csv3: return t.syntax_type;
    case core::Tok::Csv4: return t.syntax_function;
    case core::Tok::Csv5: return t.syntax_preproc;
    case core::Tok::Csv6: return t.syntax_bracket2;
    case core::Tok::Csv7: return t.syntax_error;
    case core::Tok::Plain: break;
  }
  return t.syntax_plain;
}

/// 单行内的语法高亮片段（相对该行首字节的区间 [begin, end)）。
struct SyntaxSpan {
  size_t begin = 0;
  size_t end = 0;
  core::Tok tok = core::Tok::Plain;
};

/// 将整组已展开行做一次全量词法扫描，并拆回每行局部字节区间的 SyntaxSpan。
inline std::vector<std::vector<SyntaxSpan>> highlight_document_lines(
    const std::vector<std::string>& lines, core::Lang lang,
    size_t byte_limit = 2 * 1024 * 1024) {
  std::vector<std::vector<SyntaxSpan>> per_line(lines.size());
  if (lines.empty()) return per_line;
  size_t total_bytes = lines.size();
  for (const std::string& l : lines) total_bytes += l.size();
  if (total_bytes > byte_limit) return per_line;

  std::string joined;
  joined.reserve(total_bytes);
  for (size_t i = 0; i < lines.size(); ++i) {
    if (i > 0) joined.push_back('\n');
    joined += lines[i];
  }
  std::vector<core::Span> spans;
  core::highlight(joined, lang, spans);
  if (spans.empty()) return per_line;

  size_t line_idx = 0;
  size_t line_start = 0;
  size_t line_end = lines[0].size();
  for (const core::Span& s : spans) {
    if (s.tok == core::Tok::Plain || s.begin >= s.end) continue;
    while (line_idx + 1 < lines.size() && s.begin > line_end) {
      line_start = line_end + 1;
      ++line_idx;
      line_end = line_start + lines[line_idx].size();
    }
    size_t idx = line_idx;
    size_t ls = line_start;
    size_t le = line_end;
    while (idx < lines.size()) {
      const size_t cb = std::max(s.begin, ls);
      const size_t ce = std::min(s.end, le);
      if (cb < ce) per_line[idx].push_back({cb - ls, ce - ls, s.tok});
      if (s.end <= le || idx + 1 >= lines.size()) break;
      ls = le + 1;
      ++idx;
      le = ls + lines[idx].size();
    }
  }
  return per_line;
}

/// 按行内切片 [slice_off, slice_off + slice_len) 绘制着色文本，跳过可视裁剪区外的片段。
inline void draw_highlighted_line_slice(Painter& p, const Theme& t, double origin_x,
                                        double clip_left, double clip_right, double baseline,
                                        std::string_view full_line,
                                        const std::vector<SyntaxSpan>& spans, size_t slice_off,
                                        size_t slice_len, double adv, double adv_wide) {
  if (slice_len == 0) return;
  const size_t slice_end = std::min(full_line.size(), slice_off + slice_len);
  if (slice_off >= slice_end) return;
  if (spans.empty()) {
    p.text(origin_x, baseline, full_line.substr(slice_off, slice_end - slice_off),
           t.syntax_plain);
    return;
  }

  size_t sp_idx = 0;
  while (sp_idx < spans.size() && spans[sp_idx].end <= slice_off) ++sp_idx;
  auto tok_at = [&](size_t pos) -> core::Tok {
    while (sp_idx < spans.size() && spans[sp_idx].end <= pos) ++sp_idx;
    if (sp_idx < spans.size() && spans[sp_idx].begin <= pos && pos < spans[sp_idx].end)
      return spans[sp_idx].tok;
    return core::Tok::Plain;
  };

  size_t pos = slice_off;
  double pen = 0;
  while (pos < slice_end && origin_x + pen < clip_right) {
    const core::Tok tok = tok_at(pos);
    size_t end = pos;
    double run_w = 0;
    while (end < slice_end && tok_at(end) == tok) {
      const size_t n = std::min(core::utf8_len(static_cast<unsigned char>(full_line[end])),
                                slice_end - end);
      run_w += core::utf8_wide(full_line, end) ? adv_wide : adv;
      end += std::max<size_t>(1, n);
    }
    const double x = origin_x + pen;
    if (x + run_w > clip_left) {
      p.text(x, baseline, full_line.substr(pos, end - pos), syntax_tok_color(t, tok));
    }
    pen += run_w;
    pos = end;
  }
}

}  // namespace ui
