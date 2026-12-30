#include "ui/editor_view.h"

#include "ui/emmet.h"
#include "ui/offset_painter.h"
#include "ui/snippets.h"
#include "ui/syntax_paint.h"

#include <algorithm>
#include <regex>
#include <cctype>
#include <cstdio>
#include <cmath>

#include "core/search.h"
#include "core/text.h"

namespace ui {

namespace {

std::string_view row_text(const core::Document& doc, int row) {
  if (row < 0 || row >= doc.line_count()) return {};
  const size_t b = doc.line_begin(row);
  const size_t e = doc.line_end(row);
  return std::string_view(doc.text()).substr(b, e - b);
}

std::vector<std::pair<size_t, size_t>> merge_ranges(
    std::vector<std::pair<size_t, size_t>> ranges) {
  std::sort(ranges.begin(), ranges.end());
  std::vector<std::pair<size_t, size_t>> merged;
  for (const auto& range : ranges) {
    if (!merged.empty() && range.first <= merged.back().second)
      merged.back().second = std::max(merged.back().second, range.second);
    else
      merged.push_back(range);
  }
  return merged;
}

int indent_of(std::string_view line) {
  int n = 0;
  for (const char ch : line) {
    if (ch == ' ') {
      ++n;
    } else if (ch == '\t') {
      n += 4;
    } else {
      break;
    }
  }
  return n;
}

// 记号类别 -> 颜色，直接转给共享语法绘图工具避免与其它视口分叉
inline Color tok_color(const Theme& t, core::Tok tok) { return syntax_tok_color(t, tok); }

bool ident_char(char ch) {
  return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
         ch == '_';
}

std::string_view first_word(std::string_view line) {
  size_t i = 0;
  while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
  size_t j = i;
  while (j < line.size() && ident_char(line[j])) ++j;
  return line.substr(i, j - i);
}

bool is_control(std::string_view word) {
  static const char* kWords[] = {"if",   "for",  "while", "switch", "catch", "do",
                                 "else", "return", "case",  "sizeof", "new",  "delete"};
  for (const char* w : kWords) {
    if (word == w) return true;
  }
  return false;
}

/// 从一行里认出它开启的作用域名（类、命名空间、函数、def），认不出返回空。
std::string_view scope_of(std::string_view line) {
  const std::string_view word = first_word(line);
  if (word.empty() || is_control(word)) return {};
  const bool keyword = word == "class" || word == "struct" || word == "namespace" ||
                       word == "enum" || word == "union" || word == "interface" ||
                       word == "def" || word == "function" || word == "func" || word == "fn";
  if (keyword) {
    size_t i = line.find(word) + word.size();
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    size_t j = i;
    while (j < line.size() && (ident_char(line[j]) || line[j] == ':')) ++j;
    if (j == i) return {};
    return line.substr(i, j - i);
  }
  // C 风格函数：形如 "int add(int a, int b) {"
  const size_t paren = line.find('(');
  if (paren == std::string_view::npos) return {};
  const size_t close = line.find(')', paren);
  if (close == std::string_view::npos) return {};
  if (line.find('{', close) == std::string_view::npos) return {};
  if (line.find('=', paren) != std::string_view::npos) return {};  // 调用而非定义
  size_t end = paren;
  while (end > 0 && (line[end - 1] == ' ' || line[end - 1] == '\t')) --end;
  size_t begin = end;
  while (begin > 0 && ident_char(line[begin - 1])) --begin;
  if (begin == end) return {};
  return line.substr(begin, end - begin);
}

}  // namespace

std::vector<EditorView::Symbol> EditorView::outline() const {
  std::vector<Symbol> out;
  std::vector<int> stack;
  for (int i = 0; i < doc_.line_count(); ++i) {
    const std::string_view line = row_text(doc_, i);
    const std::string_view name = scope_of(line);
    if (name.empty()) continue;
    const int ind = indent_of(line);
    while (!stack.empty() && stack.back() >= ind) stack.pop_back();
    out.push_back(Symbol{std::string(name), i, static_cast<int>(stack.size())});
    stack.push_back(ind);
  }
  return out;
}

std::vector<EditorView::Crumb> EditorView::breadcrumb() const {
  std::vector<Crumb> inner;
  int limit = indent_of(row_text(doc_, row_));
  // 无缩进的大文件不能一路扫到第 0 行，否则每帧都是 O(行号)。
  for (int i = row_ - 1; i >= 0 && inner.size() < 5 && row_ - i <= 2000; --i) {
    const std::string_view line = row_text(doc_, i);
    const int ind = indent_of(line);
    if (ind >= limit) continue;
    const std::string_view name = scope_of(line);
    if (name.empty()) continue;
    inner.push_back(Crumb{std::string(name), i});
    limit = ind;
  }
  std::vector<Crumb> out(inner.rbegin(), inner.rend());
  out.push_back(Crumb{"", row_});
  return out;
}

namespace {

const char* language_label(core::Lang lang) {
  switch (lang) {
    case core::Lang::Cpp: return "C++";
    case core::Lang::Python: return "Python";
    case core::Lang::Js: return "JavaScript";
    case core::Lang::Json: return "JSON";
    case core::Lang::Csv: return "CSV";
    case core::Lang::Html: return "HTML";
    case core::Lang::Css: return "CSS";
    case core::Lang::Markdown: return "Markdown";
    case core::Lang::Shell: return "Shell";
    case core::Lang::CMake: return "CMake";
    case core::Lang::Plain: return "Plain Text";
  }
  return "Plain Text";
}
constexpr double kTopPad = 8;
constexpr double kPadLeft = 12;

std::string_view slice(const std::string& t, size_t begin, size_t end) {
  return std::string_view(t).substr(begin, end - begin);
}
}  // namespace

EditorView::EditorView(core::Document& doc, const Theme& theme)
    : doc_(doc), owned_theme_(theme), theme_(&owned_theme_) {}

void EditorView::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
  status_h_ = status_visible_ ? default_status_h() : 0;
  if (w_ > 0) layout();
}

void EditorView::resize(int width, int height) {
  // 尺寸没变就别再对齐光标：每帧 layout 都会走这里，否则滚动条/minimap 拖动
  // 刚滚出去就被 ensure_visible 拽回光标所在行
  if (w_ == width && h_ == height) return;
  w_ = width;
  h_ = height;
  if (adv_ > 0) layout();
  ensure_visible();
}

void EditorView::layout() {
  const int digits = static_cast<int>(std::to_string(std::max(1, doc_.line_count())).size());
  // 折叠箭头单独占一列，Git diff 提示贴在行号左侧（留足与最左边界和行号之间的呼吸空间）。
  constexpr double kFoldCol = 14;
  blame_w_ = (blame_visible_ && !blame_lines_.empty())
                 ? std::round(std::clamp(adv_ * 23.0, 140.0,
                                         std::max(140.0, static_cast<double>(w_) * 0.26)))
                 : 0.0;
  // 整数像素对齐槽宽，避免非整数 adv_（如 Windows Consolas）在 1px 分隔线边缘反复叠色漂移。
  gutter_ =
      std::round((show_numbers_ ? digits * adv_ + 34 : 16) + (folds_on_ ? kFoldCol : 0) + blame_w_);
  const double top_pad = lh_ <= 21 ? kTopPad : 8.0;
  rows_ = std::max(1, static_cast<int>((h_ - status_h_ - top_pad) / lh_));
  text_x_ = gutter_ + kPadLeft;
  top_ = top_pad;
}

double EditorView::git_bar_x() const {
  const double num_edge = gutter_ - blame_w_;
  if (!show_numbers_) return std::max(4.0, num_edge - 8.0);
  const int digits = static_cast<int>(std::to_string(std::max(1, doc_.line_count())).size());
  return std::max(folds_on_ ? 19.0 : 6.0, num_edge - 14.0 - digits * adv_ - 9.0);
}

bool EditorView::git_mark_at(double lx, double ly, int& out_row) const {
  if (git_marks_.empty()) return false;
  const double bx = git_bar_x();
  if (lx < bx - 4.0 || lx > bx + 8.0) return false;
  const int r = line_at_y(ly);
  if (r < 0 || !git_marks_.count(r)) return false;
  out_row = r;
  return true;
}

bool EditorView::word_span_at(size_t off, size_t& begin, size_t& end) const {
  const std::string& t = doc_.text();
  if (off >= t.size() || !ident_char(t[off])) return false;
  begin = off;
  while (begin > 0 && ident_char(t[begin - 1])) --begin;
  end = off + 1;
  while (end < t.size() && ident_char(t[end])) ++end;
  return end > begin;
}

double EditorView::sticky_height_at(double pos) const {
  return static_cast<double>(sticky_rows(pos).size()) * lh_;
}

int EditorView::line_at_y(double y) const {
  if (segs_.empty() || lh_ <= 0) return -1;
  const int vis = static_cast<int>(std::floor(visual_scroll_pos() + (y - top_) / lh_));
  if (vis < 0 || vis >= static_cast<int>(segs_.size())) return -1;
  return segs_[static_cast<size_t>(vis)].row;
}

void EditorView::rebuild_segs() const {
  if (segs_version_ == doc_.version() && segs_w_ == w_ && segs_wrap_ == wrap_ && segs_adv_ == adv_ &&
      segs_fold_ == fold_rev_ && !segs_.empty())
    return;
  const int lines = doc_.line_count();
  segs_.clear();
  if (static_cast<int>(segs_.capacity()) < lines) segs_.reserve(static_cast<size_t>(lines));
  seg_start_.assign(static_cast<size_t>(lines) + 1, 0);
  const std::string& t = doc_.text();
  const double avail = std::max(adv_ * 4.0, static_cast<double>(w_) - text_x_ - minimap_width() - 8);
  const double max_cw = std::max(1.0, std::max(adv_, adv_wide_));
  const size_t safe_bytes = wrap_ ? static_cast<size_t>(avail / max_cw) : 0;
  const bool check_hidden = !folded_.empty();
  for (int r = 0; r < lines; ++r) {
    seg_start_[r] = static_cast<int>(segs_.size());
    if (check_hidden && hidden(r)) continue;  // 被折叠掉的行不进视觉行表
    const size_t lb = doc_.line_begin(r);
    const size_t le = doc_.line_end(r);
    size_t seg = lb;
    if (wrap_ && (le - lb) > safe_bytes) {
      size_t pos = lb;
      double w = 0;
      while (pos < le) {
        const unsigned char lead = static_cast<unsigned char>(t[pos]);
        size_t n = pos + 1;
        double cw = adv_;
        if (lead >= 0x80) {
          n = std::min(core::next_codepoint(t, pos), le);
          cw = core::utf8_wide(t, pos) ? adv_wide_ : adv_;
        }
        if (w + cw > avail && pos > seg) {
          segs_.push_back({r, seg, pos});
          seg = pos;
          w = 0;
        }
        w += cw;
        pos = n;
      }
    }
    segs_.push_back({r, seg, le});
  }
  seg_start_[lines] = static_cast<int>(segs_.size());
  segs_version_ = doc_.version();
  segs_w_ = w_;
  segs_adv_ = adv_;
  segs_wrap_ = wrap_;
  segs_fold_ = fold_rev_;
}

int EditorView::visual_index(int row, size_t offset) const {
  row = std::clamp(row, 0, std::max(0, doc_.line_count() - 1));
  const int base = seg_start_[static_cast<size_t>(row)];
  const int stop = seg_start_[static_cast<size_t>(row) + 1];
  for (int i = base; i < stop; ++i)
    if (offset <= segs_[static_cast<size_t>(i)].end) return i;
  // 被折叠隐藏的行没有视觉行：返回夹在合法范围内的位置，调用方不能再越界索引。
  return std::clamp(std::max(base, stop - 1), 0, std::max(0, visual_total() - 1));
}

void EditorView::set_word_wrap(bool on) {
  if (wrap_ == on) return;
  // 视口顶端那一行换行前后保持不动，别整屏跳回文件头
  const int top_row = segs_.empty() ? scroll_ : segs_[static_cast<size_t>(std::clamp(scroll_, 0, visual_total() - 1))].row;
  wrap_ = on;
  if (on) scroll_x_ = 0;
  rebuild_segs();
  scroll_ = visual_index(std::clamp(top_row, 0, std::max(0, doc_.line_count() - 1)), 0);
  ensure_visible();
}

double EditorView::width_between(size_t begin, size_t end) const {
  const std::string& t = doc_.text();
  end = std::min(end, t.size());
  if (begin >= end) return 0;
  if (end - begin > 4096 && doc_.row_of(begin) == doc_.row_of(end)) {
    const size_t lb = doc_.line_begin(doc_.row_of(begin));
    if (width_cache_version_ == spans_version_ && width_cache_line_ == lb &&
        !width_cache_.empty()) {
      const auto width_at = [&](size_t offset) {
        auto checkpoint = std::upper_bound(
            width_cache_.begin(), width_cache_.end(), offset,
            [](size_t value, const WidthCheckpoint& point) { return value < point.pos; });
        if (checkpoint != width_cache_.begin()) --checkpoint;
        double width = checkpoint->width;
        for (size_t i = checkpoint->pos; i < offset;) {
          const size_t n = core::utf8_len(static_cast<unsigned char>(t[i]));
          width += advance_at(t, i);
          i += std::min(n, offset - i);
        }
        return width;
      };
      return width_at(end) - width_at(begin);
    }
  }
  double w = 0;
  for (size_t i = begin; i < end;) {
    const size_t n = core::utf8_len(static_cast<unsigned char>(t[i]));
    w += advance_at(t, i);
    i += std::min(n, end - i);
  }
  return w;
}

void EditorView::set_lang(core::Lang lang) {
  lang_set_ = true;
  lang_ = lang;
  spans_version_ = static_cast<unsigned>(-1);  // 语言变了，着色必须重算
  bump_ui();
}

namespace {

bool clean_highlight_state(const core::HighlightState& s) {
  return !s.block_comment && s.triple == 0 && !s.template_string && !s.fence && !s.preproc &&
         !s.markup_comment;
}

}  // namespace

bool EditorView::refresh_spans_incremental(unsigned version, const core::Change& change,
                                           int old_line_count) {
  const std::string& text = doc_.text();
  const int new_line_count = doc_.line_count();
  if (old_line_count <= 0 || line_states_.size() != static_cast<size_t>(old_line_count))
    return false;
  if (change.version != version || change.pos > text.size()) return false;
  const int delta_lines = new_line_count - old_line_count;
  int line = doc_.row_of(std::min(change.pos, text.size()));
  line = std::clamp(line, 0, std::max(0, old_line_count - 1));
  // 从安全行首开始：状态不干净（在注释/字符串里）或旧片段跨过行首时继续往前走。
  size_t start_off = doc_.line_begin(line);
  for (int guard = 0; guard < old_line_count && guard < 256; ++guard) {
    if (!clean_highlight_state(line_states_[static_cast<size_t>(line)])) {
      if (line == 0) break;
      --line;
      start_off = doc_.line_begin(line);
      continue;
    }
    size_t crossing_begin = std::string::npos;
    const auto after = std::upper_bound(
        spans_.begin(), spans_.end(), start_off,
        [](size_t offset, const core::Span& span) { return offset < span.begin; });
    if (after != spans_.begin()) {
      const core::Span& previous = *(after - 1);
      if (previous.begin < start_off && previous.end > start_off) crossing_begin = previous.begin;
    }
    if (crossing_begin == std::string::npos) break;
    const int begin_line = doc_.row_of(crossing_begin);
    if (begin_line >= line) break;
    line = begin_line;
    start_off = doc_.line_begin(line);
  }
  const core::HighlightState seed = line_states_[static_cast<size_t>(line)];
  std::vector<core::HighlightState> scanned(static_cast<size_t>(new_line_count));
  std::vector<char> have_state(static_cast<size_t>(new_line_count), 0);
  scanned[static_cast<size_t>(line)] = seed;
  have_state[static_cast<size_t>(line)] = 1;
  std::vector<core::Span> fresh;
  bool stopped = false;
  size_t stop_off = text.size();
  int stop_line = new_line_count;
  const size_t change_end = change.pos + change.inserted;
  core::highlight_from(
      text, lang(), start_off, seed, fresh,
      [&](size_t offset, const core::HighlightState& state) {
        const int ln = doc_.row_of(offset);
        if (ln >= 0 && ln < new_line_count) {
          scanned[static_cast<size_t>(ln)] = state;
          have_state[static_cast<size_t>(ln)] = 1;
        }
        if (offset < change_end) return true;
        if (!clean_highlight_state(state)) return true;
        const int old_line = ln - delta_lines;
        if (old_line < 0 || old_line >= old_line_count) return true;
        if (!(state == line_states_[static_cast<size_t>(old_line)])) return true;
        stopped = true;
        stop_off = offset;
        stop_line = ln;
        return false;
      });
  const long long byte_delta =
      static_cast<long long>(change.inserted) - static_cast<long long>(change.removed);
  long long old_stop = 0;
  if (stopped) {
    old_stop = static_cast<long long>(stop_off) - byte_delta;
    if (old_stop < 0 || old_stop > static_cast<long long>(text.size())) return false;
  }
  std::vector<core::Span> merged;
  merged.reserve(spans_.size() + fresh.size() + 8);
  for (const core::Span& span : spans_) {
    if (span.end <= start_off) merged.push_back(span);
  }
  for (const core::Span& span : fresh) {
    if (span.end > span.begin && span.begin >= start_off) merged.push_back(span);
  }
  if (stopped) {
    for (const core::Span& span : spans_) {
      if (static_cast<long long>(span.begin) < old_stop) continue;
      core::Span shifted{static_cast<size_t>(static_cast<long long>(span.begin) + byte_delta),
                         static_cast<size_t>(static_cast<long long>(span.end) + byte_delta),
                         span.tok};
      merged.push_back(shifted);
    }
  }
  for (size_t i = 0; i < merged.size(); ++i) {
    if (merged[i].begin > merged[i].end) return false;
    if (i > 0 && merged[i].begin < merged[i - 1].end) return false;
  }
  std::vector<core::HighlightState> states(static_cast<size_t>(new_line_count));
  for (int i = 0; i < line; ++i) states[static_cast<size_t>(i)] = line_states_[static_cast<size_t>(i)];
  for (int i = line; i < new_line_count; ++i) {
    if (have_state[static_cast<size_t>(i)]) {
      states[static_cast<size_t>(i)] = scanned[static_cast<size_t>(i)];
      continue;
    }
    if (stopped) {
      const int old_i = i - delta_lines;
      if (i > stop_line && old_i >= 0 && old_i < old_line_count) {
        states[static_cast<size_t>(i)] = line_states_[static_cast<size_t>(old_i)];
        continue;
      }
    }
    return false;
  }
  spans_ = std::move(merged);
  line_states_ = std::move(states);
  spans_line_count_ = new_line_count;
  spans_lang_ = lang();
  spans_version_ = version;
  update_row_depth_incremental(change, old_line_count);
  return true;
}

void EditorView::update_row_depth_incremental(const core::Change& change, int old_line_count) {
  const int new_line_count = doc_.line_count();
  if (row_depth_.size() != static_cast<size_t>(old_line_count) + 1) return;
  const std::string& text = doc_.text();
  const int delta_lines = new_line_count - old_line_count;
  int line = std::clamp(doc_.row_of(std::min(change.pos, text.size())), 0,
                        std::max(0, new_line_count - 1));
  std::vector<int> depth(static_cast<size_t>(new_line_count) + 1, 0);
  for (int i = 0; i < line; ++i) depth[static_cast<size_t>(i)] = row_depth_[static_cast<size_t>(i)];
  int current = line == 0 ? 0 : row_depth_[static_cast<size_t>(line)];
  const int change_end_line = doc_.row_of(std::min(change.pos + change.inserted, text.size()));
  size_t sp = 0;
  for (int r = line; r < new_line_count; ++r) {
    depth[static_cast<size_t>(r)] = current;
    const size_t lb = doc_.line_begin(r);
    const size_t le = doc_.line_end(r);
    for (size_t i = lb; i < le; ++i) {
      while (sp < spans_.size() && spans_[sp].end <= i) ++sp;
      const bool skip = sp < spans_.size() && spans_[sp].begin <= i &&
                        (spans_[sp].tok == core::Tok::String || spans_[sp].tok == core::Tok::Comment ||
                         spans_[sp].tok == core::Tok::Preproc);
      if (skip) continue;
      const char c = text[i];
      if (c == '(' || c == '[' || c == '{') ++current;
      else if ((c == ')' || c == ']' || c == '}') && current > 0) --current;
    }
    if (r >= change_end_line) {
      const int old_next = r + 1 - delta_lines;
      if (old_next >= 0 && old_next <= old_line_count &&
          current == row_depth_[static_cast<size_t>(old_next)]) {
        bool ok = true;
        for (int k = r + 1; k <= new_line_count; ++k) {
          const int old_k = k - delta_lines;
          if (old_k < 0 || old_k > old_line_count) {
            ok = false;
            break;
          }
          depth[static_cast<size_t>(k)] = row_depth_[static_cast<size_t>(old_k)];
        }
        if (ok) {
          row_depth_ = std::move(depth);
          return;
        }
      }
    }
  }
  depth[static_cast<size_t>(new_line_count)] = current;
  row_depth_ = std::move(depth);
}

void EditorView::refresh_spans() {
  const unsigned version = doc_.version();
  if (spans_version_ == version) return;
  const auto now = std::chrono::steady_clock::now();
  if (span_dirty_version_ != version) {
    span_dirty_version_ = version;
    span_dirty_at_ = now;
  }
  const core::Change change = doc_.last_change();
  const int old_line_count = spans_line_count_;
  const bool can_try_incremental =
      spans_version_ != ~0u && version == spans_version_ + 1 && change.valid &&
      change.version == version && spans_lang_ == lang() && old_line_count > 0 &&
      line_states_.size() == static_cast<size_t>(old_line_count);
  if (can_try_incremental && refresh_spans_incremental(version, change, old_line_count)) return;
  // 全量扫描才做防抖：大文件一次几十毫秒，连续输入时先把旧色留着。
  if (!spans_.empty() && doc_.text().size() > 200000 &&
      now - span_dirty_at_ < std::chrono::milliseconds(300))
    return;
  const std::string& text = doc_.text();
  const int line_count = doc_.line_count();
  spans_.clear();
  line_states_.clear();
  line_states_.reserve(static_cast<size_t>(line_count));
  line_states_.push_back(core::HighlightState{});
  core::highlight_from(text, lang(), 0, core::HighlightState{}, spans_,
                       [&](size_t, const core::HighlightState& state) {
                         if (static_cast<int>(line_states_.size()) < line_count)
                           line_states_.push_back(state);
                         return true;
                       });
  line_states_.resize(static_cast<size_t>(line_count));
  spans_version_ = version;
  spans_line_count_ = line_count;
  spans_lang_ = lang();
  // 括号深度：字符串、注释、预处理器行里的括号不参与配对
  row_depth_.assign(static_cast<size_t>(line_count) + 1, 0);
  size_t sp = 0;
  int depth = 0;
  for (int r = 0; r < line_count; ++r) {
    row_depth_[static_cast<size_t>(r)] = depth;
    const size_t lb = doc_.line_begin(r);
    const size_t le = doc_.line_end(r);
    for (size_t i = lb; i < le; ++i) {
      while (sp < spans_.size() && spans_[sp].end <= i) ++sp;
      const bool skip = sp < spans_.size() && spans_[sp].begin <= i &&
                        (spans_[sp].tok == core::Tok::String || spans_[sp].tok == core::Tok::Comment ||
                         spans_[sp].tok == core::Tok::Preproc);
      if (skip) continue;
      const char c = text[i];
      if (c == '(' || c == '[' || c == '{') ++depth;
      else if ((c == ')' || c == ']' || c == '}') && depth > 0) --depth;
    }
  }
  row_depth_[static_cast<size_t>(line_count)] = depth;
}

void EditorView::set_folds(bool on) {
  if (folds_on_ == on) return;
  folds_on_ = on;
  folded_.clear();
  folds_.clear();
  folds_version_ = static_cast<size_t>(-1);
  ++fold_rev_;
  if (adv_ > 0) layout();
}

void EditorView::set_folding_ranges(std::vector<std::pair<int, int>> ranges, unsigned version) {
  if (version != doc_.version()) return;
  lsp_folds_.clear();
  lsp_folds_.reserve(ranges.size());
  for (const auto& [start, end] : ranges) {
    if (start >= 0 && end > start) lsp_folds_.push_back({start, end});
  }
  std::sort(lsp_folds_.begin(), lsp_folds_.end());
  lsp_folds_version_ = version;
  folds_version_ = static_cast<size_t>(-1);
  ++fold_rev_;
  if (adv_ > 0) layout();
}

void EditorView::refresh_folds() {
  if (folds_version_ == doc_.version()) return;
  folds_version_ = doc_.version();
  folds_.clear();
  if (!folds_on_) return;  // 折叠关掉时不扫区间，行号列也就没有箭头
  const int total = doc_.line_count();
  if (lsp_folds_version_ == doc_.version() && !lsp_folds_.empty()) {
    for (const auto& [start, end] : lsp_folds_) {
      if (start >= 0 && end > start && start < total) {
        folds_.push_back({start, std::min(end, total)});
      }
    }
  } else {
  const std::string& text = doc_.text();
  std::vector<int> indent(static_cast<size_t>(total), 0);
  std::vector<char> blank(static_cast<size_t>(total), 1);
  for (int r = 0; r < total; ++r) {
    const size_t lb = doc_.line_begin(r);
    const size_t le = doc_.line_end(r);
    int n = 0;
    bool has = false;
    for (size_t i = lb; i < le; ++i) {
      const char ch = text[i];
      if (ch == ' ') ++n;
      else if (ch == '\t') n += 4;
      else { has = true; break; }
    }
    indent[static_cast<size_t>(r)] = n;
    blank[static_cast<size_t>(r)] = has ? 0 : 1;
  }
  int r = 0;
  while (r < total) {
    if (blank[static_cast<size_t>(r)]) { ++r; continue; }
    // 只看下一个非空行：紧跟空行的普通语句不该长出折叠箭头
    int next = r + 1;
    while (next < total && blank[static_cast<size_t>(next)]) ++next;
    if (next < total && indent[static_cast<size_t>(next)] > indent[static_cast<size_t>(r)]) {
      int end = next;
      while (end < total && (blank[static_cast<size_t>(end)] || indent[static_cast<size_t>(end)] > indent[static_cast<size_t>(r)]))
        ++end;
      folds_.push_back({r, end});
    }
    ++r;
  }
  }
  // 折叠区间是嵌套的，记下每个折叠的父折叠，判断某行是否被藏起来时顺着父链往上找
  fold_parent_.assign(folds_.size(), -1);
  std::vector<size_t> stack;
  for (size_t i = 0; i < folds_.size(); ++i) {
    while (!stack.empty() && folds_[stack.back()].second <= folds_[i].first) stack.pop_back();
    fold_parent_[i] = stack.empty() ? -1 : static_cast<int>(stack.back());
    stack.push_back(i);
  }
  std::set<int> keep;
  for (const int row : folded_)
    if (has_fold(row)) keep.insert(row);
  folded_ = std::move(keep);
}

bool EditorView::hidden(int row) const {
  auto it = std::lower_bound(folds_.begin(), folds_.end(), row,
                             [](const std::pair<int, int>& f, int r) { return f.first < r; });
  if (it == folds_.begin()) return false;
  for (int i = static_cast<int>(it - folds_.begin()) - 1; i >= 0; i = fold_parent_[static_cast<size_t>(i)]) {
    if (row < folds_[static_cast<size_t>(i)].second && folded_.count(folds_[static_cast<size_t>(i)].first))
      return true;
  }
  return false;
}

bool EditorView::has_fold(int row) const {
  auto it = std::lower_bound(folds_.begin(), folds_.end(), std::pair<int, int>{row, -1});
  return it != folds_.end() && it->first == row;
}

void EditorView::toggle_fold(int row) {
  if (!folds_on_) return;
  ++fold_rev_;
  if (folded_.count(row)) folded_.erase(row);
  else if (has_fold(row)) folded_.insert(row);
  ensure_visible();
}

void EditorView::fold_current(bool expand) {
  refresh_folds();
  if (expand) unfold_at(row_);
  else if (has_fold(row_)) toggle_fold(row_);
}

void EditorView::fold_all() {
  if (!folds_on_) return;
  refresh_folds();
  for (const auto& f : folds_) folded_.insert(f.first);
  ++fold_rev_;
  ensure_visible();
}

void EditorView::fold_to_level(int level) {
  if (!folds_on_) return;
  refresh_folds();
  folded_.clear();
  // 按实际出现过的缩进层级数，而不是固定的 4 空格——两空格缩进的文件也能用
  std::vector<int> inds;
  for (const auto& f : folds_) inds.push_back(indent_of(row_text(doc_, f.first)));
  std::sort(inds.begin(), inds.end());
  inds.erase(std::unique(inds.begin(), inds.end()), inds.end());
  const size_t idx = static_cast<size_t>(std::max(1, level) - 1);
  if (idx < inds.size()) {
    for (const auto& f : folds_) {
      if (indent_of(row_text(doc_, f.first)) == inds[idx]) folded_.insert(f.first);
    }
  }
  ++fold_rev_;
  ensure_visible();
}

void EditorView::unfold_all() {
  ++fold_rev_;
  folded_.clear();
  ensure_visible();
}

void EditorView::unfold_at(int row) {
  refresh_folds();
  if (folded_.count(row)) {
    ++fold_rev_;
    folded_.erase(row);
    ensure_visible();
    return;
  }
  // 目标行可能被多层折叠包住；逐层展开到真的可见，而不是只展开最内层。
  while (hidden(row)) {
    bool erased = false;
    for (auto it = folds_.rbegin(); it != folds_.rend(); ++it)
      if (it->first <= row && row < it->second) {
        ++fold_rev_;
        folded_.erase(it->first);
        erased = true;
        break;
      }
    if (!erased) break;
  }
  ensure_visible();
}

int EditorView::next_visible_row(int row, int dir) const {
  const int total = doc_.line_count();
  for (int r = row + dir; r >= 0 && r < total; r += dir)
    if (!hidden(r)) return r;
  return row;
}

void EditorView::draw(Painter& p, bool allow_scroll_blit) {
  if (w_ <= 0 || h_ <= 0 || adv_ <= 0) return;
  refresh_spans();
  layout();

  const Theme& t = *theme_;
  const std::string& text = doc_.text();
  const double editor_h = h_ - status_h_;
  const size_t cur = cursor_offset();
  const bool sel = has_selection();
  const size_t sel_begin = sel ? std::min(anchor_, cur) : 0;
  const size_t sel_end = sel ? std::max(anchor_, cur) : 0;

  const int total = doc_.line_count();
  const double mm = minimap_width();
  refresh_folds();
  rebuild_segs();
  const int total_v = visual_total();
  if (wrap_) {
    scroll_x_ = 0.0;
  } else {
    const double max_scroll = hscroll_max_scroll();
    if (scroll_x_ > max_scroll) scroll_x_ = max_scroll;
  }
  const double content_x = text_x_ - (wrap_ ? 0 : scroll_x_);
  draw_scroll_ = vscroll_.step_frame();
  const double dpr = std::max(1.0, p.pixel_scale());
  const double raw_pos =
      std::clamp(draw_scroll_, 0.0, static_cast<double>(std::max(0, total_v - 1)));
  // 按设备像素格对齐滚动偏移：在 1.25x / 1.5x / 2x 缩放下 scroll_copy 位移严格是整数物理像素。
  const double snapped_px = std::round(raw_pos * lh_ * dpr) / dpr;
  const double pos = lh_ > 0.0 ? snapped_px / lh_ : raw_pos;
  const int top_i = static_cast<int>(std::floor(pos));
  const double sub = pos - static_cast<double>(top_i);
  const std::vector<int>& sticky = cached_sticky_rows_at(pos);
  const double sticky_h = static_cast<double>(sticky.size()) * lh_;
  const double prev_sticky_h = static_cast<double>(cached_sticky_rows_.size()) * lh_;
  const bool sticky_changed = (sticky != cached_sticky_rows_);
  const double copy_top = std::max(sticky_h, prev_sticky_h);
  const int cover_rows =
      lh_ > 0.0
          ? std::max(rows_ + 1,
                     static_cast<int>(std::ceil((editor_h - (top_ - sub * lh_)) / lh_)))
          : (rows_ + 1);
  const int shown = std::min(cover_rows, total_v - top_i);
  const bool hbar_visible = !wrap_ && hscroll_max_scroll() > 0.0;
  const double hbar_reserve = hbar_visible ? 14.0 : 0.0;
  const bool state_unchanged =
      scroll_cache_valid_ && status_h_ <= 0.0 &&
      cached_w_ == w_ && cached_h_ == h_ && cached_doc_ver_ == doc_.version() &&
      cached_spans_ver_ == spans_version_ && cached_folds_ver_ == folds_version_ &&
      cached_fold_rev_ == fold_rev_ && cached_cursor_ == cur && cached_anchor_ == anchor_ &&
      cached_selecting_ == sel && cached_extra_sel_ == extra_sel_.size() &&
      cached_wrap_ == wrap_ && cached_hbar_visible_ == hbar_visible &&
      cached_scroll_x_ == scroll_x_ &&
      cached_debug_row_ == debug_row_ && cached_inline_rev_ == inline_rev_ &&
      cached_preedit_ == !preedit_text_.empty() && cached_marks_count_ == marks_.size() &&
      cached_git_count_ == git_marks_.size() && cached_hot_git_row_ == hot_git_row_ &&
      cached_nav_begin_ == nav_link_begin_ && cached_nav_end_ == nav_link_end_ &&
      cached_finds_count_ == matches_.size() &&
      cached_find_cur_ == match_cur_ && cached_bps_ == breakpoints_.size() &&
      cached_render_ws_ == render_ws_ && cached_indent_guides_ == indent_guides_ &&
      cached_mm_ == mm && cached_total_v_ == total_v;

  const double scroll_x_end =
      std::max(0.0, static_cast<double>(w_) - mm - (total_v > rows_ ? 10.0 : 0.0));
  const double dy_px = cached_scroll_px_ - snapped_px;
  bool blit_mode = false;
  Rect dirty_strip{};
  Rect stale_sticky_band{};
  Rect stale_bottom_band{};
  // 冻结层数变化时仅把新旧冻结区并集 [0, copy_top) 标脏重绘，正文区继续走 scroll_copy，
  // 避免每次跨过 def / for 作用域边界就退化成全编辑区重绘；横向滚动条区域不参与纵向位块拷贝。
  const double scroll_bot = std::max(copy_top, editor_h - hbar_reserve);
  const Rect scroll_box{0, copy_top, scroll_x_end, std::max(0.0, scroll_bot - copy_top)};
  if (allow_scroll_blit && state_unchanged && scroll_box.h > 4.0 &&
      std::abs(dy_px) < scroll_box.h - 4.0) {
    if (dy_px == 0.0 && !sticky_changed) {
      // 亚像素滚动尚未跨越整像素边界（pos/minimap/scrollbar 与上一帧完全一致），零绘制零交换。
      last_frame_update_ = FrameUpdate{};
      return;
    } else if (dy_px == 0.0 || p.scroll_copy(scroll_box, dy_px)) {
      blit_mode = true;
      if (sticky_changed && copy_top > 0.0 && scroll_x_end > 0.0) {
        stale_sticky_band = Rect{0, 0, scroll_x_end, std::min(editor_h, copy_top)};
      }
      // 脏条带按整行边界外扩，绝不从文字字形腰部横切（避免半新半旧像素拼接割裂）。
      const double y_base = top_ - sub * lh_;
      if (dy_px < 0.0) {
        // 向下滚动时 scroll_box 在 scroll_bot 处截断，脏条带需从 scroll_bot - |dy_px| 一直覆盖到 editor_h，
        // 同步重绘新露出正文与底部横向滚动条下方的文字，避免底边 14px 留下残影。
        const double sh = std::min(editor_h, std::abs(dy_px) + hbar_reserve + top_ + 2.0);
        const double raw_top = std::max(0.0, editor_h - sh);
        const int first_i =
            std::max(0, static_cast<int>(std::floor((raw_top - y_base) / lh_)));
        const double snap_top = std::min(
            raw_top, std::max(0.0, std::floor(y_base + static_cast<double>(first_i) * lh_)));
        dirty_strip = Rect{0, snap_top, scroll_x_end, editor_h - snap_top};
      } else if (dy_px > 0.0) {
        const double raw_top = copy_top;
        const double raw_bot = std::min(editor_h, copy_top + std::abs(dy_px) + top_ + 2.0);
        const int first_i =
            std::max(0, static_cast<int>(std::floor((raw_top - y_base) / lh_)));
        const int last_i =
            std::max(first_i, static_cast<int>(std::floor((raw_bot - y_base) / lh_)));
        // 冻结行未变时跳过重绘 [0, copy_top)，dirty_strip 不得越过 copy_top 上探擦掉冻结头底边。
        const double snap_top =
            copy_top <= 0.0 ? 0.0
                            : (sticky_changed
                                   ? std::min(raw_top,
                                              std::max(0.0, std::floor(y_base + first_i * lh_)))
                                   : copy_top);
        const double snap_bot = std::max(
            raw_bot, std::min(editor_h, std::ceil(y_base + static_cast<double>(last_i + 1) * lh_)));
        dirty_strip = Rect{0, snap_top, scroll_x_end, std::max(0.0, snap_bot - snap_top)};
        // 向上滚动且存在横向滚动条时，[scroll_bot, editor_h) 未参与 scroll_copy，需要单独整行重绘。
        if (hbar_visible && scroll_bot < editor_h && scroll_x_end > 0.0) {
          const double raw_bt = std::max(copy_top, scroll_bot - 2.0);
          const int fb = std::max(0, static_cast<int>(std::floor((raw_bt - y_base) / lh_)));
          const double snap_bt = std::max(
              copy_top, std::min(raw_bt, std::floor(y_base + static_cast<double>(fb) * lh_)));
          if (snap_bt < editor_h) {
            stale_bottom_band = Rect{0, snap_bt, scroll_x_end, editor_h - snap_bt};
          }
        }
      }
    }
  }
  const auto in_band = [&](const Rect& band, double y) {
    return !band.empty() && !(y + lh_ + lh_ <= band.y || y - lh_ >= band.bottom());
  };

  p.save();
  p.clip({0, 0, static_cast<double>(w_), static_cast<double>(h_)});
  if (!blit_mode) {
    p.fill({0, 0, static_cast<double>(w_), static_cast<double>(h_)}, t.window);
    // 行号槽（状态栏背景延后到正文字段之后再画，避免底部半行或高光压线）
    p.fill({0, 0, gutter_, editor_h}, t.sidebar);
    p.fill({gutter_, 0, 1, editor_h}, t.hairline);
  } else {
    const double blank_top = (dy_px < 0.0 && sticky_h <= 0.0) ? std::max(0.0, top_ - sub * lh_) : 0.0;
    if (blank_top > 0.0) {
      const double gw = std::min(gutter_, scroll_x_end);
      const double bt_px = std::ceil(blank_top);
      p.fill({0, 0, scroll_x_end, bt_px}, t.window);
      if (gw > 0) p.fill({0, 0, gw, bt_px}, t.sidebar);
      if (gutter_ < scroll_x_end) p.fill({gutter_, 0, 1, bt_px}, t.hairline);
      const double code_x = std::min(scroll_x_end, gutter_ + 1.0);
      if (bt_px > blank_top && scroll_x_end > code_x && top_i < total_v) {
        const int top_r = segs_[static_cast<size_t>(top_i)].row;
        if (top_r == row_) {
          p.fill({code_x, blank_top, scroll_x_end - code_x, bt_px - blank_top}, t.elevated);
        }
        if (top_r == debug_row_) {
          p.fill({code_x, blank_top, scroll_x_end - code_x, bt_px - blank_top},
                 t.syntax_type.with_alpha(0.22));
        }
      }
    }
    if (!dirty_strip.empty()) {
      const double gw = std::min(gutter_, dirty_strip.w);
      p.fill(dirty_strip, t.window);
      if (gw > 0) p.fill({0, dirty_strip.y, gw, dirty_strip.h}, t.sidebar);
      if (gutter_ < dirty_strip.w) p.fill({gutter_, dirty_strip.y, 1, dirty_strip.h}, t.hairline);
    }
  }
  const auto is_bracket = [](char c) {
    return c == '(' || c == ')' || c == '[' || c == ']' || c == '{' || c == '}';
  };
  size_t bracket_at = std::string::npos;
  if (cur < text.size() && is_bracket(text[cur])) bracket_at = cur;
  else if (cur > 0 && is_bracket(text[cur - 1])) bracket_at = cur - 1;
  const size_t bracket_mate = bracket_at == std::string::npos ? std::string::npos : match_bracket(bracket_at);
  int b1_seg = -1, b2_seg = -1;
  double b1_x = 0, b2_x = 0;
  if (bracket_mate != std::string::npos) {
    b1_seg = visual_index(doc_.row_of(bracket_at), bracket_at);
    b2_seg = visual_index(doc_.row_of(bracket_mate), bracket_mate);
    b1_x = content_x + width_between(segs_[static_cast<size_t>(b1_seg)].begin, bracket_at);
    b2_x = content_x + width_between(segs_[static_cast<size_t>(b2_seg)].begin, bracket_mate);
  }
  const int cur_seg = visual_index(row_, cur);

  const auto draw_gutter_marks = [&](int r, double y) {
    if (blame_w_ > 0.0 && static_cast<size_t>(r) < blame_lines_.size()) {
      const core::GitBlameLine& bl = blame_lines_[static_cast<size_t>(r)];
      const bool same_prev =
          r > 0 && blame_lines_[static_cast<size_t>(r - 1)].hash == bl.hash && !bl.hash.empty();
      p.fill({gutter_ - blame_w_ + 2.0, y, blame_w_ - 6.0, lh_}, t.sidebar.with_alpha(0.55));
      if (!same_prev && !bl.short_hash.empty()) {
        p.save();
        p.clip({gutter_ - blame_w_ + 4.0, y, blame_w_ - 10.0, lh_});
        const std::string tag = bl.short_hash + " " + bl.author;
        p.text(gutter_ - blame_w_ + 6.0, y + asc_, tag,
               r == row_ ? t.accent : t.text_tertiary);
        p.restore();
      }
    }
    const double num_edge = gutter_ - blame_w_;
    if (breakpoints_.count(r + 1)) {
      p.fill({num_edge - 11, y + lh_ / 2 - 3.5, 7, 7}, t.syntax_error);
    }
    if (folds_on_ && has_fold(r)) {
      p.text(4, y + asc_, folded_.count(r) ? "\uf285" : "\uf282",
             folded_.count(r) ? t.accent : t.text_tertiary);
    }
    if (const auto git = git_marks_.find(r); git != git_marks_.end()) {
      const Color bar = git->second == '+' ? Color::hex(0x2DA44E)
                        : git->second == '-' ? Color::hex(0xDC322F)
                                             : Color::hex(0x268BD2);
      bool hot = false;
      if (hot_git_row_ >= 0 && git_marks_.count(hot_git_row_)) {
        if (r == hot_git_row_) {
          hot = true;
        } else if (r < hot_git_row_) {
          hot = true;
          for (int k = r + 1; k <= hot_git_row_; ++k) {
            if (!git_marks_.count(k)) {
              hot = false;
              break;
            }
          }
        } else {
          hot = true;
          for (int k = hot_git_row_; k <= r; ++k) {
            if (!git_marks_.count(k)) {
              hot = false;
              break;
            }
          }
        }
      }
      const double bx = git_bar_x();
      if (hot) {
        p.fill({bx - 2.0, y, 8.0, lh_}, bar.with_alpha(0.18));
        p.fill_rounded({bx - 0.5, y, 5.5, lh_}, 1.5, bar);
      } else {
        p.fill_rounded({bx, y, 4.0, lh_}, 1.0, bar.with_alpha(0.85));
      }
    }
    const std::string num = std::to_string(r + 1);
    const double nw = static_cast<double>(num.size()) * adv_;
    if (show_numbers_)
      p.text(num_edge - 14 - nw, y + asc_, num, r == row_ ? t.text_secondary : t.text_tertiary);
  };

  // 第一遍：当前行底色 + 行号（裁剪在编辑区高度内，防止末尾半行溢出到状态栏）
  auto draw_pass1_band = [&](const Rect& band, bool is_full) {
    p.save();
    p.clip(band);
    for (int i = 0; i < shown; ++i) {
      const double y = top_ - sub * lh_ + static_cast<double>(i) * lh_;
      // 脏条带重绘时连带裁剪绘制上下相邻一行：某些 CJK 回退字体的字形/抗锯齿会
      // 轻微溢出本行盒，只画条带内整行会在条带边界切掉邻行字形造成像素差异。
      if (!is_full && !in_band(band, y)) continue;
      const Seg& sg = segs_[static_cast<size_t>(top_i + i)];
      const int r = sg.row;
      const bool head = sg.begin == doc_.line_begin(r);
      if (r == row_)
        p.fill({gutter_ + 1, y, static_cast<double>(w_) - gutter_ - 1 - mm, lh_}, t.elevated);
      if (r == debug_row_)
        p.fill({gutter_ + 1, y, static_cast<double>(w_) - gutter_ - 1 - mm, lh_},
               t.syntax_type.with_alpha(0.22));
      if (!head) continue;
      // Git 冲突标记行淡色背景高亮（<<<<<<< / ======= / >>>>>>>）
      {
        const std::string_view line_sv =
            std::string_view(text).substr(sg.begin, doc_.line_end(r) - sg.begin);
        if (line_sv.rfind("<<<<<<<", 0) == 0)
          p.fill({gutter_ + 1, y, static_cast<double>(w_) - gutter_ - 1 - mm, lh_},
                 t.accent.with_alpha(0.14));
        else if (line_sv.rfind("=======", 0) == 0)
          p.fill({gutter_ + 1, y, static_cast<double>(w_) - gutter_ - 1 - mm, lh_},
                 t.syntax_type.with_alpha(0.14));
        else if (line_sv.rfind(">>>>>>>", 0) == 0)
          p.fill({gutter_ + 1, y, static_cast<double>(w_) - gutter_ - 1 - mm, lh_},
                 t.syntax_string.with_alpha(0.14));
      }
      draw_gutter_marks(r, y);
    }
    p.restore();
  };
  if (!blit_mode) {
    draw_pass1_band(Rect{0, 0, static_cast<double>(w_), editor_h}, true);
  } else {
    if (!stale_sticky_band.empty()) {
      p.fill(stale_sticky_band, t.window);
      const double gw = std::min(gutter_, stale_sticky_band.w);
      if (gw > 0) p.fill({0, 0, gw, stale_sticky_band.h}, t.sidebar);
      if (gutter_ < stale_sticky_band.w)
        p.fill({gutter_, 0, 1, stale_sticky_band.h}, t.hairline);
      draw_pass1_band(stale_sticky_band, false);
    }
    if (!dirty_strip.empty()) {
      draw_pass1_band(dirty_strip, false);
    }
    if (!stale_bottom_band.empty()) {
      p.fill(stale_bottom_band, t.window);
      const double gw = std::min(gutter_, stale_bottom_band.w);
      if (gw > 0) p.fill({0, stale_bottom_band.y, gw, stale_bottom_band.h}, t.sidebar);
      if (gutter_ < stale_bottom_band.w)
        p.fill({gutter_, stale_bottom_band.y, 1, stale_bottom_band.h}, t.hairline);
      draw_pass1_band(stale_bottom_band, false);
    }
  }

  // 光标所在标识符的其他出现处，套个淡框（VS Code 的 occurrencesHighlight，默认开）
  std::string occ_word;
  size_t occ_self = std::string::npos;
  {
    const auto is_word = [](unsigned char c) {
      return std::isalnum(c) != 0 || c == '_' || c == '~';
    };
    if (!sel && cur < text.size() && is_word(static_cast<unsigned char>(text[cur]))) {
      const size_t olb = doc_.line_begin(doc_.row_of(cur));
      const size_t ole = doc_.line_end(doc_.row_of(cur));
      size_t ob = cur;
      size_t oe = cur;
      constexpr size_t kMaxOccurrenceWord = 256;
      while (ob > olb && cur - ob < kMaxOccurrenceWord / 2 &&
             is_word(static_cast<unsigned char>(text[ob - 1])))
        --ob;
      while (oe < ole && oe - cur < kMaxOccurrenceWord / 2 &&
             is_word(static_cast<unsigned char>(text[oe])))
        ++oe;
      const bool bounded_left = ob == olb || !is_word(static_cast<unsigned char>(text[ob - 1]));
      const bool bounded_right = oe == ole || !is_word(static_cast<unsigned char>(text[oe]));
      if (oe - ob >= 2 && bounded_left && bounded_right) {
        occ_word = text.substr(ob, oe - ob);
        occ_self = ob;
      }
    }
  }

  // 第二遍：选区 + 文本 + 光标
  auto draw_pass2_band = [&](const Rect& band, bool is_full) {
    p.save();
    p.clip(band);
    p.begin_text_batch();
    bool cursor_visible = false;
    double cursor_x = 0;
    double cursor_y = 0;
    bool preedit_visible = false;
    double preedit_x = 0;
    double preedit_w = 0;
    // 配对括号不在同一行时，用一条竖线连接块左边界（std::min(b1_x, b2_x)），绝不从行尾 '{' 垂直穿插代码块正文。
    if (b1_seg >= top_i && b2_seg > b1_seg && b2_seg < top_i + shown) {
      const double min_bx = std::min(b1_x, b2_x);
      if (min_bx >= content_x + adv_ * 0.5) {
        const double gy1 =
            top_ - sub * lh_ + static_cast<double>(b1_seg - top_i) * lh_ + lh_ * 0.9;
        const double gy2 = top_ - sub * lh_ + static_cast<double>(b2_seg - top_i) * lh_;
        if (gy2 > gy1) {
          p.fill({min_bx + adv_ * 0.45, gy1, 1, gy2 - gy1}, t.text_tertiary.with_alpha(0.35));
        }
      }
    }
    for (int i = 0; i < shown; ++i) {
      const double y = top_ - sub * lh_ + static_cast<double>(i) * lh_;
      // 脏条带重绘时连带裁剪绘制上下相邻一行：某些 CJK 回退字体的字形/抗锯齿会
      // 轻微溢出本行盒，只画条带内整行会在条带边界切掉邻行字形造成像素差异。
      if (!is_full && !in_band(band, y)) continue;
      const Seg& sg = segs_[static_cast<size_t>(top_i + i)];
      const int r = sg.row;
      const bool head = sg.begin == doc_.line_begin(r);
      const double baseline = y + asc_;
      const size_t lb = sg.begin;
      const size_t le = sg.end;

    if (indent_guides_ && head) {
      const int indent = indent_of(row_text(doc_, r));
      for (int level = indent_width_; level <= indent; level += indent_width_) {
        p.fill({content_x + level * adv_, y, 1, lh_}, t.hairline.with_alpha(0.55));
      }
    }
    draw_matches(p, y, lb, le, t, wrap_ ? 0 : scroll_x_);

    if (sel && sel_end > lb && sel_begin <= le) {
      const size_t a = std::max(sel_begin, lb);
      const size_t b = std::min(sel_end, le);
      double x1 = content_x + width_between(lb, a);
      double x2 = content_x + width_between(lb, b);
      if (x2 <= x1) x2 = x1 + adv_ * 0.6;
      p.fill({x1, y, x2 - x1, lh_}, t.selection);
      // 被选中的行上，把空格和制表符画成小点/短横（和 VS Code 的 renderWhitespace=selection 一致）
      if (render_ws_) {
        double wx = x1;
        for (size_t i = a; i < b;) {
          const unsigned char ch = static_cast<unsigned char>(text[i]);
          const size_t n = core::utf8_len(ch);
          if (ch == ' ')
            p.fill({wx + adv_ * 0.4, y + lh_ * 0.55, 2, 2}, t.text_tertiary);
          else if (ch == '\t')
            p.fill({wx + 1, y + lh_ * 0.4, std::max(3.0, adv_ - 2), 1}, t.text_tertiary);
          wx += advance_at(text, i);
          i += std::min(n, b - i);
        }
      }
    }
    if (!occ_word.empty()) {
      size_t at = lb;
      while (at < le) {
        const size_t k = text.find(occ_word, at);
        if (k == std::string::npos || k >= le) break;
        at = k + occ_word.size();
        if (k + occ_word.size() > le) break;
        if (k == occ_self) continue;
        const double x1 = content_x + width_between(lb, k);
        const double x2 = content_x + width_between(lb, k + occ_word.size());
        p.frame({x1 + 0.5, y + 1, x2 - x1, lh_ - 2}, t.text_tertiary.with_alpha(0.6), 1.0);
      }
    }

    for (const auto& ms : extra_sel_) {
      if (ms.first == ms.second) {  // 零宽：多光标，画一根细竖线
        if (ms.first < lb || ms.first > le) continue;
        const double cx = content_x + width_between(lb, std::clamp(ms.first, lb, le));
        p.fill({cx, y + 2, 2.0, lh_ - 4}, t.accent);
        continue;
      }
      if (ms.second <= lb || ms.first >= le) continue;
      const double x1 = content_x + width_between(lb, std::max(ms.first, lb));
      const double x2 = content_x + width_between(lb, std::min(ms.second, le));
      p.fill({x1, y, std::max(adv_ * 0.5, x2 - x1), lh_}, t.selection);
    }

    const bool draw_preedit_here = (top_i + i == cur_seg) && !preedit_text_.empty();
    if (draw_preedit_here) {
      // 该行需要按光标位置拆分并局部裁剪，先冲刷前面的批处理。
      p.end_text_batch();
      preedit_visible = true;
      preedit_x = content_x + width_between(lb, std::clamp(cur, lb, le));
      preedit_w = p.text_width(preedit_text_);
      if (cur > lb) {
        p.save();
        p.clip({gutter_ + 1, y, std::max(0.0, preedit_x - (gutter_ + 1)), lh_});
        draw_line_text(p, y, lb, le, text, wrap_ ? 0 : scroll_x_);
        p.restore();
      }
      if (cur < le) {
        const double tail_x = preedit_x + preedit_w;
        p.save();
        p.clip({tail_x, y, std::max(0.0, static_cast<double>(w_) - mm - tail_x), lh_});
        OffsetPainter shifted(p, preedit_w, 0);
        draw_line_text(shifted, y, lb, le, text, wrap_ ? 0 : scroll_x_);
        p.restore();
      }
      p.fill({preedit_x, y, preedit_w, lh_}, t.elevated);
      p.text(preedit_x, baseline, preedit_text_, t.text_primary);
      p.fill({preedit_x, y + lh_ - 2.0, preedit_w, 1.5}, t.accent);
      const size_t pc = std::min(preedit_text_.size(),
                                 static_cast<size_t>(std::max(0, preedit_cursor_)));
      const double pc_x = preedit_x + p.text_width(std::string_view(preedit_text_).substr(0, pc));
      p.fill({pc_x, y + 2, 2.0, lh_ - 4}, t.accent);
      p.begin_text_batch();
    } else {
      draw_line_text(p, y, lb, le, text, wrap_ ? 0 : scroll_x_);
    }
    if (folded_.count(r) && sg.end == doc_.line_end(r)) {
      const double fx = content_x + width_between(lb, le) + adv_ + (draw_preedit_here ? preedit_w : 0);
      p.text(fx, baseline, "...", t.syntax_comment);
    }

    // 调试内联值：行末显示该行涉及的当前变量值，随每次单步更新。
    // 长行或自动换行时行尾在视口外，改为右侧叠加显示，保证变量值不会被挤没。
    if (head) {
      if (auto it = inline_values_.find(r); it != inline_values_.end() && !it->second.empty()) {
        const double right_limit = static_cast<double>(w_) - mm - 20.0;
        const double natural_ix =
            content_x + width_between(lb, le) + adv_ * 2 + (draw_preedit_here ? preedit_w : 0);
        double text_max = right_limit - natural_ix - 10.0;
        const bool overlay = text_max < adv_ * 6.0;
        if (overlay) {
          const double code_w = std::max(1.0, right_limit - text_x_);
          text_max = std::min(right_limit - text_x_ - 10.0,
                              std::max(adv_ * 10.0, code_w * 0.5));
        }
        if (text_max > adv_ * 2.0) {
          std::string shown = it->second;
          if (p.text_width(shown) > text_max) {
            const double ell = p.text_width("...");
            while (!shown.empty()) {
              const size_t prev = core::utf8_prev(shown, shown.size());
              shown.resize(prev);
              if (p.text_width(shown) + ell <= text_max) break;
            }
            shown += "...";
          }
          const double tw = p.text_width(shown);
          const double ix = overlay ? (right_limit - 5.0 - tw) : natural_ix;
          const Rect chip{ix - 5.0, y + 2.0, tw + 10.0, std::max(8.0, lh_ - 4.0)};
          const bool light = is_light_theme(t);
          p.fill_rounded(chip, 3.5, t.accent.with_alpha(light ? 0.10 : 0.16));
          p.frame_rounded(chip, 3.5, t.accent.with_alpha(light ? 0.38 : 0.45), 1.0);
          p.text(ix, y + asc_, shown, t.accent);
        }
      }
    }

    // Cmd/Ctrl 悬停跳转下划线
    if (nav_link_end_ > nav_link_begin_ && nav_link_end_ > lb && nav_link_begin_ < le) {
      const size_t b = std::clamp(nav_link_begin_, lb, le);
      const size_t e = std::clamp(nav_link_end_, lb, le);
      if (e > b) {
        const double x1 = content_x + width_between(lb, b);
        const double x2 = content_x + width_between(lb, e);
        p.fill({x1, baseline + 2.0, std::max(adv_ * 0.5, x2 - x1), 1.2}, t.accent);
      }
    }

    // 诊断下划线：错误红、警告黄、提示蓝
    for (const Mark& m : marks_) {
      if (m.row != r) continue;
      const size_t b = std::clamp(m.begin, lb, le);
      const size_t e = std::clamp(m.end, b, le);
      double x1 = content_x + width_between(lb, b);
      double x2 = content_x + width_between(lb, e);
      if (x2 - x1 < adv_ * 0.5) x2 = x1 + adv_ * 0.6;
      const Color color = m.severity <= 1 ? t.syntax_error : (m.severity == 2 ? t.syntax_type : t.accent);
      p.fill({x1, y + lh_ - 2.5, x2 - x1, 1.5}, color);
    }

    if (top_i + i == cur_seg) {
      cursor_visible = true;
      cursor_x = content_x + width_between(lb, std::clamp(cur, lb, le));
      cursor_y = y;
    }
  }
    p.end_text_batch();
    // 光标和括号框压在文字上面，批处理把文本延后绘制后必须单独补画；有行内组字时用组字光标代替主光标。
    if (cursor_visible && !preedit_visible)
      p.fill({cursor_x, cursor_y + 2, 2.0, lh_ - 4}, t.accent);
    {
      const Color c = t.text_secondary.with_alpha(0.5);
      if (b1_seg >= top_i && b1_seg < top_i + shown) {
        const double y = top_ - sub * lh_ + static_cast<double>(b1_seg - top_i) * lh_;
        p.frame({b1_x - 1, y, adv_ + 1, lh_}, c, 1);
      }
      if (b2_seg >= top_i && b2_seg < top_i + shown) {
        const double y = top_ - sub * lh_ + static_cast<double>(b2_seg - top_i) * lh_;
        p.frame({b2_x - 1, y, adv_ + 1, lh_}, c, 1);
      }
    }
    p.restore();
  };
  if (!blit_mode) {
    draw_pass2_band(
        Rect{gutter_ + 1.0, 0, std::max(0.0, scroll_x_end - gutter_ - 1.0), editor_h}, true);
  } else {
    if (!stale_sticky_band.empty()) {
      draw_pass2_band(Rect{gutter_ + 1.0, stale_sticky_band.y,
                           std::max(0.0, stale_sticky_band.w - gutter_ - 1.0),
                           stale_sticky_band.h},
                      false);
    }
    if (!dirty_strip.empty()) {
      draw_pass2_band(Rect{gutter_ + 1.0, dirty_strip.y,
                           std::max(0.0, dirty_strip.w - gutter_ - 1.0), dirty_strip.h},
                      false);
    }
    if (!stale_bottom_band.empty()) {
      draw_pass2_band(Rect{gutter_ + 1.0, stale_bottom_band.y,
                           std::max(0.0, stale_bottom_band.w - gutter_ - 1.0),
                           stale_bottom_band.h},
                      false);
    }
  }

  // 增量平移帧中，滚动条与缩略图区域必须自己清底再画，避免半透明滚动条滑块反复叠加残影；
  // 同时把落在滚动条带内的当前行/调试行高光尾段与粘性头右端底色/分隔线补齐，与整帧重绘像素完全一致。
  if (blit_mode && scroll_x_end < static_cast<double>(w_)) {
    const double right_w = static_cast<double>(w_) - mm - scroll_x_end;
    if (right_w > 0.0) {
      p.fill({scroll_x_end, 0, right_w, editor_h}, t.window);
      p.save();
      p.clip({scroll_x_end, 0, right_w, editor_h});
      for (int i = 0; i < shown; ++i) {
        const int r = segs_[static_cast<size_t>(top_i + i)].row;
        if (r != row_ && r != debug_row_) continue;
        const double y = top_ - sub * lh_ + static_cast<double>(i) * lh_;
        if (r == row_) p.fill({scroll_x_end, y, right_w, lh_}, t.elevated);
        if (r == debug_row_)
          p.fill({scroll_x_end, y, right_w, lh_}, t.syntax_type.with_alpha(0.22));
      }
      if (!sticky_changed && !sticky.empty()) {
        double sy = 0;
        for (const int r : sticky) {
          p.fill({scroll_x_end, sy, right_w, lh_}, r == row_ ? t.elevated : t.window);
          if (r == debug_row_)
            p.fill({scroll_x_end, sy, right_w, lh_}, t.syntax_type.with_alpha(0.22));
          p.fill({scroll_x_end, sy + lh_ - 1, right_w, 1}, t.hairline);
          sy += lh_;
        }
      }
      p.restore();
    }
  }

  // 粘性滚动：把外层作用域的起始行固定在顶部（最多 3 行），连同左侧行号一起冻结。
  // 增量平移帧中若冻结行列表未变，[0, sticky_h) 未受 scroll_copy 影响，直接跳过重绘与上传。
  if (!sticky.empty() && (!blit_mode || sticky_changed)) {
    const double sw = static_cast<double>(w_) - gutter_ - 1 - mm;
    const double total_w = gutter_ + 1 + sw;
    p.save();
    p.clip({0, 0, total_w, editor_h});
    double sy = 0;
    for (const int r : sticky) {
      const size_t lb = doc_.line_begin(r);
      const size_t le = doc_.line_end(r);
      p.fill({0, sy, gutter_, lh_}, t.sidebar);
      p.fill({gutter_, sy, 1, lh_}, t.hairline);
      p.fill({gutter_ + 1, sy, sw, lh_}, r == row_ ? t.elevated : t.window);
      if (r == debug_row_) p.fill({gutter_ + 1, sy, sw, lh_}, t.syntax_type.with_alpha(0.22));
      p.save();
      p.clip({0, sy, gutter_, lh_});
      draw_gutter_marks(r, sy);
      p.restore();
      p.save();
      p.clip({gutter_ + 1, sy, std::max(0.0, scroll_x_end - gutter_ - 1.0), lh_});
      draw_line_text(p, sy, lb, le, text);
      p.restore();
      p.fill({0, sy + lh_ - 1, total_w, 1}, t.hairline);
      sy += lh_;
    }
    p.restore();
  }

  // 缩略图：短文件静止铺开；超长文件按比例同步滚动缩略图内容与视口框，避免框滑出屏幕。
  bool mm_dirty = false;
  if (mm > 0 && total > 1) {
    double vy = 0, vh = 0, mm_scroll_px = 0;
    minimap_geometry(editor_h, pos, total_v, vy, vh, mm_scroll_px);
    const bool mm_need_rebuild =
        minimap_doc_ver_ != doc_.version() || minimap_span_ver_ != spans_version_ ||
        minimap_h_ != editor_h || minimap_w_ != mm || minimap_adv_ != adv_;
    const bool mm_same = blit_mode && mm_cache_valid_ && !mm_need_rebuild &&
                         std::abs(vy - cached_mm_vy_) < 0.05 &&
                         std::abs(vh - cached_mm_vh_) < 0.05 &&
                         std::abs(mm_scroll_px - cached_mm_scroll_) < 0.05;
    if (!mm_same) {
      mm_dirty = true;
      const Rect map{static_cast<double>(w_) - mm, 0, mm, editor_h};
      p.fill(map, t.window);
      p.fill({map.x, 0, 1, editor_h}, t.hairline);
      const int vis_first =
          std::max(0, static_cast<int>(std::floor(mm_scroll_px / kMinimapLineH)));
      const int vis_last = std::min(
          total - 1, static_cast<int>(std::ceil((mm_scroll_px + editor_h) / kMinimapLineH)));
      if (mm_need_rebuild || vis_first < minimap_first_row_ || vis_last > minimap_last_row_) {
        minimap_bars_.clear();
        const int cache_first = std::max(0, vis_first - 128);
        const int cache_last = std::min(total - 1, vis_last + 128);
        const double usable = mm - 14;
        const size_t first_lb = doc_.line_begin(cache_first);
        auto span_it = std::lower_bound(
            spans_.begin(), spans_.end(), first_lb,
            [](const core::Span& sp, size_t off) { return sp.end <= off; });
        for (int r = cache_first; r <= cache_last; ++r) {
          const size_t lb = doc_.line_begin(r);
          const size_t le = doc_.line_end(r);
          size_t first = lb;
          while (first < le && (text[first] == ' ' || text[first] == '\t')) ++first;
          if (first >= le) continue;
          core::Tok tok = core::Tok::Plain;
          while (span_it != spans_.end() && span_it->end <= lb) ++span_it;
          if (span_it != spans_.end() && span_it->begin < le) tok = span_it->tok;
          const size_t scan_end = std::min(le, first + 256);
          double cols = 0;
          for (size_t i = first; i < scan_end;
               i += core::utf8_len(static_cast<unsigned char>(text[i]))) {
            cols += core::utf8_wide(text, i) ? 1.5 : 1.0;
            if (cols * adv_ * 0.14 >= usable) break;
          }
          const double bar = std::clamp(cols * adv_ * 0.14, 2.0, usable);
          const double indentx = std::clamp((first - lb) * adv_ * 0.14, 0.0, usable - bar);
          const double ry = static_cast<double>(r) * kMinimapLineH;
          minimap_bars_.push_back(MinimapBar{ry, 8.0 + indentx, bar, 1.5, tok});
        }
        minimap_doc_ver_ = doc_.version();
        minimap_span_ver_ = spans_version_;
        minimap_h_ = editor_h;
        minimap_w_ = mm;
        minimap_adv_ = adv_;
        minimap_first_row_ = cache_first;
        minimap_last_row_ = cache_last;
      }
      p.save();
      p.clip(map);
      for (const MinimapBar& mb : minimap_bars_) {
        const double y = mb.ry - mm_scroll_px;
        if (y + mb.h <= 0 || y >= editor_h) continue;
        const Color c = mb.tok == core::Tok::Plain ? t.text_tertiary : tok_color(t, mb.tok);
        p.fill({map.x + mb.x_off, y, mb.w, mb.h}, c.with_alpha(0.7));
      }
      p.fill({map.x + 1, vy, mm - 2, vh}, t.accent.with_alpha(0.10));
      p.frame({map.x + 1, vy, mm - 2, vh}, t.accent.with_alpha(0.35), 1);
      p.restore();
      cached_mm_vy_ = vy;
      cached_mm_vh_ = vh;
      cached_mm_scroll_ = mm_scroll_px;
      mm_cache_valid_ = true;
    }
  } else {
    mm_cache_valid_ = false;
  }

  // 滚动条
  if (total_v > rows_) {
    const double track_x = static_cast<double>(w_) - mm - 8.0;
    const double track_y = top_;
    const double track_h = std::max(0.0, editor_h - top_ - 6);
    p.fill({track_x, track_y, 6, track_h}, t.text_tertiary.with_alpha(0.10));
    const double thumb_h = std::max(28.0, track_h * rows_ / total_v);
    const double max_scroll = static_cast<double>(total_v - rows_);
    const double thumb_y = track_y + (track_h - thumb_h) * (pos / max_scroll);
    p.fill({track_x, thumb_y, 6, thumb_h}, t.text_tertiary.with_alpha(0.55));
  }

  // 横向滚动条：宽 CSV/长行关闭折行后能拖动或点击跳到最右侧
  if (hbar_visible && (!blit_mode || dy_px != 0.0)) {
    const Rect track = horizontal_scrollbar_rect();
    const Rect thumb = horizontal_scrollbar_thumb_rect();
    // 纵向位块拷贝已重绘底部条带，此处直接叠画半透明轨道与滑块。
    p.fill_rounded(track, 3.0, t.text_tertiary.with_alpha(0.10));
    if (!thumb.empty()) p.fill_rounded(thumb, 3.0, t.text_tertiary.with_alpha(0.55));
  }

  // 状态栏（仅在未由工作区统一接管底栏时自行绘制）
  if (status_h_ > 0) {
    draw_status_bar(p, 0, editor_h, static_cast<double>(w_), status_h_);
  }

  last_frame_update_.bounds = Rect{0, 0, static_cast<double>(w_), static_cast<double>(h_)};
  last_frame_update_.dirty_rects.clear();
  if (blit_mode) {
    last_frame_update_.has_scroll = (dy_px != 0.0);
    last_frame_update_.scroll_rect = scroll_box;
    last_frame_update_.scroll_dy = dy_px;
    const double blank_top =
        (dy_px < 0.0 && copy_top <= 0.0) ? std::max(0.0, top_ - sub * lh_) : 0.0;
    if (blank_top > 0.0 && scroll_x_end > 0.0) {
      last_frame_update_.dirty_rects.push_back(Rect{0, 0, scroll_x_end, blank_top});
    }
    if (!stale_sticky_band.empty()) {
      last_frame_update_.dirty_rects.push_back(stale_sticky_band);
    }
    if (!dirty_strip.empty()) {
      last_frame_update_.dirty_rects.push_back(dirty_strip);
    }
    if (!stale_bottom_band.empty()) {
      last_frame_update_.dirty_rects.push_back(stale_bottom_band);
    }
    if (scroll_x_end < static_cast<double>(w_)) {
      const double right_end = mm_dirty ? static_cast<double>(w_) : (static_cast<double>(w_) - mm);
      if (right_end > scroll_x_end) {
        last_frame_update_.dirty_rects.push_back(
            Rect{scroll_x_end, 0, right_end - scroll_x_end, editor_h});
      }
    }
  } else {
    last_frame_update_.has_scroll = false;
    last_frame_update_.scroll_rect = Rect{};
    last_frame_update_.scroll_dy = 0.0;
    last_frame_update_.dirty_rects.push_back(last_frame_update_.bounds);
  }

  scroll_cache_valid_ = (status_h_ <= 0.0);
  cached_sticky_ = !sticky.empty();
  cached_sticky_rows_ = sticky;
  cached_w_ = w_;
  cached_h_ = h_;
  cached_doc_ver_ = doc_.version();
  cached_spans_ver_ = spans_version_;
  cached_folds_ver_ = folds_version_;
  cached_fold_rev_ = fold_rev_;
  cached_cursor_ = cur;
  cached_anchor_ = anchor_;
  cached_selecting_ = sel;
  cached_extra_sel_ = extra_sel_.size();
  cached_wrap_ = wrap_;
  cached_hbar_visible_ = hbar_visible;
  cached_scroll_x_ = scroll_x_;
  cached_scroll_px_ = snapped_px;
  cached_debug_row_ = debug_row_;
  cached_inline_rev_ = inline_rev_;
  cached_preedit_ = !preedit_text_.empty();
  cached_marks_count_ = marks_.size();
  cached_git_count_ = git_marks_.size();
  cached_hot_git_row_ = hot_git_row_;
  cached_nav_begin_ = nav_link_begin_;
  cached_nav_end_ = nav_link_end_;
  cached_finds_count_ = matches_.size();
  cached_find_cur_ = match_cur_;
  cached_bps_ = breakpoints_.size();
  cached_render_ws_ = render_ws_;
  cached_indent_guides_ = indent_guides_;
  cached_mm_ = mm;
  cached_total_v_ = total_v;

  p.restore();
}

void EditorView::draw_status_bar(Painter& p, double x, double y, double w, double h) {
  ln_rect_ = Rect{};
  indent_rect_ = Rect{};
  enc_rect_ = Rect{};
  eol_rect_ = Rect{};
  lang_rect_ = Rect{};
  if (h <= 0 || w <= 0) return;

  const Theme& t = *theme_;
  const double sb = y + (h - lh_) / 2.0 + asc_;
  UiFontScope ui_font(p);
  p.fill({x, y, w, h}, t.panel);
  p.fill({x, y, w, 1}, t.hairline);
  // 和 VS Code 一样：左侧 Ln/Col，右侧缩进、编码、行尾、语言；分屏变窄时
  // 从右往左丢弃次要段，不能让文件名和 Ln 挤在一起。
  const std::string ln = "Ln " + std::to_string(row_ + 1) + ", Col " +
                         std::to_string(cursor_column());
  const std::string spaces = "Spaces: " + std::to_string(indent_width_);
  const std::string eol = doc_.eol() == "\r\n" ? "CRLF" : "LF";
  const std::string lang_name = language_label(lang());
  const std::string enc_name = doc_.encoding() == "UTF-8" && doc_.has_utf8_bom()
                                   ? "UTF-8 BOM"
                                   : doc_.encoding();
  const double gap = p.text_width("    ");

  const double lx = x + kPadLeft;
  p.text(lx, sb, ln, t.text_secondary);
  ln_rect_ = Rect{lx, sb - asc_, p.text_width(ln), lh_};
  double left_end = lx + p.text_width(ln);
  if (left_end + gap + p.text_width(spaces) + 16 < x + w) {
    p.text(left_end + gap, sb, spaces, t.text_tertiary);
    indent_rect_ = Rect{left_end + gap, sb - asc_, p.text_width(spaces), lh_};
    left_end += gap + p.text_width(spaces);
  }

  std::string right = enc_name + "    " + eol + "    " + lang_name;
  double rx = x + w - 14 - p.text_width(right);
  if (rx < left_end + 14) {
    right = lang_name;
    rx = x + w - 14 - p.text_width(right);
  }
  if (rx >= left_end + 14) {
    p.text(rx, sb, right, t.text_tertiary);
    if (right == lang_name) {
      lang_rect_ = Rect{rx, sb - asc_, p.text_width(right), lh_};
    } else {
      double seg_x = rx;
      enc_rect_ = Rect{seg_x, sb - asc_, p.text_width(enc_name), lh_};
      seg_x += p.text_width(enc_name) + gap;
      eol_rect_ = Rect{seg_x, sb - asc_, p.text_width(eol), lh_};
      seg_x += p.text_width(eol) + gap;
      lang_rect_ = Rect{seg_x, sb - asc_, p.text_width(lang_name), lh_};
    }
  }
}

void EditorView::set_ime_preedit(const std::string& text, int cursor_bytes) {
  preedit_text_ = text;
  preedit_cursor_ = std::clamp(cursor_bytes, 0, static_cast<int>(text.size()));
}

void EditorView::cursor_screen(double& x, double& y) const {
  rebuild_segs();
  const size_t off = cursor_offset();
  const int seg = visual_index(row_, off);
  x = text_x_ - (wrap_ ? 0 : scroll_x_) +
      width_between(segs_[static_cast<size_t>(seg)].begin, off);
  y = top_ + (static_cast<double>(seg) - visual_scroll_pos()) * lh_;
}

bool EditorView::try_expand_snippet(const std::string& ext) {
  if (has_selection()) return false;
  const std::string prefix = word_before_caret();
  if (prefix.empty()) return false;
  for (const Snippet& snippet : snippets_for(ext)) {
    if (snippet.prefix != prefix) continue;
    size_t caret_offset = 0;
    const std::string body = expand_snippet(snippet.body, indent_width_, &caret_offset);
    const size_t begin = caret() - prefix.size();
    replace_range(begin, caret(), body);
    const size_t target = begin + caret_offset;
    select_range(target, target);
    return true;
  }
  // Emmet 缩写里有 # . > + * { } 这些符号，得从光标一路扫到行首或空白
  const std::string& full = doc_.text();
  size_t abbr_begin = caret();
  const size_t line_start = doc_.line_begin(row_);
  while (abbr_begin > line_start) {
    const char c = full[abbr_begin - 1];
    const bool ok = std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '#' ||
                    c == '.' || c == '>' || c == '+' || c == '*' || c == '{' || c == '}' ||
                    c == '-' || c == '[' || c == ']' || c == '=' || c == '"' || c == ':';
    if (!ok) break;
    --abbr_begin;
  }
  // 缩写左边界可能粘着上一句的 } 或 ) 之类，从短到长逐个起点试，取第一个能展开的
  const size_t abbr_end = caret();
  for (size_t start = abbr_begin; start + 1 < abbr_end; ++start) {
    const std::string candidate = full.substr(start, abbr_end - start);
    if (candidate == prefix) continue;
    std::string emmet;
    if (expand_emmet(candidate, ext, indent_width_, &emmet)) {
      const bool css = ext == ".css" || ext == ".scss" || ext == ".less";
      if (css && (abbr_end >= full.size() || full[abbr_end] != ';')) emmet.push_back(';');
      replace_range(start, abbr_end, emmet);
      select_range(start, start);
      return true;
    }
  }
  return false;
}

std::string EditorView::word_before_caret() const {
  const std::string& text = doc_.text();
  const size_t end = cursor_offset();
  const size_t lb = doc_.line_begin(row_);
  size_t b = end;
  while (b > lb) {
    const unsigned char c = static_cast<unsigned char>(text[b - 1]);
    if (std::isalnum(c) || c == '_' || c == '~') {
      --b;
    } else {
      break;
    }
  }
  return text.substr(b, end - b);
}

void EditorView::select_word_at_cursor() {
  const std::string& text = doc_.text();
  const size_t pos = cursor_offset();
  const size_t lb = doc_.line_begin(row_);
  const size_t le = doc_.line_end(row_);
  auto is_word = [](unsigned char c) {
    return std::isalnum(c) || c == '_' || c == '~';
  };
  if (pos < le && !is_word(static_cast<unsigned char>(text[pos]))) {
    select_range(pos, std::min(le, core::emoji_grapheme_end(text, pos)));
    return;
  }
  size_t b = pos;
  size_t e = pos;
  while (b > lb && is_word(static_cast<unsigned char>(text[b - 1]))) --b;
  while (e < le && is_word(static_cast<unsigned char>(text[e]))) ++e;
  select_range(b, e);
}

void EditorView::expand_selection(int dir) {
  const std::string& text = doc_.text();
  const size_t pos = cursor_offset();
  const size_t a = has_selection() ? std::min(anchor_, pos) : pos;
  const size_t b = has_selection() ? std::max(anchor_, pos) : pos;
  const int ar = doc_.row_of(a);
  const int br = doc_.row_of(b);
  const size_t alb = doc_.line_begin(ar);
  const size_t ble = doc_.line_end(br);
  const bool whole_lines = a <= alb && b >= ble && !text.empty();
  const bool whole_file = a == 0 && b >= text.size() && !text.empty();

  if (dir > 0) {
    if (a == b) {
      select_word_at_cursor();
      return;
    }
    if (!whole_lines) {
      select_range(alb, ble);
      return;
    }
    if (!whole_file) {
      select_range(0, text.size());
      return;
    }
    return;  // 已到顶
  }
  // 全选后光标停在文本末尾（可能是最后一行之后的虚拟行），收缩时回退一格定位真实行
  const size_t at = (!text.empty() && pos >= text.size()) ? text.size() - 1 : pos;
  if (whole_file) {
    const int r = doc_.row_of(at);
    select_range(doc_.line_begin(r), doc_.line_end(r));
    return;
  }
  if (whole_lines) {
    set_cursor_offset(at, false);
    select_word_at_cursor();
    return;
  }
  set_cursor_offset(a, false);
  anchor_ = a;
  selecting_ = false;
}

void EditorView::goto_position(int row, size_t column) {
  set_cursor(row, column, false);
  ensure_visible();
  scroll_x_ = 0.0;  // 跳转目标始终左对齐，水平滚动条回到最左端
}

void EditorView::goto_position_centered(int row, size_t column) {
  goto_position(row, column);
  rebuild_segs();
  const int cur = visual_index(row_, cursor_offset());
  const int max_scroll = std::max(0, visual_total() - rows_);
  scroll_ = std::clamp(cur - rows_ / 2, 0, max_scroll);
  cancel_scroll_animation();
  scroll_x_ = 0.0;  // 跳转后横向回到左对齐，避免只露出目标列导致左侧代码被裁掉
}

void EditorView::goto_character(int row, size_t column) {
  row = std::clamp(row, 0, std::max(0, doc_.line_count() - 1));
  size_t offset = doc_.line_begin(row);
  const size_t end = doc_.line_end(row);
  for (size_t i = 0; i < column && offset < end; ++i)
    offset = std::min(core::next_codepoint(doc_.text(), offset), end);
  set_cursor(row, offset - doc_.line_begin(row), false);
  ensure_visible();
  scroll_x_ = 0.0;
}

void EditorView::sync_to_document() {
  row_ = std::clamp(row_, 0, std::max(0, doc_.line_count() - 1));
  col_ = std::min(col_, doc_.line_end(row_) - doc_.line_begin(row_));
  const size_t begin = doc_.line_begin(row_);
  while (col_ > 0 && begin + col_ < doc_.text().size() &&
         (static_cast<unsigned char>(doc_.text()[begin + col_]) & 0xC0) == 0x80)
    --col_;
  selecting_ = false;
  anchor_ = cursor_offset();
  // 外部替换没有可靠的选区间映射；放弃旧选区和额外光标更安全。
  clear_multi();
  block_row_ = -1;
  folded_.clear();
  refresh_folds();
  ensure_visible();
}

size_t EditorView::cursor_column() const {
  return core::codepoint_count(doc_.text(), doc_.line_begin(row_), cursor_offset()) + 1;
}

bool EditorView::caret_view_rect(double& x, double& y, double& h) const {
  if (rows_ <= 0 || segs_.empty()) return false;
  const size_t off = cursor_offset();
  const int vi = std::clamp(visual_index(row_, off), 0, static_cast<int>(segs_.size()) - 1);
  const Seg& sg = segs_[static_cast<size_t>(vi)];
  x = text_x_ - (wrap_ ? 0 : scroll_x_) + width_between(sg.begin, std::min(off, sg.end));
  const double pos = visual_scroll_pos();
  y = top_ + (static_cast<double>(vi) - pos) * lh_;
  h = lh_;
  return true;
}

void EditorView::ensure_visible() {
  cancel_scroll_animation();
  // 嵌套折叠可能把光标包在多层里：逐层展开，直到 hidden(row_) 真的为假。
  while (hidden(row_)) {
    bool erased = false;
    for (auto it = folds_.rbegin(); it != folds_.rend(); ++it)
      if (it->first < row_ && row_ < it->second) {
        folded_.erase(it->first);
        ++fold_rev_;  // 视觉行表缓存必须失效，否则重建会沿用旧折叠结果
        erased = true;
        break;
      }
    if (!erased) break;
  }
  rebuild_segs();
  const int max_scroll = std::max(0, visual_total() - rows_);
  const int cur = visual_index(row_, cursor_offset());
  scroll_ = std::clamp(scroll_, 0, max_scroll);
  if (cur < scroll_) scroll_ = cur;
  // 光标若被顶部的粘性作用域头遮挡，上滚至冻结区下方（最多 3 层）。
  for (int iter = 0; iter < 3 && scroll_ > 0; ++iter) {
    const int sh = static_cast<int>(sticky_rows(static_cast<double>(scroll_)).size());
    if (cur >= scroll_ + sh) break;
    scroll_ = std::max(0, cur - sh);
  }
  if (cur >= scroll_ + rows_) scroll_ = cur - rows_ + 1;
  scroll_ = std::clamp(scroll_, 0, max_scroll);
  scroll_pos_ = static_cast<double>(scroll_);
  if (!vscroll_.animating()) vscroll_.reset(scroll_pos_);
  if (wrap_) {
    scroll_x_ = 0;
    return;
  }
  if (segs_.empty()) return;
  const size_t off = cursor_offset();
  const Seg& sg = segs_[static_cast<size_t>(std::clamp(cur, 0, visual_total() - 1))];
  const double caret_x = width_between(sg.begin, std::min(off, sg.end));
  const double visible = std::max(1.0, w_ - text_x_ - minimap_width() - 24);
  if (caret_x < scroll_x_) scroll_x_ = caret_x;
  if (caret_x + adv_ > scroll_x_ + visible) scroll_x_ = caret_x + adv_ - visible;
  scroll_x_ = std::max(0.0, scroll_x_);
}

void EditorView::set_cursor(int row, size_t col, bool extend) {
  const size_t before = cursor_offset();
  row = std::clamp(row, 0, std::max(0, doc_.line_count() - 1));
  const size_t begin = doc_.line_begin(row);
  const size_t end = doc_.line_end(row);
  size_t offset = std::min(begin + col, end);
  const std::string& text = doc_.text();
  // 所有入口都不能把光标放在 UTF-8  continuation byte 上；否则下一次删除会破坏编码。
  while (offset > begin && offset < end &&
         (static_cast<unsigned char>(text[offset]) & 0xC0) == 0x80)
    --offset;
  row_ = row;
  col_ = offset - begin;
  if (extend) {
    if (!selecting_) {
      anchor_ = before;
      selecting_ = true;
    }
  } else {
    selecting_ = false;
    anchor_ = cursor_offset();
    extra_sel_.clear();
  }
  ensure_visible();
}

void EditorView::set_cursor_offset(size_t offset, bool extend) {
  offset = std::min(offset, doc_.text().size());
  const int row = doc_.row_of(offset);
  set_cursor(row, offset - doc_.line_begin(row), extend);
}

void EditorView::erase_selection() {
  if (has_selection() && extra_sel_.empty()) {
    const size_t a = std::min(anchor_, cursor_offset());
    const size_t b = std::max(anchor_, cursor_offset());
    document_erase(a, b - a);
    selecting_ = false;
    set_cursor_offset(a, false);
    return;
  }
  if (extra_sel_.empty()) return;
  remember_view();
  std::vector<std::pair<size_t, size_t>> all = extra_sel_;
  if (has_selection())
    all.push_back({std::min(anchor_, cursor_offset()), std::max(anchor_, cursor_offset())});
  all = merge_ranges(std::move(all));
  extra_sel_.clear();
  // 一次 apply_edits：只重建一次行索引、只占一步撤销；逐条 erase 在大文件上是 O(光标数 × 文件大小)。
  std::vector<core::Edit> edits;
  edits.reserve(all.size());
  for (const auto& [b, e] : all)
    if (e > b) edits.push_back(core::Edit{b, e, std::string()});
  if (!edits.empty() && !doc_.apply_edits(std::move(edits))) return;
  selecting_ = false;
  set_cursor_offset(all.front().first, false);
}

void EditorView::insert_text(std::string_view s) {
  if (s.empty()) return;
  if (!extra_sel_.empty()) {
    std::vector<std::pair<size_t, size_t>> all = extra_sel_;
    all.push_back({std::min(anchor_, cursor_offset()), std::max(anchor_, cursor_offset())});
    all = merge_ranges(std::move(all));
    remember_view();
    doc_.begin_edit_group(true);
    // 先按原始坐标算出替换后每个片段的起点，再一次性批量替换。
    std::vector<size_t> starts(all.size());
    long delta = 0;
    for (size_t k = 0; k < all.size(); ++k) {
      starts[k] = static_cast<size_t>(static_cast<long>(all[k].first) + delta);
      delta += static_cast<long>(s.size()) - static_cast<long>(all[k].second - all[k].first);
    }
    std::vector<core::Edit> edits;
    edits.reserve(all.size());
    for (const auto& [b, e] : all) edits.push_back(core::Edit{b, e, std::string(s)});
    const bool applied = doc_.apply_edits(std::move(edits));
    doc_.end_edit_group();
    if (!applied) return;
    // 光标留在每个片段末尾（零宽），下一个字符继续在每个位置插入
    selecting_ = false;
    set_cursor_offset(starts.front() + s.size(), false);
    for (size_t i = 1; i < all.size(); ++i) {
      const size_t p = starts[i] + s.size();
      extra_sel_.push_back({p, p});
    }
    return;
  }
  if (has_selection()) {
    const size_t begin = std::min(anchor_, cursor_offset());
    const size_t end = std::max(anchor_, cursor_offset());
    document_splice(begin, end, s);  // 删除并插入必须只占一步撤销。
    selecting_ = false;
    set_cursor_offset(begin + s.size(), false);
    return;
  }
  const size_t off = cursor_offset();
  document_insert(off, s);
  set_cursor_offset(off + s.size(), false);
}

void EditorView::paste_text(std::string_view text) {
  if (extra_sel_.empty() || text.find('\n') == std::string_view::npos) {
    insert_text(text);
    return;
  }
  // 多光标 + 多行：行数正好等于光标数时一行一个光标，否则保持整块粘到每个光标。
  std::vector<std::string> lines;
  size_t start = 0;
  while (true) {
    const size_t nl = text.find('\n', start);
    lines.emplace_back(text.substr(start, nl == std::string_view::npos ? std::string_view::npos
                                                                     : nl - start));
    if (nl == std::string_view::npos) break;
    start = nl + 1;
  }
  if (!lines.empty() && lines.back().empty()) lines.pop_back();  // 末尾换行不算多一行
  if (lines.empty()) {
    insert_text(text);
    return;
  }
  std::vector<std::pair<size_t, size_t>> all = extra_sel_;
  all.push_back({std::min(anchor_, cursor_offset()), std::max(anchor_, cursor_offset())});
  std::sort(all.begin(), all.end());
  bool overlapping = false;
  for (size_t i = 1; i < all.size(); ++i)
    if (all[i].first < all[i - 1].second) overlapping = true;
  if (lines.size() != all.size() || overlapping) {
    insert_text(text);
    return;
  }
  doc_.begin_edit_group(false);
  std::vector<size_t> starts(all.size());
  long delta = 0;
  for (size_t k = 0; k < all.size(); ++k) {
    starts[k] = static_cast<size_t>(static_cast<long>(all[k].first) + delta);
    delta += static_cast<long>(lines[k].size()) - static_cast<long>(all[k].second - all[k].first);
  }
  for (size_t k = all.size(); k-- > 0;) document_splice(all[k].first, all[k].second, lines[k]);
  doc_.end_edit_group();
  selecting_ = false;
  set_cursor_offset(starts[0] + lines[0].size(), false);
  extra_sel_.clear();
  for (size_t i = 1; i < all.size(); ++i) {
    const size_t p = starts[i] + lines[i].size();
    extra_sel_.push_back({p, p});
  }
  ensure_visible();
}

void EditorView::newline() {
  // 回车延续当前行缩进，上一行以 { [ ( 或 : 结尾时再进一级（C++ 的 { 与 Python 的 :）
  const std::string& t = doc_.text();
  const size_t off = cursor_offset();
  const size_t lb = doc_.line_begin(row_);
  size_t indent = 0;
  while (lb + indent < off && (t[lb + indent] == ' ' || t[lb + indent] == '\t')) ++indent;
  const std::string base = t.substr(lb, indent);
  size_t last = off;
  while (last > lb && (t[last - 1] == ' ' || t[last - 1] == '\t')) --last;
  const char prev = last > lb ? t[last - 1] : 0;
  const bool opens = prev == '{' || prev == ':' || prev == '[' || prev == '(';
  const std::string level = use_tabs_ ? "\t" : std::string(static_cast<size_t>(indent_width_), ' ');
  const std::string pad = opens ? base + level : base;
  // {|} 这种：闭合括号推到下一行，光标停在中间
  if (prev == '{' && off < t.size() && t[off] == '}') {
    document_insert(off, "\n" + pad + "\n" + base);
    set_cursor_offset(off + 1 + pad.size(), false);
    return;
  }
  insert_text("\n" + pad);
}

void EditorView::type_char(char ch) {
  const std::string& t = doc_.text();
  const size_t off = cursor_offset();
  constexpr std::string_view kOpen = "([{";
  constexpr std::string_view kClose = ")]}";
  if (!has_selection()) {
    const size_t ci = kClose.find(ch);
    if (ci != std::string_view::npos && off < t.size() && t[off] == ch) {
      set_cursor_offset(off + 1, false);  // 自己补出来的闭合符：掠过
      return;
    }
    const size_t oi = kOpen.find(ch);
    if (oi != std::string_view::npos) {
      std::string pair(1, ch);
      pair.push_back(kClose[oi]);
      document_insert(off, pair);
      set_cursor_offset(off + 1, false);
      return;
    }
    if (ch == '"' || ch == '\'' || ch == '`') {
      if (off < t.size() && t[off] == ch) {
        set_cursor_offset(off + 1, false);
        return;
      }
      const bool after_ident = off > 0 &&
          (std::isalnum(static_cast<unsigned char>(t[off - 1])) != 0 || t[off - 1] == '_');
      if (!after_ident) {  // it's / don't 这类不该补第二个引号
        std::string pair(1, ch);
        pair.push_back(ch);
        document_insert(off, pair);
        set_cursor_offset(off + 1, false);
        return;
      }
    }
  }
  insert_text(std::string(1, ch));
}

void EditorView::toggle_comment(std::string_view prefix) { comment_lines(prefix, 0); }

void EditorView::comment_lines(std::string_view prefix, int mode) {
  if (prefix.empty()) return;
  const std::string& t = doc_.text();
  // 主选区/光标和所有额外选区所在的行都要参与，Ctrl+D 后 Ctrl+/ 才能一次注释多处。
  std::vector<int> rows;
  const auto add_span = [&](size_t a, size_t b) {
    const int r0 = doc_.row_of(a);
    const int r1 = doc_.row_of(b > a ? b - 1 : b);
    for (int r = r0; r <= r1; ++r) rows.push_back(r);
  };
  if (has_selection()) {
    add_span(std::min(anchor_, cursor_offset()), std::max(anchor_, cursor_offset()));
  } else {
    rows.push_back(row_);
  }
  for (const auto& [a, b] : extra_sel_) add_span(a, b);
  if (rows.empty()) return;
  std::sort(rows.begin(), rows.end());
  rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
  const int first = rows.front();
  const int last = rows.back();
  const auto is_target = [&](int r) {
    return std::binary_search(rows.begin(), rows.end(), r);
  };

  bool all_commented = true;
  bool any_content = false;
  for (const int r : rows) {
    const size_t lb = doc_.line_begin(r);
    const size_t le = doc_.line_end(r);
    size_t ws = lb;
    while (ws < le && (t[ws] == ' ' || t[ws] == '\t')) ++ws;
    if (ws == le) continue;  // 空行不参与判定
    any_content = true;
    if (t.compare(ws, prefix.size(), prefix) != 0) {
      all_commented = false;
      break;
    }
  }
  if (!any_content) all_commented = false;  // 空行也要能加注释
  const bool do_add = mode > 0 || (mode == 0 && !all_commented);

  const size_t begin = doc_.line_begin(first);
  const size_t end = doc_.line_end(last);
  std::string out;
  for (int r = first; r <= last; ++r) {
    const size_t lb = doc_.line_begin(r);
    const size_t le = doc_.line_end(r);
    if (!is_target(r)) {
      out.append(t, lb, le - lb);
      if (r != last) out.push_back('\n');
      continue;
    }
    size_t ws = lb;
    while (ws < le && (t[ws] == ' ' || t[ws] == '\t')) ++ws;
    if (!do_add) {
      if (ws < le && t.compare(ws, prefix.size(), prefix) == 0) {
        out.append(t, lb, ws - lb);
        size_t after = ws + prefix.size();
        if (after < le && t[after] == ' ') ++after;
        out.append(t, after, le - after);
      } else {
        out.append(t, lb, le - lb);
      }
    } else {
      out.append(t, lb, ws - lb);
      out.append(prefix);
      out.push_back(' ');
      out.append(t, ws, le - ws);
    }
    if (r != last) out.push_back('\n');
  }
  document_splice(begin, end, out);
  extra_sel_.clear();
  selecting_ = false;
  set_cursor(std::min(row_, doc_.line_count() - 1), col_, false);
}

void EditorView::comment_block(std::string_view open, std::string_view close) {
  if (open.empty() || close.empty()) return;
  const std::string& t = doc_.text();
  std::vector<std::pair<size_t, size_t>> ranges = extra_sel_;
  if (has_selection()) {
    ranges.push_back({std::min(anchor_, cursor_offset()), std::max(anchor_, cursor_offset())});
  } else if (ranges.empty()) {
    ranges.push_back({doc_.line_begin(row_), doc_.line_end(row_)});
  }
  ranges.erase(std::remove_if(ranges.begin(), ranges.end(),
                              [](const auto& r) { return r.second <= r.first; }),
               ranges.end());
  if (ranges.empty()) return;
  ranges = merge_ranges(std::move(ranges));
  const size_t first = ranges.front().first;
  size_t first_len = ranges.front().second - ranges.front().first;

  doc_.begin_edit_group();
  for (auto it = ranges.rbegin(); it != ranges.rend(); ++it) {
    const size_t a = it->first;
    const size_t b = it->second;
    const std::string body = t.substr(a, b - a);
    const size_t os = open.size();
    const size_t cs = close.size();
    std::string out;
    if (body.size() >= os + cs && body.compare(0, os, open) == 0 &&
        body.compare(body.size() - cs, cs, close) == 0) {
      // 已经包着：去掉定界符和它们两侧各一个空格
      size_t inner_begin = os;
      size_t inner_end = body.size() - cs;
      if (inner_begin < inner_end && body[inner_begin] == ' ') ++inner_begin;
      if (inner_end > inner_begin && body[inner_end - 1] == ' ') --inner_end;
      out = body.substr(inner_begin, inner_end - inner_begin);
    } else {
      out = std::string(open) + " " + body + " " + std::string(close);
    }
    if (a == first) first_len = out.size();
    document_splice(a, b, out);
  }
  doc_.end_edit_group();
  selecting_ = false;
  extra_sel_.clear();
  if (ranges.size() == 1) {
    anchor_ = std::min(first, doc_.text().size());
    selecting_ = true;
    set_cursor_offset(std::min(first + first_len, doc_.text().size()), true);
  } else {
    set_cursor_offset(std::min(first, doc_.text().size()), false);
  }
}

void EditorView::outdent() {
  const std::string& t = doc_.text();
  const size_t lb = doc_.line_begin(row_);
  size_t n = 0;
  while (n < 4 && lb + n < t.size() && t[lb + n] == ' ') ++n;
  if (n == 0 && lb < t.size() && t[lb] == '\t') n = 1;
  if (n == 0) return;
  document_erase(lb, n);
  set_cursor(std::min(row_, doc_.line_count() - 1), col_ > n ? col_ - n : 0, false);
}

void EditorView::tab() {
  if (!has_selection()) {
    insert_text(use_tabs_ ? "\t" : std::string(static_cast<size_t>(indent_width_), ' '));
    return;
  }
  // 跨行选中时整体加一级缩进，和 VS Code 一致
  const size_t cur = cursor_offset();
  const size_t begin = std::min(anchor_, cur);
  const size_t end = std::max(anchor_, cur);
  const size_t start = doc_.line_begin(doc_.row_of(begin));
  const size_t stop = doc_.line_end(doc_.row_of(end));
  std::string out;
  out.reserve(stop - start + 8);
  for (size_t p = start; p <= stop;) {
    const size_t le = doc_.line_end(doc_.row_of(p));
    out.append("    ");
    out.append(doc_.text(), p, le - p);
    if (le >= stop) break;
    out.push_back('\n');
    p = le + 1;
  }
  document_splice(start, stop, out);
  set_cursor(std::min(row_, doc_.line_count() - 1), col_ + 4, false);
}

void EditorView::jump_to_matching_bracket() {
  const std::string& t = doc_.text();
  if (t.empty()) return;
  const auto is_bracket = [](char c) {
    return c == '(' || c == ')' || c == '[' || c == ']' || c == '{' || c == '}';
  };
  const size_t cur = cursor_offset();
  size_t at = std::string::npos;
  if (cur < t.size() && is_bracket(t[cur])) at = cur;
  else if (cur > 0 && is_bracket(t[cur - 1])) at = cur - 1;
  if (at == std::string::npos) return;
  const size_t mate = match_bracket(at);
  if (mate == std::string::npos) return;
  set_cursor_offset(mate, false);
}

size_t EditorView::match_bracket(size_t at) const {
  if (at == bracket_cache_at_ && bracket_cache_version_ == doc_.version() &&
      bracket_cache_spans_ == spans_version_)
    return bracket_cache_mate_;
  const std::string& t = doc_.text();
  if (at >= t.size()) return std::string::npos;
  // 落在字符串或注释里的括号不参与配对
  auto bare = [this](size_t p) {
    auto it = std::lower_bound(spans_.begin(), spans_.end(), p,
                               [](const core::Span& s, size_t v) { return s.end <= v; });
    return it == spans_.end() || p < it->begin;
  };
  const char c = t[at];
  const bool open = c == '(' || c == '[' || c == '{';
  const char close = c == '(' ? ')' : c == '[' ? ']' : '}';
  const char open_c = c == ')' ? '(' : c == ']' ? '[' : '{';
  int depth = 0;
  size_t result = std::string::npos;
  if (open) {
    for (size_t i = at; i < t.size(); ++i) {
      if (!bare(i)) continue;
      if (t[i] == c) ++depth;
      else if (t[i] == close && --depth == 0) {
        result = i;
        break;
      }
    }
  } else {
    for (size_t i = at + 1; i-- > 0;) {
      if (!bare(i)) continue;
      if (t[i] == c) ++depth;
      else if (t[i] == open_c && --depth == 0) {
        result = i;
        break;
      }
    }
  }
  bracket_cache_at_ = at;
  bracket_cache_mate_ = result;
  bracket_cache_version_ = doc_.version();
  bracket_cache_spans_ = spans_version_;
  return result;
}

void EditorView::backspace() {
  if (has_selection() || !extra_sel_.empty()) return erase_selection();
  const std::string& t = doc_.text();
  const size_t off = cursor_offset();
  if (col_ > 0) {
    const size_t prev = core::prev_grapheme(t, off);
    document_erase(prev, off - prev);
    set_cursor_offset(prev, false);
  } else if (row_ > 0) {
    const size_t nl = doc_.line_begin(row_) - 1;  // 指向 '\n'
    size_t from = nl;
    if (from > 0 && t[from - 1] == '\r') --from;
    document_erase(from, nl + 1 - from);
    set_cursor_offset(from, false);
  }
}

void EditorView::delete_forward() {
  if (has_selection() || !extra_sel_.empty()) return erase_selection();
  const std::string& t = doc_.text();
  const size_t off = cursor_offset();
  const size_t le = doc_.line_end(row_);
  if (off < le) {
    document_erase(off, core::emoji_grapheme_end(t, off) - off);
  } else if (off < t.size()) {
    const size_t len = (t[off] == '\r' && off + 1 < t.size() && t[off + 1] == '\n') ? 2 : 1;
    document_erase(off, len);
    set_cursor_offset(off, false);
  }
}

void EditorView::move_word(int dir, bool extend) {
  const std::string& text = doc_.text();
  if (has_selection() && !extend) {
    const size_t edge = dir < 0 ? std::min(anchor_, cursor_offset())
                                : std::max(anchor_, cursor_offset());
    set_cursor_offset(edge, false);
    return;
  }
  const size_t pos = cursor_offset();
  // 按码点判断词边界：中文/日文整段算一个词；导航允许跨行，删除不跨行。
  const size_t target =
      dir > 0 ? core::next_word_boundary(text, pos, true)
              : core::prev_word_boundary(text, pos, true);
  set_cursor_offset(target, extend);
}

void EditorView::delete_word_backward() {
  if (has_selection() || !extra_sel_.empty()) return erase_selection();
  const std::string& text = doc_.text();
  const size_t end = cursor_offset();
  const size_t begin = core::prev_word_boundary(text, end);
  if (begin == end) return;
  document_erase(begin, end - begin);
  set_cursor_offset(begin, false);
}

void EditorView::delete_word_forward() {
  if (has_selection() || !extra_sel_.empty()) return erase_selection();
  const std::string& text = doc_.text();
  const size_t begin = cursor_offset();
  const size_t end = core::next_word_boundary(text, begin);
  if (end == begin) return;
  document_erase(begin, end - begin);
  set_cursor_offset(begin, false);
}

void EditorView::indent_lines(int dir) {
  const std::string& text = doc_.text();
  std::vector<int> rows;
  const auto add_span = [&](size_t a, size_t b) {
    int r0 = doc_.row_of(a);
    int r1 = doc_.row_of(b > a ? b - 1 : b);
    if (r1 > r0 && b == doc_.line_begin(r1)) --r1;
    for (int r = r0; r <= r1; ++r) rows.push_back(r);
  };
  if (has_selection()) {
    add_span(std::min(anchor_, cursor_offset()), std::max(anchor_, cursor_offset()));
  } else {
    rows.push_back(row_);
  }
  for (const auto& [a, b] : extra_sel_) add_span(a, b);
  if (rows.empty()) return;
  std::sort(rows.begin(), rows.end());
  rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
  const int first = rows.front();
  const int last = rows.back();
  const auto is_target = [&](int r) {
    return std::binary_search(rows.begin(), rows.end(), r);
  };

  const size_t begin = doc_.line_begin(first);
  size_t stop = doc_.line_end(last);
  const bool has_nl = stop < text.size() && text[stop] == '\n';
  if (has_nl) ++stop;
  const size_t pad = static_cast<size_t>(std::max(1, indent_width_));
  const int cur_row = row_;
  const size_t cur_col = col_;
  const int anchor_row = doc_.row_of(anchor_);
  const size_t anchor_col = anchor_ - doc_.line_begin(anchor_row);
  const bool had_sel = has_selection();
  std::vector<long> delta(static_cast<size_t>(last - first + 1), 0);
  std::string out;
  for (int r = first; r <= last; ++r) {
    const size_t lb = doc_.line_begin(r);
    const size_t le = doc_.line_end(r);
    if (is_target(r)) {
      if (dir > 0) {
        if (le > lb) {  // 空行不加缩进
          out.append(use_tabs_ ? "\t" : std::string(pad, ' '));
          delta[static_cast<size_t>(r - first)] = use_tabs_ ? 1 : static_cast<long>(pad);
        }
        out.append(text, lb, le - lb);
      } else {
        size_t n = 0;
        while (n < pad && lb + n < le && text[lb + n] == ' ') ++n;
        if (n == 0 && lb < le && text[lb] == '\t') n = 1;
        delta[static_cast<size_t>(r - first)] = -static_cast<long>(n);
        out.append(text, lb + n, le - lb - n);
      }
    } else {
      out.append(text, lb, le - lb);
    }
    if (r != last || has_nl) out.push_back('\n');
  }
  if (out == text.substr(begin, stop - begin)) return;
  document_splice(begin, stop, out);
  const auto shifted = [&](int row, size_t col) {
    if (row < first || row > last) return col;
    const long d = delta[static_cast<size_t>(row - first)];
    return static_cast<size_t>(std::max(0L, static_cast<long>(col) + d));
  };
  const size_t new_cursor =
      std::min(doc_.line_begin(cur_row) + shifted(cur_row, cur_col), doc_.line_end(cur_row));
  const size_t new_anchor =
      std::min(doc_.line_begin(anchor_row) + shifted(anchor_row, anchor_col),
               doc_.line_end(anchor_row));
  set_cursor_offset(new_cursor, false);
  anchor_ = std::min(new_anchor, doc_.text().size());
  selecting_ = had_sel;
  extra_sel_.clear();
  ensure_visible();
  refresh_spans();
}

void EditorView::trim_trailing_whitespace() {
  const int rows = doc_.line_count();
  const int cr = doc_.row_of(cursor_offset());
  const int ar = doc_.row_of(anchor_);
  const size_t cc = cursor_offset() - doc_.line_begin(cr);
  const size_t ac = anchor_ - doc_.line_begin(ar);
  for (int r = rows - 1; r >= 0; --r) {
    const size_t lb = doc_.line_begin(r);
    size_t e = doc_.line_end(r);
    size_t b = e;
    while (b > lb) {
      const char ch = doc_.text()[b - 1];
      if (ch == ' ' || ch == '\t')
        --b;
      else
        break;
    }
    if (b < e) document_erase(b, e - b);
  }
  set_cursor_offset(std::min(doc_.line_begin(cr) + cc, doc_.line_end(cr)), false);
  anchor_ = std::min(doc_.line_begin(ar) + ac, doc_.line_end(ar));
}

void EditorView::transform_selection(bool upper) {
  std::vector<std::pair<size_t, size_t>> ranges = extra_sel_;
  if (has_selection()) {
    const size_t cur = cursor_offset();
    ranges.push_back({std::min(anchor_, cur), std::max(anchor_, cur)});
  }
  if (ranges.empty()) return;
  ranges = merge_ranges(std::move(ranges));
  std::sort(ranges.begin(), ranges.end(),
            [](const std::pair<size_t, size_t>& a, const std::pair<size_t, size_t>& b) {
              return a.first > b.first;  // 从后往前改，前面的偏移不会失效
            });
  const std::string& text = doc_.text();
  if (ranges.size() > 1) doc_.begin_edit_group();
  for (const std::pair<size_t, size_t>& r : ranges) {
    if (r.second <= r.first || r.second > text.size()) continue;
    std::string piece = text.substr(r.first, r.second - r.first);
    bool changed = false;
    for (char& ch : piece) {
      if (upper && ch >= 'a' && ch <= 'z') {
        ch = static_cast<char>(ch - 'a' + 'A');
        changed = true;
      } else if (!upper && ch >= 'A' && ch <= 'Z') {
        ch = static_cast<char>(ch - 'A' + 'a');
        changed = true;
      }
    }
    if (changed) document_splice(r.first, r.second, piece);  // 长度不变，光标不动
  }
  if (ranges.size() > 1) doc_.end_edit_group();
}

void EditorView::sort_lines(bool ascending) {
  int a = row_;
  int b = row_;
  if (has_selection()) {
    const size_t lo = std::min(anchor_, cursor_offset());
    const size_t hi = std::max(anchor_, cursor_offset());
    a = doc_.row_of(lo);
    b = doc_.row_of(hi);
    if (b > a && hi == doc_.line_begin(b)) --b;  // 选区停在行首时，那一行不算
  }
  if (b <= a) return;  // 只有一行，排了也没变化

  std::vector<std::string> lines;
  lines.reserve(static_cast<size_t>(b - a + 1));
  for (int r = a; r <= b; ++r) {
    const size_t b0 = doc_.line_begin(r);
    lines.push_back(doc_.text().substr(b0, doc_.line_end(r) - b0));
  }
  std::sort(lines.begin(), lines.end());
  if (!ascending) std::reverse(lines.begin(), lines.end());

  std::string block;
  for (size_t i = 0; i < lines.size(); ++i) {
    if (i != 0) block.push_back('\n');
    block += lines[i];
  }
  const size_t begin = doc_.line_begin(a);
  const size_t stop = doc_.line_end(b);
  document_splice(begin, stop, block);
  // 选区扩到整个排序块，方便接着再排一次
  anchor_ = begin;
  set_cursor_offset(begin + block.size(), false);
}

void EditorView::transpose_chars() {
  const std::string& text = doc_.text();
  if (text.empty()) return;
  size_t cur = cursor_offset();
  if (cur > text.size()) cur = text.size();
  size_t left = cur;
  size_t right = cur;
  const bool at_eol = cur < text.size() && (text[cur] == '\n' || text[cur] == '\r');
  if (cur > 0 && cur < text.size() && !at_eol) {
    left = cur - 1;
    right = cur;
  } else if (cur >= 2) {
    left = cur - 2;
    right = cur - 1;
  } else {
    return;
  }
  const char a = text[left];
  const char b = text[right];
  if (a == b) return;
  document_splice(left, right + 1, std::string{b, a});
  set_cursor_offset(right + 1, false);
}

void EditorView::move_lines(int dir) {
  const std::string& text = doc_.text();
  std::vector<int> rows;
  const auto add_span = [&](size_t a, size_t b) {
    int r0 = doc_.row_of(a);
    int r1 = doc_.row_of(b > a ? b - 1 : b);
    if (r1 > r0 && b == doc_.line_begin(r1)) --r1;
    for (int r = r0; r <= r1; ++r) rows.push_back(r);
  };
  if (has_selection()) {
    add_span(std::min(anchor_, cursor_offset()), std::max(anchor_, cursor_offset()));
  } else {
    rows.push_back(row_);
  }
  for (const auto& [a, b] : extra_sel_) add_span(a, b);
  if (rows.empty()) return;
  std::sort(rows.begin(), rows.end());
  rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
  const int first = rows.front();
  const int last = rows.back();
  const int last_row = doc_.line_count() - 1;
  if (dir < 0 && first == 0) return;
  if (dir > 0 && last == last_row) return;

  const int low = dir < 0 ? first - 1 : first;
  const int high = dir > 0 ? last + 1 : last;
  const size_t begin = doc_.line_begin(low);
  size_t stop = doc_.line_end(high);
  bool has_nl = stop < text.size() && text[stop] == '\n';
  if (has_nl) {
    ++stop;
  } else if (high == last_row && !text.empty() && text.back() == '\n') {
    has_nl = true;
  }
  std::vector<std::string> parts;
  for (int r = low; r <= high; ++r) {
    const size_t b0 = doc_.line_begin(r);
    parts.push_back(text.substr(b0, doc_.line_end(r) - b0));
  }
  // 内容按行交换；向下从后往前处理、向上从前往后，相邻目标行会作为一块整体移动。
  if (dir > 0) {
    for (auto it = rows.rbegin(); it != rows.rend(); ++it) {
      const int k = *it - low;
      if (k < 0 || k + 1 >= static_cast<int>(parts.size())) continue;
      std::swap(parts[static_cast<size_t>(k)], parts[static_cast<size_t>(k + 1)]);
    }
  } else {
    for (const int r : rows) {
      const int k = r - low;
      if (k <= 0 || k >= static_cast<int>(parts.size())) continue;
      std::swap(parts[static_cast<size_t>(k)], parts[static_cast<size_t>(k - 1)]);
    }
  }
  std::string joined;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i) joined.push_back('\n');
    joined += parts[i];
  }
  if (has_nl) joined.push_back('\n');
  if (joined == text.substr(begin, stop - begin)) return;

  document_splice(begin, stop, joined);
  selecting_ = false;
  extra_sel_.clear();
  row_ = std::clamp(row_ + dir, 0, last_row);
  set_cursor(row_, col_, false);
  ensure_visible();
  refresh_spans();
}

void EditorView::delete_lines() {
  const std::string& text = doc_.text();
  std::vector<int> rows;
  const auto add_span = [&](size_t a, size_t b) {
    int r0 = doc_.row_of(a);
    int r1 = doc_.row_of(b > a ? b - 1 : b);
    if (r1 > r0 && b == doc_.line_begin(r1)) --r1;  // 选区停在行首时不算整行
    for (int r = r0; r <= r1; ++r) rows.push_back(r);
  };
  if (has_selection()) {
    add_span(std::min(anchor_, cursor_offset()), std::max(anchor_, cursor_offset()));
  } else {
    rows.push_back(row_);
  }
  for (const auto& [a, b] : extra_sel_) add_span(a, b);
  if (rows.empty()) return;
  std::sort(rows.begin(), rows.end());
  rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
  const int first = rows.front();
  const int last = rows.back();
  const auto is_target = [&](int r) {
    return std::binary_search(rows.begin(), rows.end(), r);
  };

  const size_t begin = doc_.line_begin(first);
  size_t stop = doc_.line_end(last);
  if (is_target(last) && stop < text.size() && text[stop] == '\n') ++stop;
  std::string out;
  for (int r = first; r <= last; ++r) {
    if (is_target(r)) continue;
    const size_t lb = doc_.line_begin(r);
    const size_t le = doc_.line_end(r);
    out.append(text, lb, le - lb);
    if (r != last) out.push_back('\n');
  }
  document_splice(begin, stop, out);
  selecting_ = false;
  extra_sel_.clear();
  row_ = std::min(first, doc_.line_count() - 1);
  col_ = 0;
  ensure_visible();
  refresh_spans();
}

void EditorView::insert_line_below() {
  const size_t at = doc_.line_end(row_);
  document_splice(at, at, "\n");
  set_cursor(row_ + 1, 0, false);
}

void EditorView::insert_line_above() {
  const size_t at = doc_.line_begin(row_);
  document_splice(at, at, "\n");
  set_cursor(row_, 0, false);
}

void EditorView::block_begin() {
  block_row_ = row_;
  // 列选锚点用视觉列（CJK 两格、Tab 展开），不能用字节列，否则跨行矩形会错位。
  block_col_ = visual_column_at_byte(row_, cursor_offset() - doc_.line_begin(row_));
}

void EditorView::block_extend(double x, double y) {
  if (block_row_ < 0) return;
  rebuild_segs();
  const double base_pos = visual_scroll_pos();
  const int idx = std::clamp(static_cast<int>(std::floor(base_pos + (y - top_) / lh_)), 0,
                             std::max(0, visual_total() - 1));
  const int target = segs_[static_cast<size_t>(idx)].row;
  const size_t target_col =
      visual_column_at_byte(target, column_at(target, x));
  const size_t col_a = std::min(block_col_, target_col);
  const size_t col_b = std::max(block_col_, target_col);
  const int lo = std::min(block_row_, target);
  const int hi = std::max(block_row_, target);
  std::vector<std::pair<size_t, size_t>> keep;
  size_t pri_a = 0;
  size_t pri_b = 0;
  for (int r = lo; r <= hi; ++r) {
    const size_t lb = doc_.line_begin(r);
    const size_t a = lb + byte_column_at_visual(r, col_a);
    const size_t b = lb + byte_column_at_visual(r, col_b);
    if (r == target) {
      pri_a = a;
      pri_b = b;
      continue;
    }
    if (b > a) keep.push_back({a, b});
  }
  std::sort(keep.begin(), keep.end());
  // select_range 用 extend 路径，不会清掉刚填好的其它行选区。
  select_range(pri_a, pri_b);
  extra_sel_ = std::move(keep);
  ensure_visible();
}

void EditorView::goto_matching_bracket() {
  const std::string& t = doc_.text();
  const size_t cur = cursor_offset();
  const auto is_bracket = [](char c) { return c == '(' || c == '[' || c == '{' || c == ')' || c == ']' || c == '}'; };
  size_t at = std::string::npos;
  if (cur < t.size() && is_bracket(t[cur])) at = cur;
  else if (cur > 0 && is_bracket(t[cur - 1])) at = cur - 1;
  if (at == std::string::npos) return;
  const size_t mate = match_bracket(at);
  if (mate == std::string::npos) return;
  const int row = doc_.row_of(mate);
  set_cursor(row, mate - doc_.line_begin(row), false);
  ensure_visible();
}

void EditorView::add_cursor(int dir) {
  const int target = row_ + dir;
  if (target < 0 || target >= doc_.line_count()) return;
  const size_t off_now = cursor_offset();
  const size_t a = has_selection() ? std::min(anchor_, off_now) : off_now;
  const size_t b = has_selection() ? std::max(anchor_, off_now) : off_now;
  const size_t col = col_;
  std::vector<std::pair<size_t, size_t>> keep = extra_sel_;
  set_cursor(target, col, false);
  extra_sel_ = std::move(keep);
  extra_sel_.push_back({a, b});
  std::sort(extra_sel_.begin(), extra_sel_.end());
  ensure_visible();
}

void EditorView::add_cursor_to_line_ends() {
  if (!has_selection()) return;
  const size_t a = std::min(anchor_, cursor_offset());
  const size_t b = std::max(anchor_, cursor_offset());
  const int r0 = doc_.row_of(a);
  int r1 = doc_.row_of(b);
  // 选区恰好结束于下一行开头时，该行没有被选中，不应多一个行尾光标。
  if (r1 > r0 && b == doc_.line_begin(r1)) --r1;
  std::vector<size_t> ends;
  for (int r = r0; r <= r1; ++r) ends.push_back(doc_.line_end(r));
  std::sort(ends.begin(), ends.end());
  ends.erase(std::unique(ends.begin(), ends.end()), ends.end());
  if (ends.empty()) return;
  const size_t last = ends.back();
  ends.pop_back();
  // set_cursor 会清掉 extra_sel_，所以先挪光标再补多光标
  set_cursor_offset(last, false);
  for (size_t e : ends) extra_sel_.push_back({e, e});
  ensure_visible();
}

void EditorView::select_all_occurrences() {
  if (!has_selection()) select_next_occurrence();
  if (!has_selection()) return;
  const std::string q = selection_text();
  if (q.empty()) return;
  const size_t a = std::min(anchor_, cursor_offset());
  const std::string& text = doc_.text();
  extra_sel_.clear();
  for (size_t pos = text.find(q); pos != std::string::npos; pos = text.find(q, pos + q.size()))
    if (pos != a) extra_sel_.push_back({pos, pos + q.size()});
  std::sort(extra_sel_.begin(), extra_sel_.end());
}

void EditorView::duplicate_lines(int dir) {
  const std::string& text = doc_.text();
  std::vector<int> rows;
  const auto add_span = [&](size_t a, size_t b) {
    int r0 = doc_.row_of(a);
    int r1 = doc_.row_of(b > a ? b - 1 : b);
    if (r1 > r0 && b == doc_.line_begin(r1)) --r1;
    for (int r = r0; r <= r1; ++r) rows.push_back(r);
  };
  if (has_selection()) {
    add_span(std::min(anchor_, cursor_offset()), std::max(anchor_, cursor_offset()));
  } else {
    rows.push_back(row_);
  }
  for (const auto& [a, b] : extra_sel_) add_span(a, b);
  if (rows.empty()) return;
  std::sort(rows.begin(), rows.end());
  rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
  const int first = rows.front();
  const int last = rows.back();
  const auto is_target = [&](int r) {
    return std::binary_search(rows.begin(), rows.end(), r);
  };

  const size_t begin = doc_.line_begin(first);
  size_t stop = doc_.line_end(last);
  const bool has_nl = stop < text.size() && text[stop] == '\n';
  if (has_nl) ++stop;
  std::string out;
  for (int r = first; r <= last; ++r) {
    const size_t lb = doc_.line_begin(r);
    const size_t le = doc_.line_end(r);
    const bool target = is_target(r);
    if (dir < 0 && target) {
      out.append(text, lb, le - lb);
      out.push_back('\n');
    }
    out.append(text, lb, le - lb);
    out.push_back('\n');
    if (dir > 0 && target) {
      out.append(text, lb, le - lb);
      out.push_back('\n');
    }
  }
  if (!has_nl && !out.empty()) out.pop_back();
  document_splice(begin, stop, out);
  selecting_ = false;
  extra_sel_.clear();
  row_ = std::min(first + (dir > 0 ? 1 : 0), doc_.line_count() - 1);
  col_ = 0;
  ensure_visible();
  refresh_spans();
}

void EditorView::select_current_line() {
  select_range(doc_.line_begin(row_), doc_.line_end(row_));
}

void EditorView::document_insert(size_t offset, std::string_view text) {
  remember_view();
  doc_.insert(offset, text);
}

void EditorView::document_erase(size_t offset, size_t length) {
  remember_view();
  doc_.erase(offset, length);
}

void EditorView::document_splice(size_t begin, size_t end, std::string_view with) {
  remember_view();
  doc_.splice(begin, end, with);
}

void EditorView::remember_view() {
  view_history_[doc_.state_id()] = ViewState{cursor_offset(), anchor_, extra_sel_, selecting_,
                                             scroll_, scroll_x_};
  // 文档保留 200 步文本历史；视图历史略大一些，覆盖撤销与重做两侧。
  while (view_history_.size() > 512) view_history_.erase(view_history_.begin());
}

void EditorView::restore_view(uint64_t state) {
  const auto it = view_history_.find(state);
  if (it == view_history_.end()) {
    set_cursor(std::min(row_, doc_.line_count() - 1), col_, false);
    return;
  }
  const ViewState saved = it->second;
  set_cursor_offset(std::min(saved.cursor, doc_.text().size()), false);
  selecting_ = saved.selecting;
  anchor_ = std::min(saved.anchor, doc_.text().size());
  for (const auto& selection : saved.extra) {
    const size_t begin = std::min(selection.first, doc_.text().size());
    const size_t end = std::min(selection.second, doc_.text().size());
    extra_sel_.push_back({begin, end});
  }
  cancel_scroll_animation();
  rebuild_segs();
  scroll_ = std::clamp(saved.scroll, 0, std::max(0, visual_total() - 1));
  scroll_x_ = std::max(0.0, saved.scroll_x);
  scroll_pos_ = static_cast<double>(scroll_);
  draw_scroll_ = scroll_pos_;
  vscroll_.reset(scroll_pos_);
}

bool EditorView::undo() {
  remember_view();
  if (!doc_.undo()) return false;
  restore_view(doc_.state_id());
  return true;
}

bool EditorView::redo() {
  remember_view();
  if (!doc_.redo()) return false;
  restore_view(doc_.state_id());
  return true;
}

bool EditorView::save() {
  doc_.save();
  return true;
}

void EditorView::move(int dx, int dy, bool extend) {
  doc_.end_undo_group();
  const std::string& t = doc_.text();
  if (dy != 0) {
    refresh_folds();
    rebuild_segs();
    // 上下键按屏幕视觉列移动；offset_at 内部会加回水平滚动量。
    const Seg& from = segs_[static_cast<size_t>(visual_index(row_, cursor_offset()))];
    const double goal_x = text_x_ - (wrap_ ? 0 : scroll_x_) +
                          width_between(from.begin, cursor_offset());
    int target = row_;
    if (wrap_) {
      const int current = visual_index(row_, cursor_offset());
      const int to = std::clamp(current + dy, 0, std::max(0, visual_total() - 1));
      const Seg& sg = segs_[static_cast<size_t>(to)];
      set_cursor(sg.row, offset_at(sg.begin, sg.end, goal_x) - doc_.line_begin(sg.row), extend);
      return;
    }
    for (int step = 0; step < std::abs(dy); ++step) {
      const int next = next_visible_row(target, dy > 0 ? 1 : -1);
      if (next == target) break;
      target = next;
    }
    const Seg& sg = segs_[static_cast<size_t>(visual_index(target, doc_.line_begin(target)))];
    set_cursor(target, offset_at(sg.begin, sg.end, goal_x) - doc_.line_begin(target), extend);
    return;
  }
  if (dx < 0) {
    const size_t off = cursor_offset();
    if (off == 0) return;
    set_cursor_offset(core::prev_grapheme(t, off), extend);
  } else if (dx > 0) {
    const size_t off = cursor_offset();
    if (off >= t.size()) return;
    set_cursor_offset(core::emoji_grapheme_end(t, off), extend);
  }
}

void EditorView::to_line_start(bool extend) {
  doc_.end_undo_group();
  // VS Code 的习惯：先到第一个非空白字符，已经在缩进处（或行首）再按才回 0。
  const std::string& text = doc_.text();
  const size_t lb = doc_.line_begin(row_);
  const size_t le = doc_.line_end(row_);
  size_t indent = 0;
  while (lb + indent < le && (text[lb + indent] == ' ' || text[lb + indent] == '\t')) ++indent;
  const size_t target = (col_ == indent && indent > 0) ? 0 : indent;
  set_cursor(row_, static_cast<int>(target), extend);
}

void EditorView::to_line_end(bool extend) {
  doc_.end_undo_group();
  set_cursor(row_, doc_.line_end(row_) - doc_.line_begin(row_), extend);
}

void EditorView::to_file_start(bool extend) {
  doc_.end_undo_group();
  set_cursor(0, 0, extend);
  scroll_ = 0;
  ensure_visible();
}

void EditorView::to_file_end(bool extend) {
  doc_.end_undo_group();
  const int last = doc_.line_count() - 1;
  set_cursor(last, doc_.line_end(last) - doc_.line_begin(last), extend);
  ensure_visible();
}

void EditorView::page(int direction, bool extend) {
  doc_.end_undo_group();
  rebuild_segs();
  const int target = std::clamp(scroll_ + direction * rows_, 0, std::max(0, visual_total() - 1));
  set_cursor(segs_[static_cast<size_t>(target)].row, col_, extend);
}

void EditorView::select_all() {
  selecting_ = true;
  anchor_ = 0;
  set_cursor(doc_.line_count() - 1, doc_.line_end(doc_.line_count() - 1) - doc_.line_begin(doc_.line_count() - 1),
             true);
  anchor_ = 0;
}

void EditorView::cancel_scroll_animation() {
  scroll_pos_ = static_cast<double>(scroll_);
  draw_scroll_ = scroll_pos_;
  vscroll_.reset(scroll_pos_);
}

void EditorView::scroll_horizontal(double pixels) {
  if (wrap_) {
    scroll_x_ = 0;
    return;
  }
  rebuild_segs();
  const double widest = hscroll_widest_all();
  const double visible = std::max(1.0, w_ - text_x_ - minimap_width() - 24);
  const double max_scroll = std::max(0.0, widest - visible);
  const double next = std::clamp(scroll_x_ + pixels, 0.0, max_scroll);
  if (next != scroll_x_) {
    scroll_x_ = next;
    bump_ui();
  }
}

void EditorView::scroll_rows(int rows) {
  rebuild_segs();
  const double max_scroll = static_cast<double>(std::max(0, visual_total() - rows_));
  const double cur_draw = vscroll_.animating() ? vscroll_.draw_pos() : scroll_pos_;
  const double base = vscroll_.animating() ? scroll_pos_ : cur_draw;
  const double next = std::clamp(base + static_cast<double>(rows), 0.0, max_scroll);
  if (std::abs(next - base) < 1e-9 && !vscroll_.animating()) return;
  scroll_pos_ = next;
  scroll_ = std::clamp(static_cast<int>(std::floor(scroll_pos_)), 0,
                       std::max(0, visual_total() - rows_));
  if (!smooth_scroll_) {
    draw_scroll_ = scroll_pos_;
    vscroll_.reset(scroll_pos_);
    return;
  }
  draw_scroll_ = cur_draw;
  if (!vscroll_.animating()) vscroll_.reset(cur_draw);
  vscroll_.smooth_to_range(scroll_pos_, max_scroll,
                           0.15 / std::max(1.0, lh_), 1.5 / std::max(1.0, lh_));
}

void EditorView::scroll_precise(double delta_rows) {
  if (delta_rows == 0.0) return;
  rebuild_segs();
  const double max_scroll = static_cast<double>(std::max(0, visual_total() - rows_));
  const double cur = vscroll_.animating() ? vscroll_.draw_pos() : scroll_pos_;
  scroll_pos_ = std::clamp(cur + delta_rows, 0.0, max_scroll);
  scroll_ = static_cast<int>(std::floor(scroll_pos_));
  draw_scroll_ = scroll_pos_;
  vscroll_.reset(scroll_pos_);
}

void EditorView::set_scroll_row(int row) {
  rebuild_segs();
  scroll_ = std::clamp(row, 0, std::max(0, visual_total() - rows_));
  cancel_scroll_animation();
}

double EditorView::hscroll_visible_width() const {
  return std::max(1.0, static_cast<double>(w_) - text_x_ - minimap_width() - 24.0);
}

double EditorView::hscroll_widest_all() const {
  auto* self = const_cast<EditorView*>(this);
  self->refresh_folds();
  self->rebuild_segs();
  if (wrap_ || segs_.empty()) return 0.0;
  // 按全文件（未折叠）最长行算横向范围，避免垂直滚动到短行时横向滚动条抖动或位置被截断。
  if (hscroll_widest_ver_ == doc_.version() && hscroll_widest_adv_ == adv_ &&
      hscroll_widest_fold_ == fold_rev_)
    return hscroll_widest_;
  double widest = 0.0;
  for (const Seg& sg : segs_) {
    widest = std::max(widest, width_between(sg.begin, sg.end));
  }
  hscroll_widest_ = widest;
  hscroll_widest_ver_ = doc_.version();
  hscroll_widest_adv_ = adv_;
  hscroll_widest_fold_ = fold_rev_;
  return widest;
}

double EditorView::hscroll_max_scroll() const {
  if (wrap_) return 0.0;
  return std::max(0.0, hscroll_widest_all() - hscroll_visible_width());
}

Rect EditorView::horizontal_scrollbar_rect() const {
  if (w_ <= 0 || h_ <= 0) return {};
  const double mm = minimap_width();
  const double h = 8.0;
  const double track_x = text_x_;
  const double track_w = std::max(0.0, static_cast<double>(w_) - text_x_ - mm - 14.0);
  const double y = static_cast<double>(h_ - status_h_) - h - 3.0;
  if (y < top_ || track_w <= 0.0) return {};
  return Rect{track_x, y, track_w, h};
}

Rect EditorView::horizontal_scrollbar_thumb_rect() const {
  if (wrap_) return {};
  const Rect track = horizontal_scrollbar_rect();
  if (track.w <= 0.0) return {};
  const double widest = hscroll_widest_all();
  const double visible = hscroll_visible_width();
  if (widest <= visible + 0.5) return {};
  const double max_scroll = widest - visible;
  const double thumb_w =
      std::min(track.w, std::max(28.0, track.w * visible / widest));
  const double span = std::max(1.0, track.w - thumb_w);
  const double frac = std::clamp(scroll_x_ / max_scroll, 0.0, 1.0);
  return Rect{track.x + span * frac, track.y, thumb_w, track.h};
}

bool EditorView::horizontal_scrollbar_visible() const {
  return horizontal_scrollbar_thumb_rect().w > 0.0;
}

bool EditorView::on_hscrollbar(double x, double y) const {
  if (!horizontal_scrollbar_visible()) return false;
  const Rect track = horizontal_scrollbar_rect();
  return x >= track.x - 2.0 && x <= track.x + track.w + 2.0 &&
         y >= track.y - 2.0 && y <= track.y + track.h + 2.0;
}

bool EditorView::hscrollbar_grab(double x, double y, double& grab) const {
  if (!horizontal_scrollbar_visible()) return false;
  const Rect thumb = horizontal_scrollbar_thumb_rect();
  if (x < thumb.x || x > thumb.x + thumb.w || y < thumb.y - 2.0 || y > thumb.y + thumb.h + 2.0)
    return false;
  grab = x - thumb.x;
  return true;
}

void EditorView::hscrollbar_drag_to(double x, double grab) {
  if (wrap_) {
    scroll_x_ = 0.0;
    return;
  }
  const Rect track = horizontal_scrollbar_rect();
  const double widest = hscroll_widest_all();
  const double visible = hscroll_visible_width();
  const double max_scroll = std::max(0.0, widest - visible);
  if (track.w <= 0.0 || max_scroll <= 0.0) {
    scroll_x_ = 0.0;
    bump_ui();
    return;
  }
  const double thumb_w = std::min(track.w, std::max(28.0, track.w * visible / widest));
  const double span = std::max(1.0, track.w - thumb_w);
  double thumb_x = grab < 0.0 ? x - thumb_w * 0.5 : x - grab;
  thumb_x = std::clamp(thumb_x, track.x, track.x + span);
  scroll_x_ = (thumb_x - track.x) / span * max_scroll;
  bump_ui();
}

bool EditorView::on_scrollbar(double x, double y) const {
  if (visual_total() <= rows_ || status_h_ >= h_) return false;
  const double sx = static_cast<double>(w_) - minimap_width() - 8.0;
  return x >= sx - 3 && x <= sx + 9 && y >= top_ && y < h_ - status_h_;
}

bool EditorView::scrollbar_grab(double y, double& grab) const {
  const int total_v = visual_total();
  if (total_v <= rows_ || status_h_ >= h_) return false;
  const double editor_h = h_ - status_h_;
  const double track_y = top_;
  const double track_h = std::max(0.0, editor_h - top_ - 6);
  const double thumb_h = std::max(28.0, track_h * rows_ / total_v);
  const double max_scroll = static_cast<double>(total_v - rows_);
  const double thumb_y = track_y + (track_h - thumb_h) * (scroll_ / max_scroll);
  if (y < thumb_y || y > thumb_y + thumb_h) return false;
  grab = y - thumb_y;
  return true;
}

void EditorView::scrollbar_drag_to(double y, double grab) {
  const int total_v = visual_total();
  if (total_v <= rows_ || status_h_ >= h_) return;
  const double editor_h = h_ - status_h_;
  const double track_y = top_;
  const double track_h = std::max(0.0, editor_h - top_ - 6);
  const double thumb_h = std::max(28.0, track_h * rows_ / total_v);
  const double span = std::max(1.0, track_h - thumb_h);
  const double top = std::clamp(y - grab, track_y, track_y + span);
  scroll_to_frac((top - track_y) / span);
}

bool EditorView::on_minimap(double x, double y) const {
  const double mm = minimap_width();
  return mm > 0 && x >= static_cast<double>(w_) - mm && y >= 0 && y < h_ - status_h_;
}

void EditorView::minimap_geometry(double& vy, double& vh, double& mm_scroll_px) const {
  minimap_geometry(body_height(), visual_scroll_pos(), visual_total(), vy, vh, mm_scroll_px);
}

void EditorView::minimap_geometry(double editor_h, double pos, int total_v, double& vy, double& vh,
                                  double& mm_scroll_px) const {
  const int total = std::max(1, doc_.line_count());
  const double mm_total_h = static_cast<double>(total) * kMinimapLineH;
  const double mm_vis_h = std::min(editor_h, mm_total_h);
  if (editor_h <= 0 || total_v <= rows_) {
    vy = 0.0;
    vh = mm_vis_h;
    mm_scroll_px = 0.0;
    return;
  }
  const double max_scroll = std::max(1.0, static_cast<double>(total_v - rows_));
  const double frac = std::clamp(pos / max_scroll, 0.0, 1.0);
  const double raw_vh = static_cast<double>(rows_) / std::max(1, total_v) * mm_total_h;
  vh = std::clamp(raw_vh, 10.0, std::max(10.0, mm_vis_h * 0.6));
  vy = frac * std::max(0.0, mm_vis_h - vh);
  mm_scroll_px = mm_total_h > editor_h ? frac * (mm_total_h - editor_h) : 0.0;
}

bool EditorView::minimap_grab(double y, double& grab) const {
  const int total_v = visual_total();
  const double editor_h = h_ - status_h_;
  if (editor_h <= 0 || doc_.line_count() <= 1 || total_v <= rows_) return false;
  double vy = 0, vh = 0, mm_scroll = 0;
  minimap_geometry(editor_h, visual_scroll_pos(), total_v, vy, vh, mm_scroll);
  if (y >= vy && y <= vy + vh) {
    grab = y - vy;
    return true;
  }
  grab = vh * 0.5;
  return false;
}

void EditorView::minimap_drag_to(double y, double grab) {
  const int total_v = visual_total();
  const double editor_h = h_ - status_h_;
  if (editor_h <= 0 || doc_.line_count() <= 1 || total_v <= rows_) return;
  double vy = 0, vh = 0, mm_scroll = 0;
  minimap_geometry(editor_h, visual_scroll_pos(), total_v, vy, vh, mm_scroll);
  const double mm_h = std::min(editor_h, static_cast<double>(doc_.line_count()) * kMinimapLineH);
  const double span = std::max(1.0, mm_h - vh);
  const double top = std::clamp(y - grab, 0.0, span);
  scroll_to_frac(top / span);
}

void EditorView::scroll_to_frac(double f) {
  cancel_scroll_animation();
  rebuild_segs();
  const int max_scroll = std::max(0, visual_total() - rows_);
  scroll_ = std::clamp(static_cast<int>(std::lround(std::clamp(f, 0.0, 1.0) * max_scroll)), 0,
                       max_scroll);
  scroll_pos_ = static_cast<double>(scroll_);
  draw_scroll_ = scroll_pos_;
  vscroll_.reset(scroll_pos_);
}

size_t EditorView::offset_at(size_t begin, size_t end, double x) const {
  const std::string& t = doc_.text();
  const double rel = x - text_x_ + (wrap_ ? 0 : scroll_x_);
  if (rel <= 0) return begin;
  double acc = 0;
  size_t pos = begin;
  while (pos < end) {
    const size_t next = std::min(core::emoji_grapheme_end(t, pos), end);
    double w = 0;
    for (size_t part = pos; part < next; part = core::next_codepoint(t, part))
      w += advance_at(t, part);
    if (rel < acc + w * 0.5) break;
    acc += w;
    pos = next;
  }
  return pos;
}

bool EditorView::offset_at_point(double x, double y, size_t& offset) const {
  auto* self = const_cast<EditorView*>(this);
  self->refresh_folds();
  self->rebuild_segs();
  if (segs_.empty()) return false;
  const int segi = std::clamp(scroll_ + static_cast<int>(std::floor((y - top_) / lh_)), 0,
                              static_cast<int>(segs_.size()) - 1);
  const Seg& seg = segs_[static_cast<size_t>(segi)];
  offset = offset_at(seg.begin, seg.end, x);
  return true;
}

bool EditorView::text_offset_at_point(double x, double y, size_t& offset) const {
  auto* self = const_cast<EditorView*>(this);
  self->refresh_folds();
  self->rebuild_segs();
  if (segs_.empty() || y < top_ || y >= body_height() || x < text_x_ || lh_ <= 0) return false;
  const int segi = scroll_ + static_cast<int>(std::floor((y - top_) / lh_));
  if (segi < 0 || segi >= static_cast<int>(segs_.size())) return false;
  const Seg& seg = segs_[static_cast<size_t>(segi)];
  if (seg.end <= seg.begin) return false;
  const double line_x0 = text_x_ - (wrap_ ? 0.0 : scroll_x_);
  const double line_x1 = line_x0 + width_between(seg.begin, seg.end);
  if (x < line_x0 || x >= line_x1) return false;
  const std::string& t = doc_.text();
  double acc = line_x0;
  size_t pos = seg.begin;
  while (pos < seg.end) {
    const size_t next = std::min(core::emoji_grapheme_end(t, pos), seg.end);
    double w = 0;
    for (size_t part = pos; part < next; part = core::next_codepoint(t, part))
      w += advance_at(t, part);
    if (x < acc + w) {
      if (t[pos] == ' ' || t[pos] == '\t') return false;
      offset = pos;
      return true;
    }
    acc += w;
    pos = next;
  }
  return false;
}

size_t EditorView::column_at(int row, double x) const {
  return offset_at(doc_.line_begin(row), doc_.line_end(row), x) - doc_.line_begin(row);
}

size_t EditorView::visual_column_at_byte(int row, size_t byte_col) const {
  row = std::clamp(row, 0, std::max(0, doc_.line_count() - 1));
  const size_t lb = doc_.line_begin(row);
  const size_t le = doc_.line_end(row);
  byte_col = std::min(byte_col, le - lb);
  const std::string& text = doc_.text();
  size_t cells = 0;
  for (size_t i = lb; i < lb + byte_col;) {
    if (text[i] == '\t')
      cells += static_cast<size_t>(std::max(1, indent_width_));
    else
      cells += core::utf8_wide(text, i) ? 2 : 1;
    i += std::min(core::utf8_len(static_cast<unsigned char>(text[i])), lb + byte_col - i);
  }
  return cells;
}

size_t EditorView::byte_column_at_visual(int row, size_t visual) const {
  row = std::clamp(row, 0, std::max(0, doc_.line_count() - 1));
  const size_t lb = doc_.line_begin(row);
  const size_t le = doc_.line_end(row);
  const std::string& text = doc_.text();
  size_t cells = 0;
  size_t i = lb;
  while (i < le) {
    const size_t step = text[i] == '\t' ? static_cast<size_t>(std::max(1, indent_width_))
                                        : (core::utf8_wide(text, i) ? 2u : 1u);
    if (cells + step > visual) break;  // 列落在宽字符/制表符中间时取字符起点
    cells += step;
    i += std::min(core::utf8_len(static_cast<unsigned char>(text[i])), le - i);
  }
  return i - lb;
}

void EditorView::click(double x, double y, bool extend, bool add) {
  doc_.end_undo_group();
  const double mm = minimap_width();
  if (mm > 0 && x >= w_ - mm && y < h_ - status_h_) {
    const int total = std::max(1, doc_.line_count());
    double vy = 0, vh = 0, mm_scroll = 0;
    minimap_geometry(std::max(1.0, h_ - status_h_), visual_scroll_pos(), visual_total(), vy, vh,
                     mm_scroll);
    const int row = std::clamp(static_cast<int>((y + mm_scroll) / kMinimapLineH), 0, total - 1);
    set_cursor(row, 0, extend);
    ensure_visible();
    return;
  }
  refresh_folds();
  rebuild_segs();
  const double base_pos = visual_scroll_pos();
  const int idx = std::clamp(static_cast<int>(std::floor(base_pos + (y - top_) / lh_)), 0,
                             std::max(0, visual_total() - 1));
  const Seg& sg = segs_[static_cast<size_t>(idx)];
  if (x <= 22 && sg.begin == doc_.line_begin(sg.row) && has_fold(sg.row)) {
    toggle_fold(sg.row);
    return;
  }
  const size_t off = offset_at(sg.begin, sg.end, x);
  if (add) {
    // Alt+点击：留住原来的光标/选区和已有的多光标，在新位置再加一个
    const size_t off_now = cursor_offset();
    const size_t a = has_selection() ? std::min(anchor_, off_now) : off_now;
    const size_t b = has_selection() ? std::max(anchor_, off_now) : off_now;
    std::vector<std::pair<size_t, size_t>> keep = extra_sel_;
    set_cursor(sg.row, off - doc_.line_begin(sg.row), false);
    extra_sel_ = std::move(keep);
    extra_sel_.push_back({a, b});
    std::sort(extra_sel_.begin(), extra_sel_.end());
    return;
  }
  set_cursor(sg.row, off - doc_.line_begin(sg.row), extend);
}

void EditorView::drag(double x, double y) { click(x, y, true); }

void EditorView::select_next_occurrence() {
  const std::string& text = doc_.text();
  if (!has_selection()) {
    select_word_at_cursor();
    extra_sel_.clear();
    return;
  }
  const std::string q = selection_text();
  if (q.empty()) return;
  const size_t cur_a = std::min(anchor_, cursor_offset());
  const size_t cur_b = std::max(anchor_, cursor_offset());
  size_t found = std::string::npos;
  for (int wrap = 0; wrap < 2 && found == std::string::npos; ++wrap) {
    size_t pos = text.find(q, wrap == 0 ? cur_b : 0);
    while (pos != std::string::npos) {
      bool dup = (pos == cur_a);
      for (const auto& s : extra_sel_)
        if (s.first == pos && s.second == pos + q.size()) dup = true;
      if (!dup) { found = pos; break; }
      pos = text.find(q, pos + 1);
    }
  }
  if (found == std::string::npos) return;
  extra_sel_.push_back({cur_a, cur_b});
  std::sort(extra_sel_.begin(), extra_sel_.end());
  select_range(found, found + q.size());
  ensure_visible();
}

void EditorView::select_range(size_t begin, size_t end) {
  doc_.end_undo_group();
  const size_t n = doc_.text().size();
  begin = std::min(begin, n);
  end = std::min(end, n);
  anchor_ = begin;
  selecting_ = true;
  set_cursor_offset(end, true);
}

std::string EditorView::selection_text() const {
  if (!has_selection()) return {};
  const size_t a = std::min(anchor_, doc_.offset(row_, col_));
  const size_t b = std::max(anchor_, doc_.offset(row_, col_));
  return doc_.text().substr(a, b - a);
}

std::string EditorView::all_selection_text() const {
  std::vector<std::pair<size_t, size_t>> ranges = extra_sel_;
  if (has_selection()) {
    const size_t cur = cursor_offset();
    ranges.push_back({std::min(anchor_, cur), std::max(anchor_, cur)});
  }
  ranges = merge_ranges(std::move(ranges));
  std::string out;
  for (const auto& [a, b] : ranges) {
    if (b <= a) continue;
    if (!out.empty()) out.push_back('\n');
    out += doc_.text().substr(a, b - a);
  }
  return out;
}

bool EditorView::selection_bounds(size_t& begin, size_t& end) const {
  bool any = false;
  size_t lo = 0;
  size_t hi = 0;
  const auto add = [&](size_t a, size_t b) {
    if (b <= a) return;
    if (!any) {
      lo = a;
      hi = b;
      any = true;
    } else {
      lo = std::min(lo, a);
      hi = std::max(hi, b);
    }
  };
  if (has_selection()) {
    const size_t cur = cursor_offset();
    add(std::min(anchor_, cur), std::max(anchor_, cur));
  }
  for (const auto& [a, b] : extra_sel_) add(a, b);
  begin = lo;
  end = hi;
  return any;
}

void EditorView::delete_selection() { erase_selection(); }

size_t EditorView::find_from(std::string_view q, size_t from, bool case_sensitive, bool forward) const {
  const std::string& t = doc_.text();
  if (q.empty() || q.size() > t.size()) return std::string::npos;
  const auto eq = [case_sensitive](char a, char b) {
    if (case_sensitive) return a == b;
    return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
  };
  const size_t start = std::min(from, t.size());
  if (forward) {
    for (size_t i = start; i + q.size() <= t.size(); ++i)
      if (std::equal(q.begin(), q.end(), t.begin() + static_cast<std::ptrdiff_t>(i), eq)) return i;
    return std::string::npos;
  }
  for (size_t i = start; i-- > 0;) {
    if (i + q.size() <= t.size() &&
        std::equal(q.begin(), q.end(), t.begin() + static_cast<std::ptrdiff_t>(i), eq))
      return i;
  }
  return std::string::npos;
}

void EditorView::collect_matches(std::string_view q, bool case_sensitive, bool whole_word, bool regex,
                                std::vector<size_t>& out, std::vector<size_t>& lens,
                                std::vector<std::vector<std::string>>* groups,
                                size_t max_results, bool* truncated) const {
  out.clear();
  lens.clear();
  if (groups) groups->clear();
  if (truncated) *truncated = false;
  if (q.empty()) return;
  const std::string& t = doc_.text();
  const auto word_char = [](char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
  };
  if (regex) {
    if (!core::regex_safety_error(q).empty()) return;
    std::regex::flag_type flags = std::regex::ECMAScript;
    if (!case_sensitive) flags |= std::regex::icase;
    std::regex re;
    try {
      re = std::regex(std::string(q), flags);
    } catch (const std::regex_error&) {
      return;  // 输入还没写完的正则：当作没有匹配
    }
    for (std::sregex_iterator it(t.begin(), t.end(), re), end; it != end; ++it) {
      if (out.size() >= max_results) {
        if (truncated) *truncated = true;
        break;
      }
      const size_t pos = static_cast<size_t>(it->position());
      const size_t len = static_cast<size_t>(it->length());
      // 零长度命中也保留给替换；sregex_iterator 自身负责前进，不会死循环。
      if (whole_word && ((pos > 0 && word_char(t[pos - 1])) ||
                         (pos + len < t.size() && word_char(t[pos + len]))))
        continue;
      out.push_back(pos);
      lens.push_back(len);
      if (groups) {
        std::vector<std::string> captures;
        captures.reserve(it->size());
        for (const auto& group : *it) captures.push_back(group.str());
        groups->push_back(std::move(captures));
      }
    }
    return;
  }
  const auto eq = [case_sensitive](char a, char b) {
    if (case_sensitive) return a == b;
    return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
  };
  for (size_t i = 0; i + q.size() <= t.size(); ++i) {
    if (!std::equal(q.begin(), q.end(), t.begin() + static_cast<std::ptrdiff_t>(i), eq)) continue;
    if (whole_word && ((i > 0 && word_char(t[i - 1])) || (i + q.size() < t.size() && word_char(t[i + q.size()]))))
      continue;
    if (out.size() >= max_results) {
      if (truncated) *truncated = true;
      break;
    }
    out.push_back(i);
    lens.push_back(q.size());
    if (groups) groups->emplace_back();
  }
}

void EditorView::set_matches(std::vector<size_t> starts, std::vector<size_t> lens, size_t current) {
  matches_ = std::move(starts);
  match_lens_ = std::move(lens);
  match_len_ = match_lens_.empty() ? 0 : match_lens_.front();
  match_cur_ = current;
  bump_ui();
}

void EditorView::clear_matches() {
  if (matches_.empty() && match_cur_ == static_cast<size_t>(-1)) return;
  matches_.clear();
  match_lens_.clear();
  match_len_ = 0;
  match_cur_ = static_cast<size_t>(-1);
  bump_ui();
}

void EditorView::replace_range(size_t begin, size_t end, std::string_view with) {
  const size_t n = doc_.text().size();
  begin = std::min(begin, n);
  end = std::min(end, n);
  if (end < begin) std::swap(begin, end);
  document_splice(begin, end, with);
  set_cursor_offset(begin + with.size(), false);
}

void EditorView::draw_line_text(Painter& p, double y, size_t lb, size_t le,
                               const std::string& text, double offset_x) const {
  const Theme& t = *theme_;
  const double baseline = y + asc_;
  const double origin = text_x_ - offset_x;
  const double right = w_ - minimap_width() - 12 + offset_x;
  const int row = doc_.row_of(lb);
  int depth = row >= 0 && static_cast<size_t>(row) < row_depth_.size() ? row_depth_[static_cast<size_t>(row)] : 0;
  const auto bracket_color = [&t](int d) {
    return d % 3 == 0 ? t.syntax_bracket1 : (d % 3 == 1 ? t.syntax_bracket2 : t.syntax_bracket3);
  };
  const auto is_open = [](char c) { return c == '(' || c == '[' || c == '{'; };
  const auto is_close = [](char c) { return c == ')' || c == ']' || c == '}'; };
  // spans_ 按位置有序：二分定位到本行第一个可能覆盖的跨度，别再从头线性扫。
  // （原来从 si = 0 起扫，20 万行时是 O(行数 x 跨度数)，滚动直接掉到 3fps）
  size_t si = static_cast<size_t>(std::lower_bound(
      spans_.begin(), spans_.end(), lb,
      [](const core::Span& s, size_t v) { return s.end <= v; }) - spans_.begin());
  const auto tok_at = [&](size_t pos) {
    while (si < spans_.size() && spans_[si].end <= pos) ++si;
    return (si < spans_.size() && spans_[si].begin <= pos) ? spans_[si].tok : core::Tok::Plain;
  };
  size_t pos = lb;
  double pen = 0;  // 从行首累计的像素宽度，避免每次 width_between(lb, pos) 重算整行
  if (offset_x > 0 && le - lb > 4096) {
    if (width_cache_version_ != spans_version_ || width_cache_line_ != lb) {
      width_cache_.clear();
      size_t build_pos = lb;
      size_t build_si = si;
      double build_pen = 0;
      int build_depth = depth;
      width_cache_.push_back({build_pos, build_pen, build_depth});
      while (build_pos < le) {
        while (build_si < spans_.size() && spans_[build_si].end <= build_pos) ++build_si;
        const core::Tok tok = build_si < spans_.size() && spans_[build_si].begin <= build_pos
                                  ? spans_[build_si].tok
                                  : core::Tok::Plain;
        const bool bare = tok != core::Tok::String && tok != core::Tok::Comment &&
                          tok != core::Tok::Preproc;
        if (bare && is_open(text[build_pos])) ++build_depth;
        if (bare && is_close(text[build_pos]) && build_depth > 0) --build_depth;
        build_pen += advance_at(text, build_pos);
        build_pos = std::min(core::next_codepoint(text, build_pos), le);
        if ((build_pos - lb) % 256 == 0)
          width_cache_.push_back({build_pos, build_pen, build_depth});
      }
      width_cache_.push_back({le, build_pen, build_depth});
      width_cache_version_ = spans_version_;
      width_cache_line_ = lb;
    }
    auto checkpoint = std::upper_bound(
        width_cache_.begin(), width_cache_.end(), offset_x,
        [](double value, const WidthCheckpoint& point) { return value < point.width; });
    if (checkpoint != width_cache_.begin()) --checkpoint;
    pos = checkpoint->pos;
    pen = checkpoint->width;
    depth = checkpoint->depth;
    while (pos < le) {
      const double width = advance_at(text, pos);
      if (pen + width > offset_x) break;
      const core::Tok tok = tok_at(pos);
      const bool bare = tok != core::Tok::String && tok != core::Tok::Comment &&
                        tok != core::Tok::Preproc;
      if (bare && is_open(text[pos])) ++depth;
      if (bare && is_close(text[pos]) && depth > 0) --depth;
      pen += width;
      pos = std::min(core::next_codepoint(text, pos), le);
    }
  }
  while (pos < le && origin + pen < right) {
    const core::Tok tok = tok_at(pos);
    const char ch = text[pos];
    // 字符串、注释、宏里的括号不参与配对，按原来的语法色画
    const bool bare = tok != core::Tok::String && tok != core::Tok::Comment && tok != core::Tok::Preproc;
    if (bare && is_open(ch)) {
      p.text(origin + pen, baseline, slice(text, pos, pos + 1), bracket_color(depth));
      ++depth;
      pen += advance_at(text, pos);
      ++pos;
      continue;
    }
    if (bare && is_close(ch)) {
      if (depth > 0) --depth;
      p.text(origin + pen, baseline, slice(text, pos, pos + 1), bracket_color(depth));
      pen += advance_at(text, pos);
      ++pos;
      continue;
    }
    const bool in_link =
        nav_link_end_ > nav_link_begin_ && pos >= nav_link_begin_ && pos < nav_link_end_;
    size_t end = pos;
    double width = 0;
    while (end < le && tok_at(end) == tok &&
           !(bare && (is_open(text[end]) || is_close(text[end])))) {
      if (nav_link_end_ > nav_link_begin_) {
        if (!in_link && end == nav_link_begin_) break;
        if (in_link && end == nav_link_end_) break;
      }
      width += advance_at(text, end);
      end += core::utf8_len(static_cast<unsigned char>(text[end]));
      if (origin + pen + width >= right) break;
    }
    const Color run_color = in_link ? t.accent : tok_color(t, tok);
    const std::string_view part = slice(text, pos, end);
    if (part.find('\t') == std::string_view::npos) {
      p.text(origin + pen, baseline, part, run_color);
    } else {
      std::string expanded;
      expanded.reserve(part.size() * static_cast<size_t>(std::max(1, indent_width_)));
      for (const char c : part) {
        if (c == '\t')
          expanded.append(static_cast<size_t>(std::max(1, indent_width_)), ' ');
        else
          expanded.push_back(c);
      }
      p.text(origin + pen, baseline, expanded, run_color);
    }
    pen += width;
    pos = end;
  }
}

const std::vector<int>& EditorView::cached_sticky_rows_at(double pos) const {
  if (segs_.empty() || lh_ <= 0.0) {
    sticky_cache_out_.clear();
    return sticky_cache_out_;
  }
  const int total_v = visual_total();
  if (total_v <= 0) {
    sticky_cache_out_.clear();
    return sticky_cache_out_;
  }
  auto probe_v = [&](int slot) {
    const double target_v = pos + (static_cast<double>(slot) * lh_ - top_) / lh_;
    return std::clamp(static_cast<int>(std::ceil(target_v)), 0, total_v - 1);
  };
  const int p0 = probe_v(0);
  const int p1 = probe_v(1);
  const int p2 = probe_v(2);
  if (sticky_cache_valid_ && sticky_cache_doc_ver_ == doc_.version() &&
      sticky_cache_folds_ver_ == folds_version_ && sticky_cache_fold_rev_ == fold_rev_ &&
      sticky_cache_wrap_ == wrap_ && sticky_cache_total_v_ == total_v &&
      sticky_cache_w_ == w_ && sticky_cache_p0_ == p0 && sticky_cache_p1_ == p1 &&
      sticky_cache_p2_ == p2) {
    return sticky_cache_out_;
  }
  sticky_cache_out_ = sticky_rows(pos);
  sticky_cache_valid_ = true;
  sticky_cache_doc_ver_ = doc_.version();
  sticky_cache_folds_ver_ = folds_version_;
  sticky_cache_fold_rev_ = fold_rev_;
  sticky_cache_wrap_ = wrap_;
  sticky_cache_total_v_ = total_v;
  sticky_cache_w_ = w_;
  sticky_cache_p0_ = p0;
  sticky_cache_p1_ = p1;
  sticky_cache_p2_ = p2;
  return sticky_cache_out_;
}

std::vector<int> EditorView::sticky_rows(double pos) const {
  std::vector<int> out;
  if (segs_.empty() || lh_ <= 0.0) return out;
  const int total_v = visual_total();
  if (total_v <= 0) return out;
  const int total_rows = doc_.line_count();
  const auto is_blank = [&](int r) {
    const std::string_view sv = row_text(doc_, r);
    for (const char c : sv) {
      if (c != ' ' && c != '\t') return false;
    }
    return true;
  };
  const auto effective_indent = [&](int r) {
    if (!is_blank(r)) return indent_of(row_text(doc_, r));
    const int limit_r = std::min(total_rows - 1, r + 64);
    for (int k = r + 1; k <= limit_r; ++k) {
      if (!hidden(k) && !is_blank(k)) return indent_of(row_text(doc_, k));
    }
    return 0;
  };
  const auto ancestors_of = [&](int row) {
    std::vector<int> anc;
    int limit = effective_indent(row);
    for (int r = row - 1; r >= 0 && row - r <= 2000; --r) {
      if (hidden(r) || is_blank(r)) continue;
      const int ind = indent_of(row_text(doc_, r));
      if (ind >= limit) continue;
      anc.push_back(r);
      limit = ind;
      if (ind == 0) break;
    }
    std::reverse(anc.begin(), anc.end());
    if (anc.size() > 3) anc.erase(anc.begin(), anc.end() - 3);
    return anc;
  };

  // 按已冻结槽位底部逐层探测首个露出的视觉行：当外层头部（如 for）刚滑入槽位覆盖区时立刻接管冻结。
  for (int slot = 0; slot < 3; ++slot) {
    const double target_v = pos + (static_cast<double>(slot) * lh_ - top_) / lh_;
    const int v = std::clamp(static_cast<int>(std::ceil(target_v)), 0, total_v - 1);
    const int probe_row = segs_[static_cast<size_t>(v)].row;
    const std::vector<int> anc = ancestors_of(probe_row);
    if (anc.size() <= static_cast<size_t>(slot)) break;
    if (slot > 0 && anc[static_cast<size_t>(slot - 1)] != out.back()) break;
    out.push_back(anc[static_cast<size_t>(slot)]);
  }
  return out;
}

void EditorView::draw_matches(Painter& p, double y, size_t lb, size_t le, const Theme& t,
                              double offset_x) {
  // 不能因为「第一个命中长度为 0」就关掉整层高亮：正则 ^ / \b 的首个命中就是零长度，
  // 后面的正常命中仍必须画出来（零长度本身画成一个小色块）。
  if (matches_.empty()) return;
  const double origin = text_x_ - offset_x;
  // matches_ 由 collect_matches 按位置升序给出：从第一个可能落进本行的命中开始，
  // 不再对每个可见行都从第 0 个命中扫起（大文件 + 多命中时这是每帧的主要开销）。
  size_t begin = static_cast<size_t>(
      std::lower_bound(matches_.begin(), matches_.end(), lb) - matches_.begin());
  while (begin > 0) {
    const size_t prev = begin - 1;
    const size_t plen = (prev < match_lens_.size()) ? match_lens_[prev] : match_len_;
    if (matches_[prev] + plen > lb)
      --begin;
    else
      break;
  }
  for (size_t i = begin; i < matches_.size(); ++i) {
    const size_t m = matches_[i];
    if (m > le) break;
    const size_t len = (i < match_lens_.size()) ? match_lens_[i] : match_len_;
    const size_t e = m + len;
    size_t a = 0;
    size_t b = 0;
    if (len == 0) {
      // 零长度命中（^ / \b / a* ）落在行首时 e == lb，用普通区间判断会被整段跳过。
      if (m < lb || m > le) continue;
      a = m;
      b = m;
    } else {
      if (e <= lb) continue;
      a = std::max(m, lb);
      b = std::min(e, le);
    }
    const double x1 = origin + width_between(lb, a);
    const double x2 = origin + width_between(lb, b);
    const double w = std::max(x2 - x1, adv_ * 0.6);
    const Color c = (i == match_cur_) ? t.syntax_type.with_alpha(0.55) : t.syntax_type.with_alpha(0.20);
    p.fill({x1, y, w, lh_}, c);
  }
}

}  // namespace ui
