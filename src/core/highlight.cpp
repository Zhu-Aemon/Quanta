#include "core/highlight.h"

#include "core/csv.h"
#include "core/languages/language.h"
#include "core/text.h"

#include <algorithm>
#include <array>
#include <string_view>

namespace core {
namespace {

// 不要用 std::isalpha 这类 locale-aware 函数：主窗口启动时 setlocale(LC_ALL, "")
// 会把它们变成逐字节查 locale 的慢路径，20 万行文件一次高亮从 50ms 掉到 190ms。
bool ascii_alpha(unsigned char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool ascii_digit(unsigned char c) { return c >= '0' && c <= '9'; }
bool ascii_alnum(unsigned char c) { return ascii_alpha(c) || ascii_digit(c); }
bool ascii_xdigit(unsigned char c) {
  return ascii_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool ident_start(unsigned char c) { return ascii_alpha(c) || c == '_' || c >= 0x80; }
bool ident_char(unsigned char c) { return ascii_alnum(c) || c == '_' || c >= 0x80; }

bool is_number_start(const std::string& t, size_t i) {
  const unsigned char c = static_cast<unsigned char>(t[i]);
  if (ascii_digit(c)) return true;
  return c == '.' && i + 1 < t.size() && ascii_digit(static_cast<unsigned char>(t[i + 1]));
}

/// 词法扫描器公共上下文：封装缓冲指针、行首状态、行首增量回调与公共词元扫描原语。
class LexerContext {
 public:
  LexerContext(const std::string& text, Lang lang, std::vector<Span>& out, size_t from,
               const HighlightState* state,
               std::function<bool(size_t, const HighlightState&)> on_line)
      : t_(text),
        lang_(lang),
        out_(out),
        i_(from),
        block_from_(from),
        triple_from_(from),
        template_from_(from),
        fence_from_(from),
        markup_from_(from),
        on_line_(std::move(on_line)) {
    if (!state) return;
    block_comment_ = state->block_comment;
    template_ = state->template_string;
    fence_ = state->fence;
    preproc_ = state->preproc;
    css_block_ = state->css_block;
    markup_comment_ = state->markup_comment;
    triple_ = state->triple;
    line_head_ = state->line_head;
    csv_quoted_ = state->csv_quoted;
    csv_col_ = state->csv_col;
    csv_delim_ = state->csv_delim;
  }

  char peek(size_t ahead) const { return i_ + ahead < t_.size() ? t_[i_ + ahead] : '\0'; }

  HighlightState state() const {
    HighlightState s;
    s.block_comment = block_comment_;
    s.template_string = template_;
    s.fence = fence_;
    s.preproc = preproc_;
    s.css_block = css_block_;
    s.markup_comment = markup_comment_;
    s.triple = triple_;
    s.line_head = line_head_;
    s.csv_quoted = csv_quoted_;
    s.csv_col = csv_col_;
    s.csv_delim = csv_delim_;
    return s;
  }

  bool report_line() {
    if (!on_line_) return true;
    if (on_line_(i_, state())) return true;
    stopped_ = true;
    return false;
  }

  void record_line() {
    if (on_line_) (void)on_line_(i_, state());
  }

  void emit(size_t begin, size_t end, Tok tok) {
    if (end > begin) out_.push_back(Span{begin, end, tok});
  }

  void string_literal(char quote) {
    const size_t from = i_++;
    while (i_ < t_.size()) {
      const char c = t_[i_];
      if (c == '\\') {
        i_ += 2;
        continue;
      }
      if (c == '\n') break;  // 未闭合的字符串在行尾收住
      ++i_;
      if (c == quote) break;
    }
    emit(from, std::min(i_, t_.size()), Tok::String);
    line_head_ = false;
  }

  void number() {
    const size_t from = i_;
    while (i_ < t_.size()) {
      const unsigned char c = static_cast<unsigned char>(t_[i_]);
      if (ascii_alnum(c) || c == '.' || c == '_' || c == '\'') {
        // 只吞构成数字的后缀：1.5f、0xFFu、1e-9 里的指数符号单独处理
        if (c == 'e' || c == 'E') {
          ++i_;
          if (i_ < t_.size() && (t_[i_] == '+' || t_[i_] == '-')) ++i_;
          continue;
        }
        ++i_;
        continue;
      }
      break;
    }
    emit(from, i_, Tok::Number);
    line_head_ = false;
  }

  const std::string& t_;
  Lang lang_;
  std::vector<Span>& out_;
  size_t i_ = 0;
  size_t block_from_ = 0;
  size_t triple_from_ = 0;
  size_t template_from_ = 0;
  size_t fence_from_ = 0;
  size_t markup_from_ = 0;
  bool block_comment_ = false;
  bool template_ = false;
  bool fence_ = false;
  bool preproc_ = false;
  bool css_block_ = false;
  bool markup_comment_ = false;
  bool stopped_ = false;
  std::function<bool(size_t, const HighlightState&)> on_line_;
  bool line_head_ = true;
  char triple_ = 0;
  bool csv_quoted_ = false;
  int csv_col_ = 0;
  char csv_delim_ = 0;
};

struct CodeSyntax {
  bool slash_comments = false;
  bool hash_comments = false;
  bool cpp_preproc = false;
  bool py_triple_quotes = false;
  bool js_template_strings = false;
  bool shell_vars = false;
};

/// 通用代码族扫描器（C++/Python/JS/JSON/Shell/CMake 共用一套状态机，由 CodeSyntax 参数驱动）。
class CodeLexer {
 public:
  CodeLexer(LexerContext& ctx, CodeSyntax syn) : c_(ctx), syn_(syn) {}

  void run() {
    while (c_.i_ < c_.t_.size() && !c_.stopped_) {
      const char ch = c_.t_[c_.i_];
      if (c_.block_comment_) {
        scan_block_comment();
      } else if (c_.triple_ != 0) {
        scan_triple();
      } else if (c_.template_) {
        scan_template();
      } else if (c_.preproc_) {
        preprocessor();
      } else if (ch == '\n') {
        ++c_.i_;
        c_.line_head_ = true;
        if (!c_.report_line()) return;
      } else if (ch == ' ' || ch == '\t' || ch == '\r') {
        ++c_.i_;
      } else if (ch == '/' && c_.peek(1) == '/' && syn_.slash_comments) {
        line_comment();
      } else if (ch == '/' && c_.peek(1) == '*' && syn_.slash_comments) {
        c_.block_from_ = c_.i_;
        c_.i_ += 2;
        c_.block_comment_ = true;
      } else if (ch == '#' && syn_.hash_comments) {
        line_comment();
      } else if (ch == '#' && syn_.cpp_preproc && c_.line_head_) {
        preprocessor();
      } else if (ch == '`' && syn_.js_template_strings) {
        template_string();
      } else if (ch == '"' || ch == '\'') {
        if (syn_.py_triple_quotes && c_.peek(1) == ch && c_.peek(2) == ch) {
          c_.triple_from_ = c_.i_;
          c_.i_ += 3;
          c_.triple_ = ch;
          scan_triple();
        } else {
          c_.string_literal(ch);
        }
      } else if (ch == '$' && syn_.shell_vars) {
        shell_variable();
      } else if (is_number_start(c_.t_, c_.i_)) {
        c_.number();
      } else if (ident_start(static_cast<unsigned char>(ch))) {
        identifier();
      } else {
        ++c_.i_;
        c_.line_head_ = false;
      }
    }
  }

 private:
  void line_comment() {
    const size_t from = c_.i_;
    while (c_.i_ < c_.t_.size() && c_.t_[c_.i_] != '\n') ++c_.i_;
    c_.emit(from, c_.i_, Tok::Comment);
    c_.line_head_ = false;
  }

  void scan_block_comment() {
    const size_t from = c_.block_from_;
    while (c_.i_ < c_.t_.size() && !c_.stopped_) {
      if (c_.t_[c_.i_] == '*' && c_.peek(1) == '/') {
        c_.i_ += 2;
        c_.block_comment_ = false;
        break;
      }
      if (c_.t_[c_.i_] == '\n') {
        ++c_.i_;
        c_.record_line();
        continue;
      }
      ++c_.i_;
    }
    c_.emit(from, c_.i_, Tok::Comment);
  }

  void scan_triple() {
    const size_t from = c_.triple_from_;
    const char q = c_.triple_;
    while (c_.i_ < c_.t_.size() && !c_.stopped_) {
      if (c_.t_[c_.i_] == q && c_.peek(1) == q && c_.peek(2) == q) {
        c_.i_ += 3;
        c_.triple_ = 0;
        break;
      }
      if (c_.t_[c_.i_] == '\\') {
        c_.i_ += 2;
        continue;
      }
      if (c_.t_[c_.i_] == '\n') {
        ++c_.i_;
        c_.line_head_ = true;
        c_.record_line();
        continue;
      }
      ++c_.i_;
    }
    c_.emit(from, std::min(c_.i_, c_.t_.size()), Tok::String);
  }

  void scan_template() {
    const size_t from = c_.template_from_;
    while (c_.i_ < c_.t_.size() && !c_.stopped_) {
      const char ch = c_.t_[c_.i_];
      if (ch == '\\') {
        c_.i_ += 2;
        continue;
      }
      if (ch == '`') {
        ++c_.i_;
        c_.template_ = false;
        break;
      }
      if (ch == '\n') {
        ++c_.i_;
        c_.line_head_ = true;
        c_.record_line();
        continue;
      }
      ++c_.i_;
    }
    c_.emit(from, std::min(c_.i_, c_.t_.size()), Tok::String);
    c_.line_head_ = false;
  }

  void preprocessor() {
    const size_t from = c_.i_;
    while (c_.i_ < c_.t_.size() && !c_.stopped_) {
      if (c_.t_[c_.i_] == '\\' && c_.peek(1) == '\n') {
        c_.i_ += 2;
        c_.preproc_ = true;
        c_.line_head_ = true;
        c_.record_line();
        continue;
      }
      if (c_.t_[c_.i_] == '\n') break;
      ++c_.i_;
    }
    c_.preproc_ = false;
    c_.emit(from, c_.i_, Tok::Preproc);
    c_.line_head_ = false;
  }

  void template_string() {
    c_.template_from_ = c_.i_;
    ++c_.i_;
    c_.template_ = true;
    scan_template();
  }

  void shell_variable() {
    const size_t from = c_.i_++;
    if (c_.i_ < c_.t_.size() && c_.t_[c_.i_] == '{') {
      while (c_.i_ < c_.t_.size() && c_.t_[c_.i_] != '}') ++c_.i_;
      if (c_.i_ < c_.t_.size()) ++c_.i_;
    } else {
      while (c_.i_ < c_.t_.size() && ident_char(static_cast<unsigned char>(c_.t_[c_.i_]))) ++c_.i_;
    }
    if (c_.i_ > from + 1) c_.emit(from, c_.i_, Tok::Type);
  }

  void identifier() {
    const size_t from = c_.i_;
    while (c_.i_ < c_.t_.size() && ident_char(static_cast<unsigned char>(c_.t_[c_.i_]))) ++c_.i_;
    const std::string_view word(c_.t_.data() + from, c_.i_ - from);
    c_.line_head_ = false;

    Tok tok = Tok::Plain;
    if (const LanguageDef* def = language_by_id(c_.lang_)) {
      if (def->keywords && def->keywords->count(word)) {
        tok = Tok::Keyword;
      } else if (def->types && def->types->count(word)) {
        tok = Tok::Type;
      }
    }
    if (tok == Tok::Plain) {
      size_t j = c_.i_;
      while (j < c_.t_.size() && (c_.t_[j] == ' ' || c_.t_[j] == '\t')) ++j;
      if (j < c_.t_.size() && c_.t_[j] == '(') tok = Tok::Function;
    }
    if (tok != Tok::Plain) c_.emit(from, c_.i_, tok);
  }

  LexerContext& c_;
  CodeSyntax syn_;
};

/// 标记语言扫描器（HTML / XML / SVG）。
class MarkupLexer {
 public:
  explicit MarkupLexer(LexerContext& ctx) : c_(ctx) {}

  void run() {
    while (c_.i_ < c_.t_.size() && !c_.stopped_) {
      if (c_.markup_comment_) {
        scan_markup_comment();
        continue;
      }
      const char ch = c_.t_[c_.i_];
      if (ch == '<' && c_.peek(1) == '!' && c_.peek(2) == '-' && c_.peek(3) == '-') {
        c_.markup_from_ = c_.i_;
        c_.i_ += 4;
        c_.markup_comment_ = true;
        scan_markup_comment();
      } else if (ch == '<' && (ascii_alpha(static_cast<unsigned char>(c_.peek(1))) ||
                               c_.peek(1) == '/' || c_.peek(1) == '?' || c_.peek(1) == '!')) {
        scan_tag();
      } else if (ch == '&') {
        const size_t from = c_.i_++;
        while (c_.i_ < c_.t_.size() && c_.t_[c_.i_] != ';' && c_.i_ - from < 10) ++c_.i_;
        if (c_.i_ < c_.t_.size() && c_.t_[c_.i_] == ';') ++c_.i_;
        c_.emit(from, c_.i_, Tok::Number);
      } else if (ch == '\n') {
        ++c_.i_;
        c_.record_line();
      } else {
        ++c_.i_;
      }
    }
  }

 private:
  void scan_markup_comment() {
    const size_t from = c_.markup_from_;
    while (c_.i_ < c_.t_.size() && !c_.stopped_) {
      if (c_.t_[c_.i_] == '-' && c_.peek(1) == '-' && c_.peek(2) == '>') {
        c_.i_ += 3;
        c_.markup_comment_ = false;
        break;
      }
      if (c_.t_[c_.i_] == '\n') {
        ++c_.i_;
        c_.record_line();
        continue;
      }
      ++c_.i_;
    }
    c_.emit(from, c_.i_, Tok::Comment);
  }

  void scan_tag() {
    ++c_.i_;  // '<'
    if (c_.i_ < c_.t_.size() && (c_.t_[c_.i_] == '/' || c_.t_[c_.i_] == '?' || c_.t_[c_.i_] == '!'))
      ++c_.i_;
    const size_t nfrom = c_.i_;
    while (c_.i_ < c_.t_.size() &&
           (ident_char(static_cast<unsigned char>(c_.t_[c_.i_])) || c_.t_[c_.i_] == '-' ||
            c_.t_[c_.i_] == ':'))
      ++c_.i_;
    c_.emit(nfrom, c_.i_, Tok::Keyword);
    while (c_.i_ < c_.t_.size()) {
      const char ch = c_.t_[c_.i_];
      if (ch == '>') {
        ++c_.i_;
        break;
      }
      if (ch == '/' && c_.peek(1) == '>') {
        c_.i_ += 2;
        break;
      }
      if (ch == '"' || ch == '\'') {
        c_.string_literal(ch);
        continue;
      }
      if (ident_start(static_cast<unsigned char>(ch)) || ch == ':' || ch == '@' || ch == '-') {
        const size_t afrom = c_.i_;
        while (c_.i_ < c_.t_.size() &&
               (ident_char(static_cast<unsigned char>(c_.t_[c_.i_])) || c_.t_[c_.i_] == ':' ||
                c_.t_[c_.i_] == '-' || c_.t_[c_.i_] == '@'))
          ++c_.i_;
        c_.emit(afrom, c_.i_, Tok::Type);
        continue;
      }
      ++c_.i_;
    }
  }

  LexerContext& c_;
};

/// 样式表扫描器（CSS / SCSS / LESS）。
class StyleLexer {
 public:
  explicit StyleLexer(LexerContext& ctx) : c_(ctx) {}

  void run() {
    while (c_.i_ < c_.t_.size() && !c_.stopped_) {
      const char ch = c_.t_[c_.i_];
      if (ch == '\n') {
        ++c_.i_;
        c_.line_head_ = true;
        if (!c_.report_line()) return;
        continue;
      }
      if (ch == '/' && c_.peek(1) == '*') {
        const size_t from = c_.i_;
        c_.i_ += 2;
        while (c_.i_ < c_.t_.size() && !(c_.t_[c_.i_] == '*' && c_.peek(1) == '/')) {
          if (c_.t_[c_.i_] == '\n') {
            ++c_.i_;
            c_.record_line();
            continue;
          }
          ++c_.i_;
        }
        if (c_.i_ < c_.t_.size()) c_.i_ += 2;
        c_.emit(from, c_.i_, Tok::Comment);
        continue;
      }
      if (ch == '"' || ch == '\'') {
        c_.string_literal(ch);
        continue;
      }
      if (ch == '{') {
        ++c_.i_;
        c_.css_block_ = true;
        continue;
      }
      if (ch == '}') {
        ++c_.i_;
        c_.css_block_ = false;
        continue;
      }
      if (ch == '@') {
        const size_t from = c_.i_++;
        while (c_.i_ < c_.t_.size() &&
               (ident_char(static_cast<unsigned char>(c_.t_[c_.i_])) || c_.t_[c_.i_] == '-'))
          ++c_.i_;
        c_.emit(from, c_.i_, Tok::Preproc);
        continue;
      }
      if (ch == '$') {
        const size_t from = c_.i_++;
        while (c_.i_ < c_.t_.size() &&
               (ident_char(static_cast<unsigned char>(c_.t_[c_.i_])) || c_.t_[c_.i_] == '-'))
          ++c_.i_;
        c_.emit(from, c_.i_, Tok::Type);
        continue;
      }
      if (ch == '#' && c_.peek(1) != '\0' && ascii_xdigit(static_cast<unsigned char>(c_.peek(1)))) {
        size_t j = c_.i_ + 1;
        while (j < c_.t_.size() && ascii_xdigit(static_cast<unsigned char>(c_.t_[j]))) ++j;
        const size_t digits = j - c_.i_ - 1;
        if (digits == 3 || digits == 4 || digits == 6 || digits == 8) {
          c_.emit(c_.i_, j, Tok::Number);
          c_.i_ = j;
          continue;
        }
      }
      if (is_number_start(c_.t_, c_.i_)) {
        c_.number();
        continue;
      }
      if (ident_start(static_cast<unsigned char>(ch)) ||
          (ch == '-' && ident_start(static_cast<unsigned char>(c_.peek(1))))) {
        const size_t from = c_.i_;
        if (ch == '-') ++c_.i_;
        while (c_.i_ < c_.t_.size() &&
               (ident_char(static_cast<unsigned char>(c_.t_[c_.i_])) || c_.t_[c_.i_] == '-'))
          ++c_.i_;
        size_t j = c_.i_;
        while (j < c_.t_.size() && (c_.t_[j] == ' ' || c_.t_[j] == '\t')) ++j;
        const bool attr = c_.css_block_ && j < c_.t_.size() && c_.t_[j] == ':';
        c_.emit(from, c_.i_, attr ? Tok::Type : (c_.css_block_ ? Tok::Plain : Tok::Function));
        continue;
      }
      if (ch == '.' && !c_.css_block_) {
        const size_t from = c_.i_++;
        while (c_.i_ < c_.t_.size() &&
               (ident_char(static_cast<unsigned char>(c_.t_[c_.i_])) || c_.t_[c_.i_] == '-'))
          ++c_.i_;
        c_.emit(from, c_.i_, Tok::Function);
        continue;
      }
      ++c_.i_;
    }
  }

 private:
  LexerContext& c_;
};

/// Markdown 文档扫描器。
class MarkdownLexer {
 public:
  explicit MarkdownLexer(LexerContext& ctx) : c_(ctx) {}

  void run() {
    while (c_.i_ < c_.t_.size() && !c_.stopped_) {
      if (c_.fence_) {
        scan_fence();
        continue;
      }
      if (c_.line_head_) {
        size_t j = c_.i_;
        while (j < c_.t_.size() && (c_.t_[j] == ' ' || c_.t_[j] == '\t')) ++j;
        if (j < c_.t_.size() && c_.t_[j] == '#') {
          size_t k = j;
          while (k < c_.t_.size() && c_.t_[k] == '#') ++k;
          if (k - j <= 6) {
            c_.i_ = k;
            while (c_.i_ < c_.t_.size() && c_.t_[c_.i_] != '\n') ++c_.i_;
            c_.emit(j, c_.i_, Tok::Keyword);
            continue;
          }
        }
        c_.line_head_ = false;
      }
      const char ch = c_.t_[c_.i_];
      if (ch == '\n') {
        ++c_.i_;
        c_.line_head_ = true;
        if (!c_.report_line()) return;
        continue;
      }
      if (ch == '`') {
        const size_t from = c_.i_;
        if (c_.peek(1) == '`' && c_.peek(2) == '`') {
          c_.fence_from_ = from;
          c_.i_ += 3;
          while (c_.i_ < c_.t_.size() && c_.t_[c_.i_] != '\n') ++c_.i_;
          if (c_.i_ < c_.t_.size()) ++c_.i_;
          c_.fence_ = true;
          scan_fence();
          continue;
        }
        ++c_.i_;
        while (c_.i_ < c_.t_.size() && c_.t_[c_.i_] != '`' && c_.t_[c_.i_] != '\n') ++c_.i_;
        if (c_.i_ < c_.t_.size() && c_.t_[c_.i_] == '`') ++c_.i_;
        c_.emit(from, c_.i_, Tok::String);
        continue;
      }
      if (ch == '*' && c_.peek(1) == '*') {
        const size_t from = c_.i_;
        c_.i_ += 2;
        while (c_.i_ < c_.t_.size() && !(c_.t_[c_.i_] == '*' && c_.peek(1) == '*')) ++c_.i_;
        if (c_.i_ < c_.t_.size()) c_.i_ += 2;
        c_.emit(from, std::min(c_.i_, c_.t_.size()), Tok::Type);
        continue;
      }
      if (ch == '[') {
        const size_t from = c_.i_++;
        while (c_.i_ < c_.t_.size() && c_.t_[c_.i_] != ']' && c_.t_[c_.i_] != '\n') ++c_.i_;
        if (c_.i_ < c_.t_.size() && c_.t_[c_.i_] == ']') ++c_.i_;
        c_.emit(from, c_.i_, Tok::Function);
        continue;
      }
      if (ch == '>' && c_.line_head_) {
        const size_t from = c_.i_++;
        while (c_.i_ < c_.t_.size() && c_.t_[c_.i_] != '\n') ++c_.i_;
        c_.emit(from, c_.i_, Tok::Comment);
        continue;
      }
      ++c_.i_;
    }
  }

 private:
  void scan_fence() {
    const size_t from = c_.fence_from_;
    while (c_.i_ < c_.t_.size() && !c_.stopped_) {
      if (c_.t_[c_.i_] == '`' && c_.peek(1) == '`' && c_.peek(2) == '`') {
        c_.i_ += 3;
        c_.fence_ = false;
        break;
      }
      if (c_.t_[c_.i_] == '\n') {
        ++c_.i_;
        c_.line_head_ = true;
        c_.record_line();
        continue;
      }
      ++c_.i_;
    }
    c_.emit(from, std::min(c_.i_, c_.t_.size()), Tok::String);
  }

  LexerContext& c_;
};

bool plain_ascii_symbol(unsigned char c) {
  switch (c) {
    case '=': case ':': case ';': case ',': case '.': case '?': case '!':
    case '+': case '-': case '*': case '/': case '%': case '<': case '>':
    case '&': case '|': case '^': case '~': case '@': case '#': case '$':
    case '"': case '\'': case '\\': case '`':
    case '(': case ')': case '[': case ']': case '{': case '}':
      return true;
    default:
      return false;
  }
}

bool plain_unicode_symbol(char32_t cp) {
  switch (cp) {
    // 中英文常用标点
    case 0x2018: case 0x2019: case 0x201C: case 0x201D:  // ‘ ’ “ ”
    case 0x2013: case 0x2014: case 0x2026: case 0x00B7:  // – — … ·
    case 0x3001: case 0x3002: case 0x300A: case 0x300B:  // 、 。 《 》
    case 0x300C: case 0x300D: case 0x300E: case 0x300F:  // 「 」 『 』
    case 0x3010: case 0x3011: case 0x3014: case 0x3015:  // 【 】 〔 〕
    case 0xFF01: case 0xFF08: case 0xFF09: case 0xFF0C:  // ！ （ ） ，
    case 0xFF1A: case 0xFF1B: case 0xFF1F: case 0xFF3B:  // ： ； ？ ［
    case 0xFF3D: case 0xFF5B: case 0xFF5D: case 0xFF5C:  // ］ ｛ ｝ ｜
    case 0xFF05: case 0xFF0E: case 0xFF0F:               // ％ ． ／
    // 箭头与运算符
    case 0x00D7: case 0x00F7: case 0x00B1:               // × ÷ ±
    case 0x2190: case 0x2191: case 0x2192: case 0x2193: case 0x2194:  // ← ↑ → ↓ ↔
    case 0x21D0: case 0x21D1: case 0x21D2: case 0x21D3:  // ⇐ ⇑ ⇒ ⇓
    case 0x2264: case 0x2265: case 0x2260: case 0x2248:  // ≤ ≥ ≠ ≈
    case 0x221E: case 0x221A: case 0x2211: case 0x2208:  // ∞ √ ∑ ∈
    case 0xFFE5: case 0x00A5:                            // ￥ ¥
      return true;
    default:
      return false;
  }
}

/// Plain Text 的轻量着色：数字 + 常见标点/运算符，正文保持原色。
class PlainLexer {
 public:
  explicit PlainLexer(LexerContext& ctx) : c_(ctx) {}

  void run() {
    while (c_.i_ < c_.t_.size() && !c_.stopped_) {
      const size_t i = c_.i_;
      const unsigned char ch = static_cast<unsigned char>(c_.t_[i]);
      if (ch == '\n') {
        ++c_.i_;
        c_.line_head_ = true;
        if (!c_.report_line()) return;
        continue;
      }
      if (plain_number_start(i)) {
        plain_number();
        continue;
      }
      if (ch < 0x80) {
        if (plain_ascii_symbol(ch)) c_.emit(i, i + 1, Tok::Type);
        ++c_.i_;
        c_.line_head_ = false;
        continue;
      }
      const size_t next = next_codepoint(c_.t_, i);
      if (plain_unicode_symbol(codepoint_at(c_.t_, i))) c_.emit(i, next, Tok::Type);
      c_.i_ = next;
      c_.line_head_ = false;
    }
  }

 private:
  bool plain_number_start(size_t i) const {
    if (!is_number_start(c_.t_, i)) return false;
    if (i == 0) return true;
    const unsigned char prev = static_cast<unsigned char>(c_.t_[i - 1]);
    if (ascii_alnum(prev) || prev == '_') return false;
    if (prev == '.' && i >= 2) {
      const unsigned char before = static_cast<unsigned char>(c_.t_[i - 2]);
      if (ascii_alnum(before) || before == '_') return false;
    }
    return true;
  }

  void plain_number() {
    const size_t from = c_.i_;
    while (c_.i_ < c_.t_.size() && ascii_digit(static_cast<unsigned char>(c_.t_[c_.i_])))
      ++c_.i_;
    if (c_.i_ + 1 < c_.t_.size() && c_.t_[c_.i_] == '.' &&
        ascii_digit(static_cast<unsigned char>(c_.t_[c_.i_ + 1]))) {
      ++c_.i_;
      while (c_.i_ < c_.t_.size() && ascii_digit(static_cast<unsigned char>(c_.t_[c_.i_])))
        ++c_.i_;
    }
    c_.emit(from, c_.i_, Tok::Number);
    c_.line_head_ = false;
  }

  LexerContext& c_;
};

using LexerRunner = void (*)(LexerContext&);

template <CodeSyntax Syn>
void run_code(LexerContext& ctx) {
  CodeLexer(ctx, Syn).run();
}

void run_markup(LexerContext& ctx) { MarkupLexer(ctx).run(); }
void run_style(LexerContext& ctx) { StyleLexer(ctx).run(); }
void run_markdown(LexerContext& ctx) { MarkdownLexer(ctx).run(); }
/// CSV/TSV 彩虹列扫描器：每列一种颜色，分隔符跟随前一列；支持双引号转义与跨行引号字段。
class CsvLexer {
 public:
  explicit CsvLexer(LexerContext& ctx) : c_(ctx) {}

  void run() {
    if (c_.csv_delim_ == 0) c_.csv_delim_ = detect_csv_delimiter(c_.t_);
    const char delim = c_.csv_delim_;
    const size_t n = c_.t_.size();
    while (c_.i_ < n && !c_.stopped_) {
      if (c_.csv_quoted_) {
        scan_continuation(delim);
        continue;
      }
      const size_t field_start = c_.i_;
      size_t u = c_.i_;
      while (u < n && c_.t_[u] == ' ') ++u;
      if (u < n && c_.t_[u] == '"') {
        c_.i_ = u + 1;
        bool closed = false;
        while (c_.i_ < n) {
          const char ch = c_.t_[c_.i_];
          if (ch == '"') {
            if (c_.i_ + 1 < n && c_.t_[c_.i_ + 1] == '"') {
              c_.i_ += 2;
              continue;
            }
            ++c_.i_;
            closed = true;
            break;
          }
          if (ch == '\n') break;
          ++c_.i_;
        }
        if (!closed) {
          c_.emit(field_start, c_.i_, csv_tok(c_.csv_col_));
          if (c_.i_ < n && c_.t_[c_.i_] == '\n') {
            ++c_.i_;
            c_.csv_quoted_ = true;
            c_.line_head_ = true;
            if (!c_.report_line()) return;
          } else {
            c_.csv_quoted_ = false;
            c_.csv_col_ = 0;
          }
          continue;
        }
      } else {
        c_.i_ = field_start;
      }
      // 未加引号的字段，或引号闭合后的剩余部分：扫到分隔符/换行；分隔符归入前一列颜色。
      while (c_.i_ < n && c_.t_[c_.i_] != delim && c_.t_[c_.i_] != '\n') ++c_.i_;
      const bool at_delim = c_.i_ < n && c_.t_[c_.i_] == delim;
      if (at_delim) ++c_.i_;
      c_.emit(field_start, c_.i_, csv_tok(c_.csv_col_));
      if (at_delim) {
        c_.csv_col_ = (c_.csv_col_ + 1) % 8;
        c_.csv_quoted_ = false;
        continue;
      }
      c_.csv_col_ = 0;
      c_.csv_quoted_ = false;
      if (c_.i_ < n && c_.t_[c_.i_] == '\n') {
        ++c_.i_;
        c_.line_head_ = true;
        if (!c_.report_line()) return;
      }
    }
  }

 private:
  static Tok csv_tok(int col) {
    const int c = ((col % 8) + 8) % 8;
    return static_cast<Tok>(static_cast<unsigned char>(Tok::Csv0) + static_cast<unsigned char>(c));
  }

  void scan_continuation(char delim) {
    const size_t n = c_.t_.size();
    const size_t field_start = c_.i_;
    bool closed = false;
    while (c_.i_ < n) {
      const char ch = c_.t_[c_.i_];
      if (ch == '"') {
        if (c_.i_ + 1 < n && c_.t_[c_.i_ + 1] == '"') {
          c_.i_ += 2;
          continue;
        }
        ++c_.i_;
        closed = true;
        break;
      }
      if (ch == '\n') break;
      ++c_.i_;
    }
    if (!closed) {
      c_.emit(field_start, c_.i_, csv_tok(c_.csv_col_));
      if (c_.i_ < n && c_.t_[c_.i_] == '\n') {
        ++c_.i_;
        c_.csv_quoted_ = true;
        c_.line_head_ = true;
        if (!c_.report_line()) return;
      } else {
        c_.csv_quoted_ = false;
      }
      return;
    }
    while (c_.i_ < n && c_.t_[c_.i_] != delim && c_.t_[c_.i_] != '\n') ++c_.i_;
    const bool at_delim = c_.i_ < n && c_.t_[c_.i_] == delim;
    if (at_delim) ++c_.i_;
    c_.emit(field_start, c_.i_, csv_tok(c_.csv_col_));
    if (at_delim) {
      c_.csv_col_ = (c_.csv_col_ + 1) % 8;
      c_.csv_quoted_ = false;
      return;
    }
    c_.csv_col_ = 0;
    c_.csv_quoted_ = false;
    if (c_.i_ < n && c_.t_[c_.i_] == '\n') {
      ++c_.i_;
      c_.line_head_ = true;
      (void)c_.report_line();
    }
  }

  LexerContext& c_;
};

void run_plain(LexerContext& ctx) { PlainLexer(ctx).run(); }
void run_csv(LexerContext& ctx) { CsvLexer(ctx).run(); }

/// 语言 → 词法策略注册表：新增语言族只需补一条 LexerRunner 与表项。
LexerRunner lexer_for(Lang lang) {
  struct Entry {
    Lang lang;
    LexerRunner run;
  };
  static constexpr CodeSyntax kCppSyn{true, false, true, false, false, false};
  static constexpr CodeSyntax kPySyn{false, true, false, true, false, false};
  static constexpr CodeSyntax kJsSyn{true, false, false, false, true, false};
  static constexpr CodeSyntax kJsonSyn{false, false, false, false, false, false};
  static constexpr CodeSyntax kShellSyn{false, true, false, false, false, true};
  static constexpr CodeSyntax kCMakeSyn{false, true, false, false, false, false};
  static constexpr std::array<Entry, 11> kRegistry{{
      {Lang::Cpp, &run_code<kCppSyn>},
      {Lang::Python, &run_code<kPySyn>},
      {Lang::Js, &run_code<kJsSyn>},
      {Lang::Json, &run_code<kJsonSyn>},
      {Lang::Html, &run_markup},
      {Lang::Css, &run_style},
      {Lang::Markdown, &run_markdown},
      {Lang::Shell, &run_code<kShellSyn>},
      {Lang::Plain, &run_plain},
      {Lang::CMake, &run_code<kCMakeSyn>},
      {Lang::Csv, &run_csv},
  }};
  for (const Entry& e : kRegistry) {
    if (e.lang == lang) return e.run;
  }
  return &run_plain;
}

}  // namespace

void highlight(const std::string& text, Lang lang, std::vector<Span>& out) {
  out.clear();
  // 常见源码每 10–20 字节一个着色片段；预留可减少扩容浪费，密度更高时仍自然增长。
  out.reserve(text.size() / 12);
  LexerContext ctx(text, lang, out, 0, nullptr, {});
  lexer_for(lang)(ctx);
}

void highlight_from(const std::string& text, Lang lang, size_t from, HighlightState state,
                    std::vector<Span>& out,
                    const std::function<bool(size_t, const HighlightState&)>& on_line) {
  LexerContext ctx(text, lang, out, from, &state, on_line);
  lexer_for(lang)(ctx);
}

}  // namespace core
