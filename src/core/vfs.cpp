#include "core/vfs.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

#include "core/paths.h"

namespace core {

namespace {

std::vector<std::string_view> split_posix(std::string_view p) {
  std::vector<std::string_view> segs;
  size_t i = 0;
  while (i < p.size()) {
    while (i < p.size() && p[i] == '/') ++i;
    if (i >= p.size()) break;
    const size_t j = p.find('/', i);
    const std::string_view seg = j == std::string_view::npos ? p.substr(i) : p.substr(i, j - i);
    if (seg == "..") {
      if (!segs.empty()) segs.pop_back();
    } else if (seg != ".") {
      segs.push_back(seg);
    }
    if (j == std::string_view::npos) break;
    i = j + 1;
  }
  return segs;
}

int hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

std::string percent_encode_uri_path(std::string_view path, bool keep_colon = false) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(path.size() + 8);
  for (unsigned char c : path) {
    const bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                      (c >= '0' && c <= '9') || c == '/' || c == '-' || c == '_' ||
                      c == '.' || c == '~' || (keep_colon && c == ':');
    if (safe) {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[(c >> 4) & 0x0F]);
      out.push_back(kHex[c & 0x0F]);
    }
  }
  return out;
}

std::string percent_decode_uri_path(std::string_view uri_path) {
  std::string out;
  out.reserve(uri_path.size());
  for (size_t i = 0; i < uri_path.size(); ++i) {
    if (uri_path[i] == '%' && i + 2 < uri_path.size()) {
      const int hi = hex_val(uri_path[i + 1]);
      const int lo = hex_val(uri_path[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    out.push_back(uri_path[i]);
  }
  return out;
}

}  // namespace

std::string posix_normalize(std::string_view path, std::string_view base) {
  std::string combined;
  if (path.empty()) {
    combined = base.empty() ? "/" : std::string(base);
  } else if (path.front() == '/') {
    combined = std::string(path);
  } else if (!base.empty()) {
    combined = posix_join(base, path);
  } else {
    combined = std::string(path);
  }
  const bool abs = !combined.empty() && combined.front() == '/';
  const auto segs = split_posix(combined);
  if (abs) {
    std::string out = "/";
    for (size_t i = 0; i < segs.size(); ++i) {
      if (i > 0) out.push_back('/');
      out.append(segs[i]);
    }
    return out;
  }
  std::string out;
  for (size_t i = 0; i < segs.size(); ++i) {
    if (i > 0) out.push_back('/');
    out.append(segs[i]);
  }
  return out.empty() ? "." : out;
}

std::string posix_parent(std::string_view path) {
  const std::string norm = posix_normalize(path);
  if (norm == "/") return "/";
  const size_t slash = norm.rfind('/');
  if (slash == std::string::npos) return ".";
  if (slash == 0) return "/";
  return norm.substr(0, slash);
}

std::string posix_filename(std::string_view path) {
  const std::string norm = posix_normalize(path);
  if (norm == "/") return "/";
  const size_t slash = norm.rfind('/');
  return slash == std::string::npos ? norm : norm.substr(slash + 1);
}

std::string posix_join(std::string_view a, std::string_view b) {
  if (b.empty()) return std::string(a);
  if (b.front() == '/') return posix_normalize(b);
  if (a.empty()) return std::string(b);
  std::string out(a);
  if (out.back() != '/') out.push_back('/');
  out.append(b);
  return posix_normalize(out);
}

std::string posix_relative(std::string_view full, std::string_view root) {
  const std::string nf = posix_normalize(full);
  const std::string nr = posix_normalize(root);
  if (nf == nr) return ".";
  if (nr == "/" && !nf.empty() && nf.front() == '/') return nf.substr(1);
  if (nf.size() > nr.size() && nf.compare(0, nr.size(), nr) == 0 && nf[nr.size()] == '/')
    return nf.substr(nr.size() + 1);
  return nf;
}

bool posix_path_inside(std::string_view child, std::string_view root) {
  const std::string nc = posix_normalize(child);
  const std::string nr = posix_normalize(root);
  if (nc.empty() || nr.empty()) return false;
  if (nc == nr) return true;
  if (nr == "/") return nc.front() == '/';
  return nc.size() > nr.size() && nc.compare(0, nr.size(), nr) == 0 && nc[nr.size()] == '/';
}

std::string posix_path_to_uri(std::string_view path) {
  const std::string norm = posix_normalize(path);
  if (norm.empty() || norm.front() != '/') return {};
  return "file://" + percent_encode_uri_path(norm);
}

std::string posix_uri_to_path(std::string_view uri) {
  if (uri.rfind("file://", 0) != 0) return {};
  std::string_view rest = uri.substr(7);
  if (rest.rfind("localhost/", 0) == 0) rest = rest.substr(9);
  if (rest.empty() || rest.front() != '/') return {};
  return posix_normalize(percent_decode_uri_path(rest));
}

FileStat LocalVfs::stat(const std::string& path) {
  FileStat st;
  if (path.empty()) return st;
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path io = io_path(path);
  const fs::file_status s = fs::status(io, ec);
  if (ec || !fs::exists(s)) return st;
  st.exists = true;
  st.is_dir = fs::is_directory(s);
  st.is_regular = fs::is_regular_file(s);
  if (st.is_regular) {
    const uint64_t sz = fs::file_size(io, ec);
    if (!ec) st.size = sz;
  }
  const auto mt = fs::last_write_time(io, ec);
  if (!ec) {
    st.mtime_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(mt.time_since_epoch()).count();
  }
  return st;
}

bool LocalVfs::read_file(const std::string& path, std::string& out, std::string* err) {
  std::ifstream in(io_path(path), std::ios::binary);
  if (!in) {
    if (err) *err = "打不开文件: " + path;
    return false;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  out = ss.str();
  return true;
}

bool LocalVfs::write_file_atomic(const std::string& path, std::string_view data, std::string* err) {
  if (!write_all(path, std::string(data))) {
    if (err) *err = "写入文件失败: " + path;
    return false;
  }
  return true;
}

std::vector<DirEntry> LocalVfs::list_dir(const std::string& path) { return core::list_dir(path); }

bool LocalVfs::mkdir_p(const std::string& path) {
  if (path.empty()) return false;
  std::error_code ec;
  std::filesystem::create_directories(io_path(path), ec);
  return !ec;
}

bool LocalVfs::remove_file(const std::string& path) {
  if (path.empty()) return false;
  std::error_code ec;
  return std::filesystem::remove(io_path(path), ec) && !ec;
}

bool LocalVfs::remove_tree(const std::string& path) {
  if (path.empty()) return false;
  if (remove_tree_fn_) return remove_tree_fn_(path);
  std::error_code ec;
  std::filesystem::remove_all(io_path(path), ec);
  return !ec;
}

bool LocalVfs::copy_tree(const std::string& src, const std::string& dst) {
  if (src.empty() || dst.empty()) return false;
  if (copy_tree_fn_) return copy_tree_fn_(src, dst);
  std::error_code ec;
  std::filesystem::copy(io_path(src), io_path(dst),
                        std::filesystem::copy_options::recursive |
                            std::filesystem::copy_options::overwrite_existing,
                        ec);
  return !ec;
}

bool LocalVfs::rename_path(const std::string& src, const std::string& dst) {
  if (src.empty() || dst.empty()) return false;
  std::error_code ec;
  std::filesystem::rename(io_path(src), io_path(dst), ec);
  return !ec;
}

std::string LocalVfs::normalize_path(const std::string& path, const std::string& base) {
  if (path.empty() && base.empty()) return {};
  std::error_code ec;
  std::filesystem::path p = to_path(path.empty() ? base : path);
  if (!p.is_absolute() && !base.empty()) p = to_path(base) / p;
  if (!p.is_absolute()) p = std::filesystem::absolute(p, ec);
  if (ec || p.empty()) return path;
  return from_path(p.lexically_normal());
}

std::string LocalVfs::parent_path(const std::string& path) {
  if (path.empty()) return {};
  return from_path(to_path(path).parent_path());
}

std::string LocalVfs::filename(const std::string& path) {
  if (path.empty()) return {};
  return from_path(to_path(path).filename());
}

std::string LocalVfs::join_path(const std::string& a, const std::string& b) {
  return core::join_path(a, b);
}

std::string LocalVfs::relative_path(const std::string& full, const std::string& root) {
  if (full.empty() || root.empty()) return full;
  std::error_code ec;
  const std::string rel = from_path(std::filesystem::relative(to_path(full), to_path(root), ec));
  return (!ec && !rel.empty()) ? rel : full;
}

bool LocalVfs::same_path(const std::string& a, const std::string& b) {
  if (a.empty() || b.empty()) return false;
  std::error_code ec;
  const std::string fa = normalize_path(a);
  const std::string fb = normalize_path(b);
  if (fa == fb) return true;
  return std::filesystem::equivalent(io_path(fa), io_path(fb), ec) && !ec;
}

bool LocalVfs::path_inside(const std::string& child, const std::string& root) {
  if (child.empty() || root.empty()) return false;
  const std::filesystem::path nc = to_path(normalize_path(child));
  const std::filesystem::path nr = to_path(normalize_path(root));
  auto ci = nc.begin();
  auto ri = nr.begin();
  for (; ri != nr.end(); ++ri, ++ci) {
    if (ri->empty() || *ri == ".") continue;
    while (ci != nc.end() && (ci->empty() || *ci == ".")) ++ci;
    if (ci == nc.end()) return false;
#ifdef _WIN32
    std::wstring a = ci->native();
    std::wstring b = ri->native();
    for (wchar_t& ch : a) ch = static_cast<wchar_t>(std::towlower(ch));
    for (wchar_t& ch : b) ch = static_cast<wchar_t>(std::towlower(ch));
    if (a != b) return false;
#else
    if (*ci != *ri) return false;
#endif
  }
  return true;
}

std::string LocalVfs::path_to_uri(const std::string& path) {
  if (!path.empty() && path.front() == '/')
    return "file://" + percent_encode_uri_path(path, true);
  std::filesystem::path abs(path);
  if (abs.is_relative()) {
    std::error_code ec;
    abs = std::filesystem::current_path(ec) / abs;
  }
  std::string text = abs.generic_string();
  if (!text.empty() && text[0] != '/') text.insert(text.begin(), '/');
  return "file://" + percent_encode_uri_path(text, true);
}

std::string LocalVfs::uri_to_path(const std::string& uri) {
  const std::string prefix = "file://";
  if (uri.rfind(prefix, 0) != 0) return uri;
  std::string path = percent_decode_uri_path(uri.substr(prefix.size()));
#ifdef _WIN32
  if (path.size() >= 3 && path[0] == '/' && std::isalpha(static_cast<unsigned char>(path[1])) != 0 &&
      path[2] == ':')
    path.erase(path.begin());
#endif
  return path;
}

std::string LocalVfs::home_dir() {
#ifdef _WIN32
  if (const char* up = std::getenv("USERPROFILE"); up && *up) return up;
#else
  if (const char* home = std::getenv("HOME"); home && *home) return home;
#endif
  std::error_code ec;
  return from_path(std::filesystem::current_path(ec));
}

LocalVfs& local_vfs() {
  static LocalVfs instance;
  return instance;
}

}  // namespace core
