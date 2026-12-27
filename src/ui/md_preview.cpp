#include "ui/md_preview.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/text.h"

extern "C" {
#include "md4c.h"
}

namespace ui {

namespace {

constexpr double kPadX = 18.0;
constexpr double kPadY = 12.0;
constexpr double kHeadExtra = 10.0;
constexpr double kCellPadX = 10.0;
constexpr double kCellPadY = 6.0;
constexpr double kMarkerW = 22.0;

std::string trim_ws(std::string s) {
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' ||
                        s.back() == '\n'))
    s.pop_back();
  size_t b = 0;
  while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
  return s.substr(b);
}

void append_utf8(std::string& out, unsigned cp) {
  if (cp <= 0x7F) {
    out.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FF) {
    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0xFFFF) {
    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0x10FFFF) {
    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

std::string decode_entity(std::string_view s) {
  if (s.size() < 3 || s.front() != '&' || s.back() != ';') return std::string(s);
  std::string_view body = s.substr(1, s.size() - 2);
  if (!body.empty() && body.front() == '#') {
    unsigned cp = 0;
    if (body.size() > 1 && (body[1] == 'x' || body[1] == 'X')) {
      if (body.size() <= 2) return std::string(s);
      for (size_t i = 2; i < body.size(); ++i) {
        char c = body[i];
        if (c >= '0' && c <= '9') cp = cp * 16 + static_cast<unsigned>(c - '0');
        else if (c >= 'a' && c <= 'f') cp = cp * 16 + static_cast<unsigned>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') cp = cp * 16 + static_cast<unsigned>(c - 'A' + 10);
        else return std::string(s);
      }
    } else {
      for (size_t i = 1; i < body.size(); ++i) {
        if (body[i] < '0' || body[i] > '9') return std::string(s);
        cp = cp * 10 + static_cast<unsigned>(body[i] - '0');
      }
    }
    std::string out;
    append_utf8(out, cp);
    return out;
  }
  static const struct {
    const char* name;
    const char* value;
  } kEntities[] = {
      {"amp", "&"},     {"lt", "<"},       {"gt", ">"},       {"quot", "\""},
      {"apos", "'"},    {"nbsp", " "},     {"mdash", "—"},    {"ndash", "–"},
      {"hellip", "…"},  {"copy", "©"},     {"reg", "®"},      {"trade", "™"},
      {"times", "×"},   {"divide", "÷"},   {"laquo", "«"},    {"raquo", "»"},
      {"lsquo", "‘"},   {"rsquo", "’"},    {"ldquo", "“"},    {"rdquo", "”"},
      {"bull", "•"},    {"middot", "·"},   {"deg", "°"},      {"plusmn", "±"},
  };
  for (const auto& e : kEntities) {
    if (body == e.name) return e.value;
  }
  return std::string(s);
}

std::string decode_entities(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    if (s[i] == '&') {
      const size_t semi = s.find(';', i + 1);
      if (semi != std::string_view::npos && semi - i <= 12) {
        out += decode_entity(s.substr(i, semi - i + 1));
        i = semi + 1;
        continue;
      }
    }
    out.push_back(s[i++]);
  }
  return out;
}

std::string strip_inline_html(std::string_view s) {
  std::string out;
  for (size_t i = 0; i < s.size();) {
    if (s[i] == '<') {
      const size_t close = s.find('>', i + 1);
      if (close != std::string_view::npos) {
        i = close + 1;
        continue;
      }
    }
    out.push_back(s[i++]);
  }
  return out;
}

std::string attr_string(const MD_ATTRIBUTE& a) {
  if (!a.text || a.size == 0) return {};
  return std::string(a.text, a.size);
}

std::string base_name(std::string s) {
  // 去掉查询串/锚点后取最后一段，用于图片 alt 为空时的占位。
  const size_t q = s.find_first_of("?#");
  if (q != std::string::npos) s.resize(q);
  const size_t slash = s.find_last_of("/\\");
  if (slash != std::string::npos) s = s.substr(slash + 1);
  return s.empty() ? "图片" : s;
}

}  // namespace

struct MdPreviewBuilder {
  MdPreview& view;
  std::vector<MdPreview::Block> blocks;
  MdPreview::Style style;
  std::vector<MdPreview::Style> style_stack;
  std::vector<MdPreview::Run>* active_runs = nullptr;
  MdPreview::Block cur;
  bool in_cur = false;
  MdPreview::Cell cell;
  bool in_cell = false;
  std::vector<MdPreview::Cell> table_row;
  std::vector<std::vector<MdPreview::Cell>> table_rows;
  bool in_table = false;
  unsigned table_cols = 0;
  unsigned table_header_rows = 1;
  int table_ld = 0, table_marker = 0, table_num = 0, table_quote = 0;
  struct ListState {
    bool ordered = false;
    unsigned next = 1;
  };
  std::vector<ListState> lists;
  struct ItemState {
    int depth = 0;
    int marker = 0;
    int num = 0;
    bool pending = true;
  };
  std::vector<ItemState> items;
  int quote_depth = 0;
  bool in_code = false;
  std::string code_text;
  std::string code_lang;
  int code_ld = 0, code_marker = 0, code_num = 0, code_quote = 0;
  bool in_html = false;
  std::string html_text;
  int html_ld = 0, html_marker = 0, html_num = 0, html_quote = 0;
  struct ImageMark {
    size_t run_start = 0;
    std::string src;
  };
  std::vector<ImageMark> images;

  explicit MdPreviewBuilder(MdPreview& v) : view(v) {}

  static void append_run(std::vector<MdPreview::Run>& runs, std::string text,
                         const MdPreview::Style& st) {
    if (text.empty()) return;
    if (!runs.empty()) {
      auto& last = runs.back();
      if (!last.hard_break && last.style == st) {
        last.text += text;
        return;
      }
    }
    MdPreview::Run r;
    r.text = std::move(text);
    r.style = st;
    runs.push_back(std::move(r));
  }

  void take_item_attrs(int& ld, int& marker, int& num) {
    ld = 0;
    marker = 0;
    num = 0;
    if (items.empty()) return;
    ItemState& it = items.back();
    ld = it.depth;
    if (it.pending) {
      marker = it.marker;
      num = it.num;
      it.pending = false;
    }
  }

  void flush_cur() {
    if (!in_cur) return;
    blocks.push_back(std::move(cur));
    in_cur = false;
    active_runs = nullptr;
  }

  void start_item_paragraph() {
    int ld, marker, num;
    take_item_attrs(ld, marker, num);
    cur = MdPreview::Block{};
    cur.type = MdPreview::Block::Type::Paragraph;
    cur.quote_depth = quote_depth;
    cur.list_depth = ld;
    cur.marker = marker;
    cur.marker_num = num;
    cur.runs.clear();
    in_cur = true;
    active_runs = &cur.runs;
  }

  static int enter_block_cb(MD_BLOCKTYPE t, void* d, void* ud) {
    return static_cast<MdPreviewBuilder*>(ud)->on_enter_block(t, d);
  }
  static int leave_block_cb(MD_BLOCKTYPE t, void* d, void* ud) {
    return static_cast<MdPreviewBuilder*>(ud)->on_leave_block(t, d);
  }
  static int enter_span_cb(MD_SPANTYPE t, void* d, void* ud) {
    return static_cast<MdPreviewBuilder*>(ud)->on_enter_span(t, d);
  }
  static int leave_span_cb(MD_SPANTYPE t, void* d, void* ud) {
    return static_cast<MdPreviewBuilder*>(ud)->on_leave_span(t, d);
  }
  static int text_cb(MD_TEXTTYPE t, const MD_CHAR* text, MD_SIZE size, void* ud) {
    return static_cast<MdPreviewBuilder*>(ud)->on_text(t, text, size);
  }

  int on_enter_block(MD_BLOCKTYPE type, void* detail) {
    switch (type) {
      case MD_BLOCK_DOC:
        break;
      case MD_BLOCK_QUOTE:
        ++quote_depth;
        break;
      case MD_BLOCK_UL:
        flush_cur();
        lists.push_back(ListState{false, 1});
        break;
      case MD_BLOCK_OL: {
        flush_cur();
        ListState ls;
        ls.ordered = true;
        if (detail) ls.next = static_cast<MD_BLOCK_OL_DETAIL*>(detail)->start;
        lists.push_back(ls);
        break;
      }
      case MD_BLOCK_LI: {
        ItemState it;
        it.depth = static_cast<int>(lists.size());
        const auto* d = static_cast<MD_BLOCK_LI_DETAIL*>(detail);
        if (d && d->is_task) {
          it.marker = (d->task_mark == ' ' || d->task_mark == '\0') ? 3 : 4;
        } else if (!lists.empty() && lists.back().ordered) {
          it.marker = 2;
          it.num = static_cast<int>(lists.back().next++);
        } else {
          it.marker = 1;
        }
        items.push_back(it);
        break;
      }
      case MD_BLOCK_P: {
        flush_cur();
        int ld, marker, num;
        take_item_attrs(ld, marker, num);
        cur = MdPreview::Block{};
        cur.type = MdPreview::Block::Type::Paragraph;
        cur.quote_depth = quote_depth;
        cur.list_depth = ld;
        cur.marker = marker;
        cur.marker_num = num;
        cur.runs.clear();
        in_cur = true;
        active_runs = &cur.runs;
        break;
      }
      case MD_BLOCK_H: {
        flush_cur();
        int ld, marker, num;
        take_item_attrs(ld, marker, num);
        cur = MdPreview::Block{};
        cur.type = MdPreview::Block::Type::Heading;
        cur.level = detail ? static_cast<int>(static_cast<MD_BLOCK_H_DETAIL*>(detail)->level) : 1;
        cur.quote_depth = quote_depth;
        cur.list_depth = ld;
        cur.marker = marker;
        cur.marker_num = num;
        cur.runs.clear();
        in_cur = true;
        active_runs = &cur.runs;
        break;
      }
      case MD_BLOCK_CODE: {
        flush_cur();
        take_item_attrs(code_ld, code_marker, code_num);
        code_quote = quote_depth;
        in_code = true;
        code_text.clear();
        const auto* d = static_cast<MD_BLOCK_CODE_DETAIL*>(detail);
        code_lang = d ? attr_string(d->lang) : std::string();
        if (code_lang.empty() && d) {
          // 无 lang 时用 info 的第一个词，至少显示语言名。
          std::string info = attr_string(d->info);
          const size_t sp = info.find_first_of(" \t");
          if (sp != std::string::npos) info.resize(sp);
          code_lang = info;
        }
        active_runs = nullptr;
        break;
      }
      case MD_BLOCK_HTML: {
        flush_cur();
        take_item_attrs(html_ld, html_marker, html_num);
        html_quote = quote_depth;
        in_html = true;
        html_text.clear();
        active_runs = nullptr;
        break;
      }
      case MD_BLOCK_HR: {
        flush_cur();
        int ld, marker, num;
        take_item_attrs(ld, marker, num);
        MdPreview::Block b;
        b.type = MdPreview::Block::Type::Rule;
        b.quote_depth = quote_depth;
        b.list_depth = ld;
        b.marker = marker;
        b.marker_num = num;
        blocks.push_back(std::move(b));
        break;
      }
      case MD_BLOCK_TABLE: {
        flush_cur();
        take_item_attrs(table_ld, table_marker, table_num);
        table_quote = quote_depth;
        in_table = true;
        table_rows.clear();
        table_row.clear();
        in_cell = false;
        const auto* d = static_cast<MD_BLOCK_TABLE_DETAIL*>(detail);
        table_cols = d ? d->col_count : 0;
        table_header_rows = d && d->head_row_count > 0 ? d->head_row_count : 1;
        break;
      }
      case MD_BLOCK_THEAD:
      case MD_BLOCK_TBODY:
        break;
      case MD_BLOCK_TR:
        if (in_table) table_row.clear();
        break;
      case MD_BLOCK_TH:
      case MD_BLOCK_TD:
        if (in_table) {
          in_cell = true;
          cell = MdPreview::Cell{};
          if (detail) {
            cell.align = static_cast<int>(static_cast<MD_BLOCK_TD_DETAIL*>(detail)->align);
          }
          cell.runs.clear();
          active_runs = &cell.runs;
        }
        break;
      default:
        break;
    }
    return 0;
  }

  int on_leave_block(MD_BLOCKTYPE type, void* /*detail*/) {
    switch (type) {
      case MD_BLOCK_QUOTE:
        if (quote_depth > 0) --quote_depth;
        break;
      case MD_BLOCK_UL:
      case MD_BLOCK_OL:
        if (!lists.empty()) lists.pop_back();
        break;
      case MD_BLOCK_LI:
        flush_cur();
        if (!items.empty()) items.pop_back();
        break;
      case MD_BLOCK_P:
      case MD_BLOCK_H:
        if (in_cur) {
          blocks.push_back(std::move(cur));
          in_cur = false;
          active_runs = nullptr;
        }
        break;
      case MD_BLOCK_CODE:
        if (in_code) {
          MdPreview::Block b;
          b.type = MdPreview::Block::Type::Code;
          b.code_text = std::move(code_text);
          b.code_lang = std::move(code_lang);
          b.quote_depth = code_quote;
          b.list_depth = code_ld;
          b.marker = code_marker;
          b.marker_num = code_num;
          blocks.push_back(std::move(b));
          in_code = false;
          code_text.clear();
        }
        break;
      case MD_BLOCK_HTML:
        if (in_html) {
          const std::string text = trim_ws(decode_entities(strip_inline_html(html_text)));
          if (!text.empty()) {
            MdPreview::Block b;
            b.type = MdPreview::Block::Type::Paragraph;
            b.quote_depth = html_quote;
            b.list_depth = html_ld;
            b.marker = html_marker;
            b.marker_num = html_num;
            MdPreview::Style st;
            append_run(b.runs, text, st);
            blocks.push_back(std::move(b));
          }
          in_html = false;
          html_text.clear();
        }
        break;
      case MD_BLOCK_TABLE:
        if (in_table) {
          MdPreview::Block b;
          b.type = MdPreview::Block::Type::Table;
          b.rows = std::move(table_rows);
          b.col_count = static_cast<int>(table_cols);
          b.header_rows = static_cast<int>(table_header_rows);
          b.quote_depth = table_quote;
          b.list_depth = table_ld;
          b.marker = table_marker;
          b.marker_num = table_num;
          blocks.push_back(std::move(b));
          in_table = false;
          table_rows.clear();
        }
        break;
      case MD_BLOCK_TH:
      case MD_BLOCK_TD:
        if (in_cell) {
          table_row.push_back(std::move(cell));
          in_cell = false;
          active_runs = nullptr;
        }
        break;
      case MD_BLOCK_TR:
        if (in_table) {
          table_rows.push_back(std::move(table_row));
          table_row.clear();
        }
        break;
      default:
        break;
    }
    return 0;
  }

  int on_enter_span(MD_SPANTYPE type, void* detail) {
    style_stack.push_back(style);
    switch (type) {
      case MD_SPAN_EM:
        style.italic = true;
        break;
      case MD_SPAN_STRONG:
        style.bold = true;
        break;
      case MD_SPAN_A: {
        style.link = true;
        if (detail) style.href = attr_string(static_cast<MD_SPAN_A_DETAIL*>(detail)->href);
        break;
      }
      case MD_SPAN_CODE:
        style.code = true;
        break;
      case MD_SPAN_DEL:
        style.strike = true;
        break;
      case MD_SPAN_U:
      case MD_SPAN_INS:
        style.underline = true;
        break;
      case MD_SPAN_IMG: {
        style.image = true;
        style.link = true;
        std::string src;
        if (detail) src = attr_string(static_cast<MD_SPAN_IMG_DETAIL*>(detail)->src);
        style.href = src;
        ImageMark mark;
        mark.run_start = active_runs ? active_runs->size() : 0;
        mark.src = src;
        images.push_back(std::move(mark));
        break;
      }
      default:
        break;
    }
    return 0;
  }

  int on_leave_span(MD_SPANTYPE type, void* /*detail*/) {
    if (type == MD_SPAN_IMG && !images.empty()) {
      ImageMark mark = images.back();
      images.pop_back();
      if (active_runs && active_runs->size() == mark.run_start) {
        // altt 为空时也要有可见内容，用图片文件名兜底。
        MdPreview::Style st = style;
        st.image = true;
        st.link = true;
        append_run(*active_runs, base_name(mark.src), st);
      }
    }
    if (!style_stack.empty()) {
      style = style_stack.back();
      style_stack.pop_back();
    }
    return 0;
  }

  int on_text(MD_TEXTTYPE type, const MD_CHAR* text, MD_SIZE size) {
    std::string s(text ? text : "", size);
    if (in_code) {
      if (type == MD_TEXT_NULLCHAR) code_text += "\xEF\xBF\xBD";
      else code_text += s;
      return 0;
    }
    if (in_html) {
      html_text += s;
      return 0;
    }
    if (!active_runs) {
      if (in_table || items.empty()) return 0;
      start_item_paragraph();
    }
    switch (type) {
      case MD_TEXT_NULLCHAR:
        s = "\xEF\xBF\xBD";
        break;
      case MD_TEXT_BR: {
        MdPreview::Run r;
        r.hard_break = true;
        r.style = style;
        active_runs->push_back(std::move(r));
        return 0;
      }
      case MD_TEXT_SOFTBR:
        s = " ";
        break;
      case MD_TEXT_ENTITY:
        s = decode_entity(s);
        break;
      case MD_TEXT_CODE:
      case MD_TEXT_LATEXMATH: {
        MdPreview::Style cs = style;
        cs.code = true;
        append_run(*active_runs, s, cs);
        return 0;
      }
      case MD_TEXT_HTML: {
        // 内联 HTML 标签直接忽略，<br> 当硬换行，其它标签中的文本保留。
        std::string low;
        for (char c : s) low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        if (low.rfind("<br", 0) == 0) {
          MdPreview::Run r;
          r.hard_break = true;
          r.style = style;
          active_runs->push_back(std::move(r));
          return 0;
        }
        s = strip_inline_html(s);
        if (s.empty()) return 0;
        break;
      }
      case MD_TEXT_NORMAL:
      default:
        break;
    }
    append_run(*active_runs, s, style);
    return 0;
  }

  static double run_width(const Painter& p, const std::vector<MdPreview::Run>& runs) {
    double w = 0;
    for (const auto& r : runs) {
      if (r.hard_break) continue;
      w += p.text_width(r.text);
    }
    return w;
  }

  struct SChar {
    std::string ch;
    MdPreview::Style style;
    bool hard = false;
  };

  static std::vector<MdPreview::WrappedLine> wrap_runs(
      const Painter& p, const std::vector<MdPreview::Run>& runs, double max_w, double indent,
      int quote_depth, int marker, int marker_num, bool code, double line_h) {
    std::vector<SChar> chars;
    chars.reserve(runs.size() * 8);
    for (const auto& r : runs) {
      if (r.hard_break) {
        SChar sc;
        sc.hard = true;
        sc.style = r.style;
        chars.push_back(std::move(sc));
        continue;
      }
      for (size_t i = 0; i < r.text.size();) {
        const size_t len =
            std::min(core::utf8_len(static_cast<unsigned char>(r.text[i])), r.text.size() - i);
        SChar sc;
        sc.ch = r.text.substr(i, len);
        sc.style = r.style;
        chars.push_back(std::move(sc));
        i += len;
      }
    }
    std::vector<MdPreview::WrappedLine> out;
    if (chars.empty()) {
      MdPreview::WrappedLine line;
      line.quote_depth = quote_depth;
      line.indent = indent;
      line.line_h = line_h;
      line.code = code;
      if (marker && !code) {
        line.marker = marker;
        line.marker_num = marker_num;
      }
      out.push_back(std::move(line));
      return out;
    }
    max_w = std::max(20.0, max_w);
    const auto width_between = [&](size_t a, size_t b) {
      double w = 0;
      for (size_t k = a; k < b; ++k) {
        if (!chars[k].hard) w += p.text_width(chars[k].ch);
      }
      return w;
    };
    bool first_line = true;
    const auto emit = [&](size_t a, size_t b) {
      MdPreview::WrappedLine line;
      line.quote_depth = quote_depth;
      line.indent = indent;
      line.line_h = line_h;
      line.code = code;
      if (first_line && marker && !code) {
        line.marker = marker;
        line.marker_num = marker_num;
      }
      size_t end = b;
      if (!code) {
        while (end > a && chars[end - 1].ch == " ") --end;
      }
      size_t start = a;
      if (!code) {
        while (start < end && chars[start].ch == " ") ++start;
      }
      double w = 0;
      for (size_t k = start; k < end; ++k) {
        if (chars[k].hard) continue;
        append_run(line.runs, chars[k].ch, chars[k].style);
        w += p.text_width(chars[k].ch);
      }
      line.width = w;
      out.push_back(std::move(line));
      first_line = false;
    };

    size_t line_start = 0;
    size_t i = 0;
    double cur_w = 0;
    auto recompute = [&]() { cur_w = width_between(line_start, i); };
    while (i < chars.size()) {
      if (chars[i].hard) {
        emit(line_start, i);
        ++i;
        line_start = i;
        cur_w = 0;
        continue;
      }
      const std::string& ch = chars[i].ch;
      const double cw = p.text_width(ch);
      if (cur_w + cw > max_w && i > line_start) {
        size_t end = i;
        while (end > line_start && chars[end - 1].ch == " ") --end;
        size_t split = end;
        size_t sp = std::string::npos;
        if (!code) {
          for (size_t j = end; j > line_start; --j) {
            if (chars[j - 1].ch == " ") {
              sp = j - 1;
              break;
            }
          }
        }
        if (sp != std::string::npos && sp > line_start &&
            width_between(line_start, sp) > max_w * 0.25) {
          end = sp;
          split = sp;
        }
        emit(line_start, end);
        line_start = split;
        while (line_start < i && chars[line_start].ch == " ") ++line_start;
        if (line_start == i && ch == " ") {
          ++i;
          line_start = i;
          cur_w = 0;
          continue;
        }
        recompute();
        continue;
      }
      cur_w += cw;
      ++i;
    }
    if (line_start < chars.size() || (first_line && out.empty())) {
      emit(line_start, chars.size());
    }
    return out;
  }

  void run() {
    MD_PARSER parser{};
    parser.abi_version = 0;
    parser.flags = MD_FLAG_TABLES | MD_FLAG_STRIKETHROUGH | MD_FLAG_TASKLISTS |
                   MD_FLAG_PERMISSIVEURLAUTOLINKS | MD_FLAG_PERMISSIVEEMAILAUTOLINKS |
                   MD_FLAG_PERMISSIVEWWWAUTOLINKS | MD_FLAG_COLLAPSEWHITESPACE;
    parser.enter_block = &enter_block_cb;
    parser.leave_block = &leave_block_cb;
    parser.enter_span = &enter_span_cb;
    parser.leave_span = &leave_span_cb;
    parser.text = &text_cb;
    parser.debug_log = nullptr;
    parser.syntax = nullptr;
    md_parse(view.source_.data(), static_cast<MD_SIZE>(view.source_.size()), &parser, this);
    view.blocks_ = std::move(blocks);
  }
};

void MdPreview::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
  layout_dirty_ = true;
}

void MdPreview::resize(Rect area) {
  if (std::abs(area.x - area_.x) < 0.01 && std::abs(area.y - area_.y) < 0.01 &&
      std::abs(area.w - area_.w) < 0.01 && std::abs(area.h - area_.h) < 0.01)
    return;
  area_ = area;
  layout_dirty_ = true;
}

void MdPreview::clear() {
  source_.clear();
  blocks_.clear();
  layout_.clear();
  total_h_ = 0;
  scroll_ = 0;
  layout_dirty_ = true;
}

void MdPreview::set_text(std::string markdown) {
  source_ = std::move(markdown);
  layout_.clear();
  total_h_ = 0;
  scroll_ = 0;
  parse_markdown();
  layout_dirty_ = true;
}

void MdPreview::parse_markdown() {
  blocks_.clear();
  MdPreviewBuilder builder(*this);
  builder.run();
}

double MdPreview::heading_line_h(int level) const {
  const double base = lh_ + 6.0;
  if (level <= 1) return base * 1.45;
  if (level == 2) return base * 1.28;
  if (level == 3) return base * 1.15;
  return base * 1.05;
}

double MdPreview::code_line_h() const { return lh_ + 2.0; }

double MdPreview::block_gap_before(Block::Type type, int heading) const {
  if (type == Block::Type::Paragraph) return 8.0;
  if (type == Block::Type::Heading) return heading <= 2 ? 16.0 : 12.0;
  if (type == Block::Type::Rule) return 10.0;
  return 10.0;
}

double MdPreview::block_gap_after(Block::Type) const { return 0.0; }

void MdPreview::layout(Painter& p) {
  layout_.clear();
  total_h_ = 0;
  const double content_w = std::max(40.0, area_.w - kPadX * 2.0 - 14.0);
  double y = kPadY;
  bool first = true;
  for (const Block& b : blocks_) {
    LayoutBlock lb;
    lb.type = b.type;
    lb.heading = b.level;
    lb.quote_depth = b.quote_depth;
    lb.list_depth = b.list_depth;
    lb.code_lang = b.code_lang;
    double gap = block_gap_before(b.type, b.level);
    if (b.type == Block::Type::Paragraph && b.list_depth > 0) gap = 3.0;
    if (!first) y += gap;
    const double base_indent =
        b.quote_depth * 16.0 + b.list_depth * 18.0 + (b.marker ? kMarkerW : 0.0);
    lb.block_indent = base_indent;
    const double avail = std::max(30.0, content_w - base_indent);
    lb.y = y;
    switch (b.type) {
      case Block::Type::Paragraph:
      case Block::Type::Heading: {
        const double line_h =
            b.type == Block::Type::Heading ? heading_line_h(b.level) : (lh_ + 6.0);
        lb.lines = MdPreviewBuilder::wrap_runs(p, b.runs, avail, base_indent, b.quote_depth,
                                               b.marker, b.marker_num, false, line_h);
        double h = 0;
        for (const auto& line : lb.lines) h += line.line_h;
        if (lb.lines.empty()) {
          WrappedLine line;
          line.quote_depth = b.quote_depth;
          line.indent = base_indent;
          line.line_h = line_h;
          lb.lines.push_back(std::move(line));
          h = line_h;
        }
        lb.height = h;
        break;
      }
      case Block::Type::Code: {
        const double clh = code_line_h();
        std::string text = b.code_text;
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
        std::vector<std::string> raw_lines;
        size_t pos = 0;
        while (true) {
          const size_t eol = text.find('\n', pos);
          std::string line = eol == std::string::npos ? text.substr(pos)
                                                      : text.substr(pos, eol - pos);
          if (!line.empty() && line.back() == '\r') line.pop_back();
          raw_lines.push_back(std::move(line));
          if (eol == std::string::npos) break;
          pos = eol + 1;
        }
        if (raw_lines.empty()) raw_lines.push_back("");
        const double code_indent = base_indent + 10.0;
        const double code_w = std::max(20.0, avail - 20.0);
        for (std::string& line : raw_lines) {
          std::string expanded;
          expanded.reserve(line.size());
          for (char c : line) {
            if (c == '\t') expanded += "    ";
            else expanded.push_back(c);
          }
          Run r;
          r.text = std::move(expanded);
          r.style.code = true;
          std::vector<Run> runs;
          if (!r.text.empty()) runs.push_back(std::move(r));
          auto wrapped = MdPreviewBuilder::wrap_runs(p, runs, code_w, code_indent, b.quote_depth, 0,
                                                     0, true, clh);
          if (wrapped.empty()) {
            WrappedLine empty;
            empty.quote_depth = b.quote_depth;
            empty.indent = code_indent;
            empty.line_h = clh;
            empty.code = true;
            wrapped.push_back(std::move(empty));
          }
          for (auto& wl : wrapped) {
            wl.code = true;
            wl.line_h = clh;
            lb.lines.push_back(std::move(wl));
          }
        }
        lb.height = lb.lines.size() * clh + 16.0;
        break;
      }
      case Block::Type::Rule:
        lb.height = 8.0;
        break;
      case Block::Type::Table: {
        int cols = std::max(1, b.col_count);
        for (const auto& row : b.rows) cols = std::max(cols, static_cast<int>(row.size()));
        std::vector<double> col_w(static_cast<size_t>(cols), 40.0);
        for (const auto& row : b.rows) {
          for (int c = 0; c < static_cast<int>(row.size()); ++c) {
            const double natural =
                MdPreviewBuilder::run_width(p, row[static_cast<size_t>(c)].runs) + kCellPadX * 2.0;
            col_w[static_cast<size_t>(c)] =
                std::max(col_w[static_cast<size_t>(c)], std::max(32.0, natural));
          }
        }
        const double avail_t = std::max(60.0, avail);
        double total = 0;
        for (double w : col_w) total += w;
        if (total > avail_t && total > 0) {
          double f = avail_t / total;
          for (double& w : col_w) w = std::max(28.0, w * f);
          double sum2 = 0;
          for (double w : col_w) sum2 += w;
          if (sum2 > avail_t) {
            double f2 = avail_t / sum2;
            for (double& w : col_w) w = std::max(20.0, w * f2);
          }
        }
        lb.table.col_w = col_w;
        double table_w = 0;
        for (double w : col_w) table_w += w;
        lb.table.width = table_w;
        const int rows = static_cast<int>(b.rows.size());
        lb.table.cells.resize(static_cast<size_t>(rows));
        lb.table.aligns.resize(static_cast<size_t>(rows));
        lb.table.row_h.resize(static_cast<size_t>(rows), 0.0);
        lb.table.header.resize(static_cast<size_t>(rows), false);
        const double tlh = lh_ + 4.0;
        double table_h = 0;
        for (int r = 0; r < rows; ++r) {
          const auto& src_row = b.rows[static_cast<size_t>(r)];
          lb.table.header[static_cast<size_t>(r)] = r < b.header_rows;
          lb.table.cells[static_cast<size_t>(r)].resize(static_cast<size_t>(cols));
          lb.table.aligns[static_cast<size_t>(r)].assign(static_cast<size_t>(cols), 0);
          double row_h = 0;
          for (int c = 0; c < cols; ++c) {
            const MdPreview::Cell* sc =
                c < static_cast<int>(src_row.size()) ? &src_row[static_cast<size_t>(c)] : nullptr;
            std::vector<Run> runs;
            int align = 0;
            if (sc) {
              runs = sc->runs;
              align = sc->align;
            }
            lb.table.aligns[static_cast<size_t>(r)][static_cast<size_t>(c)] = align;
            const double cell_w = std::max(12.0, col_w[static_cast<size_t>(c)] - kCellPadX * 2.0);
            auto lines = MdPreviewBuilder::wrap_runs(p, runs, cell_w, 0, 0, 0, 0, false, tlh);
            if (lines.empty()){
              WrappedLine empty;
              empty.line_h = tlh;
              lines.push_back(std::move(empty));
            }
            for (auto& l : lines) l.line_h = tlh;
            const double cell_h = lines.size() * tlh + kCellPadY * 2.0;
            row_h = std::max(row_h, cell_h);
            lb.table.cells[static_cast<size_t>(r)][static_cast<size_t>(c)] = std::move(lines);
          }
          if (row_h <= 0) row_h = tlh + kCellPadY * 2.0;
          lb.table.row_h[static_cast<size_t>(r)] = row_h;
          table_h += row_h;
        }
        lb.height = table_h;
        break;
      }
    }
    y += lb.height;
    layout_.push_back(std::move(lb));
    first = false;
  }
  total_h_ = y + kPadY;
  layout_dirty_ = false;
  wrap_w_ = area_.w;
  clamp_scroll();
}

void MdPreview::clamp_scroll() {
  const double head_h = lh_ + kHeadExtra;
  const double view_h = std::max(0.0, area_.h - head_h - 1.0);
  const int max_scroll = std::max(0, static_cast<int>(std::ceil(total_h_ - view_h)));
  scroll_ = std::clamp(scroll_, 0, max_scroll);
}

void MdPreview::scroll(int delta) {
  scroll_ = std::max(0, scroll_ + delta);
  clamp_scroll();
}

void MdPreview::page(int dir) {
  const double head_h = lh_ + kHeadExtra;
  const int step = std::max(1, static_cast<int>((area_.h - head_h) / lh_) - 2);
  scroll_ += dir * step * static_cast<int>(lh_);
  clamp_scroll();
}

bool MdPreview::in_scratch(double x, double y) const {
  return x >= area_.x && x <= area_.right() && y >= area_.y && y <= area_.bottom();
}

void MdPreview::scrollbar_geom(double& track_x, double& track_y, double& track_h,
                               double& thumb_h, double& thumb_y, double& max_scroll) const {
  const double head_h = lh_ + kHeadExtra;
  const double view_top = area_.y + head_h + 1.0;
  const double view_h = std::max(0.0, area_.h - head_h - 1.0);
  track_x = area_.right() - 8.0;
  track_y = view_top + 6.0;
  track_h = std::max(0.0, view_h - 12.0);
  thumb_h = std::min(track_h, std::max(28.0, track_h * view_h / std::max(1.0, total_h_)));
  max_scroll = std::max(1.0, total_h_ - view_h);
  const double frac = std::clamp(static_cast<double>(scroll_) / max_scroll, 0.0, 1.0);
  thumb_y = track_y + (track_h - thumb_h) * frac;
}

bool MdPreview::on_scrollbar(double x, double y) const {
  const double head_h = lh_ + kHeadExtra;
  const double view_h = std::max(0.0, area_.h - head_h - 1.0);
  if (total_h_ <= view_h + 0.5) return false;
  double tx, ty, th, thumb_h, thumb_y, max_scroll;
  scrollbar_geom(tx, ty, th, thumb_h, thumb_y, max_scroll);
  if (th <= 0.0) return false;
  return x >= tx - 3.0 && x <= tx + 9.0 && y >= area_.y + head_h + 1.0 &&
         y < area_.y + head_h + 1.0 + view_h;
}

bool MdPreview::scrollbar_grab(double y, double& grab) const {
  double tx, ty, th, thumb_h, thumb_y, max_scroll;
  scrollbar_geom(tx, ty, th, thumb_h, thumb_y, max_scroll);
  if (th <= 0.0 || total_h_ <= 0.5) return false;
  if (y < thumb_y || y > thumb_y + thumb_h) return false;
  grab = y - thumb_y;
  return true;
}

void MdPreview::scrollbar_drag_to(double y, double grab) {
  double tx, ty, th, thumb_h, thumb_y, max_scroll;
  scrollbar_geom(tx, ty, th, thumb_h, thumb_y, max_scroll);
  if (th <= 0.0) return;
  const double span = std::max(1.0, th - thumb_h);
  const double top = std::clamp(y - grab, ty, ty + span);
  const double frac = (top - ty) / span;
  scroll_ = std::max(0, static_cast<int>(std::llround(frac * max_scroll)));
  clamp_scroll();
}

void MdPreview::draw(Painter& p, const Theme& t) {
  if (!visible_) return;
  UiFontScope mono_font(p, false);
  if (layout_dirty_ || std::abs(wrap_w_ - area_.w) >= 0.5) layout(p);
  p.fill(area_, t.window);
  const bool light = is_light_theme(t);
  const Color add_col = light ? Color::hex(0x1A7F37) : Color::hex(0x3FB950);
  const Color del_col = light ? Color::hex(0xCF222E) : Color::hex(0xF85149);
  const Color link_col = t.accent;
  const Color code_bg = t.panel;

  const double head_h = lh_ + kHeadExtra;
  const Rect head{area_.x, area_.y, area_.w, head_h};
  {
    UiFontScope ui_head(p, true);
    p.fill(head, t.panel);
    p.fill(Rect{area_.x, head.bottom(), area_.w, 1}, t.hairline);
    p.text(area_.x + kPadX, area_.y + (head.h - lh_) / 2.0 + asc_, title_, t.text_primary);
    const std::string hint = "Ctrl+Shift+V 返回编辑";
    p.text(area_.right() - kPadX - p.text_width(hint), area_.y + (head.h - lh_) / 2.0 + asc_,
           hint, t.text_tertiary);
  }

  const Rect view{area_.x, head.bottom() + 1.0, area_.w, std::max(0.0, area_.h - head_h - 1.0)};
  const double content_x0 = area_.x + kPadX;
  const double content_right = area_.right() - kPadX - 14.0;
  p.save();
  p.clip(view);
  const double origin_y = view.y - static_cast<double>(scroll_);

  auto draw_runs = [&](const std::vector<Run>& runs, double x, double baseline, double top,
                       double line_h, const Color& base_color, bool force_bold) {
    double rx = x;
    for (const auto& run : runs) {
      if (run.hard_break) continue;
      const double w = p.text_width(run.text);
      Color c = base_color;
      if (run.style.image || run.style.link) c = link_col;
      else if (run.style.code) c = t.syntax_string;
      const bool bold = force_bold || run.style.bold;
      if (run.style.code) {
        p.fill_rounded(Rect{rx - 2.0, top + 2.0, w + 4.0, std::max(8.0, line_h - 4.0)}, 3.0,
                       code_bg);
      }
      p.text_styled(rx, baseline, run.text, c, bold, run.style.italic);
      if (run.style.strike) {
        const double sy = baseline - asc_ * 0.36;
        p.fill(Rect{rx, sy, w, 1.2}, c);
      }
      if (run.style.underline || run.style.link) {
        p.fill(Rect{rx, baseline + 2.0, w, 1.0}, c.with_alpha(0.75));
      }
      rx += w;
    }
    return rx;
  };

  for (const LayoutBlock& lb : layout_) {
    const double top = origin_y + lb.y;
    if (top > view.bottom()) break;
    if (top + lb.height < view.y) continue;
    if (lb.quote_depth > 0) {
      for (int d = 0; d < lb.quote_depth; ++d) {
        const double bx = content_x0 + d * 16.0 - 9.0;
        p.fill(Rect{bx, top + 1.0, 3.0, std::max(0.0, lb.height - 2.0)},
               lb.quote_depth > 1 ? t.accent.with_alpha(0.4) : t.accent.with_alpha(0.6));
      }
    }
    if (lb.type == Block::Type::Rule) {
      const double x0 = content_x0 + lb.block_indent;
      p.fill(Rect{x0, top + 3.0, std::max(0.0, content_right - x0), 1.2}, t.hairline);
      continue;
    }
    if (lb.type == Block::Type::Code) {
      const double bg_x = content_x0 + lb.block_indent - 6.0;
      const double bg_w = std::max(40.0, content_right - bg_x + 6.0);
      p.fill_rounded(Rect{bg_x, top, bg_w, lb.height}, 6.0, code_bg);
      if (lb.heading == 0) {
        p.frame_rounded(Rect{bg_x, top, bg_w, lb.height}, 6.0, t.hairline, 1.0);
      }
      if (!lb.code_lang.empty()) {
        UiFontScope compact(p);
        const double lw = p.text_width(lb.code_lang);
        p.text(bg_x + bg_w - lw - 10.0, top + 3.0 + asc_, lb.code_lang, t.text_tertiary);
      }
      double ly = top + 8.0;
      for (const WrappedLine& line : lb.lines) {
        const double x0 = content_x0 + line.indent;
        const double base = ly + (line.line_h - lh_) / 2.0 + asc_;
        draw_runs(line.runs, x0, base, ly, line.line_h, t.text_primary, false);
        ly += line.line_h;
      }
      continue;
    }
    if (lb.type == Block::Type::Table) {
      const double tx = content_x0 + lb.block_indent;
      double ty = top;
      const double tlh = lh_ + 4.0;
      for (size_t r = 0; r < lb.table.cells.size(); ++r) {
        const double row_h = lb.table.row_h[r];
        if (lb.table.header[r]) p.fill(Rect{tx, ty, lb.table.width, row_h}, t.panel);
        double cx = tx;
        for (size_t c = 0; c < lb.table.col_w.size(); ++c) {
          const double cw = lb.table.col_w[c];
          p.fill(Rect{cx, ty, 1.0, row_h}, t.hairline);
          const auto& lines = lb.table.cells[r][c];
          const int align = c < lb.table.aligns[r].size() ? lb.table.aligns[r][c] : 0;
          double ly = ty + kCellPadY;
          for (const WrappedLine& line : lines) {
            const double line_w = line.width;
            double lx = cx + kCellPadX;
            if (align == 1) lx = cx + std::max(kCellPadX, (cw - line_w) * 0.5);
            else if (align == 2) lx = cx + std::max(kCellPadX, cw - kCellPadX - line_w);
            const double base = ly + (tlh - lh_) / 2.0 + asc_;
            draw_runs(line.runs, lx, base, ly, tlh, t.text_primary, lb.table.header[r]);
            ly += tlh;
          }
          cx += cw;
        }
        p.fill(Rect{tx, ty, lb.table.width, 1.0}, t.hairline);
        p.fill(Rect{cx, ty, 1.0, row_h}, t.hairline);
        ty += row_h;
      }
      p.fill(Rect{tx, ty, lb.table.width, 1.0}, t.hairline);
      continue;
    }
    // Paragraph / Heading
    const bool heading = lb.type == Block::Type::Heading;
    const Color head_col = heading && lb.heading == 1 ? t.accent : t.text_primary;
    double ly = top;
    for (const WrappedLine& line : lb.lines) {
      if (line.marker) {
        const double mx = content_x0 + line.indent - kMarkerW + 3.0;
        const double cy = ly + line.line_h * 0.5;
        const double base = ly + (line.line_h - lh_) / 2.0 + asc_;
        if (line.marker == 1) {
          p.fill_rounded(Rect{mx, cy - 3.0, 6.0, 6.0}, 3.0, t.accent.with_alpha(0.8));
        } else if (line.marker == 2) {
          const std::string num = std::to_string(line.marker_num) + ".";
          const double nw = p.text_width(num);
          p.text(content_x0 + line.indent - 6.0 - nw, base, num, t.text_secondary);
        } else {
          const Rect box{mx, cy - 6.0, 12.0, 12.0};
          p.frame_rounded(box, 2.5, t.text_secondary, 1.2);
          if (line.marker == 4) {
            p.fill_rounded(Rect{mx + 2.0, cy - 4.0, 8.0, 8.0}, 1.5, add_col);
            p.line(mx + 3.5, cy, mx + 5.5, cy + 2.0, 1.6, Color::hex(0xFFFFFF));
            p.line(mx + 5.5, cy + 2.0, mx + 8.5, cy - 2.0, 1.6, Color::hex(0xFFFFFF));
          }
        }
      }
      const double x0 = content_x0 + line.indent;
      const Color base_col = heading ? head_col
                                     : (line.marker == 4 ? t.text_tertiary : t.text_primary);
      const double base = ly + (line.line_h - lh_) / 2.0 + asc_;
      draw_runs(line.runs, x0, base, ly, line.line_h, base_col, heading);
      ly += line.line_h;
    }
    if (heading && lb.heading == 1 && !lb.lines.empty()) {
      const double line_top = top + lb.height - 6.0;
      const double x0 = content_x0 + lb.block_indent;
      p.fill(Rect{x0, line_top, std::max(0.0, content_right - x0), 1.2}, t.accent.with_alpha(0.75));
    }
  }
  p.restore();

  // 预览滚动条：与编辑器一致，6px 宽、可点击/拖动。
  double track_x, track_y, track_h, thumb_h, thumb_y, max_scroll;
  scrollbar_geom(track_x, track_y, track_h, thumb_h, thumb_y, max_scroll);
  const double view_h = std::max(0.0, area_.h - head_h - 1.0);
  if (total_h_ > view_h + 0.5 && track_h > 0.0) {
    p.fill(Rect{track_x, track_y, 6.0, track_h}, t.text_tertiary.with_alpha(0.10));
    p.fill(Rect{track_x, thumb_y, 6.0, thumb_h}, t.text_tertiary.with_alpha(0.55));
  }
}

}  // namespace ui
