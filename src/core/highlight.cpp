#include "core/highlight.h"

#include "core/languages/language.h"

#include <algorithm>
#include <cctype>
#include <string_view>
#include <unordered_set>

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
  unsigned char c = static_cast<unsigned char>(t[i]);
  if (ascii_digit(c)) return true;
  return c == '.' && i + 1 < t.size() && ascii_digit(static_cast<unsigned char>(t[i + 1]));
}

/// 一次从上到下扫完整个缓冲，产出行内片段（绝对偏移、按 begin/end 递增）。
class Scanner {
 public:
  Scanner(const std::string& text, Lang lang, std::vector<Span>& out, size_t from = 0,
          const HighlightState* state = nullptr,
          std::function<bool(size_t, const HighlightState&)> on_line = {})
      : t_(text), lang_(lang), out_(out), i_(from), block_from_(from), triple_from_(from),
        template_from_(from), fence_from_(from), markup_from_(from),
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
  }

  void run() {
    switch (lang_) {
      case Lang::Html:
        scan_markup();
        return;
      case Lang::Css:
        scan_style();
        return;
      case Lang::Markdown:
        scan_markdown();
        return;
      default:
        scan_code();
        return;
    }
  }

 private:
  char peek(size_t ahead) const {
    return i_ + ahead < t_.size() ? t_[i_ + ahead] : '\0';
  }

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

  bool is_cpp() const { return lang_ == Lang::Cpp; }
  bool is_py() const { return lang_ == Lang::Python; }
  bool is_js() const { return lang_ == Lang::Js; }
  bool slash_comment() const { return is_cpp() || is_js(); }

  // ---- 代码型语言（C++/Python/JS/JSON/Shell）----

  void scan_code() {
    while (i_ < t_.size() && !stopped_) {
      const char c = t_[i_];
      if (block_comment_) {
        scan_block_comment();
      } else if (triple_ != 0) {
        scan_triple();
      } else if (template_) {
        scan_template();
      } else if (preproc_) {
        preprocessor();
      } else if (c == '\n') {
        ++i_;
        line_head_ = true;
        if (!report_line()) return;
      } else if (c == ' ' || c == '\t' || c == '\r') {
        ++i_;
      } else if (c == '/' && peek(1) == '/' && slash_comment()) {
        line_comment();
      } else if (c == '/' && peek(1) == '*' && slash_comment()) {
        block_from_ = i_;
        i_ += 2;
        block_comment_ = true;
      } else if (c == '#' && (is_py() || lang_ == Lang::Shell || lang_ == Lang::CMake)) {
        line_comment();
      } else if (c == '#' && is_cpp() && line_head_) {
        preprocessor();
      } else if (c == '`' && is_js()) {
        template_string();
      } else if (c == '"' || c == '\'') {
        string_literal(c);
      } else if (c == '$' && lang_ == Lang::Shell) {
        shell_variable();
      } else if (is_number_start(t_, i_)) {
        number();
      } else if (ident_start(static_cast<unsigned char>(c))) {
        identifier();
      } else {
        ++i_;
        line_head_ = false;
      }
    }
  }

  void line_comment() {
    size_t from = i_;
    while (i_ < t_.size() && t_[i_] != '\n') ++i_;
    emit(from, i_, Tok::Comment);
    line_head_ = false;
  }

  void scan_block_comment() {
    const size_t from = block_from_;
    while (i_ < t_.size() && !stopped_) {
      if (t_[i_] == '*' && peek(1) == '/') {
        i_ += 2;
        block_comment_ = false;
        break;
      }
      if (t_[i_] == '\n') {
        ++i_;
        record_line();
        continue;
      }
      ++i_;
    }
    emit(from, i_, Tok::Comment);
  }

  void scan_triple() {
    const size_t from = triple_from_;
    const char q = triple_;
    while (i_ < t_.size() && !stopped_) {
      if (t_[i_] == q && peek(1) == q && peek(2) == q) {
        i_ += 3;
        triple_ = 0;
        break;
      }
      if (t_[i_] == '\\') {
        i_ += 2;
        continue;
      }
      if (t_[i_] == '\n') {
        ++i_;
        line_head_ = true;
        record_line();
        continue;
      }
      ++i_;
    }
    emit(from, std::min(i_, t_.size()), Tok::String);
  }

  void scan_template() {
    const size_t from = template_from_;
    while (i_ < t_.size() && !stopped_) {
      const char c = t_[i_];
      if (c == '\\') {
        i_ += 2;
        continue;
      }
      if (c == '`') {
        ++i_;
        template_ = false;
        break;
      }
      if (c == '\n') {
        ++i_;
        line_head_ = true;
        record_line();
        continue;
      }
      ++i_;
    }
    emit(from, std::min(i_, t_.size()), Tok::String);
    line_head_ = false;
  }

  void preprocessor() {
    size_t from = i_;
    while (i_ < t_.size() && !stopped_) {
      if (t_[i_] == '\\' && peek(1) == '\n') {
        i_ += 2;
        preproc_ = true;
        line_head_ = true;
        record_line();
        continue;
      }
      if (t_[i_] == '\n') break;
      ++i_;
    }
    preproc_ = false;
    emit(from, i_, Tok::Preproc);
    line_head_ = false;
  }

  void string_literal(char quote) {
    if (is_py() && peek(1) == quote && peek(2) == quote) {
      triple_from_ = i_;
      i_ += 3;
      triple_ = quote;
      scan_triple();
      return;
    }
    size_t from = i_++;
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

  /// JS 模板串：可跨行、里面还能塞 ${}
  void template_string() {
    template_from_ = i_;
    ++i_;  // 跳过反引号
    template_ = true;
    scan_template();
  }

  void shell_variable() {
    const size_t from = i_++;
    if (i_ < t_.size() && t_[i_] == '{') {
      while (i_ < t_.size() && t_[i_] != '}') ++i_;
      if (i_ < t_.size()) ++i_;
    } else {
      while (i_ < t_.size() && ident_char(static_cast<unsigned char>(t_[i_]))) ++i_;
    }
    if (i_ > from + 1) emit(from, i_, Tok::Type);
  }

  void number() {
    const size_t from = i_;
    while (i_ < t_.size()) {
      unsigned char c = static_cast<unsigned char>(t_[i_]);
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

  void identifier() {
    const size_t from = i_;
    while (i_ < t_.size() && ident_char(static_cast<unsigned char>(t_[i_]))) ++i_;
    const std::string_view word(t_.data() + from, i_ - from);
    line_head_ = false;

    Tok tok = Tok::Plain;
    if (const LanguageDef* def = language_by_id(lang_)) {
      if (def->keywords && def->keywords->count(word)) {
        tok = Tok::Keyword;
      } else if (def->types && def->types->count(word)) {
        tok = Tok::Type;
      }
    }
    if (tok == Tok::Plain) {
      size_t j = i_;
      while (j < t_.size() && (t_[j] == ' ' || t_[j] == '\t')) ++j;
      if (j < t_.size() && t_[j] == '(') tok = Tok::Function;
    }
    if (tok != Tok::Plain) emit(from, i_, tok);
  }

  // ---- 标记语言（HTML/XML/SVG）----

  void scan_markup() {
    while (i_ < t_.size() && !stopped_) {
      if (markup_comment_) {
        scan_markup_comment();
        continue;
      }
      const char c = t_[i_];
      if (c == '<' && peek(1) == '!' && peek(2) == '-' && peek(3) == '-') {
        markup_from_ = i_;
        i_ += 4;
        markup_comment_ = true;
        scan_markup_comment();
      } else if (c == '<' && (ascii_alpha(static_cast<unsigned char>(peek(1))) ||
                              peek(1) == '/' || peek(1) == '?' || peek(1) == '!')) {
        scan_tag();
      } else if (c == '&') {
        const size_t from = i_++;
        while (i_ < t_.size() && t_[i_] != ';' && i_ - from < 10) ++i_;
        if (i_ < t_.size() && t_[i_] == ';') ++i_;
        emit(from, i_, Tok::Number);
      } else if (c == '\n') {
        ++i_;
        record_line();
      } else {
        ++i_;
      }
    }
  }

  void scan_markup_comment() {
    const size_t from = markup_from_;
    while (i_ < t_.size() && !stopped_) {
      if (t_[i_] == '-' && peek(1) == '-' && peek(2) == '>') {
        i_ += 3;
        markup_comment_ = false;
        break;
      }
      if (t_[i_] == '\n') {
        ++i_;
        record_line();
        continue;
      }
      ++i_;
    }
    emit(from, i_, Tok::Comment);
  }

  void scan_tag() {
    ++i_;  // '<'
    if (i_ < t_.size() && (t_[i_] == '/' || t_[i_] == '?' || t_[i_] == '!')) ++i_;
    const size_t nfrom = i_;
    while (i_ < t_.size() &&
           (ident_char(static_cast<unsigned char>(t_[i_])) || t_[i_] == '-' || t_[i_] == ':'))
      ++i_;
    emit(nfrom, i_, Tok::Keyword);
    while (i_ < t_.size()) {
      const char c = t_[i_];
      if (c == '>') {
        ++i_;
        break;
      }
      if (c == '/' && peek(1) == '>') {
        i_ += 2;
        break;
      }
      if (c == '"' || c == '\'') {
        string_literal(c);
        continue;
      }
      if (ident_start(static_cast<unsigned char>(c)) || c == ':' || c == '@' || c == '-') {
        const size_t afrom = i_;
        while (i_ < t_.size() && (ident_char(static_cast<unsigned char>(t_[i_])) || t_[i_] == ':' ||
                                  t_[i_] == '-' || t_[i_] == '@'))
          ++i_;
        emit(afrom, i_, Tok::Type);
        continue;
      }
      ++i_;
    }
  }

  // ---- 样式表（CSS/SCSS/LESS）----

  void scan_style() {
    while (i_ < t_.size() && !stopped_) {
      const char c = t_[i_];
      if (c == '\n') {
        ++i_;
        line_head_ = true;
        if (!report_line()) return;
        continue;
      }
      if (c == '/' && peek(1) == '*') {
        const size_t from = i_;
        i_ += 2;
        while (i_ < t_.size() && !(t_[i_] == '*' && peek(1) == '/')) {
          if (t_[i_] == '\n') {
            ++i_;
            record_line();
            continue;
          }
          ++i_;
        }
        if (i_ < t_.size()) i_ += 2;
        emit(from, i_, Tok::Comment);
        continue;
      }
      if (c == '"' || c == '\'') {
        string_literal(c);
        continue;
      }
      if (c == '{') {
        ++i_;
        css_block_ = true;
        continue;
      }
      if (c == '}') {
        ++i_;
        css_block_ = false;
        continue;
      }
      if (c == '@') {
        const size_t from = i_++;
        while (i_ < t_.size() &&
               (ident_char(static_cast<unsigned char>(t_[i_])) || t_[i_] == '-'))
          ++i_;
        emit(from, i_, Tok::Preproc);
        continue;
      }
      if (c == '$') {
        const size_t from = i_++;
        while (i_ < t_.size() &&
               (ident_char(static_cast<unsigned char>(t_[i_])) || t_[i_] == '-'))
          ++i_;
        emit(from, i_, Tok::Type);
        continue;
      }
      if (c == '#' && peek(1) != '\0' && ascii_xdigit(static_cast<unsigned char>(peek(1)))) {
        // #fff / #00ff88 当颜色，选择器的 #id 留给下面的分支
        size_t j = i_ + 1;
        while (j < t_.size() && ascii_xdigit(static_cast<unsigned char>(t_[j]))) ++j;
        const size_t digits = j - i_ - 1;
        if (digits == 3 || digits == 4 || digits == 6 || digits == 8) {
          emit(i_, j, Tok::Number);
          i_ = j;
          continue;
        }
      }
      if (is_number_start(t_, i_)) {
        number();
        continue;
      }
      if (ident_start(static_cast<unsigned char>(c)) ||
          (c == '-' && ident_start(static_cast<unsigned char>(peek(1))))) {
        const size_t from = i_;
        if (c == '-') ++i_;
        while (i_ < t_.size() &&
               (ident_char(static_cast<unsigned char>(t_[i_])) || t_[i_] == '-'))
          ++i_;
        size_t j = i_;
        while (j < t_.size() && (t_[j] == ' ' || t_[j] == '\t')) ++j;
        const bool attr = css_block_ && j < t_.size() && t_[j] == ':';
        emit(from, i_, attr ? Tok::Type : (css_block_ ? Tok::Plain : Tok::Function));
        continue;
      }
      if (c == '.' && !css_block_) {
        const size_t from = i_++;
        while (i_ < t_.size() &&
               (ident_char(static_cast<unsigned char>(t_[i_])) || t_[i_] == '-'))
          ++i_;
        emit(from, i_, Tok::Function);
        continue;
      }
      ++i_;
    }
  }

  // ---- Markdown ----

  void scan_markdown() {
    while (i_ < t_.size() && !stopped_) {
      if (fence_) {
        scan_fence();
        continue;
      }
      if (line_head_) {
        size_t j = i_;
        while (j < t_.size() && (t_[j] == ' ' || t_[j] == '\t')) ++j;
        if (j < t_.size() && t_[j] == '#') {
          size_t k = j;
          while (k < t_.size() && t_[k] == '#') ++k;
          if (k - j <= 6) {
            i_ = k;
            while (i_ < t_.size() && t_[i_] != '\n') ++i_;
            emit(j, i_, Tok::Keyword);
            continue;
          }
        }
        line_head_ = false;
      }
      const char c = t_[i_];
      if (c == '\n') {
        ++i_;
        line_head_ = true;
        if (!report_line()) return;
        continue;
      }
      if (c == '`') {
        const size_t from = i_;
        if (peek(1) == '`' && peek(2) == '`') {
          fence_from_ = from;
          i_ += 3;
          while (i_ < t_.size() && t_[i_] != '\n') ++i_;  // 语言名
          if (i_ < t_.size()) ++i_;
          fence_ = true;
          scan_fence();
          continue;
        }
        ++i_;
        while (i_ < t_.size() && t_[i_] != '`' && t_[i_] != '\n') ++i_;
        if (i_ < t_.size() && t_[i_] == '`') ++i_;
        emit(from, i_, Tok::String);
        continue;
      }
      if (c == '*' && peek(1) == '*') {
        const size_t from = i_;
        i_ += 2;
        while (i_ < t_.size() && !(t_[i_] == '*' && peek(1) == '*')) ++i_;
        if (i_ < t_.size()) i_ += 2;
        emit(from, std::min(i_, t_.size()), Tok::Type);
        continue;
      }
      if (c == '[') {
        const size_t from = i_++;
        while (i_ < t_.size() && t_[i_] != ']' && t_[i_] != '\n') ++i_;
        if (i_ < t_.size() && t_[i_] == ']') ++i_;
        emit(from, i_, Tok::Function);
        continue;
      }
      if (c == '>' && line_head_) {
        const size_t from = i_++;
        while (i_ < t_.size() && t_[i_] != '\n') ++i_;
        emit(from, i_, Tok::Comment);
        continue;
      }
      ++i_;
    }
  }

  void scan_fence() {
    const size_t from = fence_from_;
    while (i_ < t_.size() && !stopped_) {
      if (t_[i_] == '`' && peek(1) == '`' && peek(2) == '`') {
        i_ += 3;
        fence_ = false;
        break;
      }
      if (t_[i_] == '\n') {
        ++i_;
        line_head_ = true;
        record_line();
        continue;
      }
      ++i_;
    }
    emit(from, std::min(i_, t_.size()), Tok::String);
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
};

}  // namespace

void highlight(const std::string& text, Lang lang, std::vector<Span>& out) {
  out.clear();
  // 常见源码每 10–20 字节一个着色片段；预留可减少扩容浪费，密度更高时仍自然增长。
  out.reserve(text.size() / 12);
  if (lang == Lang::Plain) return;
  Scanner(text, lang, out).run();
}

void highlight_from(const std::string& text, Lang lang, size_t from, HighlightState state,
                    std::vector<Span>& out,
                    const std::function<bool(size_t, const HighlightState&)>& on_line) {
  if (lang == Lang::Plain) return;
  Scanner scanner(text, lang, out, from, &state, on_line);
  scanner.run();
}

}  // namespace core
