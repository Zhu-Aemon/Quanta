#include "ui/diff_view.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <regex>
#include <tuple>

#include "core/diff.h"
#include "core/search.h"
#include "core/text.h"

namespace ui {

namespace {

constexpr double kTitleH = 28;
constexpr double kCodePad = 10.0;
constexpr double kDiffMapW = 20.0;
constexpr double kDiffMapMargin = 2.0;
constexpr double kHScrollH = 12.0;
constexpr double kMapThumbMinH = 32.0;
constexpr size_t kMaxSearchHits = 5000;

double scrollbar_thumb_h(double body_h, int vis, int count) {
  if (body_h <= 0 || count <= 0) return 0.0;
  return std::min(body_h, std::max(kMapThumbMinH,
                                   body_h * static_cast<double>(vis) / static_cast<double>(count)));
}

bool inside(const Rect& r, double x, double y) {
  return x >= r.x && x < r.right() && y >= r.y && y < r.bottom();
}

std::vector<std::string> split_lines(const std::string& text) {
  std::vector<std::string> out;
  size_t b = 0;
  while (b <= text.size()) {
    size_t e = text.find('\n', b);
    if (e == std::string::npos) {
      if (b < text.size()) {
        std::string line = text.substr(b);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        out.push_back(std::move(line));
      }
      break;
    }
    std::string line = text.substr(b, e - b);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    out.push_back(std::move(line));
    b = e + 1;
  }
  return out;
}

std::string expand_tabs(const std::string& s) {
  if (s.find('\t') == std::string::npos) return s;
  std::string out;
  out.reserve(s.size() + 8);
  for (char c : s) {
    if (c == '\t')
      out.append(4, ' ');
    else
      out.push_back(c);
  }
  return out;
}

void text_fit(Painter& p, double x, double right, double baseline, std::string_view text,
              Color color) {
  const double available = right - x;
  if (available <= 0 || text.empty()) return;
  if (p.text_width(text) <= available) {
    p.text(x, baseline, text, color);
    return;
  }
  constexpr std::string_view ellipsis = "…";
  const double budget = available - p.text_width(ellipsis);
  size_t cut = 0;
  while (cut < text.size()) {
    const size_t next =
        std::min(text.size(), cut + std::max<size_t>(1, core::utf8_len(text[cut])));
    if (p.text_width(text.substr(0, next)) > budget) break;
    cut = next;
  }
  p.text(x, baseline, std::string(text.substr(0, cut)) + std::string(ellipsis), color);
}

std::vector<std::pair<size_t, size_t>> slice_wrapped(const std::string& text, double max_w,
                                                     double adv, double adv_wide) {
  std::vector<std::pair<size_t, size_t>> slices;
  if (text.empty()) {
    slices.emplace_back(0, 0);
    return slices;
  }
  const double limit = std::max(adv, max_w);
  size_t line_start = 0;
  size_t pos = 0;
  size_t last_space_end = std::string::npos;
  double width = 0;
  while (pos < text.size()) {
    const size_t len = std::min(core::utf8_len(static_cast<unsigned char>(text[pos])),
                                text.size() - pos);
    const double cw = core::utf8_wide(text, pos) ? adv_wide : adv;
    if (pos > line_start && width + cw > limit) {
      size_t split = pos;
      if (last_space_end != std::string::npos && last_space_end > line_start) {
        split = last_space_end;
      }
      slices.emplace_back(line_start, split - line_start);
      line_start = split;
      pos = split;
      last_space_end = std::string::npos;
      width = 0;
      continue;
    }
    width += cw;
    if (text[pos] == ' ') last_space_end = pos + len;
    pos += len;
  }
  if (line_start < text.size()) slices.emplace_back(line_start, text.size() - line_start);
  return slices;
}

void compute_inline_diff(std::string_view a, std::string_view b, size_t& a_off, size_t& a_len,
                         size_t& b_off, size_t& b_len) {
  a_off = 0;
  a_len = 0;
  b_off = 0;
  b_len = 0;
  if (a.empty() || b.empty()) return;
  size_t pre = 0;
  const size_t min_sz = std::min(a.size(), b.size());
  while (pre < min_sz && a[pre] == b[pre]) ++pre;
  // 回退到 UTF-8 码点起始，避免把多字节汉字劈开。
  while (pre > 0 && (static_cast<unsigned char>(a[pre]) & 0xC0) == 0x80) --pre;
  size_t suf = 0;
  while (pre + suf < a.size() && pre + suf < b.size() &&
         a[a.size() - 1 - suf] == b[b.size() - 1 - suf]) {
    ++suf;
  }
  while (suf > 0 && (static_cast<unsigned char>(a[a.size() - suf]) & 0xC0) == 0x80) --suf;
  a_off = pre;
  a_len = a.size() > pre + suf ? a.size() - pre - suf : 0;
  b_off = pre;
  b_len = b.size() > pre + suf ? b.size() - pre - suf : 0;
}

double slice_advance(std::string_view s, size_t begin, size_t end, double adv, double adv_wide) {
  double w = 0.0;
  size_t pos = std::min(begin, s.size());
  const size_t stop = std::min(end, s.size());
  while (pos < stop) {
    const size_t len = std::min(core::utf8_len(static_cast<unsigned char>(s[pos])), stop - pos);
    w += core::utf8_wide(s, pos) ? adv_wide : adv;
    pos += len;
  }
  return w;
}

size_t byte_at_x(std::string_view s, size_t begin, size_t end, double local, double adv,
                 double adv_wide) {
  if (local <= 0) return begin;
  size_t pos = begin;
  double pen = 0;
  while (pos < end) {
    const size_t n =
        std::min(core::utf8_len(static_cast<unsigned char>(s[pos])), end - pos);
    const double cw = core::utf8_wide(s, pos) ? adv_wide : adv;
    if (local < pen + cw * 0.5) break;
    pen += cw;
    pos += n;
  }
  return pos;
}

std::vector<size_t> line_starts(const std::string& text) {
  std::vector<size_t> out;
  size_t b = 0;
  while (b <= text.size()) {
    const size_t e = text.find('\n', b);
    if (e == std::string::npos) {
      if (b < text.size()) out.push_back(b);
      break;
    }
    out.push_back(b);
    b = e + 1;
  }
  return out;
}

bool ident_char(char ch) {
  return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
         ch == '_';
}

size_t expanded_to_raw_col(std::string_view raw, size_t exp_col) {
  size_t raw_i = 0;
  size_t exp = 0;
  while (raw_i < raw.size() && exp < exp_col) {
    if (raw[raw_i] == '\t') {
      if (exp + 4 > exp_col) return raw_i;
      exp += 4;
      ++raw_i;
    } else {
      ++exp;
      ++raw_i;
    }
  }
  return std::min(raw_i, raw.size());
}

}  // namespace

void DiffView::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  const bool adv_changed = adv_ != advance || adv_wide_ != advance_wide;
  if (adv_changed) wrap_dirty_ = true;
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
  if (adv_changed && !rows_.empty()) recompute_max_line_w();
}

void DiffView::set_word_wrap(bool on) {
  if (wrap_ == on) return;
  clear_selection();
  clear_nav_link();
  const double cur_pos = vscroll_.draw_pos();
  const int cur_row = static_cast<int>(std::floor(cur_pos));
  const double cur_frac = std::clamp(cur_pos - static_cast<double>(cur_row), 0.0, 0.999);
  const int anchor_row =
      wrap_ ? (cur_row >= 0 && cur_row < static_cast<int>(wrapped_.size()) ? wrapped_[cur_row].row
                                                                          : 0)
            : cur_row;
  wrap_ = on;
  wrap_dirty_ = true;
  if (wrap_) {
    hscroll_.reset(0.0);
    pending_anchor_row_ = anchor_row;
    pending_anchor_seg_ = 0;
    pending_anchor_frac_ = cur_frac;
  } else {
    pending_anchor_row_ = -1;
    pending_anchor_seg_ = 0;
    pending_anchor_frac_ = 0.0;
    vscroll_.reset(static_cast<double>(anchor_row) + cur_frac);
  }
  clamp_scroll();
  layout_.valid = false;
  ++ui_rev_;
}

void DiffView::open(std::string title, const std::string& old_text, const std::string& new_text,
                    core::Lang lang) {
  open(std::move(title), old_text, new_text, lang, lang);
}

void DiffView::open(std::string title, const std::string& old_text, const std::string& new_text,
                    core::Lang lang_a, core::Lang lang_b) {
  title_ = std::move(title);
  ++open_serial_;
  hunk_actions_.reset();
  hunk_hits_.clear();
  hot_hunk_btn_ = -1;
  hover_hunk_row_ = -1;
  hover_known_ = false;
  hover_ever_ = false;
  build(old_text, new_text, lang_a, lang_b);
  vscroll_.reset(0);
  hscroll_.reset(0);
  invalidate_scroll_blit();
  hot_close_ = false;
  split_drag_ = false;
  hscroll_drag_ = false;
  hbar_track_ = Rect{};
  hbar_thumb_ = Rect{};
  nav_side_new_ = true;
  nav_row_ = -1;
  nav_lo_ = 0;
  nav_hi_ = 0;
  search_hits_.clear();
  search_cur_ = static_cast<size_t>(-1);
  search_query_.clear();
  search_truncated_ = false;
  clear_selection();
  layout_.valid = false;
  wrap_dirty_ = true;
  visible_ = true;
  ++ui_rev_;
  // 若首个差异离顶部很远，打开时直接滚到首个差异前几行，省得先翻几页白板。
  first_diff_row_ = -1;
  for (int i = 0; i < static_cast<int>(rows_.size()); ++i) {
    if (rows_[static_cast<size_t>(i)].kind != Kind::Same) {
      first_diff_row_ = i;
      break;
    }
  }
  pending_jump_diff_ = first_diff_row_ >= 0 && wrap_;
  pending_anchor_row_ = -1;
  pending_anchor_seg_ = 0;
  const int vis = rows_visible();
  if (!wrap_ && first_diff_row_ >= 0 && first_diff_row_ >= vis - 2) {
    vscroll_.reset(static_cast<double>(std::max(0, first_diff_row_ - 3)));
    clamp_scroll();
  }
}

void DiffView::build(const std::string& old_text, const std::string& new_text,
                     core::Lang lang_a, core::Lang lang_b) {
  rows_.clear();
  old_raw_ = old_text;
  new_raw_ = new_text;
  old_line_off_ = line_starts(old_text);
  new_line_off_ = line_starts(new_text);
  added_ = 0;
  removed_ = 0;
  max_line_ = 1;
  const std::vector<std::string> a = split_lines(old_text);
  const std::vector<std::string> b = split_lines(new_text);
  std::vector<std::string> exp_a;
  exp_a.reserve(a.size());
  for (const std::string& s : a) exp_a.push_back(expand_tabs(s));
  std::vector<std::string> exp_b;
  exp_b.reserve(b.size());
  for (const std::string& s : b) exp_b.push_back(expand_tabs(s));
  auto per_line_a = highlight_document_lines(exp_a, lang_a);
  auto per_line_b = highlight_document_lines(exp_b, lang_b);

  max_line_ = std::max<int>({1, static_cast<int>(a.size()), static_cast<int>(b.size())});
  // 行级 LCS 对齐（core 里可单测）：中间插入一行不会再让后半段全部标成改动。
  for (const core::DiffLine& line : core::line_diff(a, b)) {
    Row row;
    switch (line.kind) {
      case core::DiffLineKind::Same: row.kind = Kind::Same; break;
      case core::DiffLineKind::Del:
        row.kind = Kind::Del;
        ++removed_;
        break;
      case core::DiffLineKind::Add:
        row.kind = Kind::Add;
        ++added_;
        break;
      case core::DiffLineKind::Change:
        row.kind = Kind::Change;
        ++added_;
        ++removed_;
        break;
    }
    row.a = line.a;
    row.b = line.b;
    if (line.a >= 0) {
      row.text_a = std::move(exp_a[static_cast<size_t>(line.a)]);
      row.spans_a = std::move(per_line_a[static_cast<size_t>(line.a)]);
    }
    if (line.b >= 0) {
      row.text_b = std::move(exp_b[static_cast<size_t>(line.b)]);
      row.spans_b = std::move(per_line_b[static_cast<size_t>(line.b)]);
    }
    if (row.kind == Kind::Change) {
      compute_inline_diff(row.text_a, row.text_b, row.diff_a_off, row.diff_a_len,
                          row.diff_b_off, row.diff_b_len);
    }
  rows_.push_back(std::move(row));
  }
  recompute_max_line_w();
}

void DiffView::recompute_max_line_w() {
  max_line_w_ = 0;
  for (const Row& r : rows_) {
    if (!r.text_a.empty())
      max_line_w_ =
          std::max(max_line_w_, slice_advance(r.text_a, 0, r.text_a.size(), adv_, adv_wide_));
    if (!r.text_b.empty())
      max_line_w_ =
          std::max(max_line_w_, slice_advance(r.text_b, 0, r.text_b.size(), adv_, adv_wide_));
  }
}

void DiffView::rebuild_wrap(double left_w, double right_w) {
  if (!wrap_) {
    wrapped_.clear();
    wrap_dirty_ = false;
    return;
  }
  if (!wrap_dirty_ && std::abs(wrapped_w_ - left_w) <= 0.5 &&
      std::abs(wrapped_rw_ - right_w) <= 0.5)
    return;
  wrapped_.clear();
  wrapped_w_ = left_w;
  wrapped_rw_ = right_w;
  wrap_dirty_ = false;
  int jump_visual = -1;
  int anchor_visual = -1;
  for (int i = 0; i < static_cast<int>(rows_.size()); ++i) {
    const Row& r = rows_[static_cast<size_t>(i)];
    if (i == first_diff_row_ && jump_visual < 0) {
      jump_visual = static_cast<int>(wrapped_.size());
    }
    if (i == pending_anchor_row_ && anchor_visual < 0) {
      anchor_visual = static_cast<int>(wrapped_.size());
    }
    const auto sa = r.a >= 0 ? slice_wrapped(r.text_a, left_w, adv_, adv_wide_)
                             : std::vector<std::pair<size_t, size_t>>{{0, 0}};
    const auto sb = r.b >= 0 ? slice_wrapped(r.text_b, right_w, adv_, adv_wide_)
                             : std::vector<std::pair<size_t, size_t>>{{0, 0}};
    const size_t n = std::max(sa.size(), sb.size());
    for (size_t k = 0; k < n; ++k) {
      VisualRow vr;
      vr.row = i;
      vr.head = k == 0;
      if (r.a >= 0 && k < sa.size()) {
        vr.a_off = sa[k].first;
        vr.a_len = sa[k].second;
      }
      if (r.b >= 0 && k < sb.size()) {
        vr.b_off = sb[k].first;
        vr.b_len = sb[k].second;
      }
      wrapped_.push_back(vr);
    }
  }
  if (pending_jump_diff_) {
    pending_jump_diff_ = false;
    const int vis = rows_visible();
    if (jump_visual >= 0 && jump_visual >= vis - 2)
      vscroll_.reset(static_cast<double>(std::max(0, jump_visual - 3)));
  } else if (pending_anchor_row_ >= 0) {
    if (anchor_visual >= 0) {
      int segs = 1;
      for (size_t k = static_cast<size_t>(anchor_visual) + 1;
           k < wrapped_.size() && wrapped_[k].row == pending_anchor_row_; ++k)
        ++segs;
      vscroll_.reset(
          static_cast<double>(anchor_visual + std::min(pending_anchor_seg_, segs - 1)) +
          pending_anchor_frac_);
    }
    pending_anchor_row_ = -1;
    pending_anchor_seg_ = 0;
    pending_anchor_frac_ = 0.0;
  }
  clamp_scroll();
}

void DiffView::set_hunk_actions(std::optional<HunkActions> actions) {
  hunk_actions_ = std::move(actions);
  ++ui_rev_;
  for (Row& r : rows_) {
    r.hunk_idx = -1;
    r.hunk_head = false;
  }
  if (!hunk_actions_) return;
  for (size_t hi = 0; hi < hunk_actions_->hunks.size(); ++hi) {
    const core::GitDiffHunk& h = hunk_actions_->hunks[hi];
    const int a0 = std::max(0, h.old_start - 1);
    const int a1 = a0 + std::max(1, h.old_count);
    const int b0 = std::max(0, h.new_start - 1);
    const int b1 = b0 + std::max(1, h.new_count);
    bool marked_head = false;
    for (Row& r : rows_) {
      if (r.kind == Kind::Same) continue;
      const bool in_a = r.a >= a0 && r.a < a1;
      const bool in_b = r.b >= b0 && r.b < b1;
      if (in_a || in_b) {
        r.hunk_idx = static_cast<int>(hi);
        if (!marked_head) {
          r.hunk_head = true;
          marked_head = true;
        }
      }
    }
  }
}

bool DiffView::row_has_text(int row, SelSide side) const {
  if (row < 0 || row >= static_cast<int>(rows_.size())) return false;
  if (side == SelSide::Left) return rows_[static_cast<size_t>(row)].a >= 0;
  if (side == SelSide::Right) return rows_[static_cast<size_t>(row)].b >= 0;
  return false;
}

const std::string& DiffView::side_row_text(int row, SelSide side) const {
  static const std::string kEmpty;
  if (!row_has_text(row, side)) return kEmpty;
  const Row& r = rows_[static_cast<size_t>(row)];
  return side == SelSide::Left ? r.text_a : r.text_b;
}

int DiffView::nearest_row_with_text(int row, SelSide side) const {
  if (row_has_text(row, side)) return row;
  for (int d = 1; d < static_cast<int>(rows_.size()); ++d) {
    if (row_has_text(row - d, side)) return row - d;
    if (row_has_text(row + d, side)) return row + d;
  }
  return -1;
}

bool DiffView::has_selection() const {
  return sel_side_ != SelSide::NoSide && !(sel_anchor_ == sel_cursor_);
}

void DiffView::clear_selection() {
  if (sel_side_ == SelSide::NoSide && !selecting_) return;
  sel_side_ = SelSide::NoSide;
  selecting_ = false;
  ++ui_rev_;
}

void DiffView::search_clear() {
  if (search_hits_.empty() && search_cur_ == static_cast<size_t>(-1)) return;
  search_hits_.clear();
  search_cur_ = static_cast<size_t>(-1);
  search_truncated_ = false;
  ++ui_rev_;
}

void DiffView::search_focus_current() {
  if (search_cur_ >= search_hits_.size()) return;
  const SearchHit& hit = search_hits_[search_cur_];
  int target_row = hit.row;
  if (wrap_) {
    for (size_t i = 0; i < wrapped_.size(); ++i) {
      if (wrapped_[i].row == hit.row) {
        target_row = static_cast<int>(i);
        break;
      }
    }
  }
  const int count = total_rows();
  const int vis = rows_visible();
  const double max_pos = ScrollModel::max_scroll(count, vis);
  vscroll_.reset(std::clamp(static_cast<double>(target_row) - vis / 3.0, 0.0, max_pos));
  if (!wrap_ && layout_.valid) {
    const std::string& text = side_row_text(hit.row, hit.side);
    const double x0 = slice_advance(text, 0, std::min(hit.off, text.size()), adv_, adv_wide_);
    const double x1 = slice_advance(text, 0,
                                    std::min(text.size(), hit.off + hit.len), adv_, adv_wide_);
    const double w = std::max(adv_ * 0.6, x1 - x0);
    const double code_w = std::max(adv_ * 4.0, layout_.code_w);
    double target_x = hscroll_.pos;
    if (x0 < target_x) target_x = x0;
    if (x0 + w > target_x + code_w) target_x = x0 + w - code_w;
    hscroll_.reset(std::clamp(target_x, 0.0, std::max(0.0, max_scroll_x_)));
  }
  clamp_scroll();
  ++ui_rev_;
}

void DiffView::search_set(std::string query, bool case_sensitive, bool whole_word, bool regex,
                          bool focus) {
  search_query_ = std::move(query);
  search_cs_ = case_sensitive;
  search_whole_ = whole_word;
  search_regex_ = regex;
  search_truncated_ = false;
  search_hits_.clear();
  search_cur_ = static_cast<size_t>(-1);
  if (!search_query_.empty()) {
    const auto word_char = [](char c) {
      return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    };
    std::regex re;
    bool re_ok = !regex;
    if (regex && core::regex_safety_error(search_query_).empty()) {
      try {
        std::regex::flag_type flags = std::regex::ECMAScript;
        if (!case_sensitive) flags |= std::regex::icase;
        re = std::regex(search_query_, flags);
        re_ok = true;
      } catch (const std::regex_error&) {
        re_ok = false;
      }
    }
    const auto add_matches = [&](const std::string& text, SelSide side, int row) {
      if (search_hits_.size() >= kMaxSearchHits) {
        search_truncated_ = true;
        return;
      }
      if (regex) {
        if (!re_ok) return;
        for (std::sregex_iterator it(text.begin(), text.end(), re), end; it != end; ++it) {
          if (search_hits_.size() >= kMaxSearchHits) {
            search_truncated_ = true;
            return;
          }
          const size_t pos = static_cast<size_t>(it->position());
          const size_t len = static_cast<size_t>(it->length());
          if (whole_word &&
              ((pos > 0 && word_char(text[pos - 1])) ||
               (pos + len < text.size() && word_char(text[pos + len]))))
            continue;
          search_hits_.push_back({side, row, pos, len});
        }
        return;
      }
      const size_t qn = search_query_.size();
      const auto eq = [case_sensitive](char a, char b) {
        if (case_sensitive) return a == b;
        return std::tolower(static_cast<unsigned char>(a)) ==
               std::tolower(static_cast<unsigned char>(b));
      };
      for (size_t i = 0; i + qn <= text.size(); ++i) {
        bool ok = true;
        for (size_t k = 0; k < qn; ++k) {
          if (!eq(text[i + k], search_query_[k])) {
            ok = false;
            break;
          }
        }
        if (!ok) continue;
        if (whole_word &&
            ((i > 0 && word_char(text[i - 1])) ||
             (i + qn < text.size() && word_char(text[i + qn]))))
          continue;
        if (search_hits_.size() >= kMaxSearchHits) {
          search_truncated_ = true;
          return;
        }
        search_hits_.push_back({side, row, i, qn});
      }
    };
    for (int row = 0; row < static_cast<int>(rows_.size()); ++row) {
      const Row& r = rows_[static_cast<size_t>(row)];
      if (r.kind == Kind::Same) {
        if (r.b >= 0)
          add_matches(r.text_b, SelSide::Right, row);
        else if (r.a >= 0)
          add_matches(r.text_a, SelSide::Left, row);
      } else if (r.kind == Kind::Del) {
        if (r.a >= 0) add_matches(r.text_a, SelSide::Left, row);
      } else if (r.kind == Kind::Add) {
        if (r.b >= 0) add_matches(r.text_b, SelSide::Right, row);
      } else {
        if (r.a >= 0) add_matches(r.text_a, SelSide::Left, row);
        if (r.b >= 0 && !search_truncated_) add_matches(r.text_b, SelSide::Right, row);
      }
      if (search_truncated_) break;
    }
  }
  if (search_hits_.empty()) {
    ++ui_rev_;
    return;
  }
  const int total = total_rows();
  const int first_vis = vscroll_.first_row(total);
  int top_row = first_vis;
  if (wrap_ && first_vis >= 0 && first_vis < static_cast<int>(wrapped_.size()))
    top_row = wrapped_[static_cast<size_t>(first_vis)].row;
  size_t idx = search_hits_.size() - 1;
  for (size_t i = 0; i < search_hits_.size(); ++i) {
    if (search_hits_[i].row >= top_row) {
      idx = i;
      break;
    }
  }
  search_cur_ = idx;
  if (focus) {
    search_focus_current();
  } else {
    ++ui_rev_;
  }
}

void DiffView::search_step(int direction) {
  if (search_hits_.empty()) return;
  if (direction == 0) {
    search_focus_current();
    return;
  }
  const size_t n = search_hits_.size();
  if (search_cur_ == static_cast<size_t>(-1)) {
    search_cur_ = direction > 0 ? 0 : n - 1;
  } else if (direction > 0) {
    search_cur_ = (search_cur_ + 1) % n;
  } else {
    search_cur_ = (search_cur_ + n - 1) % n;
  }
  search_focus_current();
}

bool DiffView::selection_row_range(int row, SelSide side, size_t& lo, size_t& hi) const {
  if (sel_side_ != side || sel_side_ == SelSide::NoSide) return false;
  if (!row_has_text(row, side)) return false;
  TextPos a = sel_anchor_;
  TextPos b = sel_cursor_;
  if (b.row < a.row || (b.row == a.row && b.off < a.off)) std::swap(a, b);
  if (row < a.row || row > b.row) return false;
  const std::string& text = side_row_text(row, side);
  lo = row == a.row ? a.off : 0;
  hi = row == b.row ? b.off : text.size();
  lo = std::min(lo, text.size());
  hi = std::min(hi, text.size());
  if (hi < lo) hi = lo;
  return true;
}

std::string DiffView::selection_text() const {
  if (!has_selection()) return {};
  TextPos a = sel_anchor_;
  TextPos b = sel_cursor_;
  if (b.row < a.row || (b.row == a.row && b.off < a.off)) std::swap(a, b);
  std::string out;
  bool first_line = true;
  const int last = std::min(b.row, static_cast<int>(rows_.size()) - 1);
  for (int row = std::max(0, a.row); row <= last; ++row) {
    if (!row_has_text(row, sel_side_)) continue;
    const std::string& text = side_row_text(row, sel_side_);
    size_t lo = row == a.row ? a.off : 0;
    size_t hi = row == b.row ? b.off : text.size();
    lo = std::min(lo, text.size());
    hi = std::min(hi, text.size());
    if (hi < lo) hi = lo;
    if (!first_line) out.push_back('\n');
    out.append(text, lo, hi - lo);
    first_line = false;
  }
  return out;
}

void DiffView::request_close() {
  if (close_request_) {
    close_request_();
    return;
  }
  close();
}

void DiffView::set_nav_paths(std::string old_path, std::string new_path) {
  old_path_ = std::move(old_path);
  new_path_ = std::move(new_path);
}

std::string_view DiffView::raw_line(bool new_side, int line) const {
  const std::string& text = new_side ? new_raw_ : old_raw_;
  const std::vector<size_t>& starts = new_side ? new_line_off_ : old_line_off_;
  if (line < 0 || line >= static_cast<int>(starts.size())) return {};
  const size_t b = starts[static_cast<size_t>(line)];
  size_t e = text.find('\n', b);
  if (e == std::string::npos) e = text.size();
  if (e > b && text[e - 1] == '\r') --e;
  return std::string_view(text).substr(b, e - b);
}

bool DiffView::over_text(double x, double y) const {
  if (!visible_ || !layout_.valid) return false;
  if (y < layout_.top || y >= layout_.top + layout_.body_h) return false;
  if (x >= area_.right() - kDiffMapW - kDiffMapMargin) return false;
  for (const HunkBtnHit& h : hunk_hits_)
    if (inside(h.box, x, y)) return false;
  const auto in_code = [&](const Rect& pane) {
    return x >= pane.x + layout_.gutter_w && x < pane.right();
  };
  return in_code(layout_.left_pane) || in_code(layout_.right_pane);
}

bool DiffView::nav_target_at(double x, double y, NavTarget& target, int& out_row,
                             size_t& out_lo, size_t& out_hi) const {
  if (!layout_.valid) return false;
  SelSide side = SelSide::NoSide;
  TextPos pos;
  if (!hit_text(x, y, SelSide::NoSide, side, pos)) return false;
  const Rect& pane = side == SelSide::Left ? layout_.left_pane : layout_.right_pane;
  const double origin_x = pane.x + layout_.gutter_w + kCodePad - (wrap_ ? 0.0 : hscroll_.draw_pos());
  if (x < origin_x || x >= area_.right() - kDiffMapW - kDiffMapMargin) return false;
  const std::string& row_text = side_row_text(pos.row, side);
  if (pos.off >= row_text.size() || !ident_char(row_text[pos.off])) return false;
  size_t lo = pos.off;
  while (lo > 0 && ident_char(row_text[lo - 1])) --lo;
  size_t hi = pos.off + 1;
  while (hi < row_text.size() && ident_char(row_text[hi])) ++hi;
  const Row& r = rows_[static_cast<size_t>(pos.row)];
  const int line = side == SelSide::Left ? r.a : r.b;
  if (line < 0) return false;
  const bool new_side = side == SelSide::Right;
  const std::string_view raw = raw_line(new_side, line);
  if (raw.empty() && !row_text.empty()) return false;
  target.new_side = new_side;
  target.line = line;
  target.raw_col = expanded_to_raw_col(raw, lo);
  target.word = row_text.substr(lo, hi - lo);
  out_row = pos.row;
  out_lo = lo;
  out_hi = hi;
  return true;
}

void DiffView::update_nav_hover(double x, double y) {
  NavTarget target;
  int row = -1;
  size_t lo = 0;
  size_t hi = 0;
  if (!nav_target_at(x, y, target, row, lo, hi)) {
    clear_nav_link();
    return;
  }
  if (nav_row_ == row && nav_side_new_ == target.new_side && nav_lo_ == lo && nav_hi_ == hi)
    return;
  nav_row_ = row;
  nav_side_new_ = target.new_side;
  nav_lo_ = lo;
  nav_hi_ = hi;
  ++ui_rev_;
}

void DiffView::clear_nav_link() {
  if (nav_row_ < 0) return;
  nav_row_ = -1;
  nav_side_new_ = true;
  nav_lo_ = 0;
  nav_hi_ = 0;
  ++ui_rev_;
}

bool DiffView::hit_text(double x, double y, SelSide side_hint, SelSide& out_side,
                        TextPos& out_pos) const {
  if (!layout_.valid || layout_.count <= 0 || layout_.vis <= 0) return false;
  if (y < layout_.top || y >= layout_.top + layout_.body_h) return false;
  SelSide side = side_hint;
  if (side == SelSide::NoSide) side = x < layout_.right_pane.x ? SelSide::Left : SelSide::Right;
  const int last_vis_row = std::min(layout_.count - 1, layout_.first + layout_.vis - 1);
  const int vi = std::clamp(
      layout_.first + static_cast<int>(std::floor((y - layout_.top + layout_.frac_y) / lh_)),
      layout_.first, std::max(layout_.first, last_vis_row));
  if (vi < 0 || vi >= layout_.count) return false;
  const Row* r = nullptr;
  size_t off = 0;
  size_t len = 0;
  int logical_row = vi;
  if (wrap_ && vi < static_cast<int>(wrapped_.size())) {
    const VisualRow& vr = wrapped_[static_cast<size_t>(vi)];
    logical_row = vr.row;
    r = &rows_[static_cast<size_t>(vr.row)];
    if (side == SelSide::Left) {
      off = vr.a_off;
      len = vr.a_len;
    } else {
      off = vr.b_off;
      len = vr.b_len;
    }
  } else if (vi < static_cast<int>(rows_.size())) {
    r = &rows_[static_cast<size_t>(vi)];
  }
  if (!r) return false;
  const int row = nearest_row_with_text(logical_row, side);
  if (row < 0) return false;
  const std::string& text = side_row_text(row, side);
  if (row != logical_row) {
    out_side = side;
    out_pos = TextPos{row, 0};
    return true;
  }
  const Rect& pane = side == SelSide::Left ? layout_.left_pane : layout_.right_pane;
  const double origin_x =
      pane.x + layout_.gutter_w + kCodePad - (wrap_ ? 0.0 : hscroll_.draw_pos());
  const double local = x - origin_x;
  const size_t begin = wrap_ ? std::min(off, text.size()) : 0;
  const size_t end = wrap_ ? std::min(off + len, text.size()) : text.size();
  out_side = side;
  out_pos = TextPos{row, byte_at_x(text, begin, end, local, adv_, adv_wide_)};
  return true;
}

void DiffView::update_selection_to(double x, double y) {
  if (sel_side_ == SelSide::NoSide) return;
  SelSide side = SelSide::NoSide;
  TextPos pos;
  if (!hit_text(x, y, sel_side_, side, pos)) return;
  if (pos == sel_cursor_) return;
  sel_cursor_ = pos;
  ++ui_rev_;
}

int DiffView::total_rows() const {
  return wrap_ ? static_cast<int>(wrapped_.size()) : static_cast<int>(rows_.size());
}

double DiffView::title_height() const { return std::max(kTitleH, lh_ + 10.0); }

int DiffView::rows_visible() const {
  const double hbar = wrap_ ? 0.0 : kHScrollH;
  const double border = show_title_ ? 1.0 : 0.0;
  const int h =
      static_cast<int>(std::max(0.0, area_.h - title_height() - hbar - border));
  return std::max(1, static_cast<int>(h / lh_));
}

double DiffView::left_pane_width() const {
  const double edge = show_title_ ? 1.0 : 0.0;
  const double usable = std::max(0.0, area_.w - edge * 2.0 - 1.0);
  if (usable <= 0) return 0.0;
  const double min_w = std::min(std::max(60.0, adv_ * 8.0), usable * 0.5);
  return std::clamp(std::round(usable * split_frac_), min_w,
                    std::max(min_w, usable - min_w));
}

double DiffView::divider_x() const {
  return area_.x + (show_title_ ? 1.0 : 0.0) + left_pane_width();
}

bool DiffView::on_divider(double x, double y) const {
  if (!visible_) return false;
  if (split_drag_) return true;
  if (!layout_.valid) return false;
  if (y < layout_.top || y >= layout_.top + layout_.body_h) return false;
  return std::abs(x - divider_x()) <= 4.0;
}

void DiffView::clamp_scroll() {
  vscroll_.clamp(total_rows(), rows_visible());
  if (wrap_) hscroll_.reset(0.0);
  else hscroll_.clamp_range(std::max(0.0, max_scroll_x_));
}

void DiffView::scroll(double rows, bool horizontal) {
  if (horizontal) {
    if (!wrap_) hscroll_.wheel_by_px(rows, std::max(1.0, adv_ * 4.0), std::max(0.0, max_scroll_x_));
    clamp_scroll();
  } else {
    vscroll_.wheel_by_rows(rows, lh_, lh_, total_rows(), rows_visible());
  }
}

void DiffView::drag_scrollbar_to(double y) {
  if (!layout_.valid || layout_.body_h <= 0) return;
  const int count = total_rows();
  const int vis = rows_visible();
  if (count <= vis) return;
  const double max_pos = ScrollModel::max_scroll(count, vis);
  if (max_pos <= 0) return;
  const double thumb_h = scrollbar_thumb_h(layout_.body_h, vis, count);
  const double travel = std::max(1.0, layout_.body_h - thumb_h);
  const double frac = std::clamp((y - scroll_grab_ - layout_.top) / travel, 0.0, 1.0);
  vscroll_.reset(frac * max_pos);
  clamp_scroll();
}

void DiffView::drag_hscroll_to(double x) {
  if (hbar_track_.w <= 0 || max_scroll_x_ <= 0) return;
  const double usable = std::max(1.0, hbar_track_.w - hbar_thumb_.w);
  const double frac = std::clamp((x - hscroll_grab_ - hbar_track_.x) / usable, 0.0, 1.0);
  hscroll_.reset(frac * max_scroll_x_);
  clamp_scroll();
}

void DiffView::drag_divider_to(double x) {
  const double edge = show_title_ ? 1.0 : 0.0;
  const double usable = std::max(1.0, area_.w - edge * 2.0 - 1.0);
  const double min_w = std::min(std::max(60.0, adv_ * 8.0), usable * 0.5);
  const double left_w =
      std::clamp(x - (area_.x + edge), min_w, std::max(min_w, usable - min_w));
  const double frac = std::clamp(left_w / usable, 0.0, 1.0);
  if (std::abs(frac - split_frac_) < 1e-6) return;
  split_frac_ = frac;
  if (wrap_) {
    wrap_dirty_ = true;
    // 折行宽度随分栏变化，重排前记下当前可见顶部源行、折行段号与行内小数偏移，避免拖中轴时内容上下跳。
    const double cur_pos = vscroll_.draw_pos();
    const int cur = static_cast<int>(std::floor(cur_pos));
    if (cur >= 0 && cur < static_cast<int>(wrapped_.size())) {
      const int row = wrapped_[static_cast<size_t>(cur)].row;
      int seg = 0;
      for (int k = cur - 1; k >= 0 && wrapped_[static_cast<size_t>(k)].row == row; --k) ++seg;
      pending_anchor_row_ = row;
      pending_anchor_seg_ = seg;
      pending_anchor_frac_ = std::clamp(cur_pos - static_cast<double>(cur), 0.0, 0.999);
    }
  }
  layout_.valid = false;
  ++ui_rev_;
}

bool DiffView::mouse_down(double x, double y, bool ctrl) {
  if (!visible_) return false;
  if (inside(close_box_, x, y)) {
    request_close();
    return true;
  }
  if (hunk_actions_) {
    for (const HunkBtnHit& hit : hunk_hits_) {
      if (inside(hit.box, x, y)) {
        if (hit.action == 1 && hunk_actions_->on_toggle_hunk)
          hunk_actions_->on_toggle_hunk(hit.hunk_idx);
        else if (hit.action == 2 && hunk_actions_->on_discard_hunk)
          hunk_actions_->on_discard_hunk(hit.hunk_idx);
        else if (hit.action == 3 && hunk_actions_->on_toggle_file)
          hunk_actions_->on_toggle_file();
        else if (hit.action == 4 && hunk_actions_->on_open_file)
          hunk_actions_->on_open_file();
        return true;
      }
    }
  }
  if (on_divider(x, y)) {
    split_drag_ = true;
    selecting_ = false;
    return true;
  }
  if (!wrap_ && layout_.valid && layout_.body_h > 0 && hbar_track_.w > 0 &&
      y >= layout_.top + layout_.body_h && y <= area_.bottom() && x >= hbar_track_.x &&
      x <= hbar_track_.right()) {
    hscroll_drag_ = true;
    if (inside(hbar_thumb_, x, y)) {
      hscroll_grab_ = x - hbar_thumb_.x;
    } else {
      hscroll_grab_ = hbar_thumb_.w * 0.5;
      drag_hscroll_to(x);
    }
    return true;
  }
  // 右侧 diff code map：点色块跳到对应改动行，点/拖空白轨道按比例滚动。
  if (layout_.valid && x >= area_.right() - kDiffMapW - kDiffMapMargin &&
      y >= layout_.top && y <= layout_.top + layout_.body_h) {
    const int count = total_rows();
    const int vis = rows_visible();
    const double thumb_h = scrollbar_thumb_h(layout_.body_h, vis, count);
    const double thumb_y =
        layout_.top + (layout_.body_h - thumb_h) * vscroll_.ratio(count, vis);
    const bool on_thumb = count > vis && y >= thumb_y && y <= thumb_y + thumb_h;
    scroll_drag_ = true;
    if (on_thumb) {
      // 按住滑块本身时保留抓取点，拖动不跳变。
      scroll_grab_ = y - thumb_y;
    } else {
      bool jumped = false;
      for (const MapBlock& b : map_blocks_) {
        if (inside(b.box, x, y)) {
          vscroll_.reset(static_cast<double>(std::max(0, b.row - 2)));
          clamp_scroll();
          jumped = true;
          break;
        }
      }
      scroll_grab_ = thumb_h * 0.5;
      if (!jumped && count > vis) drag_scrollbar_to(y);
    }
    return true;
  }
  if (ctrl) {
    NavTarget target;
    int row = -1;
    size_t lo = 0;
    size_t hi = 0;
    if (nav_target_at(x, y, target, row, lo, hi)) {
      if (on_goto_definition_) on_goto_definition_(target);
      return true;
    }
  }
  // 代码区：开始拖选文本。
  if (layout_.valid && y >= layout_.top && y < layout_.top + layout_.body_h) {
    SelSide side = SelSide::NoSide;
    TextPos pos;
    if (hit_text(x, y, SelSide::NoSide, side, pos)) {
      sel_side_ = side;
      sel_anchor_ = pos;
      sel_cursor_ = pos;
      selecting_ = true;
      ++ui_rev_;
      return true;
    }
  }
  clear_selection();
  return inside(area_, x, y);
}

void DiffView::mouse_move(double x, double y) { (void)mouse_move_changed(x, y); }

bool DiffView::mouse_move_changed(double x, double y) {
  const bool prev_close = hot_close_;
  const int prev_hunk = hot_hunk_btn_;
  const int prev_row = hover_hunk_row_;
  const bool prev_ever = hover_ever_;
  const bool prev_known = hover_known_;
  if (!visible_) {
    hot_close_ = false;
    hot_hunk_btn_ = -1;
    return hot_close_ != prev_close || hot_hunk_btn_ != prev_hunk;
  }
  if (scroll_drag_) {
    const uint64_t prev_rev = vscroll_.rev;
    drag_scrollbar_to(y);
    return vscroll_.rev != prev_rev;
  }
  if (split_drag_) {
    const uint64_t prev_rev = ui_rev_;
    drag_divider_to(x);
    return ui_rev_ != prev_rev;
  }
  if (hscroll_drag_) {
    const uint64_t prev_rev = hscroll_.rev;
    drag_hscroll_to(x);
    return hscroll_.rev != prev_rev;
  }
  if (selecting_ && sel_side_ != SelSide::NoSide) {
    const uint64_t prev_rev = ui_rev_;
    update_selection_to(x, y);
    return ui_rev_ != prev_rev;
  }
  hot_close_ = inside(close_box_, x, y);
  hot_hunk_btn_ = -1;
  for (size_t i = 0; i < hunk_hits_.size(); ++i) {
    if (inside(hunk_hits_[i].box, x, y)) {
      hot_hunk_btn_ = static_cast<int>(i);
      break;
    }
  }
  hover_hunk_row_ = -1;
  hover_ever_ = hunk_actions_.has_value();
  hover_known_ = hover_ever_ && inside(area_, x, y);
  if (hover_known_) {
    const double th = title_height();
    const double top = area_.y + th;
    const double body_h =
        std::max(0.0, area_.bottom() - top - (show_title_ ? 1.0 : 0.0) -
                          (wrap_ ? 0.0 : kHScrollH));
    if (body_h > 0 && y >= top) {
      const int vis = rows_visible();
      const int count = total_rows();
      const int first = vscroll_.draw_first_row(count);
      const int row_i =
          first + static_cast<int>(std::floor((y - top + vscroll_.draw_frac_y(lh_)) / lh_));
      (void)vis;
      if (row_i >= 0 && row_i < count) {
        const int real = wrap_ && row_i < static_cast<int>(wrapped_.size())
                             ? wrapped_[static_cast<size_t>(row_i)].row
                             : row_i;
        if (real >= 0 && real < static_cast<int>(rows_.size())) {
          const Row& r = rows_[static_cast<size_t>(real)];
          if (r.hunk_head && r.hunk_idx >= 0) hover_hunk_row_ = r.hunk_idx;
        }
      }
    }
  }
  const bool hover_changed =
      hunk_actions_.has_value() &&
      (hover_hunk_row_ != prev_row || hover_ever_ != prev_ever || hover_known_ != prev_known);
  const bool changed = hot_close_ != prev_close || hot_hunk_btn_ != prev_hunk || hover_changed;
  if (changed) ++ui_rev_;
  return changed;
}

void DiffView::mouse_up() {
  scroll_drag_ = false;
  split_drag_ = false;
  hscroll_drag_ = false;
  if (!selecting_) return;
  selecting_ = false;
  if (sel_side_ != SelSide::NoSide && sel_anchor_ == sel_cursor_) {
    sel_side_ = SelSide::NoSide;
    ++ui_rev_;
  }
}

bool DiffView::key(const KeyEvent& ev) {
  if (!visible_) return false;
  if (ev.alt && (ev.code == 'z' || ev.code == 'Z')) return false;
  if (ev.key == Key::Escape) {
    request_close();
    return true;
  }
  if (ev.key == Key::PageDown) {
    scroll(rows_visible() - 1);
    return true;
  }
  if (ev.key == Key::PageUp) {
    scroll(-(rows_visible() - 1));
    return true;
  }
  if (ev.key == Key::Down) {
    scroll(1);
    return true;
  }
  if (ev.key == Key::Up) {
    scroll(-1);
    return true;
  }
  if (ev.key == Key::Left) {
    scroll(-1, true);
    return true;
  }
  if (ev.key == Key::Right) {
    scroll(1, true);
    return true;
  }
  if (ev.key == Key::Home) {
    hscroll_.smooth_to_range(0.0, std::max(0.0, max_scroll_x_), 0.15, 1.5);
    return true;
  }
  return true;  // 差异视图只读，吞掉其余按键
}

void DiffView::draw(Painter& p, const Theme& t, bool allow_scroll_blit) {
  if (!visible_) {
    invalidate_scroll_blit();
    return;
  }
  const double dpr = std::max(1.0, p.pixel_scale());
  const double th = title_height();
  const double edge = show_title_ ? 1.0 : 0.0;
  const double mid = divider_x();
  const double left_w = std::max(0.0, mid - (area_.x + edge));
  const double top = area_.y + th;
  const double hbar_h = wrap_ ? 0.0 : kHScrollH;
  const double body_h = std::max(0.0, area_.bottom() - top - edge - hbar_h);
  const double inner_x = area_.x + edge;
  const double inner_w = std::max(0.0, area_.w - edge * 2.0);
  const Rect left_pane{inner_x, top, left_w, body_h};
  const Rect right_pane{mid + 1, top,
                        std::max(0.0, area_.right() - edge - (mid + 1)), body_h};
  const int digits = std::max(3, static_cast<int>(std::to_string(max_line_).size()));
  const double gutter_w =
      std::max(46.0, p.text_width(std::string(static_cast<size_t>(digits), '8')) + 22.0);
  const double code_pad = kCodePad;
  const double map_reserve = kDiffMapW + kDiffMapMargin + 4.0;
  const double left_code_w = std::max(0.0, left_pane.w - gutter_w - 2.0);
  const double right_code_w =
      std::max(0.0, right_pane.right() - map_reserve - (right_pane.x + gutter_w + 1.0));
  const double code_w =
      std::max(adv_ * 4.0, std::min(left_code_w, right_code_w) - code_pad);
  if (wrap_) {
    // 折行宽度按各自栏宽算：拖窄一边不应把另一边也挤窄。
    rebuild_wrap(std::max(adv_ * 4.0, left_code_w - code_pad),
                 std::max(adv_ * 4.0, right_code_w - code_pad));
  }
  max_scroll_x_ = wrap_ ? 0.0 : std::max(0.0, max_line_w_ - code_w + 20.0);
  if (hscroll_.pos > max_scroll_x_) hscroll_.clamp_range(max_scroll_x_);

  const int vis = rows_visible();
  const int count = total_rows();
  // 首次布局后视口高度才确定：夹紧一次，避免打开时按旧高度滚到超出末尾的位置。
  clamp_scroll();
  const double pad_top = std::max(1.0, (lh_ - asc_) * 0.5);
  const Rect map_bar_rect{area_.right() - kDiffMapW - kDiffMapMargin, top,
                          kDiffMapW + kDiffMapMargin, body_h};
  const double scroll_box_w = std::max(0.0, map_bar_rect.x - inner_x);
  const Rect scroll_box{inner_x, top, scroll_box_w, body_h};
  const bool state_unchanged =
      cached_ui_rev_ == ui_rev_ && cached_area_.x == area_.x && cached_area_.y == area_.y &&
      cached_area_.w == area_.w && cached_area_.h == area_.h && cached_dpr_ == dpr &&
      cached_wrap_ == wrap_ && cached_count_ == count &&
      std::abs(cached_split_frac_ - split_frac_) < 1e-6 &&
      cached_scroll_x_px_ == hscroll_.draw_px(dpr) && cached_hot_hunk_ == hot_hunk_btn_ &&
      cached_hover_hunk_ == hover_hunk_row_ && cached_hot_close_ == hot_close_;

  // 与 EditorView 共用 ScrollViewport::begin_scroll_blit_frame 同一份像素搬运与脏条带算法。
  const BlitFrame bf = begin_scroll_blit_frame(p, allow_scroll_blit, state_unchanged, scroll_box,
                                               top, top, body_h, count, double(vis), lh_, false);
  if (bf.mode == BlitFrame::Mode::Skip) return;
  const bool blit_mode = (bf.mode == BlitFrame::Mode::Blit);
  const int first = bf.first;
  const int end = bf.end;
  const double frac_y = bf.frac_y;
  const double scroll_x_px = bf.scroll_x_px;
  const Rect dirty_strip = bf.dirty_strip;

  const bool light = is_light_theme(t);
  const Color add_bg = light ? Color::hex(0x2EA043, 0.11) : Color::hex(0x2EA043, 0.15);
  const Color add_word = light ? Color::hex(0x2EA043, 0.24) : Color::hex(0x2EA043, 0.34);
  const Color add_bar = light ? Color::hex(0x1A7F37) : Color::hex(0x3FB950);
  const Color del_bg = light ? Color::hex(0xCF222E, 0.10) : Color::hex(0xF85149, 0.14);
  const Color del_word = light ? Color::hex(0xCF222E, 0.22) : Color::hex(0xF85149, 0.32);
  const Color del_bar = light ? Color::hex(0xCF222E) : Color::hex(0xF85149);
  const Color empty_bg = light ? Color::hex(0x8C959F, 0.08) : Color::hex(0x000000, 0.18);

  if (!blit_mode) {
    p.fill(area_, t.window);
    if (show_title_) p.frame(area_, t.hairline, 1);

    // 标题条：增删彩色统计、操作按钮与关闭按钮（Hosted 在标签内时不重复绘制标题文字）。
    hunk_hits_.clear();
    p.fill({area_.x, area_.y, area_.w, th}, t.panel);
    p.fill({area_.x, area_.y + th - 1, area_.w, 1}, t.hairline);
    if (!show_title_) p.fill({mid, area_.y + 4, 1, th - 8}, t.hairline);
    close_box_ = Rect{area_.right() - 28, area_.y + 4, 20, th - 8};
    if (hot_close_) p.fill_rounded(close_box_, 4, ui_hover(t));
    {
      UiFontScope ui_font(p);
      const double title_base = area_.y + (th - lh_) / 2 + asc_;
      const double close_w = p.text_width("×");
      p.text(close_box_.x + (close_box_.w - close_w) / 2, title_base, "×", t.text_secondary);

      const std::string add_stat = "+" + std::to_string(added_);
      const std::string del_stat = "-" + std::to_string(removed_);
      const double del_w = p.text_width(del_stat);
      const double add_w = p.text_width(add_stat);
      const double del_x = close_box_.x - 10.0 - del_w;
      const double add_x = del_x - 8.0 - add_w;
      p.text(add_x, title_base, add_stat, add_bar);
      p.text(del_x, title_base, del_stat, del_bar);
      double left_limit = add_x - 12.0;

      if (hunk_actions_) {
        const double bh = std::max(18.0, th - 8.0);
        const double by = area_.y + (th - bh) / 2.0;
        const char* open_lbl = "打开文件";
        const double ow = p.text_width(open_lbl) + 14.0;
        left_limit -= ow;
        Rect ob{left_limit, by, ow, bh};
        const int oi = static_cast<int>(hunk_hits_.size());
        hunk_hits_.push_back({ob, -1, 4});
        p.fill_rounded(ob, 4, hot_hunk_btn_ == oi ? ui_hover(t) : t.window);
        p.frame_rounded(ob, 4, t.border, 1.0);
        p.text(ob.x + 7.0, title_base, open_lbl, t.text_secondary);
        left_limit -= 6.0;

        const char* st_lbl = hunk_actions_->staged ? "取消暂存文件" : "暂存文件";
        const double sw = p.text_width(st_lbl) + 14.0;
        left_limit -= sw;
        Rect sb{left_limit, by, sw, bh};
        const int si = static_cast<int>(hunk_hits_.size());
        hunk_hits_.push_back({sb, -1, 3});
        p.fill_rounded(sb, 4, t.accent.with_alpha(hot_hunk_btn_ == si ? 0.28 : 0.16));
        p.frame_rounded(sb, 4, t.accent.with_alpha(0.55), 1.0);
        p.text(sb.x + 7.0, title_base, st_lbl, t.accent);
        left_limit -= 10.0;
      }

      if (show_title_) {
        text_fit(p, area_.x + 12, left_limit, title_base, title_, t.text_primary);
      } else {
        text_fit(p, area_.x + 12, mid - 8, title_base, "修改前", t.text_tertiary);
        text_fit(p, mid + 12, left_limit, title_base, "修改后", t.text_tertiary);
      }
    }
  }

  if (body_h <= 0 || area_.w <= 4) {
    layout_.valid = false;
    invalidate_scroll_blit();
    return;
  }

  layout_ = LayoutCache{left_pane, right_pane, top, body_h, gutter_w, code_w, frac_y,
                        first, count, vis, true};

  p.save();
  p.clip(blit_mode ? dirty_strip : Rect{inner_x, top, inner_w, body_h});
  if (blit_mode) p.fill(dirty_strip, t.window);

  // 第一遍画 Rebased/VS Code 风格增删底色、3px 左侧竖条、空行占位与行号。
  for (int i = first; i < end; ++i) {
    const Row& r = wrap_ ? rows_[static_cast<size_t>(wrapped_[static_cast<size_t>(i)].row)]
                         : rows_[static_cast<size_t>(i)];
    const bool draw_num = !wrap_ || wrapped_[static_cast<size_t>(i)].head;
    const double y = top + (i - first) * lh_ - frac_y;
    const Rect left{left_pane.x, y, left_pane.w, lh_};
    const Rect right{right_pane.x, y, right_pane.w, lh_};
    if (r.kind == Kind::Del || r.kind == Kind::Change) {
      p.fill(left, del_bg);
      p.fill({left_pane.x, y, 3.0, lh_}, del_bar);
    } else if (r.kind == Kind::Add) {
      p.fill(left, empty_bg);
    }
    if (r.kind == Kind::Add || r.kind == Kind::Change) {
      p.fill(right, add_bg);
      p.fill({right_pane.x, y, 3.0, lh_}, add_bar);
    } else if (r.kind == Kind::Del) {
      p.fill(right, empty_bg);
    }
    if (draw_num) {
      const double base = y + pad_top + asc_;
      if (r.a >= 0) {
        const std::string num = std::to_string(r.a + 1);
        const Color nc = (r.kind == Kind::Del || r.kind == Kind::Change) ? del_bar.with_alpha(0.85)
                                                                         : t.text_tertiary;
        p.text(left_pane.x + gutter_w - 14.0 - p.text_width(num), base, num, nc);
        if (r.kind == Kind::Del || r.kind == Kind::Change)
          p.text(left_pane.x + gutter_w - 11.0, base, "-", del_bar);
      }
      if (r.b >= 0) {
        const std::string num = std::to_string(r.b + 1);
        const Color nc = (r.kind == Kind::Add || r.kind == Kind::Change) ? add_bar.with_alpha(0.85)
                                                                         : t.text_tertiary;
        p.text(right_pane.x + gutter_w - 14.0 - p.text_width(num), base, num, nc);
        if (r.kind == Kind::Add || r.kind == Kind::Change)
          p.text(right_pane.x + gutter_w - 11.0, base, "+", add_bar);
      }
    }
  }

  const auto draw_search_row = [&](int row_i, SelSide side, double y, double origin_x,
                                   size_t off, size_t len, const std::string& text) {
    if (search_hits_.empty()) return;
    const int side_key = side == SelSide::Right ? 1 : 0;
    auto it = std::lower_bound(
        search_hits_.begin(), search_hits_.end(), std::tuple<int, int, size_t>{row_i, side_key, 0},
        [](const SearchHit& h, const std::tuple<int, int, size_t>& key) {
          return std::tuple<int, int, size_t>{
                     h.row, h.side == SelSide::Right ? 1 : 0, h.off} < key;
        });
    for (; it != search_hits_.end() && it->row == row_i && it->side == side; ++it) {
      const bool zero = it->len == 0;
      size_t s0 = 0;
      size_t s1 = 0;
      if (zero) {
        if (it->off < off || it->off > off + len) continue;
        s0 = it->off;
        s1 = it->off;
      } else {
        s0 = std::max(it->off, off);
        s1 = std::min(it->off + it->len, off + len);
        if (s1 <= s0) continue;
      }
      const double dx0 = origin_x + slice_advance(text, off, s0, adv_, adv_wide_);
      const double dx1 =
          zero ? dx0 : origin_x + slice_advance(text, off, s1, adv_, adv_wide_);
      const double w = zero ? adv_ * 0.6 : dx1 - dx0;
      if (w <= 0) continue;
      const bool cur = static_cast<size_t>(it - search_hits_.begin()) == search_cur_;
      p.fill(Rect{dx0, y, w, lh_}, t.syntax_type.with_alpha(cur ? 0.55 : 0.20));
    }
  };

  // 行号槽分隔线与中线
  p.fill({left_pane.x + gutter_w, top, 1, body_h}, t.hairline);
  p.fill({right_pane.x + gutter_w, top, 1, body_h}, t.hairline);
  p.fill({mid, top, 1, body_h}, split_drag_ ? t.accent : t.hairline);

  // 左栏代码（严格裁剪在左栏代码区内 + 字符级内联差异高亮）
  const Rect left_code{left_pane.x + gutter_w + 1, top,
                       left_code_w, body_h};
  if (left_code.w > 0) {
    p.save();
    p.clip(left_code);
    for (int i = first; i < end; ++i) {
      const double y = top + (i - first) * lh_ - frac_y;
      const Row* rp = nullptr;
      size_t off = 0;
      size_t len = 0;
      int row_i = i;
      if (wrap_) {
        const VisualRow& vr = wrapped_[static_cast<size_t>(i)];
        rp = &rows_[static_cast<size_t>(vr.row)];
        row_i = vr.row;
        off = vr.a_off;
        len = vr.a_len;
      } else {
        rp = &rows_[static_cast<size_t>(i)];
        off = 0;
        len = rp->text_a.size();
      }
      if (rp->a < 0 || len == 0) continue;
      const double origin_x = left_pane.x + gutter_w + code_pad - scroll_x_px;
      if (rp->kind == Kind::Change && rp->diff_a_len > 0) {
        const size_t s0 = std::max(off, rp->diff_a_off);
        const size_t s1 = std::min(off + len, rp->diff_a_off + rp->diff_a_len);
        if (s0 < s1) {
          const double dx0 = origin_x + slice_advance(rp->text_a, off, s0, adv_, adv_wide_);
          const double dx1 = origin_x + slice_advance(rp->text_a, off, s1, adv_, adv_wide_);
          if (dx1 > dx0) p.fill(Rect{dx0, y, dx1 - dx0, lh_}, del_word);
        }
      }
      draw_search_row(row_i, SelSide::Left, y, origin_x, off, len, rp->text_a);
      size_t sel_lo = 0;
      size_t sel_hi = 0;
      if (selection_row_range(row_i, SelSide::Left, sel_lo, sel_hi)) {
        const size_t s0 = std::max(sel_lo, off);
        const size_t s1 = std::min(sel_hi, off + len);
        if (s1 > s0) {
          const double dx0 = origin_x + slice_advance(rp->text_a, off, s0, adv_, adv_wide_);
          const double dx1 = origin_x + slice_advance(rp->text_a, off, s1, adv_, adv_wide_);
          if (dx1 > dx0) p.fill(Rect{dx0, y, dx1 - dx0, lh_}, t.selection);
        }
      }
      if (nav_row_ == row_i && !nav_side_new_) {
        const size_t s0 = std::max(nav_lo_, off);
        const size_t s1 = std::min(nav_hi_, off + len);
        if (s1 > s0) {
          const double dx0 = origin_x + slice_advance(rp->text_a, off, s0, adv_, adv_wide_);
          const double dx1 = origin_x + slice_advance(rp->text_a, off, s1, adv_, adv_wide_);
          if (dx1 > dx0)
            p.fill(Rect{dx0, y + pad_top + asc_ + 2.0, std::max(adv_ * 0.5, dx1 - dx0), 1.2},
                   t.accent);
        }
      }
      draw_highlighted_line_slice(p, t, origin_x, left_code.x, left_code.right(),
                                  y + pad_top + asc_, rp->text_a, rp->spans_a, off, len, adv_,
                                  adv_wide_);
    }
    p.restore();
  }

  // 右栏代码（严格裁剪在右栏代码区内 + 字符级内联差异高亮）
  const Rect right_code{right_pane.x + gutter_w + 1, top,
                        right_code_w, body_h};
  if (right_code.w > 0) {
    p.save();
    p.clip(right_code);
    for (int i = first; i < end; ++i) {
      const double y = top + (i - first) * lh_ - frac_y;
      const Row* rp = nullptr;
      size_t off = 0;
      size_t len = 0;
      int row_i = i;
      if (wrap_) {
        const VisualRow& vr = wrapped_[static_cast<size_t>(i)];
        rp = &rows_[static_cast<size_t>(vr.row)];
        row_i = vr.row;
        off = vr.b_off;
        len = vr.b_len;
      } else {
        rp = &rows_[static_cast<size_t>(i)];
        off = 0;
        len = rp->text_b.size();
      }
      if (rp->b < 0 || len == 0) continue;
      const double origin_x = right_pane.x + gutter_w + code_pad - scroll_x_px;
      if (rp->kind == Kind::Change && rp->diff_b_len > 0) {
        const size_t s0 = std::max(off, rp->diff_b_off);
        const size_t s1 = std::min(off + len, rp->diff_b_off + rp->diff_b_len);
        if (s0 < s1) {
          const double dx0 = origin_x + slice_advance(rp->text_b, off, s0, adv_, adv_wide_);
          const double dx1 = origin_x + slice_advance(rp->text_b, off, s1, adv_, adv_wide_);
          if (dx1 > dx0) p.fill(Rect{dx0, y, dx1 - dx0, lh_}, add_word);
        }
      }
      draw_search_row(row_i, SelSide::Right, y, origin_x, off, len, rp->text_b);
      size_t sel_lo = 0;
      size_t sel_hi = 0;
      if (selection_row_range(row_i, SelSide::Right, sel_lo, sel_hi)) {
        const size_t s0 = std::max(sel_lo, off);
        const size_t s1 = std::min(sel_hi, off + len);
        if (s1 > s0) {
          const double dx0 = origin_x + slice_advance(rp->text_b, off, s0, adv_, adv_wide_);
          const double dx1 = origin_x + slice_advance(rp->text_b, off, s1, adv_, adv_wide_);
          if (dx1 > dx0) p.fill(Rect{dx0, y, dx1 - dx0, lh_}, t.selection);
        }
      }
      if (nav_row_ == row_i && nav_side_new_) {
        const size_t s0 = std::max(nav_lo_, off);
        const size_t s1 = std::min(nav_hi_, off + len);
        if (s1 > s0) {
          const double dx0 = origin_x + slice_advance(rp->text_b, off, s0, adv_, adv_wide_);
          const double dx1 = origin_x + slice_advance(rp->text_b, off, s1, adv_, adv_wide_);
          if (dx1 > dx0)
            p.fill(Rect{dx0, y + pad_top + asc_ + 2.0, std::max(adv_ * 0.5, dx1 - dx0), 1.2},
                   t.accent);
        }
      }
      draw_highlighted_line_slice(p, t, origin_x, right_code.x, right_code.right(),
                                  y + pad_top + asc_, rp->text_b, rp->spans_b, off, len, adv_,
                                  adv_wide_);
    }
    p.restore();
  }

  // Hunk 级快捷按钮（挂在右栏每个修改块首行的右上角，支持单块暂存/撤回/放弃）
  if (hunk_actions_) {
    UiFontScope ui_font(p);
    for (int i = first; i < end; ++i) {
      const Row& r = wrap_ ? rows_[static_cast<size_t>(wrapped_[static_cast<size_t>(i)].row)]
                           : rows_[static_cast<size_t>(i)];
      const bool head =
          (!wrap_ || wrapped_[static_cast<size_t>(i)].head) && r.hunk_head && r.hunk_idx >= 0;
      if (!head) continue;
      // 鼠标进入过 DiffView 后只显示所在 hunk 的按钮（移出区域即全部隐藏），
      // 避免常驻盖住右侧代码；从未移动鼠标时全显以兼容无鼠标绘制/测试。
      if (hover_ever_ && (!hover_known_ || r.hunk_idx != hover_hunk_row_)) continue;
      const double y = top + (i - first) * lh_ - frac_y;
      const double bh = std::max(16.0, lh_ - 2.0);
      const double by = y + (lh_ - bh) / 2.0;
      const double base = y + pad_top + asc_;
      double hx = right_pane.right() - kDiffMapW - 12.0;
      if (!hunk_actions_->staged) {
        const double dw = p.text_width("↺") + 10.0;
        hx -= dw;
        Rect db{hx, by, dw, bh};
        const int di = static_cast<int>(hunk_hits_.size());
        hunk_hits_.push_back({db, r.hunk_idx, 2});
        p.fill_rounded(db, 3.0, hot_hunk_btn_ == di ? del_bg : t.panel);
        p.frame_rounded(db, 3.0, t.border, 1.0);
        p.text(db.x + 5.0, base, "↺", del_bar);
        hx -= 4.0;
      }
      const char* hl = hunk_actions_->staged ? "− 撤回块" : "+ 暂存块";
      const double hw = p.text_width(hl) + 10.0;
      hx -= hw;
      Rect hb{hx, by, hw, bh};
      const int hi = static_cast<int>(hunk_hits_.size());
      hunk_hits_.push_back({hb, r.hunk_idx, 1});
      p.fill_rounded(hb, 3.0, t.accent.with_alpha(hot_hunk_btn_ == hi ? 0.28 : 0.16));
      p.frame_rounded(hb, 3.0, t.accent.with_alpha(0.55), 1.0);
      p.text(hb.x + 5.0, base, hl, t.accent);
    }
  }

  p.restore();

  // 右侧 diff code map：连续红绿块标出所有改动区间，半透明框标出当前视口（用 draw_ratio 跟随弹簧）。
  const bool has_map = count > 0 && body_h > 24;
  map_blocks_.clear();
  if (has_map) {
    if (blit_mode) p.fill(map_bar_rect, t.window);
    const double map_x = area_.right() - kDiffMapW - kDiffMapMargin;
    const Rect track{map_x, top, kDiffMapW, body_h};
    p.fill_rounded(track, 3.0, t.text_tertiary.with_alpha(0.10));
    const bool scrollable = count > vis;
    const double thumb_h = scrollable ? scrollbar_thumb_h(body_h, vis, count) : 0.0;
    const double thumb_y =
        scrollable ? (top + (body_h - thumb_h) * vscroll_.draw_ratio(count, vis)) : top;
    if (scrollable) {
      p.fill_rounded(Rect{map_x + 0.5, thumb_y, kDiffMapW - 1.0, thumb_h}, 3.0,
                     t.accent.with_alpha(0.18));
    }
    const auto kind_at = [&](int r) {
      return (wrap_ ? rows_[static_cast<size_t>(wrapped_[static_cast<size_t>(r)].row)]
                    : rows_[static_cast<size_t>(r)])
          .kind;
    };
    const double pad = 1.5;
    int r = 0;
    while (r < count) {
      if (kind_at(r) == Kind::Same) {
        ++r;
        continue;
      }
      const int start = r;
      bool has_add = false;
      bool has_del = false;
      while (r < count && kind_at(r) != Kind::Same) {
        const Kind k = kind_at(r);
        if (k == Kind::Add || k == Kind::Change) has_add = true;
        if (k == Kind::Del || k == Kind::Change) has_del = true;
        ++r;
      }
      const double y0 = top + body_h * static_cast<double>(start) / static_cast<double>(count);
      const double y1 = top + body_h * static_cast<double>(r) / static_cast<double>(count);
      const double h = std::min(body_h, std::max(5.0, y1 - y0));
      const double y = std::clamp(y0, top, top + body_h - h);
      const double bx = map_x + pad;
      const double bw = kDiffMapW - pad * 2.0;
      if (has_add && has_del) {
        const double half_w = bw * 0.5;
        p.fill_rounded(Rect{bx, y, half_w - 0.5, h}, 1.5, del_bar);
        p.fill_rounded(Rect{bx + half_w + 0.5, y, half_w - 0.5, h}, 1.5, add_bar);
      } else {
        p.fill_rounded(Rect{bx, y, bw, h}, 1.5, has_add ? add_bar : del_bar);
      }
      map_blocks_.push_back({Rect{bx, y, bw, h}, start});
    }
    if (scrollable) {
      p.frame_rounded(Rect{map_x + 0.5, thumb_y, kDiffMapW - 1.0, thumb_h}, 3.0,
                      t.accent.with_alpha(0.85), 1.0);
    }
  }

  // 底部横向滚动条（换行模式下不存在横向溢出，不显示；垂直 scroll_blit 帧无需重绘底条）。
  if (!blit_mode) {
    hbar_track_ = Rect{};
    hbar_thumb_ = Rect{};
    if (!wrap_ && hbar_h > 0) {
      const double track_x = area_.x + edge + 4.0;
      const double track_w = std::max(0.0, area_.w - edge * 2.0 - 8.0);
      const double track_y = top + body_h + (hbar_h - 6.0) / 2.0;
      hbar_track_ = Rect{track_x, track_y, track_w, 6.0};
      const double content_w = code_w + max_scroll_x_;
      double thumb_w = track_w;
      if (max_scroll_x_ > 0 && content_w > 0)
        thumb_w = std::clamp(track_w * code_w / content_w, std::min(28.0, track_w), track_w);
      const double frac =
          max_scroll_x_ > 0 ? std::clamp(scroll_x_px / max_scroll_x_, 0.0, 1.0) : 0.0;
      hbar_thumb_ = Rect{track_x + (track_w - thumb_w) * frac, track_y, thumb_w, 6.0};
      p.fill_rounded(hbar_track_, 3.0, t.text_tertiary.with_alpha(0.10));
      p.fill_rounded(hbar_thumb_, 3.0,
                     t.text_tertiary.with_alpha(max_scroll_x_ > 0 ? 0.55 : 0.25));
    }
  }

  cached_scroll_x_px_ = scroll_x_px;
  cached_split_frac_ = split_frac_;
  cached_ui_rev_ = ui_rev_;
  cached_area_ = area_;
  cached_dpr_ = dpr;
  cached_wrap_ = wrap_;
  cached_count_ = count;
  cached_hot_hunk_ = hot_hunk_btn_;
  cached_hover_hunk_ = hover_hunk_row_;
  cached_hot_close_ = hot_close_;

  finish_scroll_blit_frame(bf, area_, map_bar_rect, has_map);
}

}  // namespace ui
