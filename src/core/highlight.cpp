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
  Scanner(const std::string& text, Lang lang, std::vector<Span>& out)
      : t_(text), lang_(lang), out_(out) {}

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

  void emit(size_t begin, size_t end, Tok tok) {
    if (end > begin) out_.push_back(Span{begin, end, tok});
  }

  bool is_cpp() const { return lang_ == Lang::Cpp; }
  bool is_py() const { return lang_ == Lang::Python; }
  bool is_js() const { return lang_ == Lang::Js; }
  bool slash_comment() const { return is_cpp() || is_js(); }

  // ---- 代码型语言（C++/Python/JS/JSON/Shell）----

  void scan_code() {
    while (i_ < t_.size()) {
      const char c = t_[i_];
      if (block_comment_) {
        scan_block_comment();
      } else if (triple_ != 0) {
        scan_triple();
      } else if (c == '\n') {
        ++i_;
        line_head_ = true;
      } else if (c == ' ' || c == '\t' || c == '\r') {
        ++i_;
      } else if (c == '/' && peek(1) == '/' && slash_comment()) {
        line_comment();
      } else if (c == '/' && peek(1) == '*' && slash_comment()) {
        block_from_ = i_;
        i_ += 2;
        block_comment_ = true;
      } else if (c == '#' && (is_py() || lang_ == Lang::Shell)) {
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
    // i_ 停在注释正文起点
    while (i_ < t_.size()) {
      if (t_[i_] == '*' && peek(1) == '/') {
        i_ += 2;
        block_comment_ = false;
        break;
      }
      ++i_;
    }
    emit(from, i_, Tok::Comment);
  }

  void scan_triple() {
    const size_t from = triple_from_;
    const char q = triple_;
    while (i_ < t_.size()) {
      if (t_[i_] == q && peek(1) == q && peek(2) == q) {
        i_ += 3;
        triple_ = 0;
        break;
      }
      if (t_[i_] == '\\') {
        i_ += 2;
        continue;
      }
      if (t_[i_] == '\n') line_head_ = true;
      ++i_;
    }
    emit(from, std::min(i_, t_.size()), Tok::String);
  }

  void preprocessor() {
    size_t from = i_;
    while (i_ < t_.size() && t_[i_] != '\n') {
      if (t_[i_] == '\\' && peek(1) == '\n') {
        i_ += 2;
        continue;
      }
      ++i_;
    }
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
    const size_t from = i_++;
    while (i_ < t_.size()) {
      const char c = t_[i_];
      if (c == '\\') {
        i_ += 2;
        continue;
      }
      if (c == '`') {
        ++i_;
        break;
      }
      if (c == '\n') line_head_ = true;
      ++i_;
    }
    emit(from, std::min(i_, t_.size()), Tok::String);
    line_head_ = false;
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
    while (i_ < t_.size()) {
      const char c = t_[i_];
      if (c == '<' && peek(1) == '!' && peek(2) == '-' && peek(3) == '-') {
        const size_t from = i_;
        i_ += 4;
        while (i_ < t_.size() && !(t_[i_] == '-' && peek(1) == '-' && peek(2) == '>')) ++i_;
        if (i_ < t_.size()) i_ += 3;
        emit(from, i_, Tok::Comment);
      } else if (c == '<' && (ascii_alpha(static_cast<unsigned char>(peek(1))) ||
                              peek(1) == '/' || peek(1) == '?' || peek(1) == '!')) {
        scan_tag();
      } else if (c == '&') {
        const size_t from = i_++;
        while (i_ < t_.size() && t_[i_] != ';' && i_ - from < 10) ++i_;
        if (i_ < t_.size() && t_[i_] == ';') ++i_;
        emit(from, i_, Tok::Number);
      } else {
        ++i_;
      }
    }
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
    bool in_block = false;
    while (i_ < t_.size()) {
      const char c = t_[i_];
      if (c == '/' && peek(1) == '*') {
        const size_t from = i_;
        i_ += 2;
        while (i_ < t_.size() && !(t_[i_] == '*' && peek(1) == '/')) ++i_;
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
        in_block = true;
        continue;
      }
      if (c == '}') {
        ++i_;
        in_block = false;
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
        const bool attr = in_block && j < t_.size() && t_[j] == ':';
        emit(from, i_, attr ? Tok::Type : (in_block ? Tok::Plain : Tok::Function));
        continue;
      }
      if (c == '.' && !in_block) {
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
    while (i_ < t_.size()) {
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
        continue;
      }
      if (c == '`') {
        const size_t from = i_;
        if (peek(1) == '`' && peek(2) == '`') {
          i_ += 3;
          while (i_ < t_.size() && t_[i_] != '\n') ++i_;  // 语言名
          if (i_ < t_.size()) ++i_;
          while (i_ < t_.size()) {
            if (t_[i_] == '`' && peek(1) == '`' && peek(2) == '`') {
              i_ += 3;
              break;
            }
            if (t_[i_] == '\n') line_head_ = true;
            ++i_;
          }
          emit(from, std::min(i_, t_.size()), Tok::String);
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

  const std::string& t_;
  Lang lang_;
  std::vector<Span>& out_;
  size_t i_ = 0;
  size_t block_from_ = 0;
  size_t triple_from_ = 0;
  bool block_comment_ = false;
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

}  // namespace core
