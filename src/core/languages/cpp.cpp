#include "core/languages/builtin.h"

namespace core {
namespace {
const std::unordered_set<std::string_view> kKeywords{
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
const std::unordered_set<std::string_view> kTypes{
    "bool", "char", "char8_t", "char16_t", "char32_t", "double", "float", "int", "long", "short",
    "signed", "unsigned", "void", "wchar_t", "size_t", "ssize_t", "int8_t", "int16_t", "int32_t",
    "int64_t", "uint8_t", "uint16_t", "uint32_t", "uint64_t", "std", "string", "string_view",
    "vector", "map", "unordered_map", "set", "unordered_set", "array", "optional", "variant",
    "pair", "tuple", "unique_ptr", "shared_ptr", "span", "byte", "ptrdiff_t", "FILE",
};
}  // namespace

const LanguageDef& cpp_language() {
  static const LanguageDef d{Lang::Cpp,
                             "C++",
                             {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inl", ".ipp"},
                             {},
                             &kKeywords,
                             &kTypes};
  return d;
}

}  // namespace core
