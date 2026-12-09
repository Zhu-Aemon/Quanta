#include "core/header_switch.h"

#include <cctype>
#include <filesystem>
#include <iterator>
#include <system_error>

#include "core/file.h"

namespace core {
namespace {

bool is_source_ext(const std::string& ext) {
  return ext == ".c" || ext == ".cc" || ext == ".cpp" || ext == ".cxx";
}

bool is_header_ext(const std::string& ext) {
  return ext == ".h" || ext == ".hpp" || ext == ".hh" || ext == ".hxx";
}

}  // namespace

std::vector<std::string> switch_header_candidates(const std::string& path) {
  std::vector<std::string> out;
  if (path.empty()) return out;
  std::string ext = from_path(to_path(path).extension());
  for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  const bool from_source = is_source_ext(ext);
  const bool from_header = is_header_ext(ext);
  if (!from_source && !from_header) return out;
  // 顺序按常见程度排：头文件先 .h 后 .hpp，源文件先 .cpp 后 .cc/.cxx/.c。
  static const char* kHeaders[] = {".h", ".hpp", ".hh", ".hxx"};
  static const char* kSources[] = {".cpp", ".cc", ".cxx", ".c"};
  const char* const* target = from_source ? kHeaders : kSources;
  const size_t count = from_source ? std::size(kHeaders) : std::size(kSources);
  const std::filesystem::path base = to_path(path);
  for (size_t i = 0; i < count; ++i) {
    std::filesystem::path candidate = base;
    candidate.replace_extension(target[i]);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(candidate, ec) || ec) continue;
    out.push_back(from_path(candidate));
  }
  return out;
}

}  // namespace core
