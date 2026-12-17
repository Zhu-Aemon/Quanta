#include "core/fs_tree.h"

#include "core/file.h"
#include "core/vfs.h"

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

void fs_load_entries(FsNode& node, const std::vector<DirEntry>& entries, Vfs* vfs) {
  if (!node.dir || node.loaded) return;
  node.loaded = true;

  Vfs& v = vfs ? *vfs : local_vfs();
  std::vector<FsNode> dirs;
  std::vector<FsNode> files;
  for (const DirEntry& entry : entries) {
    const std::string& name = entry.name;
    // 只按 kIgnoreDirs 过滤目录；.gitignore/.vscode 这类点文件照 VS Code 一样显示
    if (name.empty()) continue;
    if (entry.dir && kIgnoreDirs.count(name) != 0) continue;
    FsNode child;
    child.name = name;
    child.path = v.join_path(node.path, name);
    child.dir = entry.dir;
    (entry.dir ? dirs : files).push_back(std::move(child));
  }
  std::sort(dirs.begin(), dirs.end(), by_name);
  std::sort(files.begin(), files.end(), by_name);
  node.children.reserve(dirs.size() + files.size());
  for (FsNode& d : dirs) node.children.push_back(std::move(d));
  for (FsNode& f : files) node.children.push_back(std::move(f));
}

void fs_load(FsNode& node, Vfs* vfs) {
  if (!node.dir || node.loaded) return;
  Vfs& v = vfs ? *vfs : local_vfs();
  // 目录枚举统一走 Vfs（本地走平台注入枚举器以支持 \\?\ 长路径，远端走 SSH agent）。
  fs_load_entries(node, v.list_dir(node.path), vfs);
}

FsNode fs_root(const std::string& path, Vfs* vfs) {
  if (vfs && vfs->is_remote()) {
    std::string p = path.empty() ? vfs->home_dir() : vfs->normalize_path(path, vfs->home_dir());
    if (p.empty()) p = "/";
    const FileStat st = vfs->stat(p);
    if (st.exists && !st.is_dir) p = vfs->parent_path(p);
    if (p.empty()) p = "/";
    FsNode root;
    root.path = p;
    root.name = vfs->filename(p);
    if (root.name.empty()) root.name = root.path;
    root.dir = true;
    root.expanded = true;
    fs_load(root, vfs);
    return root;
  }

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
  fs_load(root, vfs);
  return root;
}

}  // namespace core
