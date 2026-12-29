#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace core {

struct FileStat;
class Vfs;

/// 一次批量替换中的一个非重叠区间 [begin, end) → text。
/// 用于「全部替换」和多光标：只重建一次行索引，也只占一步撤销。
struct Edit {
  size_t begin = 0;
  size_t end = 0;
  std::string text;
};

/// 最近一次单区间修改（供增量高亮/增量深度使用；批量编辑视为无效）。
struct Change {
  size_t pos = 0;
  size_t removed = 0;
  size_t inserted = 0;
  unsigned version = 0;
  bool valid = false;
};

class Vfs;

/// 一个打开的文件：整块 UTF-8 缓冲 + 行首索引。
/// 编辑是一次 O(n) 的重建行索引，对几十万字符的源码足够；
/// 撤销用整块快照，不做增量日志（M0 阶段够用）。
class Document {
 public:
  Document() { record_saved_baseline(); }
  static Document open(const std::string& path, Vfs* vfs = nullptr);
  /// 用后台线程已拉回的原始字节直接构造文档（零阻塞 RPC）。
  static Document from_bytes(const std::string& path, Vfs* vfs, std::string raw,
                             int64_t remote_mtime_ns = 0);
  static Document blank();

  void set_vfs(Vfs* vfs) { vfs_ = vfs; }
  Vfs* vfs() const { return vfs_; }

  const std::string& text() const { return text_; }
  const std::string& path() const { return path_; }
  /// 图片预览这类「有路径但没有文本」的标签用它挂名字。
  void set_path(std::string path) {
    path_ = std::move(path);
    utf8_bom_ = false;
    saved_bom_ = false;
  }
  /// 本地历史目录：每次保存前把磁盘上的旧版本复制进去（由 Workspace 按文件分配）。
  void set_history_dir(std::string dir) { history_dir_ = std::move(dir); }
  /// 只读文档（图片预览）：save 直接跳过，免得把二进制文件清空。
  bool read_only() const { return read_only_; }
  void set_read_only(bool v) { read_only_ = v; }
  std::string name() const;
  bool dirty() const { return dirty_; }
  /// 文本编码名（"UTF-8" / "GBK"），由 set_encoding 切换；切换会按新编码重读磁盘。
  const std::string& encoding() const { return encoding_; }
  bool has_utf8_bom() const { return utf8_bom_; }
  void set_utf8_bom(bool value) {
    if (utf8_bom_ == value) return;
    utf8_bom_ = value;
    update_dirty();
    ++version_;
  }
  void set_encoding(std::string enc);
  /// 由 platform 注入的转换器：enc + 数据 + 方向（true=转成 UTF-8），失败返回空串。
  /// core 里不直接调 iconv，Windows 上换成 MultiByteToWideChar 即可。
  using Codec =
      std::function<std::string(const std::string& enc, const std::string& data, bool to_utf8)>;
  static void set_codec(Codec c) { codec_ = std::move(c); }
  /// 故障测试只替换临时文件的底层写入，正式文件替换事务仍走生产逻辑。
  using Writer = std::function<void(const std::string& path, const std::string& bytes)>;
  static void set_writer(Writer writer);
  /// 平台可注入同卷系统替换；未注入时使用标准 rename 与备份回滚。
  using Replacer = std::function<void(const std::string& temp, const std::string& target)>;
  static void set_replacer(Replacer replacer);
  /// 落盘后的持久化钩子（fsync / FlushFileBuffers）；由平台入口注入。
  using Syncer = std::function<void(const std::string& path)>;
  static void set_syncer(Syncer syncer);
  /// 行尾风格："\n"（LF）或 "\r\n"（CRLF）。内部一律按 "\n" 存，落盘时再还原。
  const std::string& eol() const { return eol_; }
  void set_eol(std::string eol);
  unsigned version() const { return version_; }
  /// 最近一次修改（批量编辑/撤销/重载后 valid=false）。
  Change last_change() const { return last_change_; }
  /// 撤销历史中的稳定状态编号；视图可据此保存和恢复光标。
  uint64_t state_id() const { return current_state_; }
  int line_count() const { return static_cast<int>(lines_.size()); }

  size_t line_begin(int row) const;
  size_t line_end(int row) const;  // 不含 '\n' 与 '\r'
  int row_of(size_t offset) const;
  size_t offset(int row, size_t col) const;

  void insert(size_t offset, std::string_view s);
  void erase(size_t offset, size_t len);
  /// 用 with 替换 [begin, end)，只占一步撤销。
  void splice(size_t begin, size_t end, std::string_view with);
  /// 一次性应用多个互不重叠的编辑：单次重建行索引、单步撤销。
  /// 有重叠/越界时返回 false 且不改动文档。
  bool apply_edits(std::vector<Edit> edits);
  void save();
  void save_as(const std::string& path);  // 另存：先写新路径，成功后才改 path_
  /// 磁盘上的文件被别人改过了吗（用来在编辑器里自动重载）。
  bool disk_changed() const;
  /// 使用预先查好的 stat 结果判断磁盘变化（避免在远端主线程同步发 RPC）。
  bool disk_changed(const FileStat& st) const;
  /// 已打开的文件是否被外部删除；删除时保留内存内容，由用户决定是否重建。
  bool disk_missing() const;
  /// 使用预先查好的 stat 结果判断磁盘删除（避免在远端主线程同步发 RPC）。
  bool disk_missing(const FileStat& st) const;
  /// 丢掉内存里的内容，按磁盘当前文本重来；撤销栈和脏标记一并清掉。
  void reload();

  bool undo();
  bool redo();
  /// 光标移动/其它操作调用：结束当前连续输入，下一次输入单独占一步撤销。
  void end_undo_group();
  /// 多光标一次编辑包成一个事务：只落一个撤销快照。
  /// coalesce_typing=true 时，连续多光标输入共用同一个输入组。
  void begin_edit_group(bool coalesce_typing = false);
  void end_edit_group();

 private:
  void rebuild_lines();
  /// 在文本替换前按旧行索引更新受影响区间，避免每个字符都全文扫描。
  void update_lines(size_t begin, size_t end, std::string_view with);
  /// 落盘用的文本：把 "\n" 按当前 eol() 展开。
  std::string disk_text() const;
  /// 保存前落一份旧内容到历史目录。
  void snapshot();
  std::string encode_bytes(std::string bytes) const;
  void checkpoint();
  /// 编辑组内第一次真实修改时补落快照（begin_edit_group 不再立即 checkpoint）。
  void group_checkpoint_if_needed();
  void mark_changed();
  void reset_history();
  void record_saved_baseline();
  void update_dirty();

  std::string text_;
  std::string path_;
  std::string eol_ = "\n";
  std::string saved_eol_ = "\n";
  std::vector<size_t> lines_{0};
  std::vector<std::string> undo_;
  std::vector<std::string> redo_;
  std::vector<uint64_t> undo_states_;
  std::vector<uint64_t> redo_states_;
  uint64_t current_state_ = 0;
  uint64_t saved_state_ = 0;
  uint64_t next_state_ = 1;
  uint64_t saved_hash_lo_ = 0;
  uint64_t saved_hash_hi_ = 0;
  size_t saved_size_ = 0;
  bool dirty_ = false;
  bool read_only_ = false;
  bool utf8_bom_ = false;
  bool saved_bom_ = false;
  std::string encoding_ = "UTF-8";
  std::string saved_encoding_ = "UTF-8";
  static Codec codec_;
  Vfs* vfs_ = nullptr;
  std::string history_dir_;
  std::filesystem::file_time_type mtime_{};
  int64_t remote_mtime_ns_ = 0;
  unsigned version_ = 0;
  Change last_change_;
  bool typing_group_ = false;
  size_t typing_end_ = 0;
  std::chrono::steady_clock::time_point typing_at_{};
  bool erase_group_ = false;
  size_t erase_next_ = 0;
  std::chrono::steady_clock::time_point erase_at_{};
  int edit_group_depth_ = 0;
  bool edit_group_typing_ = false;
  /// 编辑组里是否已经有真实修改；空组不能落撤销快照，否则 Ctrl+Z 会「按了没反应」。
  bool edit_group_dirty_ = false;
  /// 组的快照延迟到第一次真实修改时才落，避免空操作清掉重做栈。
  bool edit_group_needs_checkpoint_ = false;
};

}  // namespace core
