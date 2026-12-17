#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "core/file.h"

namespace core {

/// 统一文件元数据：供 Document::disk_changed、图片/大文件拦截与远端 stat 共用。
struct FileStat {
  bool exists = false;
  bool is_dir = false;
  bool is_regular = false;
  uint64_t size = 0;
  int64_t mtime_ns = 0;
};

/// 抽象文件系统：本地实现走 LocalVfs，远端 SSH 模式走 RemoteVfs。
/// core 与 ui 只通过该接口读写工程文件与目录，保证本地零延迟且远端可无缝切换。
class Vfs {
 public:
  virtual ~Vfs() = default;

  virtual bool is_remote() const = 0;
  /// 远端标识（本地为空串，远端例如 "ssh://user@host"）；用于区分工作区状态哈希键。
  virtual std::string target_label() const = 0;

  virtual FileStat stat(const std::string& path) = 0;
  virtual bool read_file(const std::string& path, std::string& out,
                         std::string* err = nullptr) = 0;
  virtual bool write_file_atomic(const std::string& path, std::string_view data,
                                 std::string* err = nullptr) = 0;
  virtual std::vector<DirEntry> list_dir(const std::string& path) = 0;

  virtual bool mkdir_p(const std::string& path) = 0;
  virtual bool remove_file(const std::string& path) = 0;
  virtual bool remove_tree(const std::string& path) = 0;
  virtual bool copy_tree(const std::string& src, const std::string& dst) = 0;
  virtual bool rename_path(const std::string& src, const std::string& dst) = 0;

  virtual std::string normalize_path(const std::string& path, const std::string& base = "") = 0;
  virtual std::string parent_path(const std::string& path) = 0;
  virtual std::string filename(const std::string& path) = 0;
  virtual std::string join_path(const std::string& a, const std::string& b) = 0;
  virtual std::string relative_path(const std::string& full, const std::string& root) = 0;
  virtual bool same_path(const std::string& a, const std::string& b) = 0;
  virtual bool path_inside(const std::string& child, const std::string& root) = 0;
  virtual std::string path_to_uri(const std::string& path) = 0;
  virtual std::string uri_to_path(const std::string& uri) = 0;
  virtual std::string home_dir() = 0;
};

/// 纯 POSIX 路径工具：Windows 客户端连远端 Linux 时不能交给 std::filesystem（否则会混入盘符与反斜杠）。
std::string posix_normalize(std::string_view path, std::string_view base = "");
std::string posix_parent(std::string_view path);
std::string posix_filename(std::string_view path);
std::string posix_join(std::string_view a, std::string_view b);
std::string posix_relative(std::string_view full, std::string_view root);
bool posix_path_inside(std::string_view child, std::string_view root);
std::string posix_path_to_uri(std::string_view path);
std::string posix_uri_to_path(std::string_view uri);

/// 本地文件系统默认实现；平台入口可注入原生 remove_tree / copy_tree（如 Win32 长路径实现）。
class LocalVfs final : public Vfs {
 public:
  void set_tree_ops(std::function<bool(const std::string&)> remove_tree_fn,
                    std::function<bool(const std::string&, const std::string&)> copy_tree_fn) {
    remove_tree_fn_ = std::move(remove_tree_fn);
    copy_tree_fn_ = std::move(copy_tree_fn);
  }

  bool is_remote() const override { return false; }
  std::string target_label() const override { return {}; }

  FileStat stat(const std::string& path) override;
  bool read_file(const std::string& path, std::string& out, std::string* err = nullptr) override;
  bool write_file_atomic(const std::string& path, std::string_view data,
                         std::string* err = nullptr) override;
  std::vector<DirEntry> list_dir(const std::string& path) override;

  bool mkdir_p(const std::string& path) override;
  bool remove_file(const std::string& path) override;
  bool remove_tree(const std::string& path) override;
  bool copy_tree(const std::string& src, const std::string& dst) override;
  bool rename_path(const std::string& src, const std::string& dst) override;

  std::string normalize_path(const std::string& path, const std::string& base = "") override;
  std::string parent_path(const std::string& path) override;
  std::string filename(const std::string& path) override;
  std::string join_path(const std::string& a, const std::string& b) override;
  std::string relative_path(const std::string& full, const std::string& root) override;
  bool same_path(const std::string& a, const std::string& b) override;
  bool path_inside(const std::string& child, const std::string& root) override;
  std::string path_to_uri(const std::string& path) override;
  std::string uri_to_path(const std::string& uri) override;
  std::string home_dir() override;

 private:
  std::function<bool(const std::string&)> remove_tree_fn_;
  std::function<bool(const std::string&, const std::string&)> copy_tree_fn_;
};

/// 进程级默认本地 VFS 实例：未显式注入远端 VFS 时，core/ui 单测与默认文档均使用它。
LocalVfs& local_vfs();

}  // namespace core
