#include "core/document.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>

#include "core/file.h"
#include "core/vfs.h"

namespace core {

namespace {
constexpr size_t kUndoLimit = 200;
/// 撤销栈总字节上限：内存换安全，但不允许一个超大文件把内存吃穿。
constexpr size_t kUndoBytes = 32u * 1024u * 1024u;
constexpr size_t kHistoryLimit = 20;

std::string read_file(const std::string& path) {
  std::ifstream in(io_path(path), std::ios::binary);
  if (!in) throw std::runtime_error("打不开文件: " + path);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

std::filesystem::file_time_type mtime_of(const std::string& path) {
  std::error_code ec;
  return std::filesystem::last_write_time(io_path(path), ec);
}

Document::Writer g_writer;
Document::Replacer g_replacer;
Document::Syncer g_syncer;

void write_direct(const std::string& path, const std::string& text) {
  std::ofstream out(io_path(path), std::ios::binary | std::ios::trunc);
  if (!out) throw std::runtime_error("写不了文件: " + path);
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
  out.flush();
  if (!out) throw std::runtime_error("写入失败: " + path);
}

std::string sidecar_path(const std::string& path, const char* kind) {
  static std::atomic<uint64_t> sequence{0};
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  return path + ".quanta-" + kind + "-" + std::to_string(stamp) + "-" +
         std::to_string(++sequence) + ".tmp";
}

void commit_file(const std::string& temp, const std::string& path) {
  namespace fs = std::filesystem;
  if (g_replacer) {
    g_replacer(temp, path);
    return;
  }
  std::error_code ec;
  fs::rename(io_path(temp), io_path(path), ec);
  if (!ec) return;
  if (!fs::exists(io_path(path))) throw std::runtime_error("替换文件失败: " + path);

  // Windows 的标准 rename 不覆盖已有文件；备份回滚也比截断正式文件安全。
  const std::string backup = sidecar_path(path, "backup");
  fs::rename(io_path(path), io_path(backup), ec);
  if (ec) throw std::runtime_error("备份原文件失败: " + path);
  fs::rename(io_path(temp), io_path(path), ec);
  if (!ec) {
    fs::remove(io_path(backup), ec);
    return;
  }
  std::error_code restore_ec;
  fs::rename(io_path(backup), io_path(path), restore_ec);
  if (restore_ec)
    throw std::runtime_error("替换失败，原文件备份保留在: " + backup);
  throw std::runtime_error("替换文件失败，已恢复原文件: " + path);
}

void write_file(const std::string& path, const std::string& text) {
  namespace fs = std::filesystem;
  std::error_code ec;
  const bool exists = fs::exists(io_path(path), ec);
  if (ec) throw std::runtime_error("检查文件失败: " + path);
  fs::perms permissions = fs::perms::unknown;
  if (exists) {
    permissions = fs::status(io_path(path), ec).permissions();
    if (ec) throw std::runtime_error("读取文件权限失败: " + path);
    const fs::perms writable = fs::perms::owner_write | fs::perms::group_write |
                               fs::perms::others_write;
    if ((permissions & writable) == fs::perms::none)
      throw std::runtime_error("文件只读: " + path);
  }

  // 目标是符号链接时写到真实文件：直接 rename 会把链接本身换成普通文件，破坏用户目录结构。
  std::string target = path;
  if (exists) {
    std::error_code link_ec;
    if (fs::is_symlink(io_path(path), link_ec) && !link_ec) {
      const auto resolved = fs::canonical(io_path(path), link_ec);
      if (!link_ec) target = from_path(resolved);
    }
  }

  const std::string temp = sidecar_path(target, "write");
  try {
    if (g_writer)
      g_writer(temp, text);
    else
      write_direct(temp, text);
    // 写入被截断/磁盘满时 ofstream 不一定报错：提交前核对实际长度。
    const auto written = fs::file_size(io_path(temp), ec);
    if (ec || written != text.size())
      throw std::runtime_error("写入长度不一致，已放弃保存: " + path);
    if (g_syncer) g_syncer(temp);
    if (exists) {
      fs::permissions(io_path(temp), permissions, fs::perm_options::replace, ec);
      if (ec) throw std::runtime_error("保留文件权限失败: " + path);
    }
    commit_file(temp, target);
  } catch (...) {
    fs::remove(io_path(temp), ec);
    throw;
  }
}
/// 是不是合法的 UTF-8（只看结构，不解码码点）。
bool utf8_valid(const std::string& bytes) {
  size_t i = 0;
  while (i < bytes.size()) {
    const unsigned char c = static_cast<unsigned char>(bytes[i]);
    if (c < 0x80) {
      ++i;
      continue;
    }
    int need = 0;
    if ((c & 0xE0) == 0xC0) need = 1;
    else if ((c & 0xF0) == 0xE0) need = 2;
    else if ((c & 0xF8) == 0xF0) need = 3;
    else return false;
    if (i + static_cast<size_t>(need) >= bytes.size()) return false;
    for (int k = 1; k <= need; ++k)
      if ((static_cast<unsigned char>(bytes[i + static_cast<size_t>(k)]) & 0xC0) != 0x80) return false;
    i += static_cast<size_t>(need) + 1;
  }
  return true;
}

/// 把非法 UTF-8 字节换成 U+FFFD：按错编码打开的文件不能把渲染层喂崩。
std::string sanitize_utf8(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  size_t i = 0;
  while (i < in.size()) {
    const unsigned char c = static_cast<unsigned char>(in[i]);
    size_t need = 4;
    if (c < 0x80) need = 0;
    else if ((c & 0xE0) == 0xC0) need = 1;
    else if ((c & 0xF0) == 0xE0) need = 2;
    else if ((c & 0xF8) == 0xF0) need = 3;
    bool ok = need <= 3 && i + need < in.size();
    for (size_t k = 1; ok && k <= need; ++k)
      if ((static_cast<unsigned char>(in[i + k]) & 0xC0) != 0x80) ok = false;
    if (ok) {
      out.append(in, i, need + 1);
      i += need + 1;
    } else {
      out += "\xEF\xBF\xBD";
      ++i;
    }
  }
  return out;
}

std::string normalize_eol(std::string text, std::string& eol) {
  eol = text.find("\r\n") != std::string::npos ? "\r\n" : "\n";
  if (eol != "\r\n") return text;
  std::string norm;
  norm.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') continue;
    norm.push_back(text[i]);
  }
  return norm;
}

std::string strip_utf8_bom(std::string text, bool& has_bom) {
  constexpr std::string_view bom = "\xEF\xBB\xBF";
  has_bom = text.starts_with(bom);
  if (has_bom) text.erase(0, bom.size());
  return text;
}

/// 含 NUL 或大量控制字符的按二进制处理，不猜编码（二进制被误判成 GBK 后保存会毁文件）。
bool looks_binary(std::string_view bytes) {
  if (bytes.find('\0') != std::string_view::npos) return true;
  size_t control = 0;
  for (const char raw : bytes) {
    const unsigned char c = static_cast<unsigned char>(raw);
    if (c < 0x09 || (c > 0x0D && c < 0x20)) ++control;
  }
  return !bytes.empty() && control * 100 > bytes.size();
}

/// 128 位非加密双通道哈希：用来判断用户手动改回原样时是否已与磁盘基线一致，
/// 不必为大文件在内存里长期保留第二份完整文本。
std::pair<uint64_t, uint64_t> hash128(std::string_view s) {
  uint64_t h1 = 14695981039346656037ULL;
  uint64_t h2 = 0x9e3779b97f4a7c15ULL;
  for (unsigned char c : s) {
    h1 ^= c;
    h1 *= 1099511628211ULL;
    h2 ^= static_cast<uint64_t>(c) + 0x9e3779b97f4a7c15ULL + (h2 << 6) + (h2 >> 2);
  }
  return {h1, h2};
}

}  // namespace

Document::Codec Document::codec_;

void Document::set_writer(Writer writer) { g_writer = std::move(writer); }

void Document::set_replacer(Replacer replacer) { g_replacer = std::move(replacer); }

void Document::set_syncer(Syncer syncer) { g_syncer = std::move(syncer); }

Document Document::open(const std::string& path, Vfs* vfs) {
  std::string raw;
  int64_t remote_mtime = 0;
  if (vfs && vfs->is_remote()) {
    remote_mtime = vfs->stat(path).mtime_ns;
    std::string err;
    if (!vfs->read_file(path, raw, &err))
      throw std::runtime_error(err.empty() ? "打不开文件: " + path : err);
    return from_bytes(path, vfs, std::move(raw), remote_mtime);
  }
  Document d = from_bytes(path, vfs, read_file(path), 0);
  d.mtime_ = mtime_of(path);
  return d;
}

Document Document::from_bytes(const std::string& path, Vfs* vfs, std::string raw,
                              int64_t remote_mtime_ns) {
  Document d;
  d.path_ = path;
  d.vfs_ = vfs;
  d.remote_mtime_ns_ = remote_mtime_ns;
  d.text_ = strip_utf8_bom(std::move(raw), d.utf8_bom_);
  // 不是合法 UTF-8 的按 GB18030 试一次（GBK 的超集，覆盖绝大多数中文老文件）。
  // 只有「解码再编码能逐字节还原」才接受，否则老文件/二进制会被误判并在保存时转码损坏。
  if (!utf8_valid(d.text_)) {
    bool decoded = false;
    if (codec_ && !looks_binary(d.text_)) {
      std::string conv = codec_("GB18030", d.text_, true);
      if (!conv.empty() && codec_("GB18030", conv, false) == d.text_) {
        d.text_ = std::move(conv);
        d.encoding_ = "GBK";
        decoded = true;
      }
    }
    // 没有转换器、转换失败或不像文本：坏字节换成 U+FFFD，不能交给字体和 LSP。
    if (!decoded) d.text_ = sanitize_utf8(d.text_);
  }
  // 记住原来的行尾风格，落盘时照原样写回；内存里统一用 "\n"。
  d.text_ = normalize_eol(std::move(d.text_), d.eol_);
  d.rebuild_lines();
  d.record_saved_baseline();
  return d;
}

void Document::set_encoding(std::string enc) {
  if (enc == encoding_) return;
  // 有未保存改动时只换「保存时用哪个编码」，绝不能重读磁盘把内存内容盖掉。
  if (path_.empty() || read_only_ || !codec_ || dirty()) {
    encoding_ = std::move(enc);
    update_dirty();
    return;
  }
  std::string raw;
  try {
    if (vfs_ && vfs_->is_remote()) {
      std::string err;
      if (!vfs_->read_file(path_, raw, &err))
        throw std::runtime_error(err.empty() ? "打不开文件: " + path_ : err);
    } else {
      raw = read_file(path_);
    }
  } catch (const std::exception&) {
    // 文件已经不在或读不了：只记下用户选择的编码，不制造空文档。
    encoding_ = std::move(enc);
    return;
  }
  bool has_bom = false;
  const std::string content = strip_utf8_bom(raw, has_bom);
  std::string text;
  if (enc != "UTF-8") {
    std::string conv = codec_(enc == "GBK" ? "GB18030" : enc, content, true);
    if (conv.empty() && !content.empty()) return;  // 转不回来就维持原编码，也保留原 BOM 标志
    text = std::move(conv);
  } else {
    text = sanitize_utf8(content);  // 按 UTF-8 打开别的编码：坏字节显示成 U+FFFD
  }
  utf8_bom_ = has_bom;  // 只有解码成功才提交，失败路径不能污染 BOM 状态
  encoding_ = std::move(enc);
  text_ = normalize_eol(std::move(text), eol_);
  reset_history();
  rebuild_lines();
  ++version_;
}

void Document::set_eol(std::string eol) {
  if (eol == eol_) return;
  eol_ = std::move(eol);
  update_dirty();
  ++version_;
}

std::string Document::encode_bytes(std::string bytes) const {
  if (encoding_ == "UTF-8") {
    if (utf8_bom_) bytes.insert(0, "\xEF\xBB\xBF");
    return bytes;
  }
  if (bytes.empty()) return bytes;
  if (!codec_) throw std::runtime_error("没有可用的编码转换器，文件未写入: " + path_);
  std::string out = codec_(encoding_ == "GBK" ? "GB18030" : encoding_, bytes, false);
  if (out.empty()) throw std::runtime_error("无法按 " + encoding_ + " 编码，文件未写入: " + path_);
  return out;
}

std::string Document::disk_text() const {
  if (eol_ != "\r\n") return text_;
  std::string out;
  out.reserve(text_.size() + text_.size() / 16);
  for (const char ch : text_) {
    if (ch == '\n') out += '\r';
    out.push_back(ch);
  }
  return out;
}

Document Document::blank() { return Document{}; }

std::string Document::name() const {
  size_t slash = path_.find_last_of("/\\");
  return slash == std::string::npos ? path_ : path_.substr(slash + 1);
}

void Document::rebuild_lines() {
  lines_.clear();
  lines_.push_back(0);
  for (size_t i = 0; i < text_.size(); ++i)
    if (text_[i] == '\n') lines_.push_back(i + 1);
  // 文件以换行结尾时，末尾多出一个空行，与多数编辑器一致，保留。
}

void Document::update_lines(size_t begin, size_t end, std::string_view with) {
  const int row = std::max(0, row_of(begin));
  const auto first = lines_.begin() + row + 1;
  // 当前行首始终保留；若替换不以换行结尾且终点在旧行首，下一段要并入当前行。
  auto first_after = std::max(first, std::lower_bound(lines_.begin(), lines_.end(), end));
  if ((with.empty() || with.back() != '\n') && first_after != lines_.end() && *first_after == end)
    ++first_after;
  const std::ptrdiff_t delta = static_cast<std::ptrdiff_t>(with.size()) -
                               static_cast<std::ptrdiff_t>(end - begin);
  for (auto it = first_after; it != lines_.end(); ++it)
    *it = static_cast<size_t>(static_cast<std::ptrdiff_t>(*it) + delta);
  std::vector<size_t> added;
  for (size_t i = 0; i < with.size(); ++i)
    if (with[i] == '\n') added.push_back(begin + i + 1);
  const auto last = lines_.erase(first, first_after);
  lines_.insert(last, added.begin(), added.end());
  lines_.erase(std::unique(lines_.begin(), lines_.end()), lines_.end());
}

size_t Document::line_begin(int row) const {
  if (row < 0) return 0;
  if (row >= line_count()) return text_.size();
  return lines_[static_cast<size_t>(row)];
}

size_t Document::line_end(int row) const {
  size_t end = (row + 1 >= line_count()) ? text_.size() : lines_[static_cast<size_t>(row) + 1] - 1;
  if (end > line_begin(row) && text_[end - 1] == '\r') --end;
  return end;
}

int Document::row_of(size_t offset) const {
  offset = std::min(offset, text_.size());
  auto it = std::upper_bound(lines_.begin(), lines_.end(), offset);
  return static_cast<int>(it - lines_.begin()) - 1;
}

size_t Document::offset(int row, size_t col) const {
  size_t begin = line_begin(row);
  size_t end = line_end(row);
  return std::min(begin + col, end);
}

void Document::checkpoint() {
  // 内容没变就不产生撤销步，也不清重做栈（空组/空 splice 不该让 Ctrl+Z 卡住一次）。
  if (!undo_.empty() && undo_.back() == text_) return;
  undo_.push_back(text_);
  undo_states_.push_back(current_state_);
  // 撤销栈按「步数 + 字节」双上限裁剪：十万行文件上 200 份全文快照会吃光内存。
  size_t total = 0;
  for (const std::string& snapshot : undo_) total += snapshot.size();
  while (undo_.size() > 1 && (undo_.size() > kUndoLimit || total > kUndoBytes)) {
    total -= undo_.front().size();
    undo_.erase(undo_.begin());
    undo_states_.erase(undo_states_.begin());
  }
  redo_.clear();
  redo_states_.clear();
}

void Document::record_saved_baseline() {
  const auto [lo, hi] = hash128(text_);
  saved_hash_lo_ = lo;
  saved_hash_hi_ = hi;
  saved_size_ = text_.size();
  saved_eol_ = eol_;
  saved_bom_ = utf8_bom_;
  saved_encoding_ = encoding_;
  dirty_ = false;
}

void Document::update_dirty() {
  if (eol_ != saved_eol_ || utf8_bom_ != saved_bom_ || encoding_ != saved_encoding_) {
    dirty_ = true;
    return;
  }
  if (current_state_ == saved_state_) {
    dirty_ = false;
    return;
  }
  if (text_.size() != saved_size_) {
    dirty_ = true;
    return;
  }
  const auto [lo, hi] = hash128(text_);
  dirty_ = (lo != saved_hash_lo_ || hi != saved_hash_hi_);
}

void Document::mark_changed() {
  current_state_ = next_state_++;
  update_dirty();
  ++version_;
  last_change_.valid = false;
}

void Document::reset_history() {
  end_undo_group();
  undo_.clear();
  redo_.clear();
  undo_states_.clear();
  redo_states_.clear();
  current_state_ = next_state_++;
  saved_state_ = current_state_;
  record_saved_baseline();
}

void Document::end_undo_group() {
  typing_group_ = false;
  erase_group_ = false;
}

void Document::begin_edit_group(bool coalesce_typing) {
  if (edit_group_depth_++ == 0) {
    const auto now = std::chrono::steady_clock::now();
    const bool continuing = coalesce_typing && typing_group_ &&
                            now - typing_at_ < std::chrono::milliseconds(500);
    // 快照延迟到组内第一次真实修改：空组既不该多一步撤销，也不该清掉重做栈。
    edit_group_dirty_ = false;
    edit_group_needs_checkpoint_ = !continuing;
    edit_group_typing_ = coalesce_typing;
    if (!coalesce_typing) {
      typing_group_ = false;
      erase_group_ = false;
    }
  }
}

void Document::end_edit_group() {
  if (edit_group_depth_ > 0) --edit_group_depth_;
  if (edit_group_depth_ == 0) {
    edit_group_needs_checkpoint_ = false;
    edit_group_dirty_ = false;
    if (!edit_group_typing_) {
      typing_group_ = false;
      erase_group_ = false;
    }
  }
}

void Document::group_checkpoint_if_needed() {
  if (edit_group_depth_ <= 0) return;
  if (edit_group_needs_checkpoint_) {
    edit_group_needs_checkpoint_ = false;
    checkpoint();
  }
  edit_group_dirty_ = true;
}

void Document::insert(size_t offset, std::string_view s) {
  if (s.empty()) return;
  const size_t at = std::min(offset, text_.size());
  const auto now = std::chrono::steady_clock::now();
  const bool single = s.size() == 1 && s[0] != '\n' && s[0] != '\r';
  const bool continuing = single && typing_group_ && at == typing_end_ &&
                          now - typing_at_ < std::chrono::milliseconds(500);
  if (edit_group_depth_ > 0) {
    group_checkpoint_if_needed();
  } else if (!continuing) {
    checkpoint();
  }
  typing_group_ = single;
  typing_end_ = at + s.size();
  typing_at_ = now;
  erase_group_ = false;
  update_lines(at, at, s);
  text_.insert(at, s);
  mark_changed();
}

void Document::erase(size_t offset, size_t len) {
  if (len == 0 || offset >= text_.size()) return;
  const auto now = std::chrono::steady_clock::now();
  // 退格连续擦除时下一次起点是 offset-1，Delete 则是同一个 offset。
  const bool continuing = len == 1 && erase_group_ &&
                          (offset == erase_next_ || offset + 1 == erase_next_) &&
                          now - erase_at_ < std::chrono::milliseconds(500);
  if (edit_group_depth_ > 0) {
    group_checkpoint_if_needed();
  } else if (!continuing) {
    checkpoint();
  }
  typing_group_ = false;
  erase_group_ = len == 1;
  erase_next_ = offset;
  erase_at_ = now;
  const size_t erased = std::min(len, text_.size() - offset);
  update_lines(offset, offset + erased, "");
  text_.erase(offset, erased);
  mark_changed();
}

void Document::splice(size_t begin, size_t end, std::string_view with) {
  begin = std::min(begin, text_.size());
  end = std::min(std::max(end, begin), text_.size());
  if (begin == end && with.empty()) return;  // 空操作不碰撤销栈
  end_undo_group();
  if (edit_group_depth_ > 0) {
    group_checkpoint_if_needed();
  } else {
    checkpoint();
  }
  update_lines(begin, end, with);
  text_.replace(begin, end - begin, with);
  mark_changed();
  last_change_ = {begin, end - begin, with.size(), version_, true};
}

bool Document::apply_edits(std::vector<Edit> edits) {
  if (edits.empty()) return true;
  std::stable_sort(edits.begin(), edits.end(),
                   [](const Edit& a, const Edit& b) { return a.begin < b.begin; });
  size_t cursor = 0;
  size_t removed = 0;
  size_t added = 0;
  std::string out;
  out.reserve(text_.size());
  for (const Edit& edit : edits) {
    if (edit.begin > edit.end || edit.begin < cursor || edit.end > text_.size()) return false;
    out.append(text_, cursor, edit.begin - cursor);
    out += edit.text;
    cursor = edit.end;
    removed += edit.end - edit.begin;
    added += edit.text.size();
  }
  out.append(text_, cursor, std::string::npos);
  if (removed == 0 && added == 0) return true;
  if (edit_group_depth_ > 0) {
    group_checkpoint_if_needed();
  } else {
    end_undo_group();
    checkpoint();
  }
  text_ = std::move(out);
  rebuild_lines();
  mark_changed();
  return true;
}

bool Document::undo() {
  if (undo_.empty()) return false;
  end_undo_group();
  redo_.push_back(text_);
  redo_states_.push_back(current_state_);
  text_ = std::move(undo_.back());
  current_state_ = undo_states_.back();
  undo_.pop_back();
  undo_states_.pop_back();
  rebuild_lines();
  update_dirty();
  ++version_;
  return true;
}

bool Document::redo() {
  if (redo_.empty()) return false;
  end_undo_group();
  undo_.push_back(text_);
  undo_states_.push_back(current_state_);
  text_ = std::move(redo_.back());
  current_state_ = redo_states_.back();
  redo_.pop_back();
  redo_states_.pop_back();
  rebuild_lines();
  update_dirty();
  ++version_;
  return true;
}

void Document::snapshot() {
  if (history_dir_.empty() || path_.empty()) return;
  std::error_code ec;
  std::filesystem::create_directories(history_dir_, ec);
  if (ec) {
    std::fprintf(stderr, "本地历史目录创建失败，跳过快照: %s\n", history_dir_.c_str());
    return;
  }
  std::string old;
  if (vfs_ && vfs_->is_remote()) {
    if (!vfs_->read_file(path_, old)) old.clear();
  } else {
    old = read_all(path_);
  }
  if (old.empty()) return;  // 新文件第一次保存，没有旧版本可存
  const std::string stamp = std::to_string(static_cast<long long>(std::time(nullptr)));
  // 自动保存可能在一秒内触发多次；只追加序号，时间线仍能按秒解析文件名。
  bool saved = false;
  for (int suffix = 0; suffix < 64 && !saved; ++suffix) {
    const std::string name = stamp + (suffix == 0 ? "" : "-" + std::to_string(suffix)) + ".txt";
    const std::filesystem::path target = io_path(history_dir_) / name;
    if (std::filesystem::exists(target, ec)) {
      ec.clear();
      continue;
    }
    if (write_all(from_path(target), old)) saved = true;
  }
  if (!saved) {
    // 快照只是本地历史，失败不能挡住保存本身；但必须留下痕迹，不能静默重试上万次。
    std::fprintf(stderr, "本地历史快照写入失败，已跳过本次: %s\n", path_.c_str());
  }
  std::vector<std::filesystem::path> files;
  for (const DirEntry& entry : list_dir(history_dir_)) {
    if (!entry.dir) files.push_back(io_path(join_path(history_dir_, entry.name)));
  }
  if (files.size() <= kHistoryLimit) return;
  std::sort(files.begin(), files.end());
  for (size_t i = 0; i + kHistoryLimit < files.size(); ++i) {
    std::filesystem::remove(files[i], ec);
  }
}

void Document::save() {
  if (path_.empty() || read_only_) return;
  end_undo_group();
  if (dirty_) snapshot();
  const std::string bytes = encode_bytes(disk_text());
  if (vfs_ && vfs_->is_remote()) {
    std::string err;
    if (!vfs_->write_file_atomic(path_, bytes, &err))
      throw std::runtime_error(err.empty() ? "写入失败: " + path_ : err);
    remote_mtime_ns_ = vfs_->stat(path_).mtime_ns;
  } else {
    write_file(path_, bytes);
    mtime_ = mtime_of(path_);
  }
  saved_state_ = current_state_;
  record_saved_baseline();
}

void Document::save_as(const std::string& path) {
  if (read_only_) return;
  end_undo_group();
  if (dirty_) snapshot();
  const std::string bytes = encode_bytes(disk_text());
  if (vfs_ && vfs_->is_remote()) {
    std::string err;
    if (!vfs_->write_file_atomic(path, bytes, &err))
      throw std::runtime_error(err.empty() ? "写入失败: " + path : err);
    path_ = path;
    remote_mtime_ns_ = vfs_->stat(path_).mtime_ns;
  } else {
    write_file(path, bytes);
    path_ = path;
    mtime_ = mtime_of(path_);
  }
  saved_state_ = current_state_;
  record_saved_baseline();
}

bool Document::disk_changed() const {
  if (path_.empty() || read_only_) return false;
  if (vfs_ && vfs_->is_remote()) {
    return disk_changed(vfs_->stat(path_));
  }
  std::error_code ec;
  if (!std::filesystem::exists(io_path(path_), ec)) return false;
  return mtime_of(path_) != mtime_;
}

bool Document::disk_changed(const FileStat& st) const {
  if (path_.empty() || read_only_) return false;
  if (!st.exists) return false;
  return st.mtime_ns != remote_mtime_ns_;
}

bool Document::disk_missing() const {
  if (path_.empty() || read_only_) return false;
  if (vfs_ && vfs_->is_remote()) return !vfs_->stat(path_).exists;
  std::error_code ec;
  const bool exists = std::filesystem::exists(io_path(path_), ec);
  return !ec && !exists;
}

bool Document::disk_missing(const FileStat& st) const {
  if (path_.empty() || read_only_) return false;
  return !st.exists;
}

void Document::reload() {
  if (path_.empty() || read_only_) return;
  bool has_bom = false;
  std::string raw_bytes;
  if (vfs_ && vfs_->is_remote()) {
    std::string err;
    if (!vfs_->read_file(path_, raw_bytes, &err))
      throw std::runtime_error(err.empty() ? "打不开文件: " + path_ : err);
  } else {
    raw_bytes = read_file(path_);
  }
  const std::string raw = strip_utf8_bom(std::move(raw_bytes), has_bom);
  std::string text;
  if (encoding_ == "UTF-8") {
    text = sanitize_utf8(raw);
  } else {
    if (!codec_) throw std::runtime_error("没有可用的编码转换器，无法重新加载: " + path_);
    text = codec_(encoding_ == "GBK" ? "GB18030" : encoding_, raw, true);
    if (text.empty() && !raw.empty())
      throw std::runtime_error("无法按 " + encoding_ + " 解码，保留当前内容: " + path_);
  }
  utf8_bom_ = has_bom;  // 解码成功后才提交，失败时保持原状态
  text_ = normalize_eol(std::move(text), eol_);
  reset_history();
  rebuild_lines();
  ++version_;
  if (vfs_ && vfs_->is_remote())
    remote_mtime_ns_ = vfs_->stat(path_).mtime_ns;
  else
    mtime_ = mtime_of(path_);
}

}  // namespace core
