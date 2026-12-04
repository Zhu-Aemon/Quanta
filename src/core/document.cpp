#include "core/document.h"

#include <algorithm>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>

#include "core/file.h"

namespace core {

namespace {
constexpr size_t kUndoLimit = 200;
constexpr size_t kHistoryLimit = 20;

std::string read_file(const std::string& path) {
  std::ifstream in(to_path(path), std::ios::binary);
  if (!in) throw std::runtime_error("打不开文件: " + path);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

std::filesystem::file_time_type mtime_of(const std::string& path) {
  std::error_code ec;
  return std::filesystem::last_write_time(path, ec);
}

void write_file(const std::string& path, const std::string& text) {
  std::ofstream out(to_path(path), std::ios::binary | std::ios::trunc);
  if (!out) throw std::runtime_error("写不了文件: " + path);
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
  out.flush();
  if (!out) throw std::runtime_error("写入失败: " + path);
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

}  // namespace

Document::Codec Document::codec_;

Document Document::open(const std::string& path) {
  Document d;
  d.path_ = path;
  d.mtime_ = mtime_of(path);
  d.text_ = read_file(path);
  // 不是合法 UTF-8 的按 GB18030 试一次（GBK 的超集，覆盖绝大多数中文老文件）
  if (!utf8_valid(d.text_) && codec_) {
    std::string conv = codec_("GB18030", d.text_, true);
    if (!conv.empty()) {
      d.text_ = std::move(conv);
      d.encoding_ = "GBK";
    }
  }
  // 记住原来的行尾风格，落盘时照原样写回；内存里统一用 "\n"
  if (d.text_.find("\r\n") != std::string::npos) {
    d.eol_ = "\r\n";
    std::string norm;
    norm.reserve(d.text_.size());
    for (size_t i = 0; i < d.text_.size(); ++i) {
      if (d.text_[i] == '\r' && i + 1 < d.text_.size() && d.text_[i + 1] == '\n') continue;
      norm.push_back(d.text_[i]);
    }
    d.text_ = std::move(norm);
  }
  d.rebuild_lines();
  return d;
}

void Document::set_encoding(std::string enc) {
  if (enc == encoding_) return;
  if (path_.empty() || read_only_ || !codec_) {
    encoding_ = std::move(enc);
    return;
  }
  const std::string raw = read_file(path_);
  std::string text = raw;
  if (enc != "UTF-8") {
    std::string conv = codec_(enc == "GBK" ? "GB18030" : enc, raw, true);
    if (conv.empty()) return;  // 转不回来就维持原编码，别把内容弄坏
    text = std::move(conv);
  } else {
    text = sanitize_utf8(raw);  // 按 UTF-8 打开别的编码：坏字节显示成 U+FFFD
  }
  text_ = std::move(text);
  eol_ = text_.find("\r\n") != std::string::npos ? "\r\n" : "\n";
  if (eol_ == "\r\n") {
    std::string norm;
    norm.reserve(text_.size());
    for (size_t i = 0; i < text_.size(); ++i) {
      if (text_[i] == '\r' && i + 1 < text_.size() && text_[i + 1] == '\n') continue;
      norm.push_back(text_[i]);
    }
    text_ = std::move(norm);
  }
  encoding_ = std::move(enc);
  dirty_ = false;
  rebuild_lines();
  ++version_;
}

void Document::set_eol(std::string eol) {
  if (eol == eol_) return;
  eol_ = std::move(eol);
  dirty_ = true;
  ++version_;
}

std::string Document::encode_bytes(std::string bytes) const {
  if (encoding_ == "UTF-8" || !codec_) return bytes;
  std::string out = codec_(encoding_ == "GBK" ? "GB18030" : encoding_, bytes, false);
  return out.empty() ? bytes : out;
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
  undo_.push_back(text_);
  if (undo_.size() > kUndoLimit) undo_.erase(undo_.begin());
  redo_.clear();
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
    if (!continuing) checkpoint();
    edit_group_typing_ = coalesce_typing;
    if (!coalesce_typing) {
      typing_group_ = false;
      erase_group_ = false;
    }
  }
}

void Document::end_edit_group() {
  if (edit_group_depth_ > 0) --edit_group_depth_;
  if (edit_group_depth_ == 0 && !edit_group_typing_) {
    typing_group_ = false;
    erase_group_ = false;
  }
}

void Document::insert(size_t offset, std::string_view s) {
  if (s.empty()) return;
  const size_t at = std::min(offset, text_.size());
  const auto now = std::chrono::steady_clock::now();
  const bool single = s.size() == 1 && s[0] != '\n' && s[0] != '\r';
  const bool continuing = single && typing_group_ && at == typing_end_ &&
                          now - typing_at_ < std::chrono::milliseconds(500);
  if (edit_group_depth_ == 0 && !continuing) checkpoint();
  typing_group_ = single;
  typing_end_ = at + s.size();
  typing_at_ = now;
  erase_group_ = false;
  text_.insert(at, s);
  rebuild_lines();
  dirty_ = true;
  ++version_;
}

void Document::erase(size_t offset, size_t len) {
  if (len == 0 || offset >= text_.size()) return;
  const auto now = std::chrono::steady_clock::now();
  // 退格连续擦除时下一次起点是 offset-1，Delete 则是同一个 offset。
  const bool continuing = len == 1 && erase_group_ &&
                          (offset == erase_next_ || offset + 1 == erase_next_) &&
                          now - erase_at_ < std::chrono::milliseconds(500);
  if (edit_group_depth_ == 0 && !continuing) checkpoint();
  typing_group_ = false;
  erase_group_ = len == 1;
  erase_next_ = offset;
  erase_at_ = now;
  text_.erase(offset, std::min(len, text_.size() - offset));
  rebuild_lines();
  dirty_ = true;
  ++version_;
}

void Document::splice(size_t begin, size_t end, std::string_view with) {
  begin = std::min(begin, text_.size());
  end = std::min(std::max(end, begin), text_.size());
  end_undo_group();
  if (edit_group_depth_ == 0) checkpoint();
  text_.replace(begin, end - begin, with);
  rebuild_lines();
  dirty_ = true;
  ++version_;
}

bool Document::undo() {
  if (undo_.empty()) return false;
  end_undo_group();
  redo_.push_back(text_);
  text_ = std::move(undo_.back());
  undo_.pop_back();
  rebuild_lines();
  dirty_ = true;
  ++version_;
  return true;
}

bool Document::redo() {
  if (redo_.empty()) return false;
  end_undo_group();
  undo_.push_back(text_);
  text_ = std::move(redo_.back());
  redo_.pop_back();
  rebuild_lines();
  dirty_ = true;
  ++version_;
  return true;
}

void Document::snapshot() {
  if (history_dir_.empty() || path_.empty()) return;
  std::error_code ec;
  std::filesystem::create_directories(history_dir_, ec);
  if (ec) return;
  const std::string old = read_all(path_);
  if (old.empty()) return;  // 新文件第一次保存，没有旧版本可存
  const std::string name = std::to_string(static_cast<long long>(std::time(nullptr))) + ".txt";
  write_all((std::filesystem::path(history_dir_) / name).string(), old);
  std::vector<std::filesystem::path> files;
  for (const auto& entry : std::filesystem::directory_iterator(history_dir_, ec)) {
    if (entry.is_regular_file(ec)) files.push_back(entry.path());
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
  write_file(path_, encode_bytes(disk_text()));
  dirty_ = false;
  mtime_ = mtime_of(path_);
}

void Document::save_as(const std::string& path) {
  if (read_only_) return;
  end_undo_group();
  if (dirty_) snapshot();
  write_file(path, encode_bytes(disk_text()));
  path_ = path;
  dirty_ = false;
  mtime_ = mtime_of(path_);
}

bool Document::disk_changed() const {
  if (path_.empty() || read_only_) return false;
  std::error_code ec;
  if (!std::filesystem::exists(path_, ec)) return false;
  return mtime_of(path_) != mtime_;
}

void Document::reload() {
  if (path_.empty() || read_only_) return;
  std::string text = sanitize_utf8(read_file(path_));
  eol_ = text.find("\r\n") != std::string::npos ? "\r\n" : "\n";
  if (eol_ == "\r\n") {
    std::string norm;
    norm.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
      if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') continue;
      norm.push_back(text[i]);
    }
    text = std::move(norm);
  }
  text_ = std::move(text);
  end_undo_group();
  undo_.clear();
  redo_.clear();
  dirty_ = false;
  rebuild_lines();
  ++version_;
  mtime_ = mtime_of(path_);
}

}  // namespace core
