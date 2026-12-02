#include "core/highlight.h"

#include <algorithm>
#include <cctype>
#include <string_view>
#include <unordered_set>

namespace core {
namespace {

bool ident_start(unsigned char c) { return std::isalpha(c) != 0 || c == '_' || c >= 0x80; }
bool ident_char(unsigned char c) { return std::isalnum(c) != 0 || c == '_' || c >= 0x80; }

const std::unordered_set<std::string_view> kCppKeywords{
    "alignas", "alignof", "asm", "auto", "break", "case", "catch", "class", "concept", "const",
    "consteval", "constexpr", "constinit", "const_cast", "continue", "co_await", "co_return",
    "co_yield", "decltype", "default", "delete", "do", "dynamic_cast", "else", "enum", "explicit",
    "export", "extern", "final", "for", "friend", "goto", "if", "inline", "mutable", "namespace",
    "new", "noexcept", "operator", "override", "private", "protected", "public", "register",
    "reinterpret_cast", "requires", "return", "sizeof", "static", "static_assert", "static_cast",
    "struct", "switch", "template", "this", "thread_local", "throw", "try", "typedef", "typeid",
    "typename", "union", "using", "virtual", "volatile", "while",
    "and", "or", "not", "xor", "true", "false", "nullptr",
};

const std::unordered_set<std::string_view> kCppTypes{
    "bool", "char", "char8_t", "char16_t", "char32_t", "double", "float", "int", "long", "short",
    "signed", "unsigned", "void", "wchar_t", "size_t", "ssize_t", "int8_t", "int16_t", "int32_t",
    "int64_t", "uint8_t", "uint16_t", "uint32_t", "uint64_t", "std", "string", "string_view",
    "vector", "map", "unordered_map", "set", "unordered_set", "array", "optional", "variant",
    "pair", "tuple", "unique_ptr", "shared_ptr", "span", "byte", "ptrdiff_t", "FILE",
};

const std::unordered_set<std::string_view> kPyKeywords{
    "and", "as", "assert", "async", "await", "break", "class", "continue", "def", "del", "elif",
    "else", "except", "False", "finally", "for", "from", "global", "if", "import", "in", "is",
    "lambda", "None", "nonlocal", "not", "or", "pass", "raise", "return", "True", "try", "while",
    "with", "yield", "match", "case", "self", "cls",
};

bool is_number_start(const std::string& t, size_t i) {
  unsigned char c = static_cast<unsigned char>(t[i]);
  if (std::isdigit(c) != 0) return true;
  return c == '.' && i + 1 < t.size() && std::isdigit(static_cast<unsigned char>(t[i + 1])) != 0;
}

/// 一次从上到下扫完整个缓冲，产出行内片段（绝对偏移）。
class Scanner {
 public:
  Scanner(const std::string& text, Lang lang, std::vector<Span>& out)
      : t_(text), lang_(lang), out_(out) {}

  void run() {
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
      } else if (c == '/' && peek(1) == '/' && lang_ == Lang::Cpp) {
        line_comment();
      } else if (c == '/' && peek(1) == '*' && lang_ == Lang::Cpp) {
        block_from_ = i_;
        i_ += 2;
        block_comment_ = true;
      } else if (c == '#' && lang_ == Lang::Python) {
        line_comment();
      } else if (c == '#' && lang_ == Lang::Cpp && line_head_) {
        preprocessor();
      } else if (c == '"' || c == '\'') {
        string_literal(c);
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

 private:
  char peek(size_t ahead) const {
    return i_ + ahead < t_.size() ? t_[i_ + ahead] : '\0';
  }

  void emit(size_t begin, size_t end, Tok tok) {
    if (end > begin) out_.push_back(Span{begin, end, tok});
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
    if (lang_ == Lang::Python && peek(1) == quote && peek(2) == quote) {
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

  void number() {
    const size_t from = i_;
    while (i_ < t_.size()) {
      unsigned char c = static_cast<unsigned char>(t_[i_]);
      if (std::isalnum(c) != 0 || c == '.' || c == '_' || c == '\'') {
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
    if (lang_ == Lang::Cpp) {
      if (kCppKeywords.count(word)) {
        tok = Tok::Keyword;
      } else if (kCppTypes.count(word)) {
        tok = Tok::Type;
      }
    } else if (lang_ == Lang::Python) {
      if (kPyKeywords.count(word)) tok = Tok::Keyword;
    }
    if (tok == Tok::Plain) {
      size_t j = i_;
      while (j < t_.size() && (t_[j] == ' ' || t_[j] == '\t')) ++j;
      if (j < t_.size() && t_[j] == '(') tok = Tok::Function;
    }
    if (tok != Tok::Plain) emit(from, i_, tok);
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

Lang lang_of(const std::string& path) {
  auto ends = [&path](const char* suffix) {
    const size_t n = std::char_traits<char>::length(suffix);
    return path.size() >= n && path.compare(path.size() - n, n, suffix) == 0;
  };
  if (ends(".py") || ends(".pyi")) return Lang::Python;
  if (ends(".c") || ends(".cc") || ends(".cpp") || ends(".cxx") || ends(".h") || ends(".hh") ||
      ends(".hpp") || ends(".hxx") || ends(".inl") || ends(".ipp"))
    return Lang::Cpp;
  return Lang::Plain;
}

void highlight(const std::string& text, Lang lang, std::vector<Span>& out) {
  out.clear();
  if (lang == Lang::Plain) return;
  Scanner(text, lang, out).run();
}

}  // namespace core
