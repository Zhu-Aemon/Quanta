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

  std::error_code ec;
  std::filesystem::directory_iterator it(to_path(node.path), ec);
  if (ec) return;  // 读不了就当空目录，右键菜单可以去别处
  const std::filesystem::directory_iterator end;

  std::vector<FsNode> dirs;
  std::vector<FsNode> files;
  for (; it != end; it.increment(ec)) {
    if (ec) break;
    const std::string name = from_path(it->path().filename());
    // 只按 kIgnoreDirs 过滤目录；.gitignore/.vscode 这类点文件照 VS Code 一样显示
    if (name.empty()) continue;
    std::error_code ec2;
    const bool is_dir = it->is_directory(ec2);
    if (ec2) continue;
    if (is_dir && kIgnoreDirs.count(name) != 0) continue;
    FsNode child;
    child.name = name;
    child.path = from_path(it->path());
    child.dir = is_dir;
    (is_dir ? dirs : files).push_back(std::move(child));
  }
  std::sort(dirs.begin(), dirs.end(), by_name);
  std::sort(files.begin(), files.end(), by_name);
  node.children.reserve(dirs.size() + files.size());
  for (FsNode& d : dirs) node.children.push_back(std::move(d));
  for (FsNode& f : files) node.children.push_back(std::move(f));
}

FsNode fs_root(const std::string& path) {
  std::error_code ec;
  std::filesystem::path p = path.empty() ? std::filesystem::current_path(ec) : to_path(path);
  if (!path.empty()) p = std::filesystem::absolute(p, ec);
  if (ec || p.empty()) p = std::filesystem::current_path(ec);
  std::error_code ec2;
  if (!std::filesystem::is_directory(p, ec2)) p = p.parent_path();
  if (p.empty() || p == p.root_path()) p = std::filesystem::current_path(ec2);

  FsNode root;
  p = p.lexically_normal();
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
