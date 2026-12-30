#include "ui/workspace_internal.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <utility>

#include "core/file.h"
#include "core/json.h"
#include "core/languages/language.h"
#include "core/launch_config.h"
#include "core/time.h"
#include "core/version.h"
#include "ui/image_browser.h"
#include "ui/pdf_tab_content.h"
#include "ui/themes/themes.h"

#include <cairo.h>
#include <jpeglib.h>
#include <webp/decode.h>

namespace ui {
using namespace ws_detail;


namespace {

bool decode_jpeg_bytes(const std::string& bytes, std::vector<unsigned char>& out, int& w, int& h) {
  if (bytes.empty()) return false;
  jpeg_decompress_struct info;
  jpeg_error_mgr err;
  info.err = jpeg_std_error(&err);
  jpeg_create_decompress(&info);
  jpeg_mem_src(&info, reinterpret_cast<const unsigned char*>(bytes.data()),
               static_cast<unsigned long>(bytes.size()));
  if (jpeg_read_header(&info, TRUE) != JPEG_HEADER_OK) {
    jpeg_destroy_decompress(&info);
    return false;
  }
  info.out_color_space = JCS_RGB;
  jpeg_start_decompress(&info);
  w = static_cast<int>(info.output_width);
  h = static_cast<int>(info.output_height);
  const int comps = info.output_components;
  if (w <= 0 || h <= 0 || comps < 3) {
    jpeg_destroy_decompress(&info);
    return false;
  }
  std::vector<unsigned char> rgb(static_cast<size_t>(w) * static_cast<size_t>(h) *
                                 static_cast<size_t>(comps));
  while (info.output_scanline < info.output_height) {
    unsigned char* row = rgb.data() + static_cast<size_t>(info.output_scanline) *
                                         static_cast<size_t>(w) * static_cast<size_t>(comps);
    jpeg_read_scanlines(&info, &row, 1);
  }
  jpeg_finish_decompress(&info);
  jpeg_destroy_decompress(&info);
  const size_t pixels = static_cast<size_t>(w) * static_cast<size_t>(h);
  out.resize(pixels * 4);
  for (size_t i = 0; i < pixels; ++i) {
    out[i * 4 + 0] = rgb[i * comps + 2];
    out[i * 4 + 1] = rgb[i * comps + 1];
    out[i * 4 + 2] = rgb[i * comps + 0];
    out[i * 4 + 3] = 255;
  }
  return true;
}

bool decode_webp_bytes(const std::string& bytes, std::vector<unsigned char>& out, int& w, int& h) {
  if (bytes.empty()) return false;
  int dw = 0, dh = 0;
  unsigned char* data = WebPDecodeBGRA(reinterpret_cast<const uint8_t*>(bytes.data()),
                                      bytes.size(), &dw, &dh);
  if (!data) return false;
  if (dw <= 0 || dh <= 0) {
    WebPFree(data);
    return false;
  }
  w = dw;
  h = dh;
  out.assign(data, data + static_cast<size_t>(dw) * static_cast<size_t>(dh) * 4);
  WebPFree(data);
  return true;
}

struct PngMemReader {
  const unsigned char* data = nullptr;
  size_t size = 0;
  size_t offset = 0;
};

cairo_status_t read_png_mem(void* closure, unsigned char* out, unsigned int length) {
  auto* reader = static_cast<PngMemReader*>(closure);
  if (!reader || reader->offset + length > reader->size) return CAIRO_STATUS_READ_ERROR;
  std::memcpy(out, reader->data + reader->offset, length);
  reader->offset += length;
  return CAIRO_STATUS_SUCCESS;
}

bool decode_image_argb_bytes(const std::string& path, const std::string& bytes,
                             std::vector<unsigned char>& pixels, int& width, int& height) {
  if (bytes.empty()) return false;
  const std::string ext = lower_ext(path);
  if (ext == ".jpg" || ext == ".jpeg" || ext == ".webp") {
    return ext == ".webp" ? decode_webp_bytes(bytes, pixels, width, height)
                          : decode_jpeg_bytes(bytes, pixels, width, height);
  }
  if (ext != ".png") return false;
  PngMemReader reader{reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(), 0};
  cairo_surface_t* surface = cairo_image_surface_create_from_png_stream(read_png_mem, &reader);
  if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy(surface);
    return false;
  }
  const int iw = cairo_image_surface_get_width(surface);
  const int ih = cairo_image_surface_get_height(surface);
  const int stride = cairo_image_surface_get_stride(surface);
  const unsigned char* data = cairo_image_surface_get_data(surface);
  if (iw <= 0 || ih <= 0 || !data || stride != iw * 4) {
    cairo_surface_destroy(surface);
    return false;
  }
  pixels.assign(data, data + static_cast<size_t>(stride) * static_cast<size_t>(ih));
  width = iw;
  height = ih;
  cairo_surface_destroy(surface);
  return true;
}

void make_thumbnail_argb(const std::vector<unsigned char>& src, int sw, int sh, int max_w,
                         int max_h, std::vector<unsigned char>& out, int& dw, int& dh) {
  out.clear();
  dw = dh = 0;
  if (src.empty() || sw <= 0 || sh <= 0) return;
  const double scale =
      std::min({1.0, static_cast<double>(max_w) / sw, static_cast<double>(max_h) / sh});
  dw = std::max(1, static_cast<int>(std::lround(sw * scale)));
  dh = std::max(1, static_cast<int>(std::lround(sh * scale)));
  if (dw == sw && dh == sh) {
    out = src;
    return;
  }
  out.assign(static_cast<size_t>(dw) * static_cast<size_t>(dh) * 4, 0);
  for (int y = 0; y < dh; ++y) {
    const int y0 = std::min(sh - 1, y * sh / dh);
    const int y1 = std::max(y0 + 1, std::min(sh, (y + 1) * sh / dh));
    for (int x = 0; x < dw; ++x) {
      const int x0 = std::min(sw - 1, x * sw / dw);
      const int x1 = std::max(x0 + 1, std::min(sw, (x + 1) * sw / dw));
      unsigned long long sum[4] = {0, 0, 0, 0};
      unsigned long long count = 0;
      for (int sy = y0; sy < y1; ++sy) {
        const unsigned char* row4 = src.data() +
                                    (static_cast<size_t>(sy) * static_cast<size_t>(sw) + x0) * 4;
        for (int sx = x0; sx < x1; ++sx) {
          const unsigned char* px = row4 + static_cast<size_t>(sx - x0) * 4;
          sum[0] += px[0];
          sum[1] += px[1];
          sum[2] += px[2];
          sum[3] += px[3];
          ++count;
        }
      }
      unsigned char* dst = out.data() + (static_cast<size_t>(y) * dw + x) * 4;
      for (int c = 0; c < 4; ++c) dst[c] = static_cast<unsigned char>(sum[c] / count);
    }
  }
}

void scan_image_browser_folder(core::Vfs& v, const std::string& scope,
                               std::vector<ImageBrowserItem>& items, bool& truncated,
                               const std::atomic<bool>& cancel) {
  constexpr size_t kMaxImages = 200;
  constexpr uint64_t kMaxImageBytes = 32ull * 1024ull * 1024ull;
  constexpr size_t kMaxThumbBytes = 24ull * 1024ull * 1024ull;
  constexpr int kThumbW = 200;
  constexpr int kThumbH = 150;
  constexpr size_t kMaxScanEntries = 20000;
  const auto base_name = [](const std::string& path) {
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
  };
  const auto skip_dir = [](const std::string& name) {
    return name == "node_modules" || name == "__pycache__" || name == ".git" ||
           name == ".svn" || name == ".hg" || name == ".cache" || name == "venv" ||
           name == ".venv";
  };
  std::vector<std::string> paths;
  std::vector<std::string> pending{scope};
  size_t scanned = 0;
  while (!pending.empty() && !truncated && !cancel.load()) {
    const std::string dir = std::move(pending.back());
    pending.pop_back();
    for (const core::DirEntry& entry : v.list_dir(dir)) {
      if (cancel.load()) return;
      if (++scanned > kMaxScanEntries) {
        truncated = true;
        break;
      }
      if (entry.dir) {
        if (!skip_dir(entry.name)) pending.push_back(v.join_path(dir, entry.name));
        continue;
      }
      const std::string ext = lower_ext(entry.name);
      if (ext != ".png" && ext != ".jpg" && ext != ".jpeg" && ext != ".webp") continue;
      if (paths.size() >= kMaxImages) {
        truncated = true;
        break;
      }
      paths.push_back(v.join_path(dir, entry.name));
    }
  }
  if (cancel.load()) return;
  std::sort(paths.begin(), paths.end());
  size_t thumb_bytes = 0;
  for (const std::string& path : paths) {
    if (cancel.load()) return;
    ImageBrowserItem item;
    item.path = path;
    item.name = base_name(path);
    item.relative_path = v.relative_path(path, scope);
    const core::FileStat st = v.stat(path);
    if (st.exists && st.is_regular && st.size <= kMaxImageBytes) {
      std::string bytes;
      std::vector<unsigned char> pixels;
      int iw = 0;
      int ih = 0;
      if (v.read_file(path, bytes, nullptr) &&
          decode_image_argb_bytes(path, bytes, pixels, iw, ih)) {
        item.source_width = iw;
        item.source_height = ih;
        make_thumbnail_argb(pixels, iw, ih, kThumbW, kThumbH, item.thumbnail, item.thumb_width,
                            item.thumb_height);
        const size_t thumb = item.thumbnail.size();
        if (thumb_bytes + thumb > kMaxThumbBytes) {
          truncated = true;
          break;
        }
        thumb_bytes += thumb;
        item.decodable = !item.thumbnail.empty();
      }
    }
    items.push_back(std::move(item));
  }
}

}  // namespace

struct Workspace::ImageBrowserJob {
  enum class Kind { Scan, Thumbs };
  Kind kind = Kind::Scan;
  std::string key;
  std::string scope_label;
  std::vector<ImageBrowserItem> items;
  bool truncated = false;
  struct ThumbResult {
    std::string path;
    std::vector<unsigned char> pixels;
    int width = 0;
    int height = 0;
  };
  std::vector<ImageBrowserTabContent::ThumbnailRequest> thumb_requests;
  std::vector<ThumbResult> thumb_results;
  std::atomic<bool> done{false};
  std::atomic<bool> cancel{false};
  std::thread thread;
};


// 含 NUL 的前 4KB 就当二进制——VS Code 也不把这种文件塞进文本缓冲区
static bool looks_binary_bytes(std::string_view bytes) {
  const size_t n = std::min<size_t>(bytes.size(), 4096);
  return std::find(bytes.data(), bytes.data() + n, '\0') != bytes.data() + n;
}

static bool looks_binary(core::Vfs& vfs, const std::string& path) {
  if (!vfs.is_remote()) {
    std::ifstream in(io_path(path), std::ios::binary);
    if (!in) return false;
    char buf[4096];
    in.read(buf, sizeof buf);
    const std::streamsize n = in.gcount();
    return std::find(buf, buf + n, '\0') != buf + n;
  }
  std::string bytes;
  if (!vfs.read_file(path, bytes)) return false;
  return looks_binary_bytes(bytes);
}


void Workspace::set_vfs(core::Vfs* vfs) {
  vfs_ = vfs;
  sidebar_.set_vfs(vfs);
  dialog_.set_vfs(vfs);
}

void Workspace::set_async_remote_ui(bool on) {
  async_remote_ui_ = on;
  sidebar_.set_async_remote(on);
  dialog_.set_async_remote(on);
}

void Workspace::set_remote_status(std::string label, bool connected, bool reconnecting) {
  remote_label_ = std::move(label);
  remote_connected_ = connected;
  remote_reconnecting_ = reconnecting;
  if (!reconnecting) remote_progress_.clear();
  full_repaint_ = true;
}

void Workspace::set_remote_progress(std::string progress) {
  if (remote_progress_ == progress) return;
  remote_progress_ = std::move(progress);
  full_repaint_ = true;
}

void Workspace::remote_log(const std::string& text) { panel_.append(text); }

void Workspace::show_remote_log() {
  if (panel_.visible()) return;
  for (auto& tm : terms_) tm->set_visible(false);
  if (term_focused()) set_focus(FocusArea::Editor);
  else sync_term_focus();
  debug_out_.set_visible(false);
  problems_view_.set_visible(false);
  ports_view_.set_visible(false);
  panel_max_ = false;
  panel_.set_visible(true);
  layout_views();
}

void Workspace::open_remote_sidebar() {
  sidebar_open_ = true;
  side_tab_ = SideTab::Remote;
  if (on_remote_panel_open) on_remote_panel_open();
  layout_views();
  set_focus(FocusArea::Editor);
}

void Workspace::open_auth_prompt(std::string title, bool masked,
                                 std::function<void(const std::string&)> submit,
                                 std::function<void()> cancel) {
  prompt_.open_auth(std::move(title), masked, std::move(submit), std::move(cancel));
  full_repaint_ = true;
}

void Workspace::open_picker(std::string title, std::vector<Picker::Item> items) {
  picker_.open(std::move(title), std::move(items));
  full_repaint_ = true;
}

void Workspace::open_prompt(std::string title, std::string initial,
                            std::function<void(const std::string&)> submit) {
  prompt_.open(std::move(title), std::move(initial), std::move(submit));
  full_repaint_ = true;
}

std::string Workspace::ws_abs(const std::string& path) const {
  if (path.empty()) return {};
  return vfs_ref().normalize_path(path, root_dir_);
}

bool Workspace::ws_same(const std::string& a, const std::string& b) const {
  if (a.empty() || b.empty()) return a.empty() && b.empty();
  return vfs_ref().same_path(a, b);
}

void Workspace::erase_same_path(std::vector<std::string>& paths, const std::string& path) const {
  paths.erase(std::remove_if(paths.begin(), paths.end(),
                             [&](const std::string& item) { return ws_same(item, path); }),
              paths.end());
}

bool Workspace::ws_inside(const std::string& child, const std::string& root) const {
  return vfs_ref().path_inside(child, root);
}

std::string Workspace::ws_rel(const std::string& full, const std::string& root) const {
  return vfs_ref().relative_path(full, root);
}

std::string Workspace::ws_join(const std::string& a, const std::string& b) const {
  return vfs_ref().join_path(a, b);
}

std::string Workspace::ws_parent(const std::string& path) const {
  return vfs_ref().parent_path(path);
}

std::string Workspace::ws_filename(const std::string& path) const {
  return vfs_ref().filename(path);
}

std::string Workspace::ws_stem(const std::string& path) const {
  const std::string name = ws_filename(path);
  const size_t dot = name.rfind('.');
  if (dot == std::string::npos || dot == 0) return name;
  return name.substr(0, dot);
}

std::string Workspace::ws_ext(const std::string& path) const {
  const std::string name = ws_filename(path);
  const size_t dot = name.rfind('.');
  if (dot == std::string::npos || dot == 0) return {};
  return name.substr(dot);
}

core::FileStat Workspace::ws_stat(const std::string& path) const {
  return vfs_ref().stat(path);
}

bool Workspace::ws_read_file(const std::string& path, std::string& out) const {
  return vfs_ref().read_file(path, out);
}

bool Workspace::ws_write_file(const std::string& path, std::string_view data) const {
  return vfs_ref().write_file_atomic(path, data);
}

void Workspace::reset_for_remote_switch(const std::string& new_root) {
  close_lsp_document();
  if (debug_active_) debug_stop();
  stop_process();
  close_ipython_panel();
  debug_panel_.clear();
  debug_out_.clear();
  debug_out_.set_visible(false);
  debug_out_.set_title("调试");
  tabs_.clear();
  settings_.close();
  active_ = -1;
  split_tab_ = -1;
  focus_right_ = false;
  set_focus(FocusArea::Editor);
  ed_scroll_drag_ = false;
  ed_hscroll_drag_ = false;
  breakpoints_.clear();
  bp_conditions_.clear();
  bp_logs_.clear();
  refresh_breakpoints();
  md_.hide();
  panel_.clear();
  problems_.clear();
  lsp_diagnostics_.clear();
  problems_view_.clear();
  ++search_generation_;
  ++scm_generation_;
  ++git_log_generation_;
  ++git_commit_generation_;
  ++git_diff_generation_;
  ++timeline_generation_;
  ++remote_disk_generation_;
  ++remote_ui_gen_;
  ++remote_open_gen_;
  ++remote_folder_gen_;
  ++remote_dialog_gen_;
  remote_busy_msg_.clear();
  {
    std::lock_guard<std::mutex> lk(remote_io_mu_);
    remote_io_queue_.clear();
    remote_io_results_ = RemoteUiResults{};
  }
  if (scm_thread_.joinable()) scm_thread_.join();
  if (git_op_thread_.joinable()) git_op_thread_.join();
  if (git_diff_thread_.joinable()) git_diff_thread_.join();
  if (git_log_thread_.joinable()) git_log_thread_.join();
  if (git_commit_thread_.joinable()) git_commit_thread_.join();
  if (timeline_thread_.joinable()) timeline_thread_.join();
  if (remote_disk_thread_.joinable()) remote_disk_thread_.join();
  scm_running_ = false;
  scm_ready_ = false;
  scm_pending_ = false;
  git_op_running_ = false;
  git_op_ready_ = false;
  git_diff_running_ = false;
  git_diff_ready_ = false;
  git_log_running_ = false;
  git_log_ready_ = false;
  git_log_pending_ = false;
  git_commit_running_ = false;
  git_commit_ready_ = false;
  timeline_running_ = false;
  timeline_ready_ = false;
  remote_disk_running_ = false;
  remote_disk_ready_ = false;
  remote_disk_dirty_ = false;
  remote_disk_last_ms_ = 0;
  search_view_.clear_results();
  scm_.set_status("");
  sidebar_.set_marks({});
  closed_paths_.clear();
  pending_open_folder_.clear();
  extra_roots_.clear();
  disk_warned_.clear();
  timeline_path_.clear();
  compare_path_.clear();
  outline_.set_entries({});
  ports_view_.set_rows({});
  if (repl_ && repl_->running()) repl_->kill();
  repl_on_ = false;
  breakpoints_.clear();
  bp_conditions_.clear();
  bp_logs_.clear();
  root_dir_.clear();
  root_set_ = false;
  recent_paths_.clear();
  session_files_.clear();
  session_recovery_.clear();
  session_cursors_.clear();
  session_active_ = -1;
  session_split_ = -1;
  session_split_h_ = false;
  session_focus_right_ = false;
  recovery_sig_ = static_cast<size_t>(-1);
  for (size_t i = 0; i < terms_.size(); ++i) {
    if (i < term_start_dirs_.size()) term_start_dirs_[i].clear();
    terms_[i] = std::make_unique<Terminal>();
    terms_[i]->set_clipboard(clipboard_);
    if (i < term_pending_.size()) term_pending_[i] = 0;
    if (i < term_kill_.size()) term_kill_[i] = 0;
    if (i < term_ids_.size()) term_ids_[i] = term_next_id_++;
  }
  term_active_ = 0;
  term_split_ = -1;
  term_focus_right_ = false;
  if (!new_root.empty()) {
    apply_open_folder(new_root);
  } else {
    sidebar_.set_root("");
    side_tab_ = SideTab::Remote;
    sidebar_open_ = true;
    sync_side_visibility();
    layout_views();
  }
  full_repaint_ = true;
}

Workspace::Workspace(const Theme& theme) : owned_theme_(theme), theme_(&owned_theme_) {
  if (theme.name && *theme.name) settings_.set_theme(theme.name);
  load_global_state();  // 跨工作区记忆：上次的目录、最近工作区、最近文件
  terms_.push_back(std::make_unique<Terminal>());
  term_pending_.assign(1, 0);
  term_kill_.assign(1, 0);
  term_ids_.push_back(term_next_id_++);
  term_start_dirs_.assign(1, "");
  build_menus();
  init_commands();
  sidebar_.set_root("");
  // 资源管理器顶部按钮与时间线点击回调必须随工作区一起生效，不能只在单文件 ensure_root 里装。
  sidebar_.set_actions(
      [this] { prompt_new(root_dir_.empty() ? "." : root_dir_, false); },
      [this] { prompt_new(root_dir_.empty() ? "." : root_dir_, true); },
      [this] {
        if (async_remote_ui_ && is_remote())
          refresh_remote_sidebar_async();
        else
          sidebar_.reload();
        scm_refresh();
      },
      [this] { sidebar_.collapse_all(); });
  sidebar_.set_empty_actions([this] { show_open_folder(); }, [this] { open_remote_sidebar(); });
  sidebar_.set_timeline_handler([this](const std::string& key) {
    if (key.rfind("git:", 0) == 0) {
      const std::string rest = key.substr(4);
      const size_t p1 = rest.find('|');
      if (p1 == std::string::npos) return;
      const size_t p2 = rest.find('|', p1 + 1);
      if (p2 == std::string::npos) return;
      show_commit_diff(rest.substr(0, p1), rest.substr(p1 + 1, p2 - p1 - 1), rest.substr(p2 + 1));
      return;
    }
    open_path(key);
  });
  Scm::Actions scm_act_cb;
  scm_act_cb.on_open_log = [this] { open_git_log(); };
  scm_act_cb.on_pull = [this] { git_pull(); };
  scm_act_cb.on_push = [this] { git_push(); };
  scm_act_cb.on_fetch = [this] { git_fetch(); };
  scm_act_cb.on_stash = [this] { show_stash_manager(); };
  scm_act_cb.on_refresh = [this] { scm_refresh(); };
  scm_act_cb.on_branches = [this] { show_branch_picker(); };
  scm_act_cb.on_commit = [this](const std::string& msg, bool amend, bool push) {
    git_commit_ext(msg, amend, push);
  };
  scm_act_cb.on_open_diff = [this](const std::string& path, bool staged, bool untracked,
                                   bool conflicted) {
    open_working_diff(path, staged, untracked, conflicted);
  };
  scm_act_cb.on_open_file = [this](const std::string& path) {
    const std::string root = root_dir_.empty() ? "." : root_dir_;
    open_or_focus_ui(core::join_path(root, path));
  };
  scm_act_cb.on_toggle_stage = [this](const std::string& path, bool unstage) {
    scm_act(path, unstage);
  };
  scm_act_cb.on_stage_all = [this](bool stage_all) { scm_stage_all(stage_all); };
  scm_act_cb.on_discard = [this](const std::string& path, bool untracked) {
    scm_discard(path, untracked);
  };
  scm_act_cb.on_discard_all = [this] { scm_discard_all(); };
  scm_act_cb.on_conflict_op = [this](bool cont) { scm_conflict_op(cont); };
  scm_act_cb.on_context_menu = [this](double mx, double my, const ScmEntry& entry, bool staged) {
    const std::string root = root_dir_.empty() ? "." : root_dir_;
    const std::string full = core::join_path(root, entry.path);
    std::vector<ContextMenu::Item> items;
    if (entry.conflicted()) {
      items.push_back({"接受当前更改 (Ours)",
                       [this, p = entry.path] { scm_conflict_resolve(p, 0); }});
      items.push_back({"接受传入更改 (Theirs)",
                       [this, p = entry.path] { scm_conflict_resolve(p, 1); }});
      items.push_back({"标记为已解决 (git add)",
                       [this, p = entry.path] { scm_conflict_resolve(p, 2); }});
      items.push_back({"", nullptr, true});
    } else if (!entry.untracked()) {
      items.push_back({"查看对比 (Diff)", [this, p = entry.path, staged] {
                         open_working_diff(p, staged, false, false);
                       }});
    }
    items.push_back({"打开原文件", [this, full] { open_or_focus_ui(full); }});
    if (!entry.conflicted()) {
      items.push_back({staged ? "取消暂存 (Unstage)" : "暂存更改 (Stage)",
                       [this, p = entry.path, staged] { scm_act(p, staged); }});
    }
    if (!staged && !entry.conflicted()) {
      items.push_back({"放弃更改 (Rollback)…",
                       [this, p = entry.path, u = entry.untracked()] { scm_discard(p, u); }});
    }
    items.push_back({"", nullptr, true});
    items.push_back({"复制相对路径", [this, p = entry.path] {
                       if (clipboard_) clipboard_->set(p);
                       notify("已复制路径：" + p);
                     }});
    ctx_.open(mx, my, std::move(items));
  };
  scm_.set_actions(std::move(scm_act_cb));
  // 自定义键位读不到就当没配置，内置快捷键照常
  {
    std::ifstream in(io_path(keybindings_path()));
    if (in) {
      const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      std::string err;
      if (!keymap_.load_text(text, &err))
        std::fprintf(stderr, "keybindings.json: %s\n", err.c_str());
    }
  }
}


void Workspace::init_commands() {
  commands_ = {
      {"run.buildProject", [this] { build_project(); }},
      {"run.addConfig", [this] { add_build_launch_config(); }},
      {"run.addCppConfig", [this] { add_cpp_launch_config(); }},
      {"run.addPythonConfig", [this] { add_python_launch_config(); }},
      {"run.selectCppTarget", [this] { select_cpp_build_target(); }},
      {"run.selectProject", [this] { choose_run_project(); }},
      {"run.cppProgram", [this] { run_cpp_program(); }},
      {"run.pythonProgram", [this] { run_python_program(); }},
      {"run.fileInIpython", [this] { run_file_in_ipython(); }},
      {"run.restartIpython", [this] { restart_ipython(); }},
      {"run.clearIpython", [this] { clear_ipython(); }},
      {"run.rebuildProject", [this] { rebuild_project(); }},
      {"debug.selectConfiguration", [this] { choose_debug_configuration(); }},
      {"debug.attachPython", [this] {
         prompt_.open("附加到 Python（host:port）", "127.0.0.1:5678", [this](const std::string& text) {
           if (!text.empty()) debug_attach_python(text);
         });
       }},
      {"file.new", [this] { new_blank(); }},
      {"file.openFolder", [this] { show_open_folder(); }},
      {"file.closeFolder", [this] { close_folder(); }},
      {"file.save", [this] { save_active(); }},
      {"file.saveAll", [this] { save_all(); }},
      {"file.close", [this] { close_active(); }},
      {"edit.find", [this] { show_find(false); }},
      {"edit.replace", [this] { show_find(true); }},
      {"edit.preserveCase", [this] { toggle_preserve_case(); }},
      {"edit.format", [this] { format_document(); }},
      {"edit.csvAlign", [this] { csv_align_active(); }},
      {"edit.csvShrink", [this] { csv_shrink_active(); }},
      {"edit.csvToggle", [this] { csv_toggle_active(); }},
      {"edit.toggleComment", [this] { toggle_comment(); }},
      {"go.definition", [this] { goto_definition(); }},
      {"go.declaration", [this] { goto_declaration(); }},
      {"go.typeDefinition", [this] { goto_type_definition(); }},
      {"go.implementation", [this] { goto_implementation(); }},
      {"go.headerSource", [this] { switch_header_source(); }},
      {"go.references", [this] { find_references(); }},
      {"go.callHierarchy", [this] { show_call_hierarchy(); }},
      {"go.typeHierarchy", [this] { show_type_hierarchy(); }},
      {"view.commandPalette", [this] { show_commands(); }},
      {"view.theme", [this] { pick_theme(); }},
      {"view.sidebar", [this] { toggle_sidebar(); }},
      {"view.remote", [this] { open_remote_sidebar(); }},
      {"view.panel", [this] { toggle_panel(); }},
      {"view.zoomIn", [this] { zoom(1); }},
      {"view.zoomOut", [this] { zoom(-1); }},
      {"view.zoomReset", [this] { zoom(0); }},
      {"view.uiScaleIn", [this] { step_ui_scale(1); }},
      {"view.uiScaleOut", [this] { step_ui_scale(-1); }},
      {"view.uiScaleReset", [this] { set_ui_scale(0.0); }},
      {"view.uiScale", [this] { pick_ui_scale(); }},
      {"view.minimap", [this] { toggle_minimap(); }},
      {"view.wordWrap", [this] { toggle_word_wrap(); }},
      {"view.tabWrap", [this] {
         settings_.set_tab_wrap(!settings_.tab_wrap());
         apply_settings_now();
         save_settings();
       }},
      {"view.ipython", [this] { toggle_ipython_panel(); }},
      {"view.data", [this] { toggle_ipython_panel(); }},
      {"git.log", [this] { open_git_log(); }},
      {"git.branches", [this] { show_branch_picker(); }},
      {"git.stash", [this] { show_stash_manager(); }},
      {"git.pull", [this] { git_pull(); }},
      {"git.push", [this] { git_push(); }},
      {"git.fetch", [this] { git_fetch(); }},
      {"git.blame", [this] { toggle_git_blame(); }},
      {"help.shortcuts", [this] { show_shortcuts(); }},
      {"remote.connect", [this] {
         if (on_remote_action) on_remote_action();
       }},
      {"remote.disconnect", [this] {
         if (on_disconnect_ssh) on_disconnect_ssh();
       }},
      {"python.selectInterpreter", [this] { pick_python_interpreter(); }},
      {"python.selectLsp", [this] { pick_python_lsp(); }},
      {"python.restartLsp", [this] {
         restart_python_lsp();
         notify("正在重启 Python 语言服务器…");
       }},
  };
  settings_.python_lsp_section().on_edit_command = [this] { edit_python_lsp_command(); };
  settings_.python_lsp_section().on_restart = [this] {
    restart_python_lsp();
    notify("正在重启 Python 语言服务器…");
  };
}


bool Workspace::dispatch_keymap(const KeyEvent& ev) {
  const std::string* command = keymap_.lookup(ev);
  if (!command) return false;
  for (const auto& [id, run] : commands_)
    if (id == *command) {
      run();
      return true;
    }
  return false;
}


Workspace::~Workspace() {
  {
    std::lock_guard<std::mutex> lk(remote_io_mu_);
    remote_io_stop_ = true;
    remote_io_queue_.clear();
  }
  remote_io_cv_.notify_all();
  if (remote_io_thread_.joinable()) remote_io_thread_.join();
  ++search_generation_;
  {
    std::lock_guard<std::mutex> lock(search_mu_);
    search_stop_ = true;
  }
  search_cv_.notify_one();
  if (search_thread_.joinable()) search_thread_.join();
  if (scm_thread_.joinable()) scm_thread_.join();
  if (git_op_thread_.joinable()) git_op_thread_.join();
  if (git_diff_thread_.joinable()) git_diff_thread_.join();
  if (git_log_thread_.joinable()) git_log_thread_.join();
  if (git_commit_thread_.joinable()) git_commit_thread_.join();
  if (timeline_thread_.joinable()) timeline_thread_.join();
  if (remote_disk_thread_.joinable()) remote_disk_thread_.join();
  if (ports_thread_.joinable()) ports_thread_.join();
  cancel_image_browser_jobs();
  if (data_poll_thread_.joinable()) data_poll_thread_.join();
  if (ipy_comp_thread_.joinable()) ipy_comp_thread_.join();
}


void Workspace::build_menus() {
  Menu file{"文件", {}};
  file.entries.push_back({"新建", "Ctrl+N", [this] { new_blank(); }});
  file.entries.push_back({"打开…", "Ctrl+O", [this] { show_open_dialog(); }});
  file.entries.push_back({"打开最近的文件…", "Ctrl+R", [this] { show_recent(); }});
  file.entries.push_back({"打开最近的工作区…", "", [this] { show_recent_workspaces(); }});
  file.entries.push_back({"打开文件夹…", "Ctrl+K Ctrl+O", [this] { show_open_folder(); }});
  file.entries.push_back({"连接到远端 SSH…", "", [this] {
                            if (on_remote_action) on_remote_action();
                          }});
  file.entries.push_back({"保存", "Ctrl+S", [this] { save_active(); }});
  file.entries.push_back({"全部保存", "Ctrl+K S", [this] { save_all(); }});
  file.entries.push_back({"另存为…", "Ctrl+Shift+S", [this] { show_save_dialog(); }});
  file.entries.push_back({"文件历史…", "Ctrl+Alt+H", [this] { show_file_history(); }});
  file.entries.push_back({"与磁盘比较", "Ctrl+K D", [this] { compare_with_saved(); }});
  file.entries.push_back({"添加文件夹到工作区…", "", [this] {
                            add_root_dialog_ = true;
                            if (!is_remote() && pick_folder) {
                              const std::string chosen = pick_folder(root_dir_);
                              add_root_dialog_ = false;
                              if (!chosen.empty()) add_workspace_folder(chosen);
                              return;
                            }
                            const std::string start =
                                root_dir_.empty() ? vfs_ref().home_dir() : root_dir_;
                            dialog_mode_ = FileMode::Folder;
                            dialog_.open_utf8(FileMode::Folder, start, "");
                          }});
  file.entries.push_back({"", "", {}, true});
  file.entries.push_back({"关闭文件夹", "", [this] { close_folder(); }});
  file.entries.push_back({"关闭标签", "Ctrl+W", [this] { close_active(); }});
  file.entries.push_back({"关闭全部标签", "Ctrl+K W", [this] {
                            std::vector<int> all;
                            for (int i = 0; i < static_cast<int>(tabs_.size()); ++i) all.push_back(i);
                            close_tabs(std::move(all));
                          }});
  file.entries.push_back({"关闭已保存的标签", "Ctrl+K U", [this] {
                            std::vector<int> clean;
                            for (int i = 0; i < static_cast<int>(tabs_.size()); ++i)
                              if (!tabs_[static_cast<size_t>(i)].doc->dirty()) clean.push_back(i);
                            close_tabs(std::move(clean));
                          }});
  file.entries.push_back({"重新打开关闭的标签", "Ctrl+Shift+T", [this] { reopen_closed_tab(); }});
  file.entries.push_back({"退出", "Ctrl+Q", [this] { request_quit(); }});

  Menu edit{"编辑", {}};
  edit.entries.push_back({"查找…", "Ctrl+F", [this] { show_find(false); }});
  edit.entries.push_back({"替换…", "Ctrl+H", [this] { show_find(true); }});
  edit.entries.push_back({"在文件中替换…", "Ctrl+Shift+H", [this] { show_replace_in_files(); }});
  edit.entries.push_back({"全局替换保留大小写（开关）", "", [this] { toggle_preserve_case(); }});
  edit.entries.push_back({"撤销全局替换", "", [this] { undo_global_replace(); }});
  edit.entries.push_back({"转到行…", "Ctrl+G", [this] { show_goto_line(); }});
  edit.entries.push_back({"", "", {}, true});
  edit.entries.push_back({"撤销", "Ctrl+Z", [this] {
                            if (Tab* t = active(); t && !t->is_virtual()) t->view->undo();
                          }});
  edit.entries.push_back({"重做", "Ctrl+Shift+Z", [this] {
                            if (Tab* t = active(); t && !t->is_virtual()) t->view->redo();
                          }});
  edit.entries.push_back({"", "", {}, true});
  edit.entries.push_back({"重命名符号", "F2", [this] { rename_symbol(); }});
  edit.entries.push_back({"代码操作…", "Ctrl+.", [this] { show_code_actions(); }});
  edit.entries.push_back({"格式化选区", "Ctrl+K Ctrl+F", [this] { format_selection(); }});
  edit.entries.push_back({"CSV 对齐/缩回", "", [this] { csv_toggle_active(); }});
  edit.entries.push_back({"转换为大写", "", [this] {
                            if (Tab* t = active(); t && !t->is_virtual()) {
                              t->view->transform_selection(true);
                              lsp_dirty_ = true;
                            }
                          }});
  edit.entries.push_back({"转换为小写", "", [this] {
                            if (Tab* t = active(); t && !t->is_virtual()) {
                              t->view->transform_selection(false);
                              lsp_dirty_ = true;
                            }
                          }});
  edit.entries.push_back({"补全提示", "Ctrl+Space", [this] { request_completion(true); }});
  edit.entries.push_back({"撤销光标位置", "Ctrl+U", [this] { cursor_undo(); }});
  edit.entries.push_back({"前进到下一个位置", "Ctrl+Alt+Shift+-", [this] { cursor_redo(); }});
  edit.entries.push_back({"", "", {}, true});
  edit.entries.push_back({"剪切", "Ctrl+X", [this] { copy_selection(true); }});
  edit.entries.push_back({"复制", "Ctrl+C", [this] { copy_selection(false); }});
  edit.entries.push_back({"粘贴", "Ctrl+V", [this] { paste_clipboard(); }});
  edit.entries.push_back({"", "", {}, true});
  edit.entries.push_back({"全选", "Ctrl+A", [this] {
                            if (Tab* t = active(); t && !t->is_virtual()) t->view->select_all();
                          }});
  edit.entries.push_back({"", "", {}, true});
  // 行操作：这些键早就在了，补进菜单和命令面板才找得到
  edit.entries.push_back({"删除行", "Ctrl+Shift+K", [this] {
                            if (Tab* t = active(); t && !t->is_virtual()) t->view->delete_lines();
                          }});
  edit.entries.push_back({"删除前一个词", "Ctrl+Backspace", [this] {
                            if (Tab* t = active(); t && !t->is_virtual()) t->view->delete_word_backward();
                          }});
  edit.entries.push_back({"删除后一个词", "Ctrl+Delete", [this] {
                            if (Tab* t = active(); t && !t->is_virtual()) t->view->delete_word_forward();
                          }});
  edit.entries.push_back({"上移行", "Alt+↑", [this] {
                            if (Tab* t = active(); t && !t->is_virtual()) t->view->move_lines(-1);
                          }});
  edit.entries.push_back({"下移行", "Alt+↓", [this] {
                            if (Tab* t = active(); t && !t->is_virtual()) t->view->move_lines(1);
                          }});
  edit.entries.push_back({"向上复制行", "Shift+Alt+↑", [this] {
                            if (Tab* t = active(); t && !t->is_virtual()) t->view->duplicate_lines(-1);
                          }});
  edit.entries.push_back({"向下复制行", "Shift+Alt+↓", [this] {
                            if (Tab* t = active(); t && !t->is_virtual()) t->view->duplicate_lines(1);
                          }});
  edit.entries.push_back({"增加缩进", "Ctrl+]", [this] {
                            if (Tab* t = active(); t && !t->is_virtual()) t->view->indent_lines(1);
                          }});
  edit.entries.push_back({"减少缩进", "Ctrl+[", [this] {
                            if (Tab* t = active(); t && !t->is_virtual()) t->view->indent_lines(-1);
                          }});
  edit.entries.push_back({"切换行注释", "Ctrl+/", [this] { toggle_comment(); }});
  edit.entries.push_back({"切换块注释", "Shift+Alt+A", [this] { toggle_block_comment(); }});
  edit.entries.push_back({"删除尾随空白", "Ctrl+K Ctrl+X", [this] {
                            if (Tab* t = active(); t && !t->is_virtual()) t->view->trim_trailing_whitespace();
                          }});
  edit.entries.push_back({"", "", {}, true});
  edit.entries.push_back({"排序行（升序）", "", [this] {
                            if (Tab* t = active(); t && !t->is_virtual()) t->view->sort_lines(true);
                          }});
  edit.entries.push_back({"排序行（降序）", "", [this] {
                            if (Tab* t = active(); t && !t->is_virtual()) t->view->sort_lines(false);
                          }});
  edit.entries.push_back({"转置字符", "", [this] {
                            if (Tab* t = active(); t && !t->is_virtual()) t->view->transpose_chars();
                          }});

  Menu select{"选择", {}};
  select.entries.push_back({"全选", "Ctrl+A", [this] {
                              if (Tab* t = active(); t && !t->is_virtual()) t->view->select_all();
                            }});
  select.entries.push_back({"扩展选区", "Shift+Alt+→", [this] {
                              if (Tab* t = active(); t && !t->is_virtual()) t->view->expand_selection(1);
                            }});
  select.entries.push_back({"缩小选区", "Shift+Alt+←", [this] {
                              if (Tab* t = active(); t && !t->is_virtual()) t->view->expand_selection(-1);
                            }});
  select.entries.push_back({"", "", {}, true});
  select.entries.push_back({"选择当前行", "Ctrl+L", [this] {
                              if (Tab* t = active(); t && !t->is_virtual()) t->view->select_current_line();
                            }});
  select.entries.push_back({"选择光标所在单词", "", [this] {
                              if (Tab* t = active(); t && !t->is_virtual()) t->view->select_word_at_cursor();
                            }});
  select.entries.push_back({"选择所有出现", "Ctrl+Shift+L", [this] {
                              if (Tab* t = active(); t && !t->is_virtual()) t->view->select_all_occurrences();
                            }});
  select.entries.push_back({"加入下一个出现", "Ctrl+D", [this] {
                              if (Tab* t = active(); t && !t->is_virtual()) t->view->select_next_occurrence();
                            }});
  select.entries.push_back({"", "", {}, true});
  select.entries.push_back({"添加上方光标", "Ctrl+Alt+↑", [this] {
                              if (Tab* t = active(); t && !t->is_virtual()) t->view->add_cursor(-1);
                            }});
  select.entries.push_back({"添加下方光标", "Ctrl+Alt+↓", [this] {
                              if (Tab* t = active(); t && !t->is_virtual()) t->view->add_cursor(1);
                            }});

  Menu go{"转到", {}};
  go.entries.push_back({"转到定义", "F12", [this] { goto_definition(); }});
  go.entries.push_back({"转到声明", "", [this] { goto_declaration(); }});
  go.entries.push_back({"转到类型定义", "", [this] { goto_type_definition(); }});
  go.entries.push_back({"转到实现", "Ctrl+F12", [this] { goto_implementation(); }});
  go.entries.push_back({"速览定义", "Alt+F12", [this] { peek_definition(); }});
  go.entries.push_back({"转到符号…", "Ctrl+Shift+O", [this] { show_symbols(); }});
  go.entries.push_back({"转到工作区符号…", "Ctrl+T", [this] { workspace_symbols(); }});
  go.entries.push_back({"转到行…", "Ctrl+G", [this] { show_goto_line(); }});
  go.entries.push_back({"切换头/源文件", "Alt+O", [this] { switch_header_source(); }});
  go.entries.push_back({"查找引用", "Shift+F12", [this] { find_references(); }});
  go.entries.push_back({"调用层级", "Shift+Alt+H", [this] { show_call_hierarchy(); }});
  go.entries.push_back({"类型层级", "Shift+Alt+T", [this] { show_type_hierarchy(); }});
  go.entries.push_back({"跳到配对括号", "Ctrl+Shift+\\", [this] {
                          if (Tab* t = active(); t && !t->is_virtual()) t->view->goto_matching_bracket();
                        }});
  go.entries.push_back({"", "", {}, true});
  go.entries.push_back({"后退", "Ctrl+Alt+-", [this] { cursor_undo(); }});
  go.entries.push_back({"前进", "Ctrl+Alt+Shift+-", [this] { cursor_redo(); }});
  go.entries.push_back({"", "", {}, true});
  go.entries.push_back({"下一个问题", "F8", [this] { goto_problem(1); }});
  go.entries.push_back({"上一个问题", "Shift+F8", [this] { goto_problem(-1); }});

  Menu view{"视图", {}};
  view.entries.push_back({"命令面板", "Ctrl+Shift+P", [this] { show_commands(); }});
  view.entries.push_back({"", "", {}, true});

  view.entries.push_back({"侧边栏", "Ctrl+B", [this] { toggle_sidebar(); }});
  view.entries.push_back({"端口", "Ctrl+Alt+O", [this] { toggle_ports(); }});
  view.entries.push_back({"IPython 面板", "Ctrl+Shift+X", [this] { toggle_ipython_panel(); }});
  view.entries.push_back({"输出面板", "Ctrl+Shift+U", [this] { toggle_panel(); }});
  view.entries.push_back({"清空输出", "", [this] { panel_.clear(); }});
  view.entries.push_back({"重新启动语言服务器", "", [this] { restart_language_server(); }});
  view.entries.push_back({"拆分编辑器（右）", "Ctrl+\\", [this] { toggle_split(); }});
  view.entries.push_back({"拆分编辑器（下）", "", [this] { toggle_split_down(); }});
  view.entries.push_back({"交换两侧标签", "Ctrl+Alt+←/→", [this] { swap_groups(); }});
  view.entries.push_back({"在侧边打开当前标签", "Ctrl+Alt+O", [this] { open_to_side(active_); }});
  view.entries.push_back({"面板停靠右侧", "Ctrl+Alt+P", [this] { toggle_panel_right(); }});
  view.entries.push_back({"侧边栏停靠右侧", "Ctrl+Alt+S", [this] { toggle_sidebar_right(); }});
  view.entries.push_back({"折叠全部", "Ctrl+K Ctrl+0", [this] {
                           if (Tab* t = active(); t && !t->is_virtual()) t->view->fold_all();
                         }});
  view.entries.push_back({"展开全部", "Ctrl+K Ctrl+J", [this] {
                           if (Tab* t = active(); t && !t->is_virtual()) t->view->unfold_all();
                         }});
  view.entries.push_back({"聚焦资源管理器", "Ctrl+Shift+E", [this] {
                           sidebar_open_ = true;
                           side_tab_ = SideTab::Explorer;
                           set_focus(FocusArea::Sidebar);
                           sidebar_.focus_row();
                           layout_views();
                         }});
  view.entries.push_back({"Markdown 预览", "Ctrl+Shift+V", [this] { toggle_markdown_preview(); }});
  view.entries.push_back({"在文件树中定位", "Ctrl+Shift+E", [this] {
                           sidebar_open_ = true;
                           side_tab_ = SideTab::Explorer;
                           layout_views();
                           if (Tab* t = active()) sidebar_.reveal(ws_abs(t->doc->path()));
                         }});
  view.entries.push_back({"禅模式", "Ctrl+K Z", [this] { toggle_zen(); }});
  view.entries.push_back({"大纲", "", [this] { toggle_outline(); }});
  view.entries.push_back({"切换活动栏", "", [this] {
                            activity_hidden_ = !activity_hidden_;
                            layout_views();
                          }});
  view.entries.push_back({"切换状态栏", "", [this] {
                            status_hidden_ = !status_hidden_;
                            layout_views();
                          }});
  view.entries.push_back({"切换空白字符显示", "", [this] {
                            if (Tab* t = active(); t && !t->is_virtual()) t->view->toggle_render_whitespace();
                          }});
  view.entries.push_back({"自动换行 (Word Wrap)", "Alt+Z", [this] { toggle_word_wrap(); }});
  view.entries.push_back({"缩略图", "", [this] { toggle_minimap(); }});
  view.entries.push_back({"代码折叠", "", [this] { toggle_folds(); }});
  view.entries.push_back({"", "", {}, true});
  view.entries.push_back({"放大字号", "Ctrl+=", [this] { zoom(1); }});
  view.entries.push_back({"缩小字号", "Ctrl+-", [this] { zoom(-1); }});
  view.entries.push_back({"重置缩放", "Ctrl+0", [this] { zoom(0); }});
  view.entries.push_back({"界面缩放…", "", [this] { pick_ui_scale(); }});
  view.entries.push_back({"", "", {}, true});
  for (const ThemeEntry& e : all_themes()) {
    view.entries.push_back({e.name, "", [this, name = std::string(e.name)] {
                                            settings_.set_theme(name);
                                            set_theme(resolve_theme(name));
                                            save_settings();
                                          }});
  }

  Menu build{"生成", {}};
  build.entries.push_back({"C++", "", {}, false, true, true});
  build.entries.push_back({"新增 C++ 配置…", "", [this] { add_cpp_launch_config(); }});
  build.entries.push_back({"构建项目", "F7", [this] { build_project(); }});
  build.entries.push_back({"清理并重新构建", "Ctrl+F7", [this] { rebuild_project(); }});
  build.entries.push_back({"", "", {}, true});
  build.entries.push_back({"Python", "", {}, false, true, true});
  build.entries.push_back({"新增 Python 配置…", "", [this] { add_python_launch_config(); }});
  build.entries.push_back(
      {"开关 IPython 面板", "Ctrl+Shift+X", [this] { toggle_ipython_panel(); }});

  Menu run{"运行", {}};
  run.entries.push_back(
      {"开始调试 / 继续", "F5", [this] { debug_start_or_continue(); }});
  run.entries.push_back({"暂停调试", "", [this] { debug_pause(); }});
  run.entries.push_back(
      {"下一步（单步跳过）", "F10", [this] { debug_step_over(); }});
  run.entries.push_back(
      {"进入函数（单步进入）", "F11", [this] { debug_step_in(); }});
  run.entries.push_back(
      {"跳出函数（单步跳出）", "Shift+F11", [this] { debug_step_out(); }});
  run.entries.push_back({"选择运行项目…", "", [this] { choose_run_project(); }});
  run.entries.push_back(
      {"重新启动调试", "Ctrl+Shift+F5", [this] { debug_restart(); }});
  run.entries.push_back({"停止调试", "Shift+F5", [this] {
                           if (debug_active_) debug_stop();
                         }});
  run.entries.push_back({"", "", {}, true});
  run.entries.push_back({"C++", "", {}, false, true, true});
  run.entries.push_back({"非调试运行 C++ 程序", "", [this] { run_cpp_program(); }});
  run.entries.push_back({"", "", {}, true});
  run.entries.push_back({"Python", "", {}, false, true, true});
  run.entries.push_back(
      {"非调试运行 Python 文件", "Ctrl+F5", [this] { run_python_program(); }});
  run.entries.push_back(
      {"在 IPython 中运行当前文件", "", [this] { run_file_in_ipython(); }});
  run.entries.push_back({"发送到 IPython", "Shift+Enter", [this] { send_to_repl(); }});
  run.entries.push_back({"重启 IPython（清空变量）", "", [this] { restart_ipython(); }});
  run.entries.push_back({"清空 IPython 控制台", "", [this] { clear_ipython(); }});
  run.entries.push_back({"附加到 Python 调试端口…", "", [this] {
                           prompt_.open("附加到 Python（host:port）", "127.0.0.1:5678",
                                        [this](const std::string& text) {
                                          if (!text.empty()) debug_attach_python(text);
                                        });
                         }});
  run.entries.push_back({"", "", {}, true});
  run.entries.push_back({"调试工具", "", {}, false, true, true});
  run.entries.push_back({"切换断点", "F9", [this] { toggle_breakpoint(); }});
  run.entries.push_back({"设置条件断点…", "", [this] { set_condition_breakpoint(); }});
  run.entries.push_back({"删除所有断点", "", [this] { delete_all_breakpoints(); }});
  run.entries.push_back({"求值表达式…", "", [this] { evaluate_expression(); }});
  run.entries.push_back({"添加监视…", "", [this] { add_watch(); }});
  run.entries.push_back({"清除所有监视", "", [this] { clear_watches(); }});
  run.entries.push_back(
      {"打开调试控制台", "Ctrl+Shift+Y", [this] { open_debug_console(); }});
  run.entries.push_back(
      {"切换未捕获异常断点", "", [this] { toggle_exception_breakpoints(0); }});
  run.entries.push_back(
      {"切换已捕获异常断点", "", [this] { toggle_exception_breakpoints(1); }});
  // 仅命令面板可见：保留快捷键入口，不把「运行」下拉撑长。
  run.entries.push_back(
      {"运行任务…", "Ctrl+Shift+B", [this] { run_task(); }, false, true, false, true});
  run.entries.push_back({"停止运行/构建", "", [this] {
                           if (debug_active_)
                             debug_stop();
                           else
                             stop_process();
                         },
                         false, true, false, true});
  run.entries.push_back(
      {"Python 交互（REPL）", "", [this] { toggle_repl(); }, false, true, false, true});

  Menu menu_term{"终端", {}};
  menu_term.entries.push_back({"新建终端", "Ctrl+Shift+`", [this] { term_new_tab(); }});
  menu_term.entries.push_back({"拆分终端", "Ctrl+Shift+5", [this] { toggle_term_split(); }});
  menu_term.entries.push_back({"切换终端", "Ctrl+`", [this] { toggle_terminal(); }});
  menu_term.entries.push_back({"关闭终端标签", "", [this] { term_close_tab(term_active_); }});
  menu_term.entries.push_back({"清空终端", "", [this] { term().clear(); }});
  menu_term.entries.push_back({"终止终端", "", [this] {
                            if (term().running()) {
                              term_kill_[static_cast<size_t>(term_active_)] = 1;
                              term().clear();
                            }
                          }});

  Menu menu_scm{"源代码管理", {}};
  menu_scm.entries.push_back({"打开提交图谱 (Git Log)", "", [this] { open_git_log(); }});
  menu_scm.entries.push_back({"分支与标签管理…", "", [this] { show_branch_picker(); }});
  menu_scm.entries.push_back({"储藏管理 (Stash)…", "", [this] { show_stash_manager(); }});
  menu_scm.entries.push_back({"切换 Git Blame 边栏", "Alt+B", [this] { toggle_git_blame(); }});
  menu_scm.entries.push_back({"", "", {}, true});
  menu_scm.entries.push_back({"获取 (Fetch)", "", [this] { git_fetch(); }});
  menu_scm.entries.push_back({"拉取 (Pull)", "", [this] { git_pull(); }});
  menu_scm.entries.push_back({"推送 (Push)", "", [this] { git_push(); }});
  menu_scm.entries.push_back({"同步", "", [this] { git_sync(); }});
  menu_scm.entries.push_back({"", "", {}, true});
  menu_scm.entries.push_back({"刷新状态", "", [this] { scm_refresh(); }});

  Menu help{"帮助", {}};
  help.entries.push_back({"快捷键表", "Ctrl+K Ctrl+S", [this] { show_shortcuts(); }});
  help.entries.push_back({"关于", "", [this] { show_about(); }});

  menu_.add(std::move(file));
  menu_.add(std::move(edit));
  menu_.add(std::move(select));
  menu_.add(std::move(go));
  menu_.add(std::move(view));
  menu_.add(std::move(build));
  menu_.add(std::move(run));
  menu_.add(std::move(menu_term));
  menu_.add(std::move(menu_scm));
  menu_.add(std::move(help));
}


void Workspace::set_native_menu(bool on) {
  full_repaint_ = true;
  if (native_menu_ == on) return;
  native_menu_ = on;
  if (on) menu_.close();
  layout_views();
}


void Workspace::show_about() {
  std::vector<Picker::Item> items;
  items.push_back({"Quanta 原生 IDE", "C++ / Cairo 自绘", {}});
  items.push_back({"版本", core::app_version(), {}});
  items.push_back({"构建", std::string(__DATE__) + " " + std::string(__TIME__), {}});
  items.push_back({"渲染", renderer_name_, {}});
  items.push_back({"语言服务", "clangd / " + core::python_lsp_auto_order_text(" / "), {}});
  items.push_back({"调试", "DAP（debugpy / gdb / lldb-dap）", {}});
  picker_.open("关于", std::move(items));
}


void Workspace::pick_theme() {
  std::vector<Picker::Item> items;
  for (const ThemeEntry& e : all_themes()) {
    items.push_back(Picker::Item{e.name, settings_.theme() == e.name ? "当前" : "",
                                 [this, name = std::string(e.name)] {
                                   settings_.set_theme(name);
                                   set_theme(resolve_theme(name));
                                   save_settings();
                                 }});
  }
  picker_.open("选择颜色主题", std::move(items));
}


void Workspace::toggle_zen() {
  zen_ = !zen_;
  if (zen_) {
    zen_sidebar_ = sidebar_open_;
    zen_panel_ = panel_.visible() || term().visible() || problems_view_.visible();
    problems_view_.set_visible(false);
  } else {
    sidebar_open_ = zen_sidebar_;
  }
  layout_views();
}


void Workspace::toggle_sidebar() {
  sidebar_open_ = !sidebar_open_;
  layout_views();
  find_.place(Rect{editor_x_, editor_top_, content_w(),
                   static_cast<double>(h_) - menu_h() - tab_h()});
}


void Workspace::toggle_minimap() {
  minimap_on_ = !minimap_on_;
  for (auto& tab : tabs_) tab.view->set_minimap(minimap_on_);
}


void Workspace::toggle_folds() {
  folds_on_ = !folds_on_;
  for (auto& tab : tabs_) tab.view->set_folds(folds_on_);
}


void Workspace::toggle_word_wrap() {
  const bool next = !settings_.wrap();
  settings_.set_wrap(next);
  for (Tab& tab : tabs_) {
    if (tab.content && tab.content->supports_word_wrap()) tab.content->set_word_wrap(next);
  }
  if (!root_dir_.empty()) save_settings();
}


void Workspace::ensure_root(const std::string& hint) {
  if (root_set_) return;
  if (hint.empty() && !is_remote()) return;  // 空文件新建不把当前 cwd（Finder 下为 "/"）当作工程根。
  if (is_remote()) {
    std::string dir = hint.empty() ? vfs_ref().home_dir() : ws_parent(ws_abs(hint));
    if (dir.empty()) dir = "/";
    root_dir_ = ws_abs(dir);
    sidebar_.set_root(root_dir_);
  } else {
    root_dir_ = ws_abs(ws_parent(hint));
    if (root_dir_.empty()) root_dir_ = ".";
    sidebar_.set_root(hint);
  }
  root_set_ = true;
  auto_single_file_root_ = true;
  load_settings();
  layout_views();
  scm_refresh();
  // 单文件打开只临时推断根路径，不覆盖用户显式打开的 last_workspace_。
}


void Workspace::set_theme(const Theme& theme) {
  full_repaint_ = true;
  owned_theme_ = theme;
  if (theme.name && *theme.name) settings_.set_theme(theme.name);
  for (Tab& t : tabs_) t.view->set_theme(owned_theme_);
  if (on_theme_changed) on_theme_changed(owned_theme_);
}


Rect Workspace::tab_pane_rect(const Tab& t) const {
  const double eh = std::max(0.0, work_bottom() - editor_top_ - bottom_h_);
  if (!split_on()) return Rect{editor_x_, editor_top_, std::max(0.0, content_w()), eh};
  const bool is_second =
      split_tab_ >= 0 && split_tab_ < static_cast<int>(tabs_.size()) &&
      &t == &tabs_[static_cast<size_t>(split_tab_)];
  if (split_h_) {
    const double top_h = std::max(0.0, split_y_ - editor_top_ - 1);
    const double bot_h = std::max(0.0, eh - top_h - 2);
    return is_second ? Rect{editor_x_, split_y_ + 1, content_w(), bot_h}
                     : Rect{editor_x_, editor_top_, content_w(), top_h};
  }
  const double left_w = std::max(0.0, split_x_ - editor_x_ - 1);
  const double right_w = std::max(0.0, content_right_ - (split_x_ + 1));
  return is_second ? Rect{split_x_ + 1, editor_top_, right_w, eh}
                   : Rect{editor_x_, editor_top_, left_w, eh};
}

void Workspace::zoom(int delta) {
  if (Tab* hovered = pane_tab_at(last_x_, last_y_);
      hovered && hovered->image() && last_x_ >= editor_x_ && last_x_ < content_right_ &&
      last_y_ >= editor_top_ && last_y_ < work_bottom() - bottom_h_) {
    hovered->image()->place(tab_pane_rect(*hovered));
    hovered->image()->zoom_at(last_x_, last_y_, delta);
    full_repaint_ = true;
    return;
  }
  if (Tab* cur = active(); cur && cur->image()) {
    cur->image()->place(tab_pane_rect(*cur));
    cur->image()->zoom_center(delta);
    full_repaint_ = true;
    return;
  }
  if (Tab* cur = active(); cur && cur->pdf()) {
    cur->pdf()->place(tab_pane_rect(*cur));
    cur->pdf()->zoom_step(delta);
    full_repaint_ = true;
    return;
  }
  constexpr int kMin = 9;
  constexpr int kMax = 32;
  const int px = delta == 0 ? 15 : std::clamp(font_px_ + delta, kMin, kMax);
  if (px == font_px_) return;
  full_repaint_ = true;
  font_px_ = px;
  settings_.set_font_px(px);
  save_settings();
  if (on_zoom) on_zoom();
}

void Workspace::set_ui_scale(double scale) {
  const double clamped = scale <= 0.0 ? 0.0 : std::clamp(scale, 1.0, 3.0);
  if (std::abs(settings_.ui_scale() - clamped) < 1e-4 &&
      std::abs(applied_ui_scale_ - clamped) < 1e-4) {
    return;
  }
  settings_.set_ui_scale(clamped);
  apply_settings_now();
  save_settings();
  save_global_state();
}

void Workspace::step_ui_scale(int delta) {
  static constexpr double kSteps[5] = {1.0, 1.25, 1.5, 1.75, 2.0};
  const double cur = settings_.ui_scale() > 0.0 ? settings_.ui_scale() : 1.0;
  int idx = 0;
  double best = 99.0;
  for (int i = 0; i < 5; ++i) {
    const double d = std::abs(cur - kSteps[i]);
    if (d < best) {
      best = d;
      idx = i;
    }
  }
  idx = std::clamp(idx + (delta >= 0 ? 1 : -1), 0, 4);
  set_ui_scale(kSteps[idx]);
}

void Workspace::pick_ui_scale() {
  struct Opt {
    const char* label;
    double val;
  };
  static constexpr Opt kOpts[6] = {
      {"自动（跟随系统 DPI / 环境变量）", 0.0},
      {"100%", 1.0},
      {"125%", 1.25},
      {"150%", 1.5},
      {"175%", 1.75},
      {"200%", 2.0},
  };
  std::vector<Picker::Item> items;
  for (const Opt& o : kOpts) {
    const bool active =
        (o.val == 0.0 && settings_.ui_scale() <= 0.0) ||
        (o.val > 0.0 && std::abs(settings_.ui_scale() - o.val) < 1e-4);
    items.push_back(
        {o.label, active ? "当前" : "", [this, v = o.val] { set_ui_scale(v); }});
  }
  picker_.open("选择界面缩放倍率", std::move(items));
}

void Workspace::apply_settings() {
  if (!settings_.take_changed()) return;
  const bool ui_scale_changed = std::abs(settings_.ui_scale() - applied_ui_scale_) > 1e-4;
  apply_settings_now();
  save_settings();
  if (ui_scale_changed) save_global_state();
}


void Workspace::apply_settings_now() {
  set_theme(resolve_theme(settings_.theme()));
  const bool font_changed = settings_.font_px() != font_px_;
  const bool glyph_changed = settings_.resolved_glyph_mode() != applied_glyph_mode_;
  const bool ui_scale_changed = std::abs(settings_.ui_scale() - applied_ui_scale_) > 1e-4;
  const bool tab_wrap_changed = settings_.tab_wrap() != tab_wrap_;
  if (font_changed) font_px_ = settings_.font_px();
  if (glyph_changed) applied_glyph_mode_ = settings_.resolved_glyph_mode();
  if (ui_scale_changed) {
    applied_ui_scale_ = settings_.ui_scale();
    full_repaint_ = true;
  }
  const bool py_lsp_changed =
      core::normalize_python_lsp_id(settings_.python_lsp()) != py_lsp_status_.configured_id ||
      settings_.python_lsp_command() != py_lsp_status_.configured_custom_cmd;
  if (py_lsp_changed) {
    restart_python_lsp();
  }
  tab_wrap_ = settings_.tab_wrap();
  if ((font_changed || glyph_changed) && metrics_ready_ && on_zoom) {
    // 字号或字形栅格化模式变化都需要重建绘图设备与 scaled font 缓存。
    on_zoom();
  }
  if (ui_scale_changed && metrics_ready_) {
    if (on_ui_scale) on_ui_scale();
    else if (on_zoom) on_zoom();
  }
  if (tab_wrap_changed) layout_views();
  const bool smooth = settings_.smooth_scroll();
  sidebar_.set_smooth_scroll(smooth);
  search_view_.set_smooth_scroll(smooth);
  scm_.set_smooth_scroll(smooth);
  outline_.set_smooth_scroll(smooth);
  debug_panel_.set_smooth_scroll(smooth);
  remote_panel_.set_smooth_scroll(smooth);
  problems_view_.set_smooth_scroll(smooth);
  ports_view_.set_smooth_scroll(smooth);
  data_panel_.set_smooth_scroll(smooth);
  settings_.set_smooth_scroll(smooth);
  for (Tab& t : tabs_) {
    t.view->set_show_numbers(settings_.line_numbers());
    t.view->set_status_visible(false);
    t.view->set_indent_width(settings_.indent());
    t.view->set_use_tabs(settings_.use_tabs());
    t.view->set_word_wrap(settings_.wrap());
    t.view->set_smooth_scroll(smooth);
    t.view->set_minimap(minimap_on_);
    t.view->set_folds(folds_on_ && t.doc->line_count() <= kFoldLineLimit);
    if (t.content) t.content->set_smooth_scroll(smooth);
    if (t.content && t.content->supports_word_wrap()) t.content->set_word_wrap(settings_.wrap());
  }
  lsp_dirty_ = true;
}


void Workspace::load_global_state() {
  std::ifstream in(io_path(global_state_path()));
  if (!in) return;
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  std::string err;
  const core::Json j = core::Json::parse(text, &err);
  if (!err.empty() || !j.is_object()) return;
  if (const core::Json* last = j.find("last_workspace"); last && last->is_string())
    last_workspace_ = last->str();
  const auto read_list = [&j](const char* key, std::vector<std::string>& out) {
    const core::Json* node = j.find(key);
    if (!node || !node->is_array()) return;
    if (const core::Json::Array* items = node->array_items())
      for (const core::Json& item : *items)
        if (item.is_string()) out.push_back(item.str());
  };
  read_list("workspaces", recent_workspaces_);
  read_list("recent_files", recent_files_);
  if (const core::Json* sc = j.find("ui_scale")) {
    settings_.set_ui_scale(Settings::parse_ui_scale(*sc));
    applied_ui_scale_ = settings_.ui_scale();
  }
}


void Workspace::save_global_state() {
  if (!persist_enabled_) return;
  const std::filesystem::path p = io_path(global_state_path());
  std::error_code ec;
  std::filesystem::create_directories(p.parent_path(), ec);
  std::ofstream out(p, std::ios::trunc);
  if (!out) return;
  core::Json j = core::Json::object();
  j.set("last_workspace", core::Json(last_workspace_));
  if (settings_.ui_scale() > 0.0)
    j.set("ui_scale", core::Json(settings_.ui_scale()));
  else
    j.set("ui_scale", core::Json("auto"));
  core::Json workspaces = core::Json::array();
  for (const std::string& w : recent_workspaces_) workspaces.push(core::Json(w));
  j.set("workspaces", std::move(workspaces));
  core::Json files = core::Json::array();
  for (const std::string& f : recent_files_) files.push(core::Json(f));
  j.set("recent_files", std::move(files));
  out << j.dump() << '\n';
}


void Workspace::touch_workspace(const std::string& dir) {
  const std::string abs = ws_abs(dir);
  last_workspace_ = abs;
  erase_same_path(recent_workspaces_, abs);
  recent_workspaces_.insert(recent_workspaces_.begin(), abs);
  if (recent_workspaces_.size() > 10) recent_workspaces_.resize(10);
  save_global_state();
}


void Workspace::touch_recent_file(const std::string& path) {
  const std::string abs = ws_abs(path);
  erase_same_path(recent_files_, abs);
  recent_files_.insert(recent_files_.begin(), abs);
  if (recent_files_.size() > 20) recent_files_.resize(20);
  save_global_state();
}


std::vector<std::string> Workspace::recent_file_list() const {
  // 绘制阶段每帧都会调这里：严禁触发本地 ::stat()/equivalent（macOS 上 /home 会进 autofs 阻塞内核），
  // 只用纯字符串归一化去重，远端模式也绝不混入本机 recent_files_。
  auto norm_cmp = [](const std::string& p) {
    return core::posix_normalize(p);
  };
  std::vector<std::string> out;
  if (is_remote()) {
    for (const std::string& p : recent_paths_) {
      if (p.empty() || ws_filename(p) == ".DS_Store") continue;
      if (std::none_of(out.begin(), out.end(),
                       [&](const std::string& item) { return norm_cmp(item) == norm_cmp(p); }))
        out.push_back(p);
    }
    if (out.size() > 15) out.resize(15);
    return out;
  }
  for (const std::string& p : recent_files_) {
    if (p.empty() || ws_filename(p) == ".DS_Store") continue;
    out.push_back(p);
  }
  for (const std::string& p : recent_paths_) {
    if (p.empty() || ws_filename(p) == ".DS_Store") continue;
    if (std::none_of(out.begin(), out.end(),
                     [&](const std::string& item) { return norm_cmp(item) == norm_cmp(p); }))
      out.push_back(p);
  }
  if (out.size() > 15) out.resize(15);
  return out;
}


void Workspace::show_recent_workspaces() {
  if (recent_workspaces_.empty()) return;
  std::vector<Picker::Item> items;
  for (const std::string& dir : recent_workspaces_) {
    const std::filesystem::path fp(dir);
    items.push_back(
        Picker::Item{fp.filename().string(), dir, [this, dir] { open_folder_ui(dir); }});
  }
  picker_.open("最近打开的工作区", std::move(items));
}


std::string Workspace::normalized_root_key(const std::string& dir) const {
  std::string norm = ws_abs(dir);
  std::replace(norm.begin(), norm.end(), '\\', '/');
  while (norm.size() > 1 && norm.back() == '/') {
    if (norm.size() == 3 && norm[1] == ':') break;  // Windows 盘符根 C:/ 保留末尾 /
    norm.pop_back();
  }
  if (is_remote()) return vfs_ref().target_label() + ":" + norm;
  return norm;
}


std::string Workspace::workspace_state_file() const {
  if (root_dir_.empty()) return {};
  return core::workspace_data_dir(normalized_root_key(root_dir_)) + "/state.json";
}


std::string Workspace::workspace_recovery_dir() const {
  if (root_dir_.empty()) return {};
  return core::workspace_data_dir(normalized_root_key(root_dir_)) + "/recovery";
}


std::string Workspace::file_history_dir(const std::string& file_path) const {
  if (root_dir_.empty() || file_path.empty()) return {};
  std::string key = ws_rel(ws_abs(file_path), root_dir_);
  if (key.empty() || key == ".") key = ws_filename(file_path);
  std::replace(key.begin(), key.end(), '\\', '/');
  std::replace(key.begin(), key.end(), '/', '_');
  return core::workspace_cache_dir("history", normalized_root_key(root_dir_)) + "/" + key;
}


std::string Workspace::single_file_bin_dir(const std::string& file_dir) const {
  const std::string norm = normalized_root_key(file_dir.empty() ? "." : file_dir);
  if (is_remote()) {
    return vfs_ref().join_path(vfs_ref().home_dir(),
                               ".cache/quanta/run/" + core::workspace_hash(norm));
  }
  std::string dir = core::workspace_cache_dir("run", norm);
  if (has_non_ascii(norm) && has_non_ascii(dir)) {
    // Windows 中文用户名下 LOCALAPPDATA 含非 ASCII 字符时，改用纯 ASCII 临时目录，不污染源码目录。
    std::error_code ec;
    const std::string tmp = core::from_path(std::filesystem::temp_directory_path(ec));
    if (!ec && !tmp.empty() && !has_non_ascii(tmp)) {
      return core::join_path(tmp, "quanta-run/" + core::workspace_hash(norm));
    }
  }
  return dir;
}


void Workspace::load_settings(const std::string* prefetched_proj_cfg, bool skip_sidebar_sync) {
  const std::string state_path = workspace_state_file();
  const std::string project_cfg_path = ws_join(root_dir_, ".quanta/settings.json");
  auto read_local_json = [](const std::string& p, core::Json& out) -> bool {
    std::ifstream in(io_path(p));
    if (!in) return false;
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::string err;
    out = core::Json::parse(text, &err);
    return err.empty() && out.is_object();
  };
  core::Json j = core::Json::object();
  bool has_state = !state_path.empty() && read_local_json(state_path, j);
  core::Json proj_cfg = core::Json::object();
  bool has_proj = false;
  {
    std::string proj_text;
    std::string err;
    const bool ok = prefetched_proj_cfg ? !prefetched_proj_cfg->empty()
                                        : ws_read_file(project_cfg_path, proj_text);
    const std::string& src = prefetched_proj_cfg ? *prefetched_proj_cfg : proj_text;
    if (ok) {
      proj_cfg = core::Json::parse(src, &err);
      has_proj = err.empty() && proj_cfg.is_object();
    }
  }
  if (!has_state) {
    if (!has_proj) {
      settings_.set_expanded({});
      if (!skip_sidebar_sync) sidebar_.set_expanded({});
      return;
    }
    // 兼容旧版：首次迁移时读取一次项目内的 .quanta/settings.json，之后只写回用户状态目录。
    j = proj_cfg;
  }
  if (const core::Json* recent = j.find("recent"); recent && recent->is_array()) {
    if (const core::Json::Array* items = recent->array_items()) {
      for (const core::Json& item : *items)
        if (item.is_string()) recent_paths_.push_back(item.str());
    }
  }
  if (const core::Json* session = j.find("session"); session && session->is_array()) {
    if (const core::Json::Array* items = session->array_items()) {
      for (const core::Json& item : *items)
        if (item.is_string()) session_files_.push_back(item.str());
    }
  }
  const std::string rec_dir = workspace_recovery_dir();
  if (const core::Json* recovery = j.find("recovery"); recovery && recovery->is_array()) {
    if (const core::Json::Array* items = recovery->array_items()) {
      for (const core::Json& item : *items) {
        const core::Json* path = item.find("path");
        const core::Json* text = item.find("text");
        const core::Json* file = item.find("file");
        std::string content;
        if (text && text->is_string()) {
          content = text->str();  // 旧格式/未命名标签仍内嵌
        } else if (file && file->is_string()) {
          const std::string name = file->str();
          // 只接受快照目录里的普通文件名，settings 被手改也不能读目录外内容。
          if (!name.empty() && name.find('/') == std::string::npos &&
              name.find('\\') == std::string::npos) {
            if (!rec_dir.empty()) {
              content = core::read_all(core::from_path(to_path(rec_dir) / name));
            }
            if (content.empty()) {
              content = core::read_all(core::from_path(
                  to_path(root_dir_) / ".quanta" / "recovery" / name));
            }
          }
        }
        if (path && path->is_string() && !content.empty())
          session_recovery_.push_back(RecoveryEntry{path->str(), std::move(content)});
      }
    }
  }
  if (const core::Json* cursors = j.find("cursors"); cursors && cursors->is_array()) {
    if (const core::Json::Array* items = cursors->array_items()) {
      for (const core::Json& item : *items) {
        const core::Json* path = item.find("path");
        const core::Json* row = item.find("row");
        const core::Json* col = item.find("col");
        if (path && path->is_string() && row && col) {
          const core::Json* anchor = item.find("anchor");
          const core::Json* selected = item.find("selected");
          const core::Json* scroll = item.find("scroll");
          session_cursors_.push_back(SessionCursor{
              path->str(), static_cast<int>(row->number()), static_cast<size_t>(col->number()),
              anchor ? static_cast<size_t>(anchor->number()) : static_cast<size_t>(col->number()),
              selected && selected->boolean(), scroll ? static_cast<int>(scroll->number()) : 0});
        }
      }
    }
  }
  if (const core::Json* active = j.find("active")) session_active_ = static_cast<int>(active->number());
  if (const core::Json* split = j.find("split")) session_split_ = static_cast<int>(split->number());
  if (const core::Json* horizontal = j.find("split_h")) session_split_h_ = horizontal->boolean();
  if (const core::Json* focus = j.find("focus_right")) session_focus_right_ = focus->boolean();
  bool loaded_breakpoints = false;
  if (const core::Json* bps = j.find("breakpoints"); bps && bps->is_array()) {
    if (const core::Json::Array* items = bps->array_items()) {
      for (const core::Json& item : *items) {
        const core::Json* path = item.find("path");
        const core::Json* line = item.find("line");
        if (!path || !path->is_string() || !line || !line->is_number()) continue;
        const int ln = static_cast<int>(line->number());
        if (ln <= 0) continue;
        const std::string file_path = path->str();
        if (file_path.empty()) continue;
        breakpoints_[file_path].insert(ln);
        if (const core::Json* cond = item.find("condition");
            cond && cond->is_string() && !cond->str().empty())
          bp_conditions_[file_path][ln] = cond->str();
        if (const core::Json* log = item.find("log");
            log && log->is_string() && !log->str().empty())
          bp_logs_[file_path][ln] = log->str();
        loaded_breakpoints = true;
      }
    }
  }
  if (loaded_breakpoints) {
    refresh_breakpoints();
    lsp_dirty_ = true;
  }
  if (const core::Json* roots = j.find("roots"); roots && roots->is_array()) {
    if (const core::Json::Array* items = roots->array_items()) {
      for (const core::Json& item : *items)
        if (item.is_string()) extra_roots_.push_back(item.str());
    }
    if (!extra_roots_.empty()) sync_sidebar_roots();
  }
  auto strip_display_local = [](core::Json& cfg) {
    if (!cfg.is_object()) return;
    if (const auto* map = cfg.object_items()) {
      core::Json filtered = core::Json::object();
      for (const auto& [k, v] : *map) {
        if (k == "theme" || k == "font_size" || k == "glyph_mode" || k == "vnc_glyph_mode" ||
            k == "smooth_scroll" || k == "sidebar_width" || k == "ui_scale") {
          continue;
        }
        filtered.set(k, v);
      }
      cfg = std::move(filtered);
    }
  };
  // 界面缩放是单机显示器级的全局设置（存在 state.json），不随单个工程或远端工程状态覆盖本机显示器。
  if (is_remote()) {
    // 远端工程的字体字号、主题、光栅化与侧栏宽度不覆盖本机显示设置（例如 4K Linux 与 Mac 互连）。
    strip_display_local(j);
    strip_display_local(proj_cfg);
  } else {
    if (j.find("ui_scale") != nullptr) {
      if (const auto* map = j.object_items()) {
        core::Json filtered = core::Json::object();
        for (const auto& [k, v] : *map) {
          if (k != "ui_scale") filtered.set(k, v);
        }
        j = std::move(filtered);
      }
    }
    if (has_state && has_proj) strip_display_local(proj_cfg);
  }
  settings_.load(j);
  if (has_state && has_proj) {
    // 若用户手动在项目内建了 .quanta/settings.json（可进 Git 的团队规范），以只读方式叠加覆盖。
    settings_.load(proj_cfg);
  }
  if (!theme_override_.empty()) settings_.set_theme(theme_override_);
  settings_.take_changed();
  apply_settings_now();
  if (!skip_sidebar_sync) sidebar_.set_expanded(settings_.expanded());
  side_w_ = std::clamp(settings_.sidebar_width(), Sidebar::kMinWidth, Sidebar::kMaxWidth);
}


void Workspace::save_settings() {
  if (!persist_enabled_) return;
  if (root_dir_.empty()) return;
  const std::string state_path = workspace_state_file();
  if (state_path.empty()) return;
  const std::filesystem::path state_file = io_path(state_path);
  const std::filesystem::path dir = state_file.parent_path();
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  std::ofstream out(state_file, std::ios::trunc);
  if (!out) return;
  core::Json saved = settings_.save();
  core::Json recent = core::Json::array();
  for (const std::string& path : recent_paths_) recent.push(core::Json(path));
  saved.set("recent", std::move(recent));
  core::Json roots = core::Json::array();
  for (const std::string& r : extra_roots_) roots.push(core::Json(r));
  saved.set("roots", std::move(roots));
  core::Json recovery = core::Json::array();
  std::set<std::string> keep_recovery;
  const std::filesystem::path recovery_dir = io_path(workspace_recovery_dir());
  if (!suppress_recovery_) {
    std::filesystem::create_directories(recovery_dir, ec);
    for (const Tab& t : tabs_) {
      if (t.is_virtual() || !t.doc->dirty()) continue;
      const std::string full = ws_abs(t.doc->path());
      core::Json entry = core::Json::object();
      entry.set("path", core::Json(t.doc->path().empty() ? std::string() : full));
      if (!t.doc->path().empty()) {
        // 未保存内容放独立快照文件：settings.json 不再被整篇大文件撑大，也少一次 JSON 转义。
        char name[40] = {};
        const size_t hash = std::hash<std::string>{}(full);
        std::snprintf(name, sizeof(name), "%016llx.txt", static_cast<unsigned long long>(hash));
        const std::filesystem::path file = recovery_dir / name;
        if (core::write_all(core::from_path(file), t.doc->text())) {
          entry.set("file", core::Json(std::string(name)));
          keep_recovery.insert(name);
        } else {
          // 快照文件写不了时退回内嵌，恢复能力不能静默消失
          entry.set("text", core::Json(t.doc->text()));
        }
      } else {
        entry.set("text", core::Json(t.doc->text()));
      }
      recovery.push(std::move(entry));
    }
  }
  saved.set("recovery", std::move(recovery));
  // 不再引用的旧快照立即清掉（丢弃修改时这里会把整个目录清空）。
  // 目录可能很长：用平台目录枚举，不能对 \\?\ 路径用 std::filesystem 迭代器。
  std::error_code rec_ec;
  for (const core::DirEntry& entry : core::list_dir(from_path(recovery_dir))) {
    if (!entry.dir && keep_recovery.count(entry.name) == 0)
      std::filesystem::remove(io_path(core::join_path(from_path(recovery_dir), entry.name)),
                              rec_ec);
  }
  core::Json cursors = core::Json::array();
  core::Json session = core::Json::array();
  int kept = 0;
  for (const Tab& t : tabs_) {
    if (t.is_virtual() || t.doc->path().empty() || kept >= 12) continue;  // 无标题/虚拟页不记
    const std::string full = ws_abs(t.doc->path());
    session.push(core::Json(full));
    core::Json cursor = core::Json::object();
    cursor.set("path", core::Json(full));
    cursor.set("row", core::Json(t.view->cursor_row()));
    const size_t byte_col = t.view->cursor_offset() - t.doc->line_begin(t.view->cursor_row());
    cursor.set("col", core::Json(static_cast<int>(byte_col)));
    cursor.set("anchor", core::Json(static_cast<int>(t.view->selection_anchor())));
    cursor.set("selected", core::Json(t.view->has_selection()));
    cursor.set("scroll", core::Json(t.view->scroll_row()));
    cursors.push(std::move(cursor));
    ++kept;
  }
  saved.set("session", std::move(session));
  saved.set("cursors", std::move(cursors));
  saved.set("active", core::Json(active_));
  saved.set("split", core::Json(split_tab_));
  saved.set("split_h", core::Json(split_h_));
  saved.set("focus_right", core::Json(focus_right_));
  core::Json bps = core::Json::array();
  for (const auto& [path, lines] : breakpoints_) {
    for (const int line : lines) {
      core::Json item = core::Json::object();
      item.set("path", core::Json(path));
      item.set("line", core::Json(line));
      if (const auto cit = bp_conditions_.find(path);
          cit != bp_conditions_.end()) {
        if (const auto lit = cit->second.find(line); lit != cit->second.end())
          item.set("condition", core::Json(lit->second));
      }
      if (const auto lit_all = bp_logs_.find(path); lit_all != bp_logs_.end()) {
        if (const auto lit = lit_all->second.find(line); lit != lit_all->second.end())
          item.set("log", core::Json(lit->second));
      }
      bps.push(std::move(item));
    }
  }
  saved.set("breakpoints", std::move(bps));
  out << saved.dump() << '\n';
}


void Workspace::restore_session(const std::vector<RemoteFilePrefetch>* prefetched_files) {
  if (!tabs_.empty()) return;
  std::map<std::string, std::string> recovered;
  for (const RecoveryEntry& entry : session_recovery_) recovered[entry.path] = entry.text;
  std::error_code ec;
  int restored = 0;
  const auto restore_text = [&restored](Tab* tab, const std::string& text) {
    if (!tab || tab->doc->read_only() || tab->doc->text() == text) return;
    tab->view->prepare_edit();
    tab->doc->begin_edit_group();
    tab->doc->splice(0, tab->doc->text().size(), text);
    tab->doc->end_edit_group();
    ++restored;
  };
  for (const std::string& path : session_files_) {
    if (tabs_.size() >= 12) break;
    const auto recovery = recovered.find(path);
    const RemoteFilePrefetch* pf = nullptr;
    if (prefetched_files) {
      for (const RemoteFilePrefetch& item : *prefetched_files) {
        if (ws_same(item.path, path)) {
          pf = &item;
          break;
        }
      }
    }
    const bool exists = pf ? pf->stat.is_regular : ws_stat(path).is_regular;
    if (!exists && recovery == recovered.end()) continue;
    if (exists) {
      if (pf) {
        RemoteFilePrefetch copy;
        copy.path = pf->path;
        copy.stat = pf->stat;
        copy.bytes = pf->bytes;
        copy.has_bytes = pf->has_bytes;
        copy.deferred = pf->deferred;
        copy.pdf = std::move(const_cast<RemoteFilePrefetch*>(pf)->pdf);
        open_preloaded_file(std::move(copy), false);
      } else {
        open_path(path);
      }
    } else {
      core::Document doc = core::Document::blank();
      doc.set_vfs(vfs_);
      doc.set_path(path);
      add_tab(std::move(doc));
    }
    if (recovery != recovered.end()) restore_text(active(), recovery->second);
  }
  for (const RecoveryEntry& entry : session_recovery_) {
    if (!entry.path.empty() || tabs_.size() >= 12) continue;
    core::Document doc = core::Document::blank();
    doc.set_vfs(vfs_);
    doc.insert(0, entry.text);
    add_tab(std::move(doc));
    ++restored;
  }
  // 先布局一次让编辑器拿到真实宽高，再恢复光标/滚动；否则在 0 宽度下 ensure_visible
  // 会把 scroll_x_ 推到一个很大的值，启动后正文被横向裁掉。
  layout_views();
  for (const SessionCursor& cursor : session_cursors_) {
    for (Tab& tab : tabs_) {
      if (ws_abs(tab.doc->path()) != cursor.path) continue;
      tab.view->goto_position(cursor.row, cursor.col);
      if (cursor.selected) tab.view->select_range(cursor.anchor, tab.view->cursor_offset());
      tab.view->set_scroll_row(cursor.scroll);
    }
  }
  if (session_active_ >= 0 && !tabs_.empty())
    active_ = std::clamp(session_active_, 0, static_cast<int>(tabs_.size()) - 1);
  if (session_split_ >= 0 && session_split_ < static_cast<int>(tabs_.size()) &&
      session_split_ != active_) {
    split_tab_ = session_split_;
    split_h_ = session_split_h_;
    focus_right_ = session_focus_right_;
  } else {
    split_tab_ = -1;
    split_h_ = false;
    focus_right_ = false;
  }
  layout_views();
  ensure_visible_deferred_tabs_loaded();
  if (restored > 0) notify("已恢复 " + std::to_string(restored) + " 个未保存文档");
}


void Workspace::move_tab(int from, int to) {
  if (from == to || from < 0 || to < 0) return;
  if (from >= static_cast<int>(tabs_.size()) || to >= static_cast<int>(tabs_.size())) return;
  if (tabs_[static_cast<size_t>(from)].pinned) return;
  int first_unpinned = 0;
  while (first_unpinned < static_cast<int>(tabs_.size()) &&
         tabs_[static_cast<size_t>(first_unpinned)].pinned)
    ++first_unpinned;
  to = std::max(to, std::min(first_unpinned, static_cast<int>(tabs_.size()) - 1));
  Tab moved = std::move(tabs_[static_cast<size_t>(from)]);
  tabs_.erase(tabs_.begin() + from);
  tabs_.insert(tabs_.begin() + to, std::move(moved));
  active_ = to;
  // 右组记住的是文件而不是下标：拖拽会让下标整体位移，必须同步修正。
  if (split_tab_ == from)
    split_tab_ = to;
  else if (from < split_tab_ && split_tab_ <= to)
    --split_tab_;
  else if (to <= split_tab_ && split_tab_ < from)
    ++split_tab_;
  lsp_dirty_ = true;
}


Workspace::Tab* Workspace::active() {
  const int i = split_on() && focus_right_ ? split_tab_ : active_;
  return (i >= 0 && i < static_cast<int>(tabs_.size())) ? &tabs_[static_cast<size_t>(i)] : nullptr;
}


const Workspace::Tab* Workspace::active() const {
  const int i = split_on() && focus_right_ ? split_tab_ : active_;
  return (i >= 0 && i < static_cast<int>(tabs_.size())) ? &tabs_[static_cast<size_t>(i)] : nullptr;
}

std::string Workspace::active_document_text() const {
  const Tab* t = active();
  return t && t->doc ? t->doc->text() : std::string();
}


int Workspace::find_settings_tab() const {
  for (size_t i = 0; i < tabs_.size(); ++i) {
    if (tabs_[i].is_settings()) return static_cast<int>(i);
  }
  return -1;
}


bool Workspace::settings_tab_active() const {
  const Tab* t = active();
  return t && t->is_settings();
}


bool Workspace::any_settings_visible() const {
  if (active() && active()->is_settings()) return true;
  if (split_on() && split_tab_ >= 0 && split_tab_ < static_cast<int>(tabs_.size())) {
    return tabs_[static_cast<size_t>(split_tab_)].is_settings();
  }
  return false;
}


void Workspace::open_settings_tab() {
  const int existing = find_settings_tab();
  if (existing >= 0) {
    if (split_on() && split_tab_ == existing) {
      focus_right_ = true;
    } else {
      active_ = existing;
      focus_right_ = false;
    }
  } else {
    add_tab(core::Document{}, false);
    tabs_.back().content = make_settings_tab_content(
        settings_, [this] { apply_settings(); }, [this] { return work_bottom(); });
    if (split_on() && focus_right_) {
      split_tab_ = static_cast<int>(tabs_.size()) - 1;
    }
  }
  settings_.open();
  set_focus(FocusArea::Editor);
  layout_views();
}


void Workspace::close_settings_tab() {
  const int idx = find_settings_tab();
  if (idx >= 0) do_close_tabs({idx});
  settings_.close();
  layout_views();
}


int Workspace::find_diff_tab(const std::string& key) const {
  if (key.empty()) return -1;
  for (size_t i = 0; i < tabs_.size(); ++i) {
    if (tabs_[i].is_diff() && tabs_[i].content->key() == key) return static_cast<int>(i);
  }
  return -1;
}


void Workspace::open_diff_tab(std::string key, std::string title, const std::string& old_text,
                              const std::string& new_text, core::Lang lang_a, core::Lang lang_b,
                              std::string old_path, std::string new_path, bool reuse_key) {
  int idx = reuse_key ? find_diff_tab(key) : -1;
  if (idx >= 0) {
    if (split_on() && split_tab_ == idx) {
      focus_right_ = true;
    } else {
      active_ = idx;
      focus_right_ = false;
    }
  } else {
    add_tab(core::Document{}, false);
    idx = static_cast<int>(tabs_.size()) - 1;
    tabs_[static_cast<size_t>(idx)].content = make_diff_tab_content(key);
    if (split_on() && focus_right_) {
      split_tab_ = idx;
    }
  }
  DiffView* dv = tabs_[static_cast<size_t>(idx)].diff();
  dv->set_close_request([this, key] {
    const int i = find_diff_tab(key);
    if (i >= 0) close_tabs({i});
  });
  dv->set_nav_paths(std::move(old_path), std::move(new_path));
  dv->set_on_goto_definition([this, key](const DiffView::NavTarget& target) {
    goto_diff_definition(key, target);
  });
  dv->set_metrics(adv_, adv_wide_, lh_, asc_);
  dv->set_word_wrap(settings_.wrap());
  dv->open(std::move(title), old_text, new_text, lang_a, lang_b);
  set_focus(FocusArea::Editor);
  layout_views();
}


void Workspace::toggle_data_panel() {
  toggle_ipython_panel();
}


bool Workspace::data_tick() {
  const bool changed = data_tick_impl();
  sync_plot_image();
  return changed;
}

void Workspace::sync_plot_image() {
  const auto& figs = data_panel_.snapshot().figures;
  const int idx = data_panel_.plot_index();
  std::string key;
  std::string full;
  if (idx >= 0 && idx < static_cast<int>(figs.size()) && !ipython_bridge_dir_.empty()) {
    key = ipython_bridge_dir_ + "|" + figs[static_cast<size_t>(idx)].file;
    full = vfs_ref().join_path(ipython_bridge_dir_, figs[static_cast<size_t>(idx)].file);
  }
  if (key == plot_image_key_) return;
  plot_image_key_ = key;
  std::vector<unsigned char> pixels;
  int w = 0;
  int h = 0;
  if (!full.empty() && read_png_argb(full, pixels, w, h)) {
    data_panel_.set_plot_image(std::move(pixels), w, h, key);
  } else {
    data_panel_.set_plot_image({}, 0, 0, key);
  }
  full_repaint_ = true;
}

void Workspace::handle_data_plot_action(int action) {
  const DataPanel::PlotAction act = static_cast<DataPanel::PlotAction>(action);
  const auto& figs = data_panel_.snapshot().figures;
  switch (act) {
    case DataPanel::PlotAction::Prev:
      data_panel_.plot_step(-1);
      sync_plot_image();
      break;
    case DataPanel::PlotAction::Next:
      data_panel_.plot_step(1);
      sync_plot_image();
      break;
    case DataPanel::PlotAction::ZoomIn:
      data_panel_.plot_zoom_step(1);
      break;
    case DataPanel::PlotAction::ZoomOut:
      data_panel_.plot_zoom_step(-1);
      break;
    case DataPanel::PlotAction::Fit:
      data_panel_.plot_fit();
      break;
    case DataPanel::PlotAction::Save: {
      if (figs.empty() || ipython_bridge_dir_.empty()) {
        notify("没有可保存的图");
        break;
      }
      if (!pick_save_file) {
        notify("无法保存图：缺少保存对话框");
        break;
      }
      const int idx = std::clamp(data_panel_.plot_index(), 0,
                                 static_cast<int>(figs.size()) - 1);
      const std::string rel = figs[static_cast<size_t>(idx)].file;
      const std::string full = vfs_ref().join_path(ipython_bridge_dir_, rel);
      const std::string target = pick_save_file(ws_filename(rel));
      if (target.empty()) break;
      std::string bytes;
      if (!vfs_ref().read_file(full, bytes, nullptr)) {
        notify("读取图片失败");
        break;
      }
      std::string err;
      if (!vfs_ref().write_file_atomic(target, bytes, &err)) {
        notify("保存图片失败" + (err.empty() ? std::string() : "：" + err));
        break;
      }
      notify("已保存图片：" + target);
      break;
    }
    case DataPanel::PlotAction::SaveAll: {
      if (figs.empty() || ipython_bridge_dir_.empty()) {
        notify("没有可保存的图");
        break;
      }
      if (!pick_folder) {
        notify("无法保存全部图：缺少目录对话框");
        break;
      }
      const std::string dir = pick_folder(root_dir_.empty() ? std::string() : root_dir_);
      if (dir.empty()) break;
      int saved = 0;
      int failed = 0;
      for (const core::IpythonFigure& fig : figs) {
        std::string bytes;
        const std::string full = vfs_ref().join_path(ipython_bridge_dir_, fig.file);
        if (!vfs_ref().read_file(full, bytes, nullptr)) {
          ++failed;
          continue;
        }
        const std::string target = vfs_ref().join_path(dir, ws_filename(fig.file));
        if (!vfs_ref().write_file_atomic(target, bytes, nullptr)) {
          ++failed;
          continue;
        }
        ++saved;
      }
      notify("已保存 " + std::to_string(saved) + " 张图" +
             (failed > 0 ? "，" + std::to_string(failed) + " 张失败" : ""));
      break;
    }
    case DataPanel::PlotAction::Copy: {
      if (figs.empty() || ipython_bridge_dir_.empty()) {
        notify("没有可复制的图");
        break;
      }
      if (!clipboard_) {
        notify("没有可用的剪贴板");
        break;
      }
      const int idx = std::clamp(data_panel_.plot_index(), 0,
                                 static_cast<int>(figs.size()) - 1);
      std::string bytes;
      if (!vfs_ref().read_file(
              vfs_ref().join_path(ipython_bridge_dir_, figs[static_cast<size_t>(idx)].file),
              bytes, nullptr) ||
          bytes.empty()) {
        notify("读取图片失败");
        break;
      }
      clipboard_->set_image(bytes);
      notify("已复制当前图到剪贴板");
      break;
    }
    case DataPanel::PlotAction::Clear: {
      if (data_panel_.snapshot().figures.empty()) break;
      if (!ipython_bridge_dir_.empty()) {
        const std::string fig_dir = vfs_ref().join_path(ipython_bridge_dir_, "figures");
        for (const core::DirEntry& entry : vfs_ref().list_dir(fig_dir)) {
          if (entry.dir) continue;
          vfs_ref().remove_file(vfs_ref().join_path(fig_dir, entry.name));
        }
      }
      plot_image_key_.clear();
      data_panel_.clear_figures();
      break;
    }
  }
  full_repaint_ = true;
  layout_views();
}

bool Workspace::data_tick_impl() {
  constexpr std::uintmax_t kMaxSnapshotBytes = 512 * 1024;
  const auto set_oversize = [&]() {
    if (data_tick_oversize_) return false;
    data_tick_oversize_ = true;
    data_tick_content_.clear();
    data_tick_content_valid_ = false;
    core::IpythonDataSnapshot snap;
    snap.valid = false;
    snap.error = "snapshot 文件过大（超过 512KB），已忽略";
    data_panel_.set_snapshot(std::move(snap));
    return true;
  };
  if (ipython_bridge_dir_.empty()) {
    const bool changed =
        data_panel_.has_data() || !data_panel_.snapshot().error.empty() ||
        data_tick_content_valid_ || data_tick_oversize_ || !data_tick_dir_.empty();
    if (changed) {
      data_panel_.clear();
      data_tick_dir_.clear();
      data_tick_content_.clear();
      data_tick_content_valid_ = false;
      data_tick_oversize_ = false;
    }
    return changed;
  }
  bool changed = false;
  if (data_tick_dir_ != ipython_bridge_dir_) {
    // 新桥接目录（新工作区或重启会话）不能沿用旧目录里的变量与图。
    ++data_poll_gen_;
    data_poll_needed_ = true;
    data_poll_next_ms_ = 0.0;
    data_panel_.clear();
    data_tick_dir_ = ipython_bridge_dir_;
    data_tick_content_.clear();
    data_tick_content_valid_ = false;
    data_tick_oversize_ = false;
    changed = true;
  }
  const std::string path = vfs_ref().join_path(data_tick_dir_, "snapshot.json");
  auto apply_snapshot_body = [&](std::string content, bool exists, bool oversize) {
    if (!exists) {
      if (data_tick_content_valid_ || data_tick_oversize_ || data_panel_.has_data() ||
          !data_panel_.snapshot().error.empty()) {
        data_panel_.clear();
        data_tick_content_.clear();
        data_tick_content_valid_ = false;
        data_tick_oversize_ = false;
        changed = true;
      }
      return;
    }
    if (oversize || content.size() > kMaxSnapshotBytes) {
      if (set_oversize()) changed = true;
      return;
    }
    data_tick_oversize_ = false;
    if (data_tick_content_valid_ && content == data_tick_content_) return;
    data_panel_.set_snapshot(core::parse_ipython_data_snapshot(content, nullptr));
    data_tick_content_ = std::move(content);
    data_tick_content_valid_ = true;
    // 快照里出现新图时登记内嵌图：
    // - Windows 本地（--simple-prompt）由桥接先打印 12 行不可见 marker 占位行，这里按 marker 叠画；
    // - Linux/macOS 的 OSC 标记路径会提前插图并写入同一份 set，这里自动跳过；
    // - 远端/其他情况由这里插入终端行并等桥接 ACK 后再放行提示符。
    IpythonConsole* active_console = ipy_active();
    if (active_console && active_console->term) {
      Terminal& term = *active_console->term;
      std::string ack_last;
      for (const core::IpythonFigure& figure : data_panel_.snapshot().figures) {
        if (!figure.inline_ok) continue;  // plt.show() 弹窗过的图不再重复内嵌控制台
        if (active_console->inline_files.count(figure.file)) continue;
        const std::string full = vfs_ref().join_path(data_tick_dir_, figure.file);
        std::vector<unsigned char> pixels;
        int iw = 0;
        int ih = 0;
        if (!read_png_argb(full, pixels, iw, ih)) continue;
        const size_t before = term.inline_image_count();
#ifdef _WIN32
        if (!is_remote()) {
          std::string base = figure.file;
          const size_t slash = base.find_last_of('/');
          if (slash != std::string::npos) base = base.substr(slash + 1);
          const size_t dot = base.rfind('.');
          if (dot != std::string::npos) base.resize(dot);
          const std::string marker = "__QIMG_" + base + "__";
          // 只有桥接真的打印过占位行（或测试里终端已有该 marker）才登记，避免快照轮询
          // 抢先占掉文件名导致后续真正的 OSC 标记/占位行被跳过。
          if (!term.has_text_marker(marker)) continue;
          term.add_inline_image_preprinted(figure.file, std::move(pixels), iw, ih, 12, marker);
        } else
#endif
        {
          term.add_inline_image(figure.file, std::move(pixels), iw, ih);
        }
        if (term.inline_image_count() > before) {
          active_console->inline_files.insert(figure.file);
          ack_last = figure.file;
        }
      }
#ifndef _WIN32
      if (!ack_last.empty())
        ws_write_file(vfs_ref().join_path(data_tick_dir_, "inline_ack.txt"), ack_last);
#endif
    }
    for (Tab& tab : tabs_) {
      DataPreviewTabContent* preview = tab.content ? tab.content->as_data_preview() : nullptr;
      if (!preview) continue;
      for (const core::IpythonVariable& variable : data_panel_.snapshot().variables) {
        if (preview->key() == "ipython-var:" + variable.name) {
          preview->set_variable(variable);
          break;
        }
      }
    }
    changed = true;
  };

  if (is_remote()) {
    if (data_poll_ready_.exchange(false)) {
      uint64_t rgen = 0;
      std::string rdir;
      std::string rbody;
      bool rok = false;
      bool rover = false;
      {
        std::lock_guard<std::mutex> lk(data_poll_mu_);
        rgen = data_poll_res_gen_;
        rdir = std::move(data_poll_res_dir_);
        rbody = std::move(data_poll_res_content_);
        rok = data_poll_res_ok_;
        rover = data_poll_res_oversize_;
      }
      if (rgen == data_poll_gen_ && rdir == data_tick_dir_) {
        apply_snapshot_body(std::move(rbody), rok, rover);
      }
    }
    const double now = now_ms();
    const bool active_shell = ipython_term_ && ipython_term_->running();
    if (!data_poll_running_ && ipython_panel_open_ &&
        (data_poll_needed_ || (active_shell && now >= data_poll_next_ms_))) {
      data_poll_needed_ = false;
      data_poll_next_ms_ = now + 450.0;
      if (data_poll_thread_.joinable()) data_poll_thread_.join();
      data_poll_running_ = true;
      const uint64_t gen = data_poll_gen_;
      const std::string dir = data_tick_dir_;
      core::Vfs* vfs_ptr = &vfs_ref();
      data_poll_thread_ = std::thread([this, gen, dir, path, vfs_ptr]() {
        const core::FileStat st = vfs_ptr->stat(path);
        std::string body;
        bool ok = false;
        bool over = false;
        if (st.exists && st.is_regular) {
          if (st.size > kMaxSnapshotBytes) {
            ok = true;
            over = true;
          } else {
            ok = vfs_ptr->read_file(path, body, nullptr);
            if (ok && body.size() > kMaxSnapshotBytes) over = true;
          }
        }
        {
          std::lock_guard<std::mutex> lk(data_poll_mu_);
          data_poll_res_gen_ = gen;
          data_poll_res_dir_ = dir;
          data_poll_res_content_ = std::move(body);
          data_poll_res_ok_ = ok;
          data_poll_res_oversize_ = over;
        }
        data_poll_ready_ = true;
        data_poll_running_ = false;
        if (on_async_wake) on_async_wake();
      });
    }
    return changed;
  }

  std::error_code ec;
  const std::uintmax_t size = std::filesystem::file_size(io_path(path), ec);
  if (ec) {
    apply_snapshot_body({}, false, false);
    return changed;
  }
  if (size > kMaxSnapshotBytes) {
    apply_snapshot_body({}, true, true);
    return changed;
  }
  // mtime/size 都可能被粗粒度文件系统或同长度改写骗过：每次读原文做字节比对，
  // 内容没变就不解析也不刷面板。
  apply_snapshot_body(core::read_all(path), true, false);
  return changed;
}


void Workspace::open_data_variable(int index) {
  const core::IpythonDataSnapshot& snap = data_panel_.snapshot();
  if (index < 0 || index >= static_cast<int>(snap.variables.size())) return;
  const core::IpythonVariable& variable = snap.variables[static_cast<size_t>(index)];
  const std::string key = "ipython-var:" + variable.name;
  int idx = -1;
  for (size_t i = 0; i < tabs_.size(); ++i) {
    if (tabs_[i].content && tabs_[i].content->kind() == TabKind::DataPreview &&
        tabs_[i].content->key() == key) {
      idx = static_cast<int>(i);
      break;
    }
  }
  if (idx >= 0) {
    if (split_on() && split_tab_ == idx) {
      focus_right_ = true;
    } else {
      active_ = idx;
      focus_right_ = false;
    }
    if (DataPreviewTabContent* preview = tabs_[static_cast<size_t>(idx)].content->as_data_preview())
      preview->set_variable(variable);
  } else {
    add_tab(core::Document{}, false);
    idx = static_cast<int>(tabs_.size()) - 1;
    tabs_[static_cast<size_t>(idx)].content = make_data_preview_tab_content(variable);
    if (split_on() && focus_right_) split_tab_ = idx;
  }
  set_focus(FocusArea::Editor);
  layout_views();
}


void Workspace::open_data_figure(int index) {
  const core::IpythonDataSnapshot& snap = data_panel_.snapshot();
  if (index < 0 || index >= static_cast<int>(snap.figures.size())) return;
  if (ipython_bridge_dir_.empty()) {
    notify("图文件已不存在，可能已被新的图顶掉");
    return;
  }
  const std::string path =
      vfs_ref().join_path(ipython_bridge_dir_, snap.figures[static_cast<size_t>(index)].file);
  if (!ws_stat(path).is_regular) {
    notify("图文件已不存在，可能已被新的图顶掉");
    return;
  }
  open_or_focus(path);
}


bool Workspace::read_png_argb(const std::string& full_path, std::vector<unsigned char>& pixels,
                              int& width, int& height) {
  if (full_path.empty()) return false;
  std::string bytes;
  if (!ws_read_file(full_path, bytes) || bytes.empty()) return false;
  PngMemReader reader{reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(), 0};
  cairo_surface_t* surface = cairo_image_surface_create_from_png_stream(read_png_mem, &reader);
  if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy(surface);
    return false;
  }
  const int iw = cairo_image_surface_get_width(surface);
  const int ih = cairo_image_surface_get_height(surface);
  const int stride = cairo_image_surface_get_stride(surface);
  const unsigned char* data = cairo_image_surface_get_data(surface);
  if (iw <= 0 || ih <= 0 || !data || stride != iw * 4) {
    cairo_surface_destroy(surface);
    return false;
  }
  pixels.assign(data, data + static_cast<size_t>(stride) * static_cast<size_t>(ih));
  width = iw;
  height = ih;
  cairo_surface_destroy(surface);
  return true;
}

Workspace::Tab* Workspace::pane_tab_at(double x, double y, int* index_out) {
  if (tabs_.empty()) return nullptr;
  int idx = active_;
  if (split_on()) {
    const bool in_right = split_h_ ? y >= split_y_ : x >= split_x_;
    idx = in_right ? split_tab_ : active_;
  }
  if (idx < 0 || idx >= static_cast<int>(tabs_.size())) return nullptr;
  if (index_out) *index_out = idx;
  return &tabs_[static_cast<size_t>(idx)];
}


void Workspace::toggle_split() {
  if (split_tab_ >= 0) {
    split_tab_ = -1;
    split_h_ = false;
    focus_right_ = false;
    layout_views();
    return;
  }
  if (tabs_.size() < 2) {
    notify("至少打开两个文件才能分屏");
    return;
  }
  split_tab_ = (active_ + 1) % static_cast<int>(tabs_.size());
  focus_right_ = false;
  layout_views();
  ensure_visible_deferred_tabs_loaded();
}


void Workspace::toggle_sidebar_right() {
  if (!sidebar_right_ && ipython_panel_open_) close_ipython_panel();
  sidebar_right_ = !sidebar_right_;
  layout_views();
}


void Workspace::toggle_panel_right() {
  if (!panel_right_ && ipython_panel_open_) close_ipython_panel();
  panel_right_ = !panel_right_;
  if (panel_right_) panel_max_ = false;
  layout_views();
}


void Workspace::swap_groups() {
  if (!split_on() || tabs_.size() < 2) return;
  std::swap(tabs_[static_cast<size_t>(active_)], tabs_[static_cast<size_t>(split_tab_)]);
  layout_views();
}


void Workspace::toggle_split_down() {
  if (split_tab_ >= 0 && split_h_) {
    split_tab_ = -1;
    split_h_ = false;
    focus_right_ = false;
    layout_views();
    return;
  }
  if (tabs_.size() < 2) {
    notify("至少打开两个文件才能分屏");
    return;
  }
  if (split_tab_ < 0) split_tab_ = (active_ + 1) % static_cast<int>(tabs_.size());
  split_h_ = true;
  focus_right_ = false;
  layout_views();
  ensure_visible_deferred_tabs_loaded();
}


void Workspace::init_tab_from_document(Tab& t, core::Document doc) {
  doc.set_vfs(vfs_);
  if (!doc.path().empty() && !root_dir_.empty()) {
    const std::string hdir = file_history_dir(doc.path());
    if (!hdir.empty()) doc.set_history_dir(hdir);
  }
  t.doc = std::make_unique<core::Document>(std::move(doc));
  t.view = std::make_unique<EditorView>(*t.doc, *theme_);
  t.view->set_metrics(adv_, adv_wide_, lh_, asc_);
  t.view->set_show_numbers(settings_.line_numbers());
  t.view->set_status_visible(false);
  t.view->set_indent_width(settings_.indent());
  t.view->set_use_tabs(settings_.use_tabs());
  t.view->set_word_wrap(settings_.wrap());
  t.view->set_smooth_scroll(settings_.smooth_scroll());
  t.view->set_folds(folds_on_ && t.doc->line_count() <= kFoldLineLimit);
  t.view->resize(std::max(80, w_ - static_cast<int>(editor_x_)),
                 std::max(40, static_cast<int>(work_bottom() - editor_top_)));
  t.content = make_editor_tab_content(*t.doc, *t.view);
}


void Workspace::add_tab(core::Document doc, bool preview) {
  Tab t;
  init_tab_from_document(t, std::move(doc));
  t.preview = preview;
  // 预览标签只占一个位置：已经有预览标签时直接把它换成新文件
  if (preview) {
    for (size_t i = 0; i < tabs_.size(); ++i) {
      if (tabs_[i].preview) {
        tabs_[i] = std::move(t);
        active_ = static_cast<int>(i);
        return;
      }
    }
  }
  tabs_.push_back(std::move(t));
  active_ = static_cast<int>(tabs_.size()) - 1;
}


void Workspace::load_image_preview_bytes(Tab& t, const std::string& path,
                                         const std::string& bytes) {
  if (bytes.empty()) return;
  const std::string ext = lower_ext(path);
  if (ext == ".jpg" || ext == ".jpeg" || ext == ".webp") {
    std::vector<unsigned char> pixels;
    int iw = 0, ih = 0;
    const bool ok = ext == ".webp" ? decode_webp_bytes(bytes, pixels, iw, ih)
                                   : decode_jpeg_bytes(bytes, pixels, iw, ih);
    if (ok && iw > 0 && ih > 0) {
      t.content = make_image_tab_content(*t.doc, std::move(pixels), iw, ih);
    }
    return;
  }
  PngMemReader reader{reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(), 0};
  cairo_surface_t* surface = cairo_image_surface_create_from_png_stream(read_png_mem, &reader);
  if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy(surface);
    return;
  }
  const int iw = cairo_image_surface_get_width(surface);
  const int ih = cairo_image_surface_get_height(surface);
  const int stride = cairo_image_surface_get_stride(surface);
  const unsigned char* data = cairo_image_surface_get_data(surface);
  if (iw > 0 && ih > 0 && data) {
    std::vector<unsigned char> pixels(static_cast<size_t>(stride) * static_cast<size_t>(ih));
    std::memcpy(pixels.data(), data, pixels.size());
    t.content = make_image_tab_content(*t.doc, std::move(pixels), iw, ih);
  }
  cairo_surface_destroy(surface);
}

void Workspace::load_image_preview(Tab& t, const std::string& path) {
  std::string bytes;
  if (!ws_read_file(path, bytes) || bytes.empty()) return;
  load_image_preview_bytes(t, path, bytes);
}

void Workspace::load_pdf_preview_bytes(Tab& t, const std::string& path, const std::string& bytes,
                                       std::unique_ptr<core::PdfDocument> parsed_pdf) {
  if (!pdf_loader_) {
    t.content = make_pdf_tab_content(*t.doc, nullptr, "当前构建未启用 PDF 预览");
    return;
  }
  std::unique_ptr<core::PdfDocument> pdf = std::move(parsed_pdf);
  if (!pdf && !bytes.empty()) pdf = pdf_loader_(bytes);
  if (!pdf || pdf->page_count() <= 0) {
    const std::string msg =
        "无法解析 PDF 文件：" + ws_filename(path) + "（可能已损坏、受密码保护或缺少系统 PDF 库）";
    t.content = make_pdf_tab_content(*t.doc, nullptr, msg);
    return;
  }
  t.content = make_pdf_tab_content(*t.doc, std::move(pdf));
  if (auto* pv = t.content ? t.content->as_pdf() : nullptr) {
    pv->set_async_render(pdf_async_render_);
    pv->set_smooth_scroll(settings_.smooth_scroll());
  }
}

void Workspace::load_pdf_preview(Tab& t, const std::string& path) {
  if (!pdf_loader_) {
    t.content = make_pdf_tab_content(*t.doc, nullptr, "当前构建未启用 PDF 预览");
    return;
  }
  std::string bytes;
  if (!ws_read_file(path, bytes) || bytes.empty()) {
    t.content = make_pdf_tab_content(*t.doc, nullptr, "无法读取 PDF 文件：" + ws_filename(path));
    return;
  }
  load_pdf_preview_bytes(t, path, bytes, nullptr);
}

void Workspace::open_image_browser(const std::string& folder) {
  const std::string base =
      folder.empty() ? (root_dir_.empty() ? ws_abs(".") : root_dir_) : folder;
  const std::string scope = ws_abs(base);
  if (scope.empty()) return;
  const std::string key = "image-browser:" + scope;
  // 同范围已有标签时直接激活，避免重复开标签（刷新可关闭后重开）。
  for (size_t i = 0; i < tabs_.size(); ++i) {
    if (!tabs_[i].content || tabs_[i].content->kind() != TabKind::ImageBrowser ||
        tabs_[i].content->key() != key)
      continue;
    const int idx = static_cast<int>(i);
    if (split_on() && split_tab_ == idx) {
      focus_right_ = true;
    } else {
      active_ = idx;
      focus_right_ = false;
    }
    set_focus(FocusArea::Editor);
    layout_views();
    return;
  }
  const std::string rel_scope =
      ws_rel(scope, root_dir_.empty() ? scope : root_dir_);
  std::string scope_label = rel_scope.empty() ? ws_filename(scope) : rel_scope;
  if (scope_label.empty()) scope_label = scope;
  add_tab(core::Document{}, false);
  tabs_.back().content = make_image_browser_tab_content(
      key, scope_label, std::vector<ImageBrowserItem>{}, false,
      [this](const std::string& path) { open_or_focus_ui(path, false); }, true);
  set_focus(FocusArea::Editor);
  layout_views();
  start_image_browser_job(scope, scope_label);
}

void Workspace::start_image_browser_job(const std::string& scope, const std::string& label) {
  auto job = std::make_shared<ImageBrowserJob>();
  job->key = "image-browser:" + scope;
  job->scope_label = label;
  ImageBrowserJob* raw = job.get();
  core::Vfs* vfs = &vfs_ref();
  raw->thread = std::thread([this, raw, vfs, scope]() {
    scan_image_browser_folder(*vfs, scope, raw->items, raw->truncated, raw->cancel);
    raw->done.store(true, std::memory_order_release);
    if (on_async_wake) on_async_wake();
  });
  image_browser_jobs_.push_back(std::move(job));
}

bool Workspace::image_browser_tick() {
  // 收集绘制阶段产生的高清缩略图请求，按标签分批交给后台解码。
  for (Tab& t : tabs_) {
    if (!t.content || t.content->kind() != TabKind::ImageBrowser) continue;
    ImageBrowserTabContent* browser = t.content->as_image_browser();
    if (!browser) continue;
    auto requests = browser->take_thumbnail_requests();
    if (requests.empty()) continue;
    auto job = std::make_shared<ImageBrowserJob>();
    job->kind = ImageBrowserJob::Kind::Thumbs;
    job->key = t.content->key();
    job->thumb_requests = std::move(requests);
    ImageBrowserJob* raw = job.get();
    core::Vfs* vfs = &vfs_ref();
    raw->thread = std::thread([this, raw, vfs]() {
      for (const auto& req : raw->thumb_requests) {
        if (raw->cancel.load()) break;
        ImageBrowserJob::ThumbResult result;
        result.path = req.path;
        std::string bytes;
        std::vector<unsigned char> pixels;
        int iw = 0;
        int ih = 0;
        if (vfs->read_file(req.path, bytes, nullptr) &&
            decode_image_argb_bytes(req.path, bytes, pixels, iw, ih)) {
          make_thumbnail_argb(pixels, iw, ih, req.width, req.height, result.pixels,
                              result.width, result.height);
        }
        raw->thumb_results.push_back(std::move(result));
      }
      raw->done.store(true, std::memory_order_release);
      if (on_async_wake) on_async_wake();
    });
    image_browser_jobs_.push_back(std::move(job));
  }
  if (image_browser_jobs_.empty()) return false;
  bool changed = false;
  for (size_t i = 0; i < image_browser_jobs_.size();) {
    ImageBrowserJob& job = *image_browser_jobs_[i];
    if (!job.done.load(std::memory_order_acquire)) {
      ++i;
      continue;
    }
    if (job.thread.joinable()) job.thread.join();
    bool applied = false;
    if (!job.cancel.load()) {
      for (Tab& t : tabs_) {
        if (!t.content || t.content->kind() != TabKind::ImageBrowser) continue;
        if (t.content->key() != job.key) continue;
        if (ImageBrowserTabContent* browser = t.content->as_image_browser()) {
          if (job.kind == ImageBrowserJob::Kind::Scan) {
            browser->set_items(std::move(job.items), job.truncated, false);
            applied = true;
          } else {
            for (auto& result : job.thumb_results) {
              const bool has_pixels = !result.pixels.empty();
              if (has_pixels) applied = true;
              browser->set_item_thumbnail(result.path, std::move(result.pixels), result.width,
                                          result.height);
            }
          }
        }
        break;
      }
    }
    image_browser_jobs_.erase(image_browser_jobs_.begin() + static_cast<long>(i));
    if (applied) changed = true;
  }
  if (changed) full_repaint_ = true;
  return changed;
}

void Workspace::cancel_image_browser_jobs() {
  for (auto& job : image_browser_jobs_)
    if (job) job->cancel.store(true);
  for (auto& job : image_browser_jobs_)
    if (job && job->thread.joinable()) job->thread.join();
  image_browser_jobs_.clear();
}

void Workspace::open_path(const std::string& path, bool preview) {
  ensure_root(path);
  for (size_t i = 0; i < tabs_.size(); ++i) {
    if (ws_same(tabs_[i].doc->path(), path)) {
      active_ = static_cast<int>(i);
      if (!preview) tabs_[i].preview = false;
      return;
    }
  }
  const std::string ext = lower_ext(path);
  const bool image = ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".webp";
  const bool pdf = ext == ".pdf";
  const core::FileStat st = ws_stat(path);
  if (image) {
    core::Document image_doc = core::Document::blank();
    image_doc.set_vfs(vfs_);
    image_doc.set_path(path);
    image_doc.set_read_only(true);
    add_tab(std::move(image_doc), preview);
    if (Tab* t = active()) load_image_preview(*t, path);
  } else if (pdf && st.exists) {
    core::Document pdf_doc = core::Document::blank();
    pdf_doc.set_vfs(vfs_);
    pdf_doc.set_path(path);
    pdf_doc.set_read_only(true);
    add_tab(std::move(pdf_doc), preview);
    if (Tab* t = active()) load_pdf_preview(*t, path);
  } else if (st.exists && looks_binary(vfs_ref(), path)) {
    // 不支持打开的二进制文件直接弹出只读确认框（无输入框），避免开出空白可编辑标签页。
    const std::string fname = ws_filename(path);
    prompt_.open_confirm(
        "不支持的文件格式",
        "无法在编辑器中打开「" + fname + "」（二进制或暂不支持的格式）。",
        {{"确定", {}, true}}, 0);
    return;
  } else if (st.exists) {
    // 只有 Quanta 自己的 .quanta/launch.json 在打开时自动格式化并回写；
    // 其它 JSON / 旧 .vscode/launch.json 一律不自动改，用户需要时手动格式化。
    const std::string full_path = ws_abs(path);
    if (core::is_quanta_launch_config_path(full_path)) {
      std::string text;
      if (ws_read_file(full_path, text)) {
        std::string format_error;
        const std::string formatted = core::format_json_text(text, &format_error);
        if (format_error.empty() && !formatted.empty() && formatted != text)
          ws_write_file(full_path, formatted);
      }
    }
    add_tab(core::Document::open(path, vfs_), preview);
  } else {
    // 和 VS Code 一样：打开一个还不存在的路径就当新建，保存时才落盘
    core::Document blank_doc = core::Document::blank();
    blank_doc.set_vfs(vfs_);
    blank_doc.set_path(path);
    add_tab(std::move(blank_doc), preview);
  }
  refresh_git_marks();
  // 重开有历史诊断的文件时立即恢复下划线，不必等服务器下一轮推送。
  apply_problem_marks();
  const std::string full = ws_abs(path);
  erase_same_path(recent_paths_, full);
  recent_paths_.insert(recent_paths_.begin(), full);
  if (recent_paths_.size() > 15) recent_paths_.resize(15);
  if (!is_remote()) touch_recent_file(full);
  save_settings();
}


void Workspace::open_or_focus(const std::string& path, bool preview) {
  settings_.close();
  for (size_t i = 0; i < tabs_.size(); ++i) {
    if (ws_same(tabs_[i].doc->path(), path)) {
      active_ = static_cast<int>(i);
      // 从文件树单击是预览，走命令面板/跳转之类打开则把预览标签转正
      if (!preview) tabs_[i].preview = false;
      ensure_visible_deferred_tabs_loaded();
      return;
    }
  }
  open_path(path, preview);
}

void Workspace::open_preloaded_file(RemoteFilePrefetch file, bool preview) {
  const std::string& path = file.path;
  for (size_t i = 0; i < tabs_.size(); ++i) {
    if (ws_same(tabs_[i].doc->path(), path)) {
      active_ = static_cast<int>(i);
      if (!preview) tabs_[i].preview = false;
      ensure_visible_deferred_tabs_loaded();
      return;
    }
  }
  const std::string ext = lower_ext(path);
  const bool image = ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".webp";
  const bool pdf = ext == ".pdf";
  if (file.deferred && file.stat.exists) {
    core::Document stub_doc = core::Document::blank();
    stub_doc.set_vfs(vfs_);
    stub_doc.set_path(path);
    stub_doc.set_read_only(true);
    add_tab(std::move(stub_doc), preview);
    if (Tab* t = active()) {
      t->deferred_remote = true;
      if (pdf) {
        t->content = make_pdf_tab_content(
            *t->doc, nullptr, "切到此标签页时将从远端按需加载 " + ws_filename(path));
      }
    }
    return;
  }
  if (image) {
    core::Document image_doc = core::Document::blank();
    image_doc.set_vfs(vfs_);
    image_doc.set_path(path);
    image_doc.set_read_only(true);
    add_tab(std::move(image_doc), preview);
    if (Tab* t = active(); t && file.has_bytes)
      load_image_preview_bytes(*t, path, file.bytes);
  } else if (pdf && file.stat.exists) {
    core::Document pdf_doc = core::Document::blank();
    pdf_doc.set_vfs(vfs_);
    pdf_doc.set_path(path);
    pdf_doc.set_read_only(true);
    add_tab(std::move(pdf_doc), preview);
    if (Tab* t = active()) {
      load_pdf_preview_bytes(*t, path, file.bytes, std::move(file.pdf));
    }
  } else if (file.stat.exists && file.has_bytes && looks_binary_bytes(file.bytes)) {
    const std::string fname = ws_filename(path);
    prompt_.open_confirm(
        "不支持的文件格式",
        "无法在编辑器中打开「" + fname + "」（二进制或暂不支持的格式）。",
        {{"确定", {}, true}}, 0);
    return;
  } else if (file.stat.exists) {
    if (!file.has_bytes) {
      notify("无法读取远端文件：" + ws_filename(path));
      return;
    }
    const std::string full_path = ws_abs(path);
    if (core::is_quanta_launch_config_path(full_path)) {
      std::string format_error;
      const std::string formatted = core::format_json_text(file.bytes, &format_error);
      if (format_error.empty() && !formatted.empty() && formatted != file.bytes) {
        file.bytes = formatted;
        ws_write_file(full_path, formatted);
      }
    }
    add_tab(core::Document::from_bytes(path, vfs_, std::move(file.bytes), file.stat.mtime_ns),
            preview);
  } else {
    core::Document blank_doc = core::Document::blank();
    blank_doc.set_vfs(vfs_);
    blank_doc.set_path(path);
    add_tab(std::move(blank_doc), preview);
  }
  refresh_git_marks();
  apply_problem_marks();
  const std::string full = ws_abs(path);
  erase_same_path(recent_paths_, full);
  recent_paths_.insert(recent_paths_.begin(), full);
  if (recent_paths_.size() > 15) recent_paths_.resize(15);
  if (!is_remote()) touch_recent_file(full);
  save_settings();
}

void Workspace::open_or_focus_ui(const std::string& path, bool preview) {
  settings_.close();
  for (size_t i = 0; i < tabs_.size(); ++i) {
    if (ws_same(tabs_[i].doc->path(), path)) {
      active_ = static_cast<int>(i);
      if (!preview) tabs_[i].preview = false;
      ensure_visible_deferred_tabs_loaded();
      return;
    }
  }
  if (!async_remote_ui_ || !is_remote()) {
    open_path(path, preview);
    return;
  }
  const uint64_t gen = ++remote_open_gen_;
  const uint64_t ui_gen = remote_ui_gen_;
  core::Vfs* vfs_ptr = &vfs_ref();
  const std::string target = path;
  const core::PdfLoader pdf_loader = pdf_loader_;
  remote_busy_msg_ = "正在打开 " + ws_filename(path) + "…";
  full_repaint_ = true;
  queue_remote_io_task([this, gen, ui_gen, preview, target, vfs_ptr, pdf_loader]() {
    {
      std::lock_guard<std::mutex> lk(remote_io_mu_);
      if (remote_io_stop_ || ui_gen != remote_ui_gen_ || gen != remote_open_gen_) return;
    }
    RemoteFilePrefetch pf;
    pf.path = target;
    pf.stat = vfs_ptr->stat(target);
    if (pf.stat.exists && !pf.stat.is_dir) {
      pf.has_bytes = vfs_ptr->read_file(target, pf.bytes);
      const std::string ext = lower_ext(target);
      if (ext == ".pdf" && pf.has_bytes && !pf.bytes.empty() && pdf_loader) {
        pf.pdf = pdf_loader(pf.bytes);
      }
    }
    {
      std::lock_guard<std::mutex> lk(remote_io_mu_);
      if (remote_io_stop_ || ui_gen != remote_ui_gen_ || gen != remote_open_gen_) return;
      remote_io_results_.open_files.push_back(
          RemoteUiResults::OpenFileRes{gen, preview, std::move(pf)});
    }
    if (on_async_wake) on_async_wake();
  });
}


void Workspace::new_blank() {
  settings_.close();
  add_tab(core::Document::blank());
}


void Workspace::close_active() {
  int i = split_on() && focus_right_ ? split_tab_ : active_;
  if (i < 0 || i >= static_cast<int>(tabs_.size())) return;
  // 固定标签按 Ctrl+W 不关，改关它右边第一个没固定的（没有就找左边）
  if (tabs_[static_cast<size_t>(i)].pinned) {
    int next = -1;
    for (int k = i + 1; k < static_cast<int>(tabs_.size()) && next < 0; ++k)
      if (!tabs_[static_cast<size_t>(k)].pinned) next = k;
    for (int k = 0; k < i && next < 0; ++k)
      if (!tabs_[static_cast<size_t>(k)].pinned) next = k;
    if (next < 0) return;
    i = next;
  }
  close_tabs({i});
}


void Workspace::close_tabs(std::vector<int> idxs) {
  if (idxs.empty()) return;
  std::vector<int> dirty;
  bool has_visible_diff = false;
  for (const int i : idxs)
    if (i >= 0 && i < static_cast<int>(tabs_.size()) &&
        tabs_[static_cast<size_t>(i)].doc->dirty()) {
      dirty.push_back(i);
    } else if (i >= 0 && i < static_cast<int>(tabs_.size())) {
      const Tab& t = tabs_[static_cast<size_t>(i)];
      const DiffView* dv = t.content ? t.content->as_diff() : nullptr;
      if (dv && dv->visible()) has_visible_diff = true;
    }
  if (dirty.empty() && !has_visible_diff) {
    do_close_tabs(std::move(idxs));
    return;
  }
  if (dirty.empty()) {
    prompt_.open_confirm("关闭对比标签", "确定要关闭这个对比标签吗？",
                         {{"取消", {}, false},
                          {"关闭对比", [this, idxs] { do_close_tabs(idxs); }, true}});
    return;
  }
  const std::string name = tabs_[static_cast<size_t>(dirty[0])].doc->name();
  const std::string what =
      dirty.size() == 1 ? "「" + (name.empty() ? std::string("未命名") : name) + "」有改动没保存"
                        : "有 " + std::to_string(dirty.size()) + " 个文件没保存";
  ctx_.open(editor_x_ + 40, menu_h() + 30,
            {{what + "：保存并关闭", [this, idxs] { save_then_close(idxs); }},
             {"不保存，直接关闭", [this, idxs] { do_close_tabs(idxs); }},
             {"取消", [] {}}});
}


void Workspace::do_close_tabs(std::vector<int> idxs) {
  idxs.erase(std::remove_if(idxs.begin(), idxs.end(),
                            [this](int i) {
                              return i >= 0 && i < static_cast<int>(tabs_.size()) &&
                                     tabs_[static_cast<size_t>(i)].pinned;
                            }),
             idxs.end());
  if (idxs.empty()) return;
  std::sort(idxs.begin(), idxs.end());
  idxs.erase(std::unique(idxs.begin(), idxs.end()), idxs.end());
  bool closed_settings = false;
  bool discarded_unsaved = false;
  for (size_t k = idxs.size(); k-- > 0;) {
    const int i = idxs[k];
    if (i < 0 || i >= static_cast<int>(tabs_.size())) continue;
    if (tabs_[static_cast<size_t>(i)].is_settings()) closed_settings = true;
    if (tabs_[static_cast<size_t>(i)].doc->dirty()) discarded_unsaved = true;
    if (const std::string& p = tabs_[static_cast<size_t>(i)].doc->path(); !p.empty()) {
      if (ws_abs(p) == lsp_synced_path_) close_lsp_document();
      closed_paths_.push_back(p);
      if (closed_paths_.size() > 20) closed_paths_.erase(closed_paths_.begin());
    }
    // 右组的下标跟着前移；关掉的正好是右组那格就把分屏收掉
    if (split_tab_ == i)
      split_tab_ = -1;
    else if (split_tab_ > i)
      --split_tab_;
    tabs_.erase(tabs_.begin() + i);
  }
  if (closed_settings && find_settings_tab() < 0) settings_.close();
  if (tabs_.empty())
    active_ = -1;
  else
    active_ = std::clamp(active_, 0, static_cast<int>(tabs_.size()) - 1);
  // 只剩一组（或两组指向同一个标签）就没必要分屏了
  if (split_tab_ >= static_cast<int>(tabs_.size()) || split_tab_ == active_) {
    split_tab_ = -1;
    focus_right_ = false;
  }
  layout_views();
  ensure_visible_deferred_tabs_loaded();
  // 丢弃了未保存的标签：立刻重写会话/快照，别让恢复数据在下一次启动复活它们。
  if (discarded_unsaved) save_settings();
}


void Workspace::save_then_close(std::vector<int> idxs) {
  for (const int i : idxs) {
    if (i < 0 || i >= static_cast<int>(tabs_.size())) continue;
    Tab& t = tabs_[static_cast<size_t>(i)];
    if (!t.doc->dirty()) continue;
    if (t.doc->path().empty()) {  // 未命名：保存完成后才继续，取消或失败都保留标签
      active_ = i;
      show_save_dialog([this, idxs](bool saved) {
        if (saved) save_then_close(idxs);
      });
      return;
    }
    if (!save_document(t)) return;
  }
  refresh_git_marks();
  do_close_tabs(std::move(idxs));
}


void Workspace::next_tab() {
  if (tabs_.size() < 2) return;
  active_ = (active_ + 1) % static_cast<int>(tabs_.size());
  if (active() && active()->is_settings())
    settings_.open();
  else if (!any_settings_visible())
    settings_.close();
  if (active() && !active()->is_virtual()) refresh_git_marks();
  ensure_visible_deferred_tabs_loaded();
}


void Workspace::prev_tab() {
  if (tabs_.size() < 2) return;
  active_ = (active_ - 1 + static_cast<int>(tabs_.size())) % static_cast<int>(tabs_.size());
  if (active() && active()->is_settings())
    settings_.open();
  else if (!any_settings_visible())
    settings_.close();
  if (active() && !active()->is_virtual()) refresh_git_marks();
  ensure_visible_deferred_tabs_loaded();
}


void Workspace::reopen_closed_tab() {
  if (closed_paths_.empty()) {
    panel_.set_visible(true);
    panel_.append("没有可重新打开的标签\n");
    layout_views();
    return;
  }
  const std::string path = closed_paths_.back();
  closed_paths_.pop_back();
  open_path(path);
}


bool Workspace::save_document(Tab& t, const std::string& path) {
  if (t.deferred_remote) {
    notify("远端按需加载标签尚在占位状态，请等待加载完成后再保存");
    return false;
  }
  try {
    // 写盘前先按设置整理文本：删行尾空白 / 补最终换行 / 调格式化器。
    if (settings_.trim_trailing_whitespace() || settings_.insert_final_newline()) {
      const std::string before = t.doc->text();
      const std::string after = core::normalize_save_text(
          before, settings_.trim_trailing_whitespace(), settings_.insert_final_newline());
      if (after != before) {
        if (t.view) t.view->prepare_edit();
        t.doc->splice(0, before.size(), after);
      }
    }
    const std::string target_path = path.empty() ? t.doc->path() : path;
    if (!target_path.empty() && core::is_quanta_launch_config_path(ws_abs(target_path))) {
      const std::string before = t.doc->text();
      std::string format_error;
      const std::string after = core::format_json_text(before, &format_error);
      if (!format_error.empty()) {
        panel_.set_visible(true);
        panel_.append("launch.json 未自动格式化：" + format_error + "\n");
        layout_views();
      } else if (!after.empty() && after != before) {
        if (t.view) t.view->prepare_edit();
        t.doc->splice(0, before.size(), after);
        if (t.view) t.view->sync_to_document();
      }
    }
    const std::string save_ext = lower_ext(target_path);
    const bool is_json = save_ext == ".json" || save_ext == ".jsonc";
    // 其它 JSON 文件不参与 format_on_save 自动格式化，只能手动格式化。
    if (settings_.format_on_save() && formatter_ && !t.doc->path().empty() && !is_json) {
      const std::string before = t.doc->text();
      const std::string after = formatter_(ws_abs(t.doc->path()), before, 0, 0);
      if (!after.empty() && after != before) {
        if (t.view) t.view->prepare_edit();
        t.doc->splice(0, before.size(), after);
      }
    }
    if (path.empty())
      t.doc->save();
    else
      t.doc->save_as(path);
    // 当前磁盘版本已被用户明确覆盖；下一次外部修改必须重新提醒。
    disk_warned_.erase(ws_abs(t.doc->path()));
    const std::string saved = ws_abs(t.doc->path());
    const std::string legacy = from_path(to_path(workspace_launch_root()) / ".vscode" / "launch.json");
    if (core::is_quanta_launch_config_path(saved) || same_path(saved, legacy)) {
      cmake_bar_dirty_ = true;
      refresh_cmake_bar(true);
      invalidate_python_bar();
      refresh_python_bar();
    }
    return true;
  } catch (const std::exception& e) {
    const std::string message = "保存失败 " + t.doc->name() + ": " + e.what();
    notify(message);
    panel_.set_visible(true);
    panel_.append(message + "\n");
    layout_views();
    return false;
  }
}


void Workspace::save_active() {
  Tab* t = active();
  if (!t || t->is_virtual()) return;
  if (t->doc->path().empty()) {
    show_save_dialog();
    return;
  }
  if (!save_document(*t)) return;
  refresh_git_marks();
  scm_refresh();
  refresh_timeline();
  notify("已保存 " + t->doc->name());
}


void Workspace::save_all() {
  int saved = 0;
  for (Tab& t : tabs_) {
    if (t.doc->path().empty() || !t.doc->dirty()) continue;
    if (save_document(t)) ++saved;
  }
  refresh_git_marks();
  if (saved > 0) {
    scm_refresh();
    notify("已保存 " + std::to_string(saved) + " 个文件");
  }
}


void Workspace::open_remote_file_dialog(FileMode mode, const std::string& start,
                                        const std::string& name) {
  dialog_mode_ = mode;
  dialog_.open_utf8(mode, start, name);
  pump_remote_ui_requests();
}

void Workspace::open_remote_file_dialog_preloaded(FileMode mode, const std::string& start,
                                                  const core::FileStat& st,
                                                  std::vector<core::DirEntry> entries) {
  dialog_mode_ = mode;
  dialog_.open_utf8(mode, start, "");
  (void)dialog_.take_pending_dir();
  dialog_.apply_remote_dir(start, st, std::move(entries));
  full_repaint_ = true;
}

void Workspace::show_open_dialog() {
  std::string start = root_dir_.empty() ? vfs_ref().home_dir() : root_dir_;
  if (const Tab* t = active())
    if (!t->doc->path().empty()) start = t->doc->path();
  if (!is_remote() && pick_file) {
    const std::string chosen = pick_file(start);
    if (!chosen.empty()) open_path(chosen);
    return;
  }
  open_remote_file_dialog(FileMode::Open, start, "");
}


void Workspace::show_save_dialog(std::function<void(bool)> done) {
  save_dialog_done_ = std::move(done);
  Tab* t = active();
  if (!t) {
    auto callback = std::move(save_dialog_done_);
    save_dialog_done_ = nullptr;
    if (callback) callback(false);
    return;
  }
  std::string start = root_dir_.empty() ? vfs_ref().home_dir() : root_dir_;
  if (!t->doc->path().empty()) {
    const std::string parent = ws_parent(t->doc->path());
    if (!parent.empty()) start = parent;
  }
  const std::string name = t->doc->name().empty() ? "untitled.txt" : t->doc->name();
  if (!is_remote() && pick_save_file) {
    const std::string chosen = pick_save_file(ws_join(start, name));
    const bool saved = !chosen.empty() && save_document(*t, chosen);
    auto callback = std::move(save_dialog_done_);
    save_dialog_done_ = nullptr;
    if (callback) callback(saved);
    return;
  }
  open_remote_file_dialog(FileMode::Save, start, name);
}


void Workspace::show_open_folder() {
  // VS Code 在 Windows 上就是系统文件夹选择器；远端模式或未注入原生对话框时用自绘对话框。
  if (!is_remote() && pick_folder) {
    const std::string chosen = pick_folder(root_dir_);
    if (!chosen.empty()) open_folder(chosen);
    return;
  }
  const std::string start = root_dir_.empty() ? vfs_ref().home_dir() : root_dir_;
  open_remote_file_dialog(FileMode::Folder, start, "");
}


void Workspace::open_folder_ui(const std::string& path) {
  if (path.empty()) return;
  if (!async_remote_ui_ || !is_remote()) {
    open_folder(path);
    return;
  }
  auto kick_async = [this, path]() {
    const uint64_t gen = ++remote_folder_gen_;
    const uint64_t ui_gen = remote_ui_gen_;
    core::Vfs* vfs_ptr = &vfs_ref();
    std::vector<std::string> expanded;
    std::vector<std::string> session_files;
    peek_local_remote_state(vfs_ptr->target_label(), path, expanded, session_files);
    remote_busy_msg_ = "正在打开远端目录 " + ws_filename(path) + "…";
    full_repaint_ = true;
    queue_remote_io_task([this, gen, ui_gen, path, expanded = std::move(expanded),
                          session_files = std::move(session_files), vfs_ptr]() {
      {
        std::lock_guard<std::mutex> lk(remote_io_mu_);
        if (remote_io_stop_ || ui_gen != remote_ui_gen_ || gen != remote_folder_gen_) return;
      }
      RemoteFolderPrefetch pf =
          prefetch_remote_folder(*vfs_ptr, path, expanded, session_files);
      {
        std::lock_guard<std::mutex> lk(remote_io_mu_);
        if (remote_io_stop_ || ui_gen != remote_ui_gen_ || gen != remote_folder_gen_) return;
        remote_io_results_.open_folders.push_back(
            RemoteUiResults::OpenFolderRes{gen, std::move(pf)});
      }
      if (on_async_wake) on_async_wake();
    });
  };
  if (!dirty()) {
    kick_async();
    return;
  }
  pending_open_folder_ = path;
  int unsaved = 0;
  for (const Tab& t : tabs_)
    if (t.doc->dirty()) ++unsaved;
  const std::string what = "有 " + std::to_string(unsaved) + " 个文件未保存";
  ctx_.open(editor_x_ + 40, menu_h() + 30,
            {{what + "：保存全部并打开文件夹",
              [this, kick_async] {
                save_all();
                if (dirty()) {
                  notify("还有未命名的文件没保存，已取消打开文件夹");
                  pending_open_folder_.clear();
                  return;
                }
                kick_async();
              }},
             {"不保存，直接打开文件夹",
              [this, kick_async] {
                suppress_recovery_ = true;
                save_settings();
                suppress_recovery_ = false;
                kick_async();
              }},
             {"取消", [this] { pending_open_folder_.clear(); }}});
}


void Workspace::open_folder(const std::string& path) {
  if (path.empty() || !ws_stat(path).is_dir) return;
  if (!dirty()) {
    apply_open_folder(path);
    return;
  }
  pending_open_folder_ = path;
  int unsaved = 0;
  for (const Tab& t : tabs_)
    if (t.doc->dirty()) ++unsaved;
  const std::string what = "有 " + std::to_string(unsaved) + " 个文件未保存";
  ctx_.open(editor_x_ + 40, menu_h() + 30,
            {{what + "：保存全部并打开文件夹",
              [this] {
                save_all();
                if (dirty()) {
                  // 未命名标签没有路径，save_all 不会替它选路径；宁可取消也不静默丢。
                  notify("还有未命名的文件没保存，已取消打开文件夹");
                  pending_open_folder_.clear();
                  return;
                }
                apply_open_folder(pending_open_folder_);
              }},
             {"不保存，直接打开文件夹",
              [this] {
                // 切换工作区同样视为丢弃：清空旧项目的热退出快照再换根。
                suppress_recovery_ = true;
                save_settings();
                suppress_recovery_ = false;
                apply_open_folder(pending_open_folder_);
              }},
             {"取消", [this] { pending_open_folder_.clear(); }}});
}


void Workspace::open_dropped_path(const std::string& path, bool allow_folder) {
  if (path.empty()) return;
  if (ws_stat(path).is_dir) {
    if (allow_folder)
      open_folder(path);
    else
      notify("混合拖放不会切换工作区；目录请单独拖入");
    return;
  }
  open_path(path);
}


void Workspace::open_arguments(const std::vector<std::string>& files) {
  bool opened_folder = false;
  const auto open = [&](const std::string& path, bool directory) {
    try {
      if (!directory) {
        open_path(path);
      } else if (opened_folder) {
        add_workspace_folder(path);
      } else {
        open_folder(path);
        opened_folder = true;
      }
    } catch (const std::exception& e) {
      notify("打开命令行参数失败：" + path + "；" + e.what());
    }
  };
  // 先确定所有根，再开文件；否则后出现的目录会把先前打开的标签清掉。
  for (const std::string& path : files) {
    if (ws_stat(path).is_dir) open(path, true);
  }
  if (opened_folder) {
    try {
      restore_session();
    } catch (const std::exception& e) {
      notify(std::string("恢复工作区会话失败：") + e.what());
    }
  }
  for (const std::string& path : files) {
    if (!ws_stat(path).is_dir) open(path, false);
  }
}


void Workspace::apply_open_folder(const std::string& path) {
  if (path.empty() || !ws_stat(path).is_dir) return;
  apply_open_folder_prefetched_impl(path, nullptr);
}

void Workspace::apply_open_folder_prefetched(RemoteFolderPrefetch* prefetched) {
  if (!prefetched || prefetched->folder.empty() || !prefetched->folder_stat.is_dir) return;
  apply_open_folder_prefetched_impl(prefetched->folder, prefetched);
}

void Workspace::apply_open_folder_prefetched_impl(const std::string& path,
                                                  RemoteFolderPrefetch* prefetched) {
  // 切工作区等价于 VS Code 的 Open Folder：旧标签、对比/预览覆盖层都收掉，
  // 否则文件树换了、编辑器里还留着上一个项目的文件。
  close_lsp_document();
  tabs_.clear();
  settings_.close();
  active_ = -1;
  split_tab_ = -1;
  focus_right_ = false;
  set_focus(FocusArea::Editor);
  ed_scroll_drag_ = false;
  ed_hscroll_drag_ = false;
  breakpoints_.clear();
  bp_conditions_.clear();
  bp_logs_.clear();
  refresh_breakpoints();
  md_.hide();
  panel_.clear();
  problems_.clear();
  lsp_diagnostics_.clear();
  problems_view_.clear();
  ++search_generation_;  // 旧工作区的后台结果不得落进新项目。
  search_view_.clear_results();
  // 新状态还没返回时也不能继续展示旧项目的分支与文件徽标。
  scm_.set_status("");
  sidebar_.set_marks({});
  closed_paths_.clear();
  pending_open_folder_.clear();
  extra_roots_.clear();
  active_cmake_lists_.clear();
  active_build_dir_.clear();
  active_cpp_config_.clear();
  if (python_completer_) python_completer_->stop();
  cmake_bar_ = CmakeBarState{};
  cmake_bar_stamp_.clear();
  cmake_bar_root_.clear();
  cmake_bar_dirty_ = true;
  hot_status_cmake_ = 0;
  python_bar_text_.clear();
  python_bar_stamp_.clear();
  python_bar_root_.clear();
  python_bar_dirty_ = true;
  root_dir_ = ws_abs(path);  // 统一绝对路径，避免相对/绝对两种写法产生重复根
  root_set_ = true;
  auto_single_file_root_ = false;
  recent_paths_.clear();
  session_files_.clear();
  session_recovery_.clear();
  session_cursors_.clear();
  session_active_ = -1;
  session_split_ = -1;
  session_split_h_ = false;
  session_focus_right_ = false;
  recovery_sig_ = static_cast<size_t>(-1);
  // 旧工作区的 IPython 桥接快照与所有控制台不能带到新项目；下一次打开面板会重新建控制台。
  for (auto& console : ipython_consoles_) {
    if (!console->bridge_dir.empty())
      vfs_ref().remove_file(vfs_ref().join_path(console->bridge_dir, "snapshot.json"));
    if (console->term) {
      std::string discarded;
      console->term->take_input(discarded);
      console->term->clear();
      console->term->set_running(false);
      console->term->set_visible(false);
    }
  }
  ipython_consoles_.clear();
  active_ipython_ = -1;
  ipython_term_ = nullptr;
  ipython_bridge_dir_.clear();
  repl_ipython_ = false;
  ++ipy_comp_seq_;
  close_ipython_completion();
  ++data_poll_gen_;
  cancel_image_browser_jobs();
  if (data_poll_thread_.joinable()) data_poll_thread_.join();
  if (ipy_comp_thread_.joinable()) ipy_comp_thread_.join();
  data_poll_ready_ = false;
  data_poll_running_ = false;
  data_poll_needed_ = true;
  ipy_comp_async_ready_ = false;
  ipy_comp_async_running_ = false;
  data_panel_.clear();
  data_tick_dir_.clear();
  data_tick_content_.clear();
  data_tick_content_valid_ = false;
  data_tick_oversize_ = false;
  if (ipython_focused()) set_focus(FocusArea::Editor);
  ipython_selecting_ = false;
  // 切换工作区文件夹后，隐藏状态的旧终端槽位重置到新工作区，避免复用旧启动目录。
  for (size_t i = 0; i < terms_.size(); ++i) {
    if (i < term_start_dirs_.size()) term_start_dirs_[i].clear();
    if (!terms_[i]->visible() && terms_[i]->running()) {
      terms_[i] = std::make_unique<Terminal>();
      terms_[i]->set_clipboard(clipboard_);
      if (i < term_pending_.size()) term_pending_[i] = 0;
      if (i < term_kill_.size()) term_kill_[i] = 0;
      if (i < term_ids_.size()) term_ids_[i] = term_next_id_++;
    }
  }
  if (prefetched) {
    if (is_remote() && side_tab_ == SideTab::Remote) side_tab_ = SideTab::Explorer;
    const std::string empty_cfg;
    load_settings(prefetched->has_proj_cfg ? &prefetched->proj_cfg_text : &empty_cfg, true);
    sidebar_.apply_preloaded_tree(root_dir_, prefetched->dirs, settings_.expanded());
    // 若本地 state 未记录展开目录或部分展开目录未预取，排队异步补全而不是阻塞主线程。
    for (const std::string& exp : settings_.expanded()) {
      if (prefetched->dirs.find(exp) == prefetched->dirs.end()) {
        // 已由 apply_preloaded_tree 标为未展开或留给用户点击时加载
      }
    }
  } else {
    sidebar_.set_root(root_dir_);
    sidebar_.reload();
    if (is_remote() && side_tab_ == SideTab::Remote) side_tab_ = SideTab::Explorer;
    load_settings();
  }
  layout_views();
  scm_refresh();
  lsp_dirty_ = true;
  if (is_remote() && on_remote_panel_open) on_remote_panel_open();
  if (!is_remote()) touch_workspace(root_dir_);
}


void Workspace::close_folder(bool force) {
  if (!force && dirty()) {
    pending_open_folder_.clear();
    std::vector<ContextMenu::Item> items;
    items.push_back({"先保存全部再关闭文件夹", [this] {
                       save_all();
                       if (!dirty()) close_folder(true);
                     }});
    items.push_back({"不保存，直接关闭文件夹", [this] {
                       suppress_recovery_ = true;
                       if (!root_dir_.empty()) save_settings();
                       suppress_recovery_ = false;
                       close_folder(true);
                     }});
    items.push_back({"取消", nullptr});
    ctx_.open(editor_x_ + 20, menu_h() + 20, std::move(items));
    return;
  }
  if (!force && !root_dir_.empty()) save_settings();
  reset_for_remote_switch("");
  if (!is_remote()) {
    side_tab_ = SideTab::Explorer;
    sidebar_open_ = false;
    sync_side_visibility();
    last_workspace_.clear();
    save_global_state();
  }
  layout_views();
}


void Workspace::add_workspace_folder(const std::string& path) {
  if (path.empty() || !ws_stat(path).is_dir) return;
  const std::string abs = ws_abs(path);
  for (const std::string& r : extra_roots_)
    if (ws_same(r, abs)) return;
  if (ws_same(abs, root_dir_)) return;
  extra_roots_.push_back(abs);
  sync_sidebar_roots();
  scm_refresh();  // 根列表已变，必须取回新增根的状态，不能沿用旧映射。
  save_settings();
  layout_views();
}


void Workspace::sync_sidebar_roots() {
  std::vector<std::string> all;
  if (!root_dir_.empty()) all.push_back(root_dir_);
  for (const std::string& r : extra_roots_) all.push_back(r);
  if (all.empty()) return;
  sidebar_.set_roots(all);
}


void Workspace::consume_dialog_result() {
  if (!dialog_.has_result()) {
    if (dialog_.active()) pump_remote_ui_requests();
    if (!dialog_.active() && save_dialog_done_) {
      auto callback = std::move(save_dialog_done_);
      save_dialog_done_ = nullptr;
      callback(false);
    }
    return;
  }
  const std::string p = dialog_.take_result_utf8();
  if (dialog_mode_ == FileMode::Open) {
    open_or_focus_ui(p);
    return;
  }
  if (dialog_mode_ == FileMode::Folder) {
    if (add_root_dialog_) {
      add_root_dialog_ = false;
      add_workspace_folder(p);
      return;
    }
    extra_roots_.clear();
    open_folder_ui(p);
    return;
  }
  bool saved = false;
  if (Tab* t = active()) saved = save_document(*t, p);
  auto callback = std::move(save_dialog_done_);
  save_dialog_done_ = nullptr;
  if (callback) callback(saved);
}


void Workspace::force_disk_refresh() {
  if (is_remote()) {
    // 远端模式绝不在主线程里被 inotify 连环轰炸卡死：防抖后交给后台探测线程批量拉回变化。
    remote_disk_dirty_ = true;
    const double now = now_ms();
    if (now - remote_disk_last_ms_ >= 1500.0) {
      scm_refresh();
      refresh_git_marks();
    }
    return;
  }
  disk_check_ms_ = 0;
  scm_refresh();
  refresh_git_marks();
}

bool Workspace::poll_remote_disk() {
  if (!remote_disk_ready_.exchange(false)) return false;
  std::map<std::string, std::vector<core::DirEntry>> dirs;
  std::map<std::string, core::FileStat> files;
  uint64_t gen = 0;
  {
    std::lock_guard<std::mutex> lk(remote_disk_mu_);
    dirs = std::move(remote_disk_dirs_);
    files = std::move(remote_disk_files_);
    gen = remote_disk_result_gen_;
  }
  if (gen != remote_disk_generation_ || !is_remote()) return false;

  bool changed = sidebar_.visible() && sidebar_.apply_remote_dirs(dirs, files);
  for (Tab& t : tabs_) {
    if (t.is_virtual() || t.deferred_remote) continue;
    const std::string full = ws_abs(t.doc->path());
    if (full.empty()) continue;
    auto fit = files.find(full);
    if (fit == files.end()) continue;
    const core::FileStat& st = fit->second;
    const bool missing = t.doc->disk_missing(st);
    if (!missing && !t.doc->disk_changed(st)) continue;
    if (missing) {
      if (disk_warned_.insert(full).second) {
        notify(t.doc->name() + " 已从磁盘删除，内容仍保留；保存可重新创建");
        changed = true;
      }
      continue;
    }
    if (t.doc->dirty()) {
      if (disk_warned_.insert(full).second) {
        notify(t.doc->name() + " 在磁盘上已更改，保存会覆盖它");
        changed = true;
      }
      continue;
    }
    const int top = t.view->scroll_row();  // 日志类文件被追加时视口要留在原处
    try {
      t.doc->reload();
    } catch (const std::exception& e) {
      if (disk_warned_.insert(full).second) {
        notify(t.doc->name() + " 重新加载失败: " + e.what());
        changed = true;
      }
      continue;
    }
    const int row = std::clamp(t.view->cursor_row(), 0, t.doc->line_count() - 1);
    t.view->goto_position(row, 0);
    t.view->set_scroll_row(top);
    disk_warned_.erase(full);
    // 干净文档的外部修改静默重载：实时日志每秒追加都会命中这里，弹气泡会一直闪烁。
    lsp_dirty_ = true;
    changed = true;
  }
  if (changed && git_run_ && !root_dir_.empty()) {
    refresh_git_marks();
    scm_refresh();
  }
  return changed;
}

bool Workspace::disk_tick() {
  const double now = now_ms();
  if (is_remote()) {
    bool changed = poll_remote_disk();
    if (!remote_disk_probe || remote_disk_running_.load()) return changed;
    const bool due_dirty = remote_disk_dirty_ && (now - remote_disk_last_ms_ >= 1500.0);
    const bool due_poll = (now - disk_check_ms_ >= 15000.0);
    if (!due_dirty && !due_poll) return changed;
    remote_disk_dirty_ = false;
    remote_disk_last_ms_ = now;
    disk_check_ms_ = now;

    std::vector<std::string> dirs = sidebar_.visible() ? sidebar_.loaded_dir_paths()
                                                       : std::vector<std::string>{};
    std::vector<std::string> files;
    for (const Tab& t : tabs_) {
      if (t.is_virtual() || t.deferred_remote) continue;
      const std::string full = ws_abs(t.doc->path());
      if (!full.empty()) files.push_back(full);
    }
    if (dirs.empty() && files.empty()) return changed;

    if (remote_disk_thread_.joinable()) remote_disk_thread_.join();
    const uint64_t gen = remote_disk_generation_;
    auto probe = remote_disk_probe;
    remote_disk_running_ = true;
    remote_disk_thread_ = std::thread([this, gen, dirs = std::move(dirs), files = std::move(files),
                                       probe = std::move(probe)] {
      std::map<std::string, std::vector<core::DirEntry>> d_out;
      std::map<std::string, core::FileStat> f_out;
      const bool ok = probe(dirs, files, d_out, f_out);
      if (ok) {
        std::lock_guard<std::mutex> lk(remote_disk_mu_);
        remote_disk_dirs_ = std::move(d_out);
        remote_disk_files_ = std::move(f_out);
        remote_disk_result_gen_ = gen;
        remote_disk_ready_ = true;
      }
      remote_disk_running_ = false;
      if (ok && on_async_wake) on_async_wake();
    });
    return changed;
  }

  const double interval = 2000.0;
  if (now - disk_check_ms_ < interval) return false;
  disk_check_ms_ = now;
  bool changed = sidebar_.visible() && sidebar_.sync_disk();
  for (Tab& t : tabs_) {
    const std::string full = ws_abs(t.doc->path());
    if (full.empty()) continue;
    const bool missing = t.doc->disk_missing();
    if (!missing && !t.doc->disk_changed()) continue;
    if (missing) {
      // 删除不是重载失败：无论是否脏都保留内存，保存时可以重新创建。
      if (disk_warned_.insert(full).second) {
        notify(t.doc->name() + " 已从磁盘删除，内容仍保留；保存可重新创建");
        changed = true;
      }
      continue;
    }
    if (t.doc->dirty()) {
      // 编辑器里也有改动：不替用户决定，只提醒一次
      if (disk_warned_.insert(full).second) {
        notify(t.doc->name() + " 在磁盘上已更改，保存会覆盖它");
        changed = true;
      }
      continue;
    }
    const int top = t.view->scroll_row();  // 日志类文件被追加时视口要留在原处
    try {
      t.doc->reload();
    } catch (const std::exception& e) {
      // 保留内存内容；失败后每轮轮询都弹通知会淹没整个界面。
      if (disk_warned_.insert(full).second) {
        notify(t.doc->name() + " 重新加载失败: " + e.what());
        changed = true;
      }
      continue;
    }
    const int row = std::clamp(t.view->cursor_row(), 0, t.doc->line_count() - 1);
    t.view->goto_position(row, 0);
    t.view->set_scroll_row(top);
    disk_warned_.erase(full);
    // 干净文档的外部修改静默重载：实时日志每秒追加都会命中这里，弹气泡会一直闪烁。
    lsp_dirty_ = true;
    changed = true;
  }
  if (changed && git_run_ && !root_dir_.empty()) {
    refresh_git_marks();
    scm_refresh();
  }
  return changed;
}


void Workspace::toggle_markdown_preview() {
  if (md_.visible()) {
    md_.hide();
    layout_views();
    return;
  }
  const Tab* t = active();
  if (!t) return;
  md_.set_title(t->doc->name().empty() ? "Markdown 预览" : t->doc->name());
  md_.set_text(t->doc->text());
  md_.show();
  layout_views();
}


void Workspace::show_recent() {
  const std::vector<std::string> list = recent_file_list();
  if (list.empty()) return;
  std::vector<Picker::Item> items;
  for (const std::string& path : list) {
    items.push_back(Picker::Item{ws_filename(path), ws_parent(path), [this, path] {
                                   open_or_focus(path);
                                 }});
  }
  picker_.open("最近打开的文件", std::move(items));
}


void Workspace::open_to_side(int idx) {
  if (idx < 0 || idx >= static_cast<int>(tabs_.size())) return;
  if (!split_on() && tabs_.size() < 2) {
    notify("至少打开两个文件才能分屏");
    return;
  }
  // 目标标签放右边；它本来是当前标签就换个标签留在左边
  if (idx == active_) {
    for (int i = 0; i < static_cast<int>(tabs_.size()); ++i)
      if (i != idx) {
        active_ = i;
        break;
      }
  }
  split_tab_ = idx;
  focus_right_ = true;
  lsp_dirty_ = true;
  layout_views();
}


std::string Workspace::title() const {
  const std::string prefix = is_remote() && !remote_label_.empty() ? "[" + remote_label_ + "] " : "";
  if (const Tab* t = active()) {
    std::string s = "quanta " + prefix + "— " + (t->content ? t->content->title() : "未命名");
    if (!t->is_virtual() && tabs_.size() > 1) {
      s += "  (" + std::to_string(active_ + 1) + "/" + std::to_string(tabs_.size()) + ")";
    }
    if (t->content && t->content->is_dirty()) s += " ●";
    return s;
  }
  if (!root_dir_.empty()) {
    const std::string name = ws_filename(root_dir_);
    if (!name.empty()) return "quanta " + prefix + "— " + name;
  }
  return is_remote() && !remote_label_.empty() ? "quanta " + prefix : "quanta";
}


void Workspace::request_quit() {
  save_settings();
  int unsaved = 0;
  for (const Tab& t : tabs_)
    if (t.doc->dirty()) ++unsaved;
  if (unsaved == 0) {
    prompt_.open_confirm("退出 Quanta", "确定要退出 Quanta 吗？",
                         {{"取消", {}, false},
                          {"退出",
                           [this] {
                             save_settings();
                             quit_ = true;
                           },
                           true}});
    return;
  }
  const std::string what = "有 " + std::to_string(unsaved) + " 个文件未保存";
  prompt_.open_confirm(
      "退出 Quanta", what + "，是否保存后退出？",
      {{"取消", {}, false},
       {"不保存，直接退出",
        [this] {
          // 用户明确丢弃修改：先写一份空 recovery，下次启动不能把它们复活。
          suppress_recovery_ = true;
          save_settings();
          suppress_recovery_ = false;
          quit_ = true;
        },
        false},
       {"全部保存并退出",
        [this] {
          save_all();
          // 只读文件、磁盘失败和未命名标签都可能仍然脏，不能把“保存并退出”当强制退出。
          if (dirty()) {
            notify("仍有文件未保存，已取消退出；请先另存或处理保存错误");
            return;
          }
          save_settings();
          quit_ = true;
        },
        true}});
}


bool Workspace::dirty() const {
  for (const Tab& t : tabs_)
    if (t.doc->dirty()) return true;
  return false;
}


bool Workspace::animating() const {
  if (const Tab* t = active(); t && t->content && t->content->animating()) return true;
  if (split_on() && split_tab_ >= 0 && split_tab_ < static_cast<int>(tabs_.size())) {
    const Tab& st = tabs_[static_cast<size_t>(split_tab_)];
    if (st.content && st.content->animating()) return true;
  }
  if (sidebar_open_ && !zen_) {
    if (side_tab_ == SideTab::Explorer && sidebar_.animating()) return true;
    if (side_tab_ == SideTab::Search && search_view_.animating()) return true;
    if (side_tab_ == SideTab::Scm && scm_.animating()) return true;
    if (side_tab_ == SideTab::Outline && outline_.animating()) return true;
    if (side_tab_ == SideTab::Debug && debug_panel_.animating()) return true;
    if (side_tab_ == SideTab::Remote && remote_panel_.animating()) return true;
  }
  if (problems_view_.visible() && problems_view_.animating()) return true;
  if (ports_view_.visible() && ports_view_.animating()) return true;
  if (ipython_panel_open_ && ipython_data_visible_ && data_panel_.animating()) return true;
  return false;
}

void Workspace::set_anim_dt_ms(double dt_ms) {
  if (Tab* t = active(); t && t->content) t->content->set_anim_dt_ms(dt_ms);
  if (split_on() && split_tab_ >= 0 && split_tab_ < static_cast<int>(tabs_.size())) {
    Tab& st = tabs_[static_cast<size_t>(split_tab_)];
    if (st.content) st.content->set_anim_dt_ms(dt_ms);
  }
  if (sidebar_open_ && !zen_) {
    if (side_tab_ == SideTab::Explorer) sidebar_.set_anim_dt_ms(dt_ms);
    if (side_tab_ == SideTab::Search) search_view_.set_anim_dt_ms(dt_ms);
    if (side_tab_ == SideTab::Scm) scm_.set_anim_dt_ms(dt_ms);
    if (side_tab_ == SideTab::Outline) outline_.set_anim_dt_ms(dt_ms);
    if (side_tab_ == SideTab::Debug) debug_panel_.set_anim_dt_ms(dt_ms);
    if (side_tab_ == SideTab::Remote) remote_panel_.set_anim_dt_ms(dt_ms);
  }
  if (problems_view_.visible()) problems_view_.set_anim_dt_ms(dt_ms);
  if (ports_view_.visible()) ports_view_.set_anim_dt_ms(dt_ms);
  if (ipython_panel_open_ && ipython_data_visible_) data_panel_.set_anim_dt_ms(dt_ms);
}


bool Workspace::needs_highlight() const {
  if (md_.visible()) return false;
  if (const Tab* t = active())
    if (t->content && t->content->kind() == TabKind::Editor && t->view->needs_highlight())
      return true;
  if (split_on() && split_tab_ >= 0 && split_tab_ < static_cast<int>(tabs_.size())) {
    const Tab& rt = tabs_[static_cast<size_t>(split_tab_)];
    if (rt.content && rt.content->kind() == TabKind::Editor && rt.view->needs_highlight())
      return true;
  }
  return false;
}


size_t Workspace::caret_offset() {
  Tab* t = active();
  return t ? t->view->caret() : 0;
}


void Workspace::remember_cursor() {  Tab* t = active();
  if (!t) return;
  CursorSpot spot;
  spot.path = ws_abs(t->doc->path());
  // CursorSpot 存的是字节列（goto_position 的约定）；cursor_column() 是 1 基码点列，
  // 只给状态栏用。混用会让中文行上的「返回上一位置」永远错位。
  const size_t off = t->view->caret();
  spot.row = t->doc->row_of(off);
  spot.col = off - t->doc->line_begin(spot.row);
  if (!cursor_stack_.empty()) {
    const CursorSpot& last = cursor_stack_.back();
    if (last.path == spot.path && last.row == spot.row && last.col == spot.col) return;
  }
  cursor_stack_.push_back(std::move(spot));
  if (cursor_stack_.size() > 64) cursor_stack_.erase(cursor_stack_.begin());
}


void Workspace::cursor_undo() {
  if (cursor_stack_.empty()) return;
  if (Tab* cur = active()) {
    CursorSpot here;
    here.path = absolute_path(cur->doc->path());
    const size_t off = cur->view->caret();
    here.row = cur->doc->row_of(off);
    here.col = off - cur->doc->line_begin(here.row);
    cursor_fwd_.push_back(std::move(here));
    if (cursor_fwd_.size() > 64) cursor_fwd_.erase(cursor_fwd_.begin());
  }
  const CursorSpot spot = cursor_stack_.back();
  cursor_stack_.pop_back();
  if (!spot.path.empty()) open_or_focus(spot.path);
  Tab* t = active();
  if (!t || t->is_virtual()) return;
  t->view->goto_position(std::clamp(spot.row, 0, t->doc->line_count() - 1), spot.col);
  lsp_dirty_ = true;
}


void Workspace::cursor_redo() {
  if (cursor_fwd_.empty()) return;
  if (Tab* cur = active()) {
    CursorSpot here;
    here.path = absolute_path(cur->doc->path());
    const size_t off = cur->view->caret();
    here.row = cur->doc->row_of(off);
    here.col = off - cur->doc->line_begin(here.row);
    cursor_stack_.push_back(std::move(here));
    if (cursor_stack_.size() > 64) cursor_stack_.erase(cursor_stack_.begin());
  }
  const CursorSpot spot = cursor_fwd_.back();
  cursor_fwd_.pop_back();
  if (!spot.path.empty()) open_or_focus(spot.path);
  Tab* t = active();
  if (!t || t->is_virtual()) return;
  t->view->goto_position(std::clamp(spot.row, 0, t->doc->line_count() - 1), spot.col);
  lsp_dirty_ = true;
}


void Workspace::show_shortcuts() {
  std::vector<Picker::Item> items;
  for (const Menu& m : menu_.menus())
    for (const MenuEntry& e : m.entries) {
      if (e.separator || e.accel.empty()) continue;
      Picker::Item item;
      item.label = e.label;
      item.detail = m.title + " · " + e.accel;
      items.push_back(std::move(item));
    }
  // 菜单里没有、但日常也常用的几个
  static const struct {
    const char* label;
    const char* accel;
  } kExtra[] = {
      {"快速打开文件", "Ctrl+P"},         {"命令面板", "Ctrl+Shift+P"},
      {"转到行", "Ctrl+G"},               {"查找", "Ctrl+F"},
      {"替换", "Ctrl+H"},                 {"项目内搜索", "Ctrl+Shift+F"},
      {"工作区符号", "Ctrl+T"},           {"键盘快捷方式", "Ctrl+K Ctrl+S"},
  };
  for (const auto& x : kExtra) items.push_back(Picker::Item{x.label, std::string("通用 · ") + x.accel, {}});
  // 用户自己在 keybindings.json 里配的键位放最前面
  if (!keymap_.empty()) {
    std::vector<Picker::Item> custom;
    for (const auto& [command, keys] : keymap_.entries())
      custom.push_back(Picker::Item{command, "自定义 · " + keys, {}});
    items.insert(items.begin(), custom.begin(), custom.end());
  }
  picker_.open("键盘快捷方式", std::move(items));
}

void Workspace::peek_local_remote_state(const std::string& target_label, const std::string& folder,
                                        std::vector<std::string>& expanded_out,
                                        std::vector<std::string>& session_files_out) const {
  expanded_out.clear();
  session_files_out.clear();
  if (folder.empty()) return;
  std::string norm = core::posix_normalize(folder);
  while (norm.size() > 1 && norm.back() == '/') norm.pop_back();
  const std::string key = target_label + ":" + norm;
  const std::string state_path = core::workspace_data_dir(key) + "/state.json";
  std::ifstream in(io_path(state_path));
  if (!in) return;
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  std::string err;
  const core::Json j = core::Json::parse(text, &err);
  if (!err.empty() || !j.is_object()) return;
  if (const core::Json* exp = j.find("expanded"); exp && exp->is_array()) {
    if (const core::Json::Array* items = exp->array_items()) {
      for (const core::Json& it : *items)
        if (it.is_string() && expanded_out.size() < 64) expanded_out.push_back(it.str());
    }
  }
  if (const core::Json* sess = j.find("session"); sess && sess->is_array()) {
    if (const core::Json::Array* items = sess->array_items()) {
      for (const core::Json& it : *items)
        if (it.is_string() && session_files_out.size() < 12) session_files_out.push_back(it.str());
    }
  }
}

Workspace::RemoteFolderPrefetch Workspace::prefetch_remote_folder(
    core::Vfs& vfs, const std::string& folder, const std::vector<std::string>& expanded_dirs,
    const std::vector<std::string>& session_files) {
  RemoteFolderPrefetch out;
  out.folder = vfs.normalize_path(folder);
  out.folder_stat = vfs.stat(out.folder);
  if (!out.folder_stat.is_dir) return out;

  const std::string proj_cfg = vfs.join_path(out.folder, ".quanta/settings.json");
  out.has_proj_cfg = vfs.read_file(proj_cfg, out.proj_cfg_text);
  out.dirs[out.folder] = vfs.list_dir(out.folder);
  for (const std::string& exp : expanded_dirs) {
    if (out.dirs.size() >= 65) break;
    if (exp.empty() || out.dirs.count(exp)) continue;
    out.dirs[exp] = vfs.list_dir(exp);
  }
  constexpr int64_t kMaxPrefetchBytes = 2LL * 1024 * 1024;
  for (const std::string& sf : session_files) {
    if (out.files.size() >= 12) break;
    if (sf.empty()) continue;
    RemoteFilePrefetch pf;
    pf.path = sf;
    pf.stat = vfs.stat(sf);
    if (pf.stat.is_regular) {
      const std::string ext = lower_ext(sf);
      const bool media = ext == ".pdf" || ext == ".png" || ext == ".jpg" ||
                         ext == ".jpeg" || ext == ".webp";
      // 媒体文件（图片等）与 >2 MiB 大文件不在连接/切目录阶段预下载，仅建占位标签按需加载。
      if (media || pf.stat.size > kMaxPrefetchBytes) {
        pf.deferred = true;
      } else {
        pf.has_bytes = vfs.read_file(sf, pf.bytes);
      }
    }
    out.files.push_back(std::move(pf));
  }
  return out;
}

void Workspace::ensure_visible_deferred_tabs_loaded() {
  if (!is_remote()) return;
  const int indices[2] = {active_, split_on() ? split_tab_ : -1};
  for (int idx : indices) {
    if (idx < 0 || idx >= static_cast<int>(tabs_.size())) continue;
    Tab& t = tabs_[static_cast<size_t>(idx)];
    if (t.deferred_remote && !t.deferred_loading) hydrate_deferred_remote_tab(idx);
  }
}

void Workspace::hydrate_deferred_remote_tab(int idx) {
  if (idx < 0 || idx >= static_cast<int>(tabs_.size())) return;
  Tab& t = tabs_[static_cast<size_t>(idx)];
  if (!t.deferred_remote || t.deferred_loading || !t.doc) return;
  const std::string path = t.doc->path();
  if (path.empty() || !is_remote()) return;
  t.deferred_loading = true;
  if (t.is_pdf()) {
    t.content =
        make_pdf_tab_content(*t.doc, nullptr, "正在从远端加载 " + ws_filename(path) + "…");
  }
  if (!async_remote_ui_) {
    RemoteFilePrefetch pf;
    pf.path = path;
    pf.stat = vfs_ref().stat(path);
    if (pf.stat.exists && !pf.stat.is_dir) {
      pf.has_bytes = vfs_ref().read_file(path, pf.bytes);
      if (lower_ext(path) == ".pdf" && pf.has_bytes && !pf.bytes.empty() && pdf_loader_) {
        pf.pdf = pdf_loader_(pf.bytes);
      }
    }
    apply_hydrated_tab(std::move(pf));
    return;
  }
  remote_busy_msg_ = "正在加载 " + ws_filename(path) + "…";
  full_repaint_ = true;
  const uint64_t ui_gen = remote_ui_gen_;
  core::Vfs* vfs_ptr = &vfs_ref();
  const core::PdfLoader pdf_loader = pdf_loader_;
  queue_remote_io_task([this, ui_gen, path, vfs_ptr, pdf_loader]() {
    {
      std::lock_guard<std::mutex> lk(remote_io_mu_);
      if (remote_io_stop_ || ui_gen != remote_ui_gen_) return;
    }
    RemoteFilePrefetch pf;
    pf.path = path;
    pf.stat = vfs_ptr->stat(path);
    if (pf.stat.exists && !pf.stat.is_dir) {
      pf.has_bytes = vfs_ptr->read_file(path, pf.bytes);
      if (lower_ext(path) == ".pdf" && pf.has_bytes && !pf.bytes.empty() && pdf_loader) {
        pf.pdf = pdf_loader(pf.bytes);
      }
    }
    {
      std::lock_guard<std::mutex> lk(remote_io_mu_);
      if (remote_io_stop_ || ui_gen != remote_ui_gen_) return;
      remote_io_results_.hydrate_tabs.push_back(
          RemoteUiResults::HydrateTabRes{ui_gen, std::move(pf)});
    }
    if (on_async_wake) on_async_wake();
  });
}

void Workspace::apply_hydrated_tab(RemoteFilePrefetch file) {
  const std::string& path = file.path;
  int found = -1;
  for (size_t i = 0; i < tabs_.size(); ++i) {
    if (tabs_[i].deferred_remote && tabs_[i].doc && ws_same(tabs_[i].doc->path(), path)) {
      found = static_cast<int>(i);
      break;
    }
  }
  if (found < 0) return;
  Tab& tab = tabs_[static_cast<size_t>(found)];
  tab.deferred_loading = false;
  tab.deferred_remote = false;
  const std::string ext = lower_ext(path);
  const bool image = ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".webp";
  const bool pdf = ext == ".pdf";
  if (image) {
    if (file.has_bytes) load_image_preview_bytes(tab, path, file.bytes);
  } else if (pdf) {
    load_pdf_preview_bytes(tab, path, file.bytes, std::move(file.pdf));
  } else if (file.stat.exists && file.has_bytes && !looks_binary_bytes(file.bytes)) {
    init_tab_from_document(
        tab, core::Document::from_bytes(path, vfs_, std::move(file.bytes), file.stat.mtime_ns));
    for (const SessionCursor& cursor : session_cursors_) {
      if (ws_abs(tab.doc->path()) != cursor.path) continue;
      tab.view->goto_position(cursor.row, cursor.col);
      if (cursor.selected) tab.view->select_range(cursor.anchor, tab.view->cursor_offset());
      tab.view->set_scroll_row(cursor.scroll);
      break;
    }
  } else if (!file.has_bytes) {
    notify("无法读取远端文件：" + ws_filename(path));
  }
  layout_views();
  refresh_git_marks();
  apply_problem_marks();
  full_repaint_ = true;
}

void Workspace::apply_preloaded_remote_folder(RemoteFolderPrefetch data) {
  if (data.folder.empty() || !data.folder_stat.is_dir) return;
  apply_open_folder_prefetched(&data);
  restore_session(&data.files);
}

void Workspace::start_remote_io_worker() {
  if (remote_io_started_ || remote_io_stop_) return;
  remote_io_started_ = true;
  remote_io_thread_ = std::thread([this] {
    while (true) {
      std::function<void()> task;
      {
        std::unique_lock<std::mutex> lk(remote_io_mu_);
        remote_io_cv_.wait(lk, [this] { return remote_io_stop_ || !remote_io_queue_.empty(); });
        if (remote_io_stop_) return;
        task = std::move(remote_io_queue_.front());
        remote_io_queue_.pop_front();
      }
      if (task) task();
    }
  });
}

void Workspace::queue_remote_io_task(std::function<void()> fn) {
  if (!fn) return;
  {
    std::lock_guard<std::mutex> lk(remote_io_mu_);
    if (remote_io_stop_) return;
    start_remote_io_worker();
    remote_io_queue_.push_back(std::move(fn));
  }
  remote_io_cv_.notify_one();
}

void Workspace::pump_remote_ui_requests() {
  if (!async_remote_ui_ || !is_remote()) return;
  core::Vfs* vfs_ptr = &vfs_ref();
  const uint64_t ui_gen = remote_ui_gen_;

  std::vector<std::string> dirs = sidebar_.take_pending_dir_loads();
  if (!dirs.empty()) {
    queue_remote_io_task([this, ui_gen, dirs = std::move(dirs), vfs_ptr]() {
      for (const std::string& d : dirs) {
        {
          std::lock_guard<std::mutex> lk(remote_io_mu_);
          if (remote_io_stop_ || ui_gen != remote_ui_gen_) return;
        }
        std::vector<core::DirEntry> list = vfs_ptr->list_dir(d);
        {
          std::lock_guard<std::mutex> lk(remote_io_mu_);
          if (remote_io_stop_ || ui_gen != remote_ui_gen_) return;
          remote_io_results_.sidebar_dirs.push_back(
              RemoteUiResults::SidebarDirRes{ui_gen, d, std::move(list)});
        }
      }
      if (on_async_wake) on_async_wake();
    });
  }

  const std::string ddir = dialog_.take_pending_dir();
  if (!ddir.empty()) {
    const uint64_t dgen = ++remote_dialog_gen_;
    queue_remote_io_task([this, ui_gen, dgen, ddir, vfs_ptr]() {
      {
        std::lock_guard<std::mutex> lk(remote_io_mu_);
        if (remote_io_stop_ || ui_gen != remote_ui_gen_ || dgen != remote_dialog_gen_) return;
      }
      std::string dir = ddir;
      core::FileStat st = vfs_ptr->stat(dir);
      if (st.exists && !st.is_dir) {
        dir = vfs_ptr->parent_path(dir);
        if (dir.empty()) dir = vfs_ptr->home_dir();
        st = vfs_ptr->stat(dir);
      }
      std::vector<core::DirEntry> list;
      if (st.exists && st.is_dir) list = vfs_ptr->list_dir(dir);
      {
        std::lock_guard<std::mutex> lk(remote_io_mu_);
        if (remote_io_stop_ || ui_gen != remote_ui_gen_ || dgen != remote_dialog_gen_) return;
        remote_io_results_.dialog_dirs.push_back(
            RemoteUiResults::DialogDirRes{dgen, std::move(dir), st, std::move(list)});
      }
      if (on_async_wake) on_async_wake();
    });
  }

  const std::string ctarget = dialog_.take_pending_confirm();
  if (!ctarget.empty()) {
    const uint64_t dgen = ++remote_dialog_gen_;
    queue_remote_io_task([this, ui_gen, dgen, ctarget, vfs_ptr]() {
      {
        std::lock_guard<std::mutex> lk(remote_io_mu_);
        if (remote_io_stop_ || ui_gen != remote_ui_gen_ || dgen != remote_dialog_gen_) return;
      }
      core::FileStat st = vfs_ptr->stat(ctarget);
      {
        std::lock_guard<std::mutex> lk(remote_io_mu_);
        if (remote_io_stop_ || ui_gen != remote_ui_gen_ || dgen != remote_dialog_gen_) return;
        remote_io_results_.dialog_confirms.push_back(
            RemoteUiResults::DialogConfirmRes{dgen, ctarget, st});
      }
      if (on_async_wake) on_async_wake();
    });
  }
}

void Workspace::refresh_remote_sidebar_async() {
  if (!async_remote_ui_ || !is_remote()) {
    sidebar_.reload();
    return;
  }
  std::vector<std::string> dirs = sidebar_.loaded_dir_paths();
  if (dirs.empty() && !root_dir_.empty()) dirs.push_back(root_dir_);
  if (dirs.empty()) return;
  std::vector<std::string> sel = sidebar_.selection();
  const uint64_t ui_gen = remote_ui_gen_;
  core::Vfs* vfs_ptr = &vfs_ref();
  queue_remote_io_task(
      [this, ui_gen, dirs = std::move(dirs), sel = std::move(sel), vfs_ptr]() {
        {
          std::lock_guard<std::mutex> lk(remote_io_mu_);
          if (remote_io_stop_ || ui_gen != remote_ui_gen_) return;
        }
        std::map<std::string, std::vector<core::DirEntry>> dmap;
        std::map<std::string, core::FileStat> smap;
        for (const std::string& d : dirs) dmap[d] = vfs_ptr->list_dir(d);
        for (const std::string& p : sel) smap[p] = vfs_ptr->stat(p);
        {
          std::lock_guard<std::mutex> lk(remote_io_mu_);
          if (remote_io_stop_ || ui_gen != remote_ui_gen_) return;
          remote_io_results_.sidebar_reloads.push_back(
              RemoteUiResults::SidebarReloadRes{ui_gen, std::move(dmap), std::move(smap)});
        }
        if (on_async_wake) on_async_wake();
      });
}

bool Workspace::poll_remote_async() {
  RemoteUiResults done;
  {
    std::lock_guard<std::mutex> lk(remote_io_mu_);
    if (remote_io_results_.sidebar_dirs.empty() && remote_io_results_.sidebar_reloads.empty() &&
        remote_io_results_.dialog_dirs.empty() && remote_io_results_.dialog_confirms.empty() &&
        remote_io_results_.open_files.empty() && remote_io_results_.open_folders.empty() &&
        remote_io_results_.hydrate_tabs.empty() && remote_io_results_.python_bars.empty() &&
        remote_io_results_.cmake_bars.empty()) {
      return false;
    }
    done = std::move(remote_io_results_);
    remote_io_results_ = RemoteUiResults{};
  }
  bool changed = false;
  for (auto& sd : done.sidebar_dirs) {
    if (sd.gen != remote_ui_gen_) continue;
    if (sidebar_.apply_remote_dir(sd.dir, sd.entries)) changed = true;
  }
  // 若加载完父目录时发现里面还有需要继续展开的子目录，紧接着派发下一级。
  pump_remote_ui_requests();

  for (auto& sr : done.sidebar_reloads) {
    if (sr.gen != remote_ui_gen_) continue;
    sidebar_.clear_loading_dirs();
    if (sidebar_.apply_remote_dirs(sr.dirs, sr.stats)) changed = true;
  }
  for (auto& dd : done.dialog_dirs) {
    if (dd.gen != remote_dialog_gen_ || !dialog_.active()) continue;
    dialog_.apply_remote_dir(dd.dir, dd.st, dd.entries);
    changed = true;
  }
  for (auto& dc : done.dialog_confirms) {
    if (dc.gen != remote_dialog_gen_ || !dialog_.active()) continue;
    dialog_.apply_remote_confirm(dc.target, dc.st);
    consume_dialog_result();
    changed = true;
  }
  for (auto& of : done.open_files) {
    if (of.gen != remote_open_gen_) continue;
    remote_busy_msg_.clear();
    open_preloaded_file(std::move(of.file), of.preview);
    set_focus(FocusArea::Editor);
    changed = true;
  }
  for (auto& ofd : done.open_folders) {
    if (ofd.gen != remote_folder_gen_) continue;
    remote_busy_msg_.clear();
    if (!ofd.folder.folder_stat.is_dir) {
      notify("打不开远端目录：" + ofd.folder.folder);
    } else {
      apply_preloaded_remote_folder(std::move(ofd.folder));
    }
    changed = true;
  }
  for (auto& ht : done.hydrate_tabs) {
    if (ht.gen != remote_ui_gen_) continue;
    remote_busy_msg_.clear();
    apply_hydrated_tab(std::move(ht.file));
    changed = true;
  }
  for (auto& pb : done.python_bars) {
    if (pb.gen != remote_ui_gen_ || pb.root != workspace_launch_root()) continue;
    python_bar_text_ = std::move(pb.text);
    cached_python_interpreter_ = std::move(pb.interpreter);
    changed = true;
  }
  for (auto& cb : done.cmake_bars) {
    if (cb.gen != remote_ui_gen_ || cb.root != workspace_launch_root()) continue;
    cmake_bar_ = std::move(cb.state);
    changed = true;
  }
  if (changed) full_repaint_ = true;
  return changed;
}

}  // namespace ui
