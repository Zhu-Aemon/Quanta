#include "core/fs_tree.h"

#include "core/file.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string_view>
#include <system_error>
#include <unordered_set>

namespace core {

namespace {

std::string lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool by_name(const FsNode& a, const FsNode& b) { return lower(a.name) < lower(b.name); }

/// 依赖和缓存目录：展开一次能上千个文件，默认不展示。
const std::unordered_set<std::string_view> kIgnoreDirs{
    "node_modules", "__pycache__", "dist", "venv", "target", ".git", ".svn", ".hg",
};

}  // namespace

void fs_load(FsNode& node) {
  if (!node.dir || node.loaded) return;
  node.loaded = true;

  std::vector<FsNode> dirs;
  std::vector<FsNode> files;
  // 目录枚举由平台注入（Windows 用 FindFirstFileW，\\?\ 长路径也能读）；
  // 不再用 std::filesystem::directory_iterator——libstdc++ 对 \\?\ 路径会返回错误内容。
  for (const DirEntry& entry : list_dir(node.path)) {
    const std::string& name = entry.name;
    // 只按 kIgnoreDirs 过滤目录；.gitignore/.vscode 这类点文件照 VS Code 一样显示
    if (name.empty()) continue;
    if (entry.dir && kIgnoreDirs.count(name) != 0) continue;
    FsNode child;
    child.name = name;
    child.path = from_path(to_path(node.path) / to_path(name));
    child.dir = entry.dir;
    (entry.dir ? dirs : files).push_back(std::move(child));
  }
  std::sort(dirs.begin(), dirs.end(), by_name);
  std::sort(files.begin(), files.end(), by_name);
  node.children.reserve(dirs.size() + files.size());
  for (FsNode& d : dirs) node.children.push_back(std::move(d));
  for (FsNode& f : files) node.children.push_back(std::move(f));
}

FsNode fs_root(const std::string& path) {
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path p = path.empty() ? fs::current_path(ec) : fs::absolute(to_path(path), ec);
  if (ec || p.empty()) p = fs::current_path(ec);
  p = p.lexically_normal();
  std::error_code dir_ec;
  if (!fs::is_directory(io_path(from_path(p)), dir_ec)) p = p.parent_path();
  if (p.empty() || p == p.root_path()) p = fs::current_path(ec);

  FsNode root;
  if (p.filename().empty() && p != p.root_path()) p = p.parent_path();
  root.path = from_path(p);
  root.name = from_path(p.filename());
  if (root.name.empty()) root.name = root.path;
  root.dir = true;
  root.expanded = true;
  fs_load(root);
  return root;
}

}  // namespace core
