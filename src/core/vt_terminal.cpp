#include "core/vt_terminal.h"

#include <ghostty/vt.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <utility>

namespace core {
namespace {

std::string decode_percent_uri_path(std::string_view raw) {
  if (raw.empty()) return {};
  std::string_view rest = raw;
  if (rest.rfind("file://", 0) == 0) {
    rest.remove_prefix(7);
    const size_t slash = rest.find('/');
    if (slash == std::string_view::npos) return {};
    rest.remove_prefix(slash);
  }
  std::string out;
  out.reserve(rest.size());
  for (size_t i = 0; i < rest.size(); ++i) {
    if (rest[i] == '%' && i + 2 < rest.size()) {
      auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + c - 'a';
        if (c >= 'A' && c <= 'F') return 10 + c - 'A';
        return -1;
      };
      const int hi = hex(rest[i + 1]);
      const int lo = hex(rest[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    out.push_back(rest[i]);
  }
#ifdef _WIN32
  // Windows file:///C:/... 形式去掉前导 '/'
  if (out.size() >= 3 && out[0] == '/' && std::isalpha(static_cast<unsigned char>(out[1])) &&
      out[2] == ':') {
    out.erase(0, 1);
  }
#endif
  return out;
}

GhosttyKey map_char_key(char c, bool& implied_shift) {
  implied_shift = false;
  if (c >= 'a' && c <= 'z') return static_cast<GhosttyKey>(GHOSTTY_KEY_A + (c - 'a'));
  if (c >= 'A' && c <= 'Z') {
    implied_shift = true;
    return static_cast<GhosttyKey>(GHOSTTY_KEY_A + (c - 'A'));
  }
  if (c >= '0' && c <= '9') return static_cast<GhosttyKey>(GHOSTTY_KEY_DIGIT_0 + (c - '0'));
  switch (c) {
    case ' ': return GHOSTTY_KEY_SPACE;
    case '-': return GHOSTTY_KEY_MINUS;
    case '_': implied_shift = true; return GHOSTTY_KEY_MINUS;
    case '=': return GHOSTTY_KEY_EQUAL;
    case '+': implied_shift = true; return GHOSTTY_KEY_EQUAL;
    case '[': return GHOSTTY_KEY_BRACKET_LEFT;
    case '{': implied_shift = true; return GHOSTTY_KEY_BRACKET_LEFT;
    case ']': return GHOSTTY_KEY_BRACKET_RIGHT;
    case '}': implied_shift = true; return GHOSTTY_KEY_BRACKET_RIGHT;
    case '\\': return GHOSTTY_KEY_BACKSLASH;
    case '|': implied_shift = true; return GHOSTTY_KEY_BACKSLASH;
    case ';': return GHOSTTY_KEY_SEMICOLON;
    case ':': implied_shift = true; return GHOSTTY_KEY_SEMICOLON;
    case '\'': return GHOSTTY_KEY_QUOTE;
    case '"': implied_shift = true; return GHOSTTY_KEY_QUOTE;
    case '`': return GHOSTTY_KEY_BACKQUOTE;
    case '~': implied_shift = true; return GHOSTTY_KEY_BACKQUOTE;
    case ',': return GHOSTTY_KEY_COMMA;
    case '<': implied_shift = true; return GHOSTTY_KEY_COMMA;
    case '.': return GHOSTTY_KEY_PERIOD;
    case '>': implied_shift = true; return GHOSTTY_KEY_PERIOD;
    case '/': return GHOSTTY_KEY_SLASH;
    case '?': implied_shift = true; return GHOSTTY_KEY_SLASH;
    default: return GHOSTTY_KEY_UNIDENTIFIED;
  }
}

GhosttyKey map_vt_key(const VtKeyInput& ev, bool& implied_shift) {
  implied_shift = false;
  switch (ev.key) {
    case VtKeyCode::Enter: return GHOSTTY_KEY_ENTER;
    case VtKeyCode::Tab: return GHOSTTY_KEY_TAB;
    case VtKeyCode::Backspace: return GHOSTTY_KEY_BACKSPACE;
    case VtKeyCode::Escape: return GHOSTTY_KEY_ESCAPE;
    case VtKeyCode::Insert: return GHOSTTY_KEY_INSERT;
    case VtKeyCode::Delete: return GHOSTTY_KEY_DELETE;
    case VtKeyCode::Home: return GHOSTTY_KEY_HOME;
    case VtKeyCode::End: return GHOSTTY_KEY_END;
    case VtKeyCode::PageUp: return GHOSTTY_KEY_PAGE_UP;
    case VtKeyCode::PageDown: return GHOSTTY_KEY_PAGE_DOWN;
    case VtKeyCode::Left: return GHOSTTY_KEY_ARROW_LEFT;
    case VtKeyCode::Right: return GHOSTTY_KEY_ARROW_RIGHT;
    case VtKeyCode::Up: return GHOSTTY_KEY_ARROW_UP;
    case VtKeyCode::Down: return GHOSTTY_KEY_ARROW_DOWN;
    case VtKeyCode::F1: return GHOSTTY_KEY_F1;
    case VtKeyCode::F2: return GHOSTTY_KEY_F2;
    case VtKeyCode::F3: return GHOSTTY_KEY_F3;
    case VtKeyCode::F4: return GHOSTTY_KEY_F4;
    case VtKeyCode::F5: return GHOSTTY_KEY_F5;
    case VtKeyCode::F6: return GHOSTTY_KEY_F6;
    case VtKeyCode::F7: return GHOSTTY_KEY_F7;
    case VtKeyCode::F8: return GHOSTTY_KEY_F8;
    case VtKeyCode::F9: return GHOSTTY_KEY_F9;
    case VtKeyCode::F10: return GHOSTTY_KEY_F10;
    case VtKeyCode::F11: return GHOSTTY_KEY_F11;
    case VtKeyCode::F12: return GHOSTTY_KEY_F12;
    case VtKeyCode::Char:
    case VtKeyCode::Unidentified:
      return ev.ascii ? map_char_key(ev.ascii, implied_shift) : GHOSTTY_KEY_UNIDENTIFIED;
  }
  return GHOSTTY_KEY_UNIDENTIFIED;
}

VtRgb to_vt_rgb(GhosttyColorRgb c) { return VtRgb{c.r, c.g, c.b}; }

GhosttyColorRgb to_ghostty_rgb(VtRgb c) { return GhosttyColorRgb{c.r, c.g, c.b}; }

void build_full_palette(const VtPalette& src, std::array<GhosttyColorRgb, 256>& dst) {
  for (int i = 0; i < 16; ++i) dst[static_cast<size_t>(i)] = to_ghostty_rgb(src.ansi[i]);
  for (int i = 16; i < 232; ++i) {
    const int v = i - 16;
    const int r = v / 36;
    const int g = (v / 6) % 6;
    const int b = v % 6;
    auto step = [](int n) -> uint8_t { return static_cast<uint8_t>(n == 0 ? 0 : 55 + n * 40); };
    dst[static_cast<size_t>(i)] = GhosttyColorRgb{step(r), step(g), step(b)};
  }
  for (int i = 232; i < 256; ++i) {
    const uint8_t gray = static_cast<uint8_t>(8 + (i - 232) * 10);
    dst[static_cast<size_t>(i)] = GhosttyColorRgb{gray, gray, gray};
  }
}

VtRgb resolve_style_color(const GhosttyStyleColor& c, const GhosttyColorRgb* palette,
                          VtRgb fallback) {
  switch (c.tag) {
    case GHOSTTY_STYLE_COLOR_PALETTE:
      return to_vt_rgb(palette[c.value.palette]);
    case GHOSTTY_STYLE_COLOR_RGB:
      return to_vt_rgb(c.value.rgb);
    default:
      return fallback;
  }
}

}  // namespace

struct VtTerminal::Impl {
  GhosttyTerminal term = nullptr;
  GhosttyRenderState render_state = nullptr;
  GhosttyRenderStateRowIterator row_iter = nullptr;
  GhosttyRenderStateRowCells row_cells = nullptr;
  GhosttyKeyEncoder key_enc = nullptr;
  GhosttyKeyEvent key_ev = nullptr;
  GhosttyMouseEncoder mouse_enc = nullptr;
  GhosttyMouseEvent mouse_ev = nullptr;
  GhosttySearch search = nullptr;
  GhosttyTrackedGridRef sel_anchor = nullptr;

  int cols = 100;
  int rows = 30;
  uint32_t cell_w_px = 9;
  uint32_t cell_h_px = 20;
  bool light_theme = false;
  std::string outbox;
  std::string title;
  std::string cwd;
  std::string clipboard_write;
  bool has_clipboard_write = false;
  bool bell = false;
  bool search_active = false;
  bool render_held = false;
  bool last_cur_valid = false;
  uint16_t last_cur_x = 0;
  uint16_t last_cur_y = 0;
  bool last_cur_visible = false;
  uint8_t last_cur_style = 0;

  std::vector<VtCell> frame_cells;
  std::string frame_utf8;

  // Effects 回调只在 vt_write 栈内同步运行，只允许写入内存缓冲，绝不重入调用 terminal。
  static void on_write_pty(GhosttyTerminal, void* ud, const uint8_t* data, size_t len) {
    if (!ud || !data || len == 0) return;
    auto* self = static_cast<Impl*>(ud);
    self->outbox.append(reinterpret_cast<const char*>(data), len);
  }

  static void on_bell(GhosttyTerminal, void* ud) {
    if (auto* self = static_cast<Impl*>(ud)) self->bell = true;
  }

  static void on_render_hold(GhosttyTerminal, void* ud, bool held) {
    if (auto* self = static_cast<Impl*>(ud)) self->render_held = held;
  }

  static void on_title_changed(GhosttyTerminal term, void* ud) {
    auto* self = static_cast<Impl*>(ud);
    if (!self) return;
    GhosttyString str{};
    if (ghostty_terminal_get(term, GHOSTTY_TERMINAL_DATA_TITLE, &str) == GHOSTTY_SUCCESS &&
        str.ptr && str.len > 0) {
      self->title.assign(reinterpret_cast<const char*>(str.ptr), str.len);
    } else {
      self->title.clear();
    }
  }

  static void on_pwd_changed(GhosttyTerminal term, void* ud) {
    auto* self = static_cast<Impl*>(ud);
    if (!self) return;
    GhosttyString str{};
    if (ghostty_terminal_get(term, GHOSTTY_TERMINAL_DATA_PWD, &str) == GHOSTTY_SUCCESS &&
        str.ptr && str.len > 0) {
      self->cwd = decode_percent_uri_path(
          std::string_view(reinterpret_cast<const char*>(str.ptr), str.len));
    } else {
      self->cwd.clear();
    }
  }

  static bool on_color_scheme(GhosttyTerminal, void* ud, GhosttyColorScheme* out) {
    auto* self = static_cast<Impl*>(ud);
    if (!self || !out) return false;
    *out = self->light_theme ? GHOSTTY_COLOR_SCHEME_LIGHT : GHOSTTY_COLOR_SCHEME_DARK;
    return true;
  }

  static bool on_device_attrs(GhosttyTerminal, void*, GhosttyDeviceAttributes* out) {
    if (!out) return false;
    out->primary.conformance_level = GHOSTTY_DA_CONFORMANCE_VT220;
    out->primary.features[0] = GHOSTTY_DA_FEATURE_ANSI_COLOR;
    out->primary.features[1] = GHOSTTY_DA_FEATURE_CLIPBOARD;
    out->primary.num_features = 2;
    out->secondary.device_type = GHOSTTY_DA_DEVICE_TYPE_VT220;
    return true;
  }

  static bool on_size(GhosttyTerminal, void* ud, GhosttySizeReportSize* out) {
    auto* self = static_cast<Impl*>(ud);
    if (!self || !out) return false;
    out->rows = static_cast<uint16_t>(std::max(1, self->rows));
    out->columns = static_cast<uint16_t>(std::max(1, self->cols));
    out->cell_width = std::max<uint32_t>(1, self->cell_w_px);
    out->cell_height = std::max<uint32_t>(1, self->cell_h_px);
    return true;
  }

  static GhosttyString on_xtversion(GhosttyTerminal, void*) {
    static const char kVer[] = "Quanta";
    return GhosttyString{reinterpret_cast<const uint8_t*>(kVer), sizeof(kVer) - 1};
  }

  static void on_clipboard_write(GhosttyTerminal, void* ud,
                                 const GhosttyClipboardWrite* write_req) {
    auto* self = static_cast<Impl*>(ud);
    if (!self || !write_req) return;
    if (write_req->location == GHOSTTY_CLIPBOARD_LOCATION_STANDARD && write_req->contents) {
      for (size_t i = 0; i < write_req->contents_len; ++i) {
        const auto& c = write_req->contents[i];
        const std::string_view mime(reinterpret_cast<const char*>(c.mime.ptr), c.mime.len);
        if (mime == "text/plain" || mime == "text/plain;charset=utf-8") {
          self->clipboard_write.assign(reinterpret_cast<const char*>(c.data.ptr), c.data.len);
          self->has_clipboard_write = true;
          break;
        }
      }
    }
    if (write_req->reply) {
      GhosttyClipboardWriteReply reply = GHOSTTY_INIT_SIZED(GhosttyClipboardWriteReply);
      reply.result = GHOSTTY_CLIPBOARD_WRITE_RESULT_SUCCESS;
      reply.remember = false;
      write_req->reply(write_req, &reply);
    }
  }

  ~Impl() {
    if (sel_anchor) ghostty_tracked_grid_ref_free(sel_anchor);
    if (search) ghostty_search_free(search);
    if (mouse_ev) ghostty_mouse_event_free(mouse_ev);
    if (mouse_enc) ghostty_mouse_encoder_free(mouse_enc);
    if (key_ev) ghostty_key_event_free(key_ev);
    if (key_enc) ghostty_key_encoder_free(key_enc);
    if (row_cells) ghostty_render_state_row_cells_free(row_cells);
    if (row_iter) ghostty_render_state_row_iterator_free(row_iter);
    if (render_state) ghostty_render_state_free(render_state);
    if (term) ghostty_terminal_free(term);
  }
};

VtTerminal::VtTerminal(int cols, int rows, size_t max_scrollback_bytes)
    : impl_(std::make_unique<Impl>()) {
  impl_->cols = std::max(2, cols);
  impl_->rows = std::max(1, rows);

  if (ghostty_terminal_new(nullptr, &impl_->term, static_cast<uint16_t>(impl_->cols),
                           static_cast<uint16_t>(impl_->rows)) != GHOSTTY_SUCCESS) {
    std::fprintf(stderr, "libghostty-vt: ghostty_terminal_new 失败\n");
    return;
  }

  GhosttyTerminalWritePtyFn cb_write_pty = &Impl::on_write_pty;
  GhosttyTerminalBellFn cb_bell = &Impl::on_bell;
  GhosttyTerminalTitleChangedFn cb_title = &Impl::on_title_changed;
  GhosttyTerminalPwdChangedFn cb_pwd = &Impl::on_pwd_changed;
  GhosttyTerminalColorSchemeFn cb_color_scheme = &Impl::on_color_scheme;
  GhosttyTerminalDeviceAttributesFn cb_da = &Impl::on_device_attrs;
  GhosttyTerminalSizeFn cb_size = &Impl::on_size;
  GhosttyTerminalXtversionFn cb_xtversion = &Impl::on_xtversion;
  GhosttyTerminalClipboardWriteFn cb_clipboard_write = &Impl::on_clipboard_write;
  GhosttyTerminalRenderHoldFn cb_render_hold = &Impl::on_render_hold;

  ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_USERDATA, impl_.get());
  ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_WRITE_PTY,
                       reinterpret_cast<const void*>(cb_write_pty));
  ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_BELL,
                       reinterpret_cast<const void*>(cb_bell));
  ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_TITLE_CHANGED,
                       reinterpret_cast<const void*>(cb_title));
  ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_PWD_CHANGED,
                       reinterpret_cast<const void*>(cb_pwd));
  ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_COLOR_SCHEME,
                       reinterpret_cast<const void*>(cb_color_scheme));
  ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_DEVICE_ATTRIBUTES,
                       reinterpret_cast<const void*>(cb_da));
  ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_SIZE,
                       reinterpret_cast<const void*>(cb_size));
  ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_XTVERSION,
                       reinterpret_cast<const void*>(cb_xtversion));
  ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_CLIPBOARD_WRITE,
                       reinterpret_cast<const void*>(cb_clipboard_write));
  ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_RENDER_HOLD,
                       reinterpret_cast<const void*>(cb_render_hold));
  ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_SCROLLBACK_MAX_BYTES,
                       &max_scrollback_bytes);

  static const char kTermName[] = "xterm-256color";
  GhosttyString tn{reinterpret_cast<const uint8_t*>(kTermName), sizeof(kTermName) - 1};
  ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_TERMINFO_NAME, &tn);

#ifdef _WIN32
  // ConPTY 自己管屏幕，不做回滚行拉回避免跟 ConPTY 缓冲打架
  bool pull_scrollback = false;
  ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_RESIZE_PULL_SCROLLBACK,
                       &pull_scrollback);
#endif

  ghostty_render_state_new(nullptr, &impl_->render_state);
  ghostty_render_state_row_iterator_new(nullptr, &impl_->row_iter);
  ghostty_render_state_row_cells_new(nullptr, &impl_->row_cells);
  ghostty_key_encoder_new(nullptr, &impl_->key_enc);
  ghostty_key_event_new(nullptr, &impl_->key_ev);
  ghostty_mouse_encoder_new(nullptr, &impl_->mouse_enc);
  ghostty_mouse_event_new(nullptr, &impl_->mouse_ev);
  if (impl_->mouse_enc) {
    bool track_last = true;
    ghostty_mouse_encoder_set(impl_->mouse_enc, GHOSTTY_MOUSE_ENCODER_OPT_TRACK_LAST_CELL,
                              &track_last);
  }
  ghostty_search_new(nullptr, &impl_->search, impl_->term);
}

VtTerminal::~VtTerminal() = default;
VtTerminal::VtTerminal(VtTerminal&&) noexcept = default;
VtTerminal& VtTerminal::operator=(VtTerminal&&) noexcept = default;

void VtTerminal::resize(int cols, int rows, uint32_t cell_w_px, uint32_t cell_h_px) {
  if (!impl_->term) return;
  const int nc = std::max(2, cols);
  const int nr = std::max(1, rows);
  const uint32_t cw = std::max<uint32_t>(1, cell_w_px);
  const uint32_t ch = std::max<uint32_t>(1, cell_h_px);
  if (nc == impl_->cols && nr == impl_->rows && cw == impl_->cell_w_px &&
      ch == impl_->cell_h_px) {
    return;
  }
  impl_->cols = nc;
  impl_->rows = nr;
  impl_->cell_w_px = cw;
  impl_->cell_h_px = ch;
  ghostty_terminal_resize(impl_->term, static_cast<uint16_t>(nc), static_cast<uint16_t>(nr), cw,
                          ch);
}

void VtTerminal::set_palette(const VtPalette& palette) {
  if (!impl_->term) return;
  impl_->light_theme = palette.light_theme;
  const GhosttyColorRgb fg = to_ghostty_rgb(palette.fg);
  const GhosttyColorRgb bg = to_ghostty_rgb(palette.bg);
  ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_COLOR_FOREGROUND, &fg);
  ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_COLOR_BACKGROUND, &bg);
  if (palette.has_cursor) {
    const GhosttyColorRgb cur = to_ghostty_rgb(palette.cursor);
    ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_COLOR_CURSOR, &cur);
  } else {
    ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_COLOR_CURSOR, nullptr);
  }
  std::array<GhosttyColorRgb, 256> full{};
  build_full_palette(palette, full);
  ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_COLOR_PALETTE, full.data());
}

void VtTerminal::reset() {
  if (!impl_->term) return;
  clear_selection();
  ghostty_terminal_reset(impl_->term);
  if (impl_->search_active && impl_->search) ghostty_search_run(impl_->search);
}

void VtTerminal::feed(std::string_view bytes) {
  if (!impl_->term || bytes.empty()) return;
  ghostty_terminal_vt_write(impl_->term, reinterpret_cast<const uint8_t*>(bytes.data()),
                            bytes.size());
  if (impl_->search_active && impl_->search) ghostty_search_run(impl_->search);
}

void VtTerminal::send_key(const VtKeyInput& ev) {
  if (!impl_->term || !impl_->key_enc || !impl_->key_ev) return;

  // 普通可打印字符（无 Ctrl/Alt）由上层 text() 提供准确输入法/布局 UTF-8，避免双输。
  if (ev.key == VtKeyCode::Char && !ev.ctrl && !ev.alt) return;

  bool implied_shift = false;
  const GhosttyKey gkey = map_vt_key(ev, implied_shift);
  if (gkey == GHOSTTY_KEY_UNIDENTIFIED) {
    if (ev.ctrl && ev.ascii >= 'a' && ev.ascii <= 'z') {
      impl_->outbox.push_back(static_cast<char>(ev.ascii - 'a' + 1));
    }
    return;
  }

  ghostty_key_encoder_set_from_terminal(impl_->key_enc, impl_->term);

  const GhosttyKeyAction action =
      ev.action == VtKeyAction::Release  ? GHOSTTY_KEY_ACTION_RELEASE
      : ev.action == VtKeyAction::Repeat ? GHOSTTY_KEY_ACTION_REPEAT
                                         : GHOSTTY_KEY_ACTION_PRESS;
  ghostty_key_event_set_action(impl_->key_ev, action);
  ghostty_key_event_set_key(impl_->key_ev, gkey);

  GhosttyMods mods = 0;
  if (ev.shift || implied_shift) mods |= GHOSTTY_MODS_SHIFT;
  if (ev.ctrl) mods |= GHOSTTY_MODS_CTRL;
  if (ev.alt) mods |= GHOSTTY_MODS_ALT;
  if (ev.super) mods |= GHOSTTY_MODS_SUPER;
  ghostty_key_event_set_mods(impl_->key_ev, mods);
  ghostty_key_event_set_consumed_mods(impl_->key_ev, 0);
  ghostty_key_event_set_composing(impl_->key_ev, false);

  uint32_t unshifted = 0;
  if (ev.ascii >= 'A' && ev.ascii <= 'Z')
    unshifted = static_cast<uint32_t>(ev.ascii - 'A' + 'a');
  else if (ev.ascii >= 32 && ev.ascii < 127)
    unshifted = static_cast<uint32_t>(ev.ascii);
  ghostty_key_event_set_unshifted_codepoint(impl_->key_ev, unshifted);

  if (!ev.ctrl && !ev.alt && !ev.utf8.empty()) {
    GhosttyString u{reinterpret_cast<const uint8_t*>(ev.utf8.data()), ev.utf8.size()};
    ghostty_key_event_set_utf8(impl_->key_ev, u);
  } else {
    ghostty_key_event_set_utf8(impl_->key_ev, GhosttyString{nullptr, 0});
  }

  uint8_t buf[128];
  size_t written = 0;
  if (ghostty_key_encoder_encode(impl_->key_enc, impl_->key_ev, buf, sizeof(buf), &written) ==
          GHOSTTY_SUCCESS &&
      written > 0) {
    impl_->outbox.append(reinterpret_cast<const char*>(buf), written);
  }
}

void VtTerminal::send_text(std::string_view utf8) {
  if (utf8.empty()) return;
  impl_->outbox.append(utf8);
}

void VtTerminal::send_paste(std::string_view utf8) {
  if (!impl_->term || utf8.empty()) return;
  GhosttyTerminalModeConfig cfg{};
  cfg.mode = GHOSTTY_MODE_BRACKETED_PASTE;
  bool bracketed = false;
  if (ghostty_terminal_get(impl_->term, GHOSTTY_TERMINAL_DATA_MODE, &cfg) == GHOSTTY_SUCCESS) {
    bracketed = cfg.value;
  }
  std::string copy(utf8);
  size_t needed = 0;
  GhosttyResult res =
      ghostty_paste_encode(copy.data(), copy.size(), bracketed, nullptr, 0, &needed);
  if (res == GHOSTTY_SUCCESS && needed == 0) return;
  if (res == GHOSTTY_OUT_OF_SPACE || needed > 0) {
    std::string out(needed, '\0');
    size_t written = 0;
    if (ghostty_paste_encode(copy.data(), copy.size(), bracketed,
                             reinterpret_cast<uint8_t*>(out.data()), out.size(),
                             &written) == GHOSTTY_SUCCESS &&
        written > 0) {
      impl_->outbox.append(out.data(), written);
    }
  }
}

bool VtTerminal::send_mouse(const VtMouseInput& ev) {
  if (!impl_->term || !impl_->mouse_enc || !impl_->mouse_ev) return false;
  if (!mouse_tracking()) return false;

  ghostty_mouse_encoder_set_from_terminal(impl_->mouse_enc, impl_->term);

  GhosttyMouseEncoderSize sz = GHOSTTY_INIT_SIZED(GhosttyMouseEncoderSize);
  sz.screen_width = std::max<uint32_t>(1, ev.screen_w_px);
  sz.screen_height = std::max<uint32_t>(1, ev.screen_h_px);
  sz.cell_width = std::max<uint32_t>(1, impl_->cell_w_px);
  sz.cell_height = std::max<uint32_t>(1, impl_->cell_h_px);
  sz.padding_left = static_cast<uint32_t>(std::max(0.0f, ev.pad_left_px));
  sz.padding_top = static_cast<uint32_t>(std::max(0.0f, ev.pad_top_px));
  ghostty_mouse_encoder_set(impl_->mouse_enc, GHOSTTY_MOUSE_ENCODER_OPT_SIZE, &sz);

  bool any_btn = ev.any_pressed;
  ghostty_mouse_encoder_set(impl_->mouse_enc, GHOSTTY_MOUSE_ENCODER_OPT_ANY_BUTTON_PRESSED,
                            &any_btn);

  const GhosttyMouseAction act =
      ev.action == VtMouseAction::Release  ? GHOSTTY_MOUSE_ACTION_RELEASE
      : ev.action == VtMouseAction::Motion ? GHOSTTY_MOUSE_ACTION_MOTION
                                           : GHOSTTY_MOUSE_ACTION_PRESS;
  ghostty_mouse_event_set_action(impl_->mouse_ev, act);

  switch (ev.button) {
    case VtMouseButton::Left:
      ghostty_mouse_event_set_button(impl_->mouse_ev, GHOSTTY_MOUSE_BUTTON_LEFT);
      break;
    case VtMouseButton::Right:
      ghostty_mouse_event_set_button(impl_->mouse_ev, GHOSTTY_MOUSE_BUTTON_RIGHT);
      break;
    case VtMouseButton::Middle:
      ghostty_mouse_event_set_button(impl_->mouse_ev, GHOSTTY_MOUSE_BUTTON_MIDDLE);
      break;
    case VtMouseButton::WheelUp:
      ghostty_mouse_event_set_button(impl_->mouse_ev, GHOSTTY_MOUSE_BUTTON_FOUR);
      break;
    case VtMouseButton::WheelDown:
      ghostty_mouse_event_set_button(impl_->mouse_ev, GHOSTTY_MOUSE_BUTTON_FIVE);
      break;
    case VtMouseButton::NoButton:
      ghostty_mouse_event_clear_button(impl_->mouse_ev);
      break;
  }

  GhosttyMods mods = 0;
  if (ev.shift) mods |= GHOSTTY_MODS_SHIFT;
  if (ev.ctrl) mods |= GHOSTTY_MODS_CTRL;
  if (ev.alt) mods |= GHOSTTY_MODS_ALT;
  ghostty_mouse_event_set_mods(impl_->mouse_ev, mods);
  ghostty_mouse_event_set_position(impl_->mouse_ev, GhosttyMousePosition{ev.x_px, ev.y_px});

  uint8_t buf[64];
  size_t written = 0;
  if (ghostty_mouse_encoder_encode(impl_->mouse_enc, impl_->mouse_ev, buf, sizeof(buf),
                                   &written) == GHOSTTY_SUCCESS &&
      written > 0) {
    impl_->outbox.append(reinterpret_cast<const char*>(buf), written);
  }
  return true;
}

void VtTerminal::send_focus(bool focused) {
  if (!impl_->term) return;
  GhosttyTerminalModeConfig cfg{};
  cfg.mode = GHOSTTY_MODE_FOCUS_EVENT;
  if (ghostty_terminal_get(impl_->term, GHOSTTY_TERMINAL_DATA_MODE, &cfg) != GHOSTTY_SUCCESS ||
      !cfg.value) {
    return;
  }
  uint8_t buf[16];
  size_t written = 0;
  if (ghostty_focus_encode(focused ? GHOSTTY_FOCUS_GAINED : GHOSTTY_FOCUS_LOST, buf, sizeof(buf),
                           &written) == GHOSTTY_SUCCESS &&
      written > 0) {
    impl_->outbox.append(reinterpret_cast<const char*>(buf), written);
  }
}

bool VtTerminal::take_pty_writes(std::string& out) {
  if (impl_->outbox.empty()) return false;
  out = std::move(impl_->outbox);
  impl_->outbox.clear();
  return true;
}

void VtTerminal::scroll_viewport(int delta_rows) {
  if (!impl_->term || delta_rows == 0) return;
  GhosttyTerminalScrollViewport sv{};
  sv.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_DELTA;
  sv.value.delta = delta_rows;
  ghostty_terminal_scroll_viewport(impl_->term, sv);
}

void VtTerminal::scroll_to_bottom() {
  if (!impl_->term) return;
  GhosttyTerminalScrollViewport sv{};
  sv.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_BOTTOM;
  ghostty_terminal_scroll_viewport(impl_->term, sv);
}

void VtTerminal::scroll_to_row(size_t row) {
  if (!impl_->term) return;
  GhosttyTerminalScrollViewport sv{};
  sv.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_ROW;
  sv.value.row = row;
  ghostty_terminal_scroll_viewport(impl_->term, sv);
}

void VtTerminal::scrollbar(size_t& total_rows, size_t& offset_rows, size_t& visible_rows) const {
  total_rows = 0;
  offset_rows = 0;
  visible_rows = static_cast<size_t>(std::max(1, impl_->rows));
  if (!impl_->term) return;
  GhosttyTerminalScrollbar sb{};
  if (ghostty_terminal_get(impl_->term, GHOSTTY_TERMINAL_DATA_SCROLLBAR, &sb) ==
      GHOSTTY_SUCCESS) {
    total_rows = sb.total;
    offset_rows = sb.offset;
    visible_rows = sb.len;
  }
}

bool VtTerminal::cursor_position(int& x, int& y) const {
  if (!impl_->term || !impl_->render_state) return false;
  if (ghostty_render_state_update(impl_->render_state, impl_->term) != GHOSTTY_SUCCESS)
    return false;
  GhosttyRenderStateCursor cur = GHOSTTY_INIT_SIZED(GhosttyRenderStateCursor);
  if (ghostty_render_state_get(impl_->render_state, GHOSTTY_RENDER_STATE_DATA_CURSOR, &cur) !=
          GHOSTTY_SUCCESS ||
      !cur.viewport_has_value)
    return false;
  x = static_cast<int>(cur.viewport_x);
  y = static_cast<int>(cur.viewport_y);
  return true;
}

bool VtTerminal::viewport_active() const {
  if (!impl_->term) return true;
  bool active = true;
  ghostty_terminal_get(impl_->term, GHOSTTY_TERMINAL_DATA_VIEWPORT_ACTIVE, &active);
  return active;
}

bool VtTerminal::alt_screen() const {
  if (!impl_->term) return false;
  GhosttyTerminalScreen scr = GHOSTTY_TERMINAL_SCREEN_PRIMARY;
  ghostty_terminal_get(impl_->term, GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN, &scr);
  return scr == GHOSTTY_TERMINAL_SCREEN_ALTERNATE;
}

bool VtTerminal::mouse_tracking() const {
  if (!impl_->term) return false;
  bool tracking = false;
  ghostty_terminal_get(impl_->term, GHOSTTY_TERMINAL_DATA_MOUSE_TRACKING, &tracking);
  return tracking;
}

bool VtTerminal::render_hold() const { return impl_->render_held; }

void VtTerminal::start_selection(int viewport_col, int viewport_row, bool rectangle) {
  if (!impl_->term) return;
  const uint16_t cx = static_cast<uint16_t>(std::clamp(viewport_col, 0, impl_->cols - 1));
  const uint32_t cy = static_cast<uint32_t>(std::clamp(viewport_row, 0, impl_->rows - 1));
  GhosttyPoint pt{};
  pt.tag = GHOSTTY_POINT_TAG_VIEWPORT;
  pt.value.coordinate = {cx, cy};

  GhosttyGridRef ref{};
  if (ghostty_terminal_grid_ref(impl_->term, pt, &ref) != GHOSTTY_SUCCESS) return;
  if (impl_->sel_anchor) {
    ghostty_tracked_grid_ref_free(impl_->sel_anchor);
    impl_->sel_anchor = nullptr;
  }
  ghostty_terminal_grid_ref_track(impl_->term, pt, &impl_->sel_anchor);

  GhosttySelection sel{};
  sel.start = ref;
  sel.end = ref;
  sel.rectangle = rectangle;
  ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_SELECTION, &sel);
}

void VtTerminal::extend_selection(int viewport_col, int viewport_row, bool rectangle) {
  if (!impl_->term) return;
  const uint16_t cx = static_cast<uint16_t>(std::clamp(viewport_col, 0, impl_->cols - 1));
  const uint32_t cy = static_cast<uint32_t>(std::clamp(viewport_row, 0, impl_->rows - 1));
  GhosttyPoint pt{};
  pt.tag = GHOSTTY_POINT_TAG_VIEWPORT;
  pt.value.coordinate = {cx, cy};

  GhosttyGridRef end_ref{};
  if (ghostty_terminal_grid_ref(impl_->term, pt, &end_ref) != GHOSTTY_SUCCESS) return;

  GhosttySelection sel{};
  if (impl_->sel_anchor && ghostty_tracked_grid_ref_has_value(impl_->sel_anchor)) {
    GhosttyPointCoordinate anchor_coord{};
    if (ghostty_tracked_grid_ref_point(impl_->sel_anchor, GHOSTTY_POINT_TAG_SCREEN,
                                       &anchor_coord) == GHOSTTY_SUCCESS) {
      GhosttyPoint anchor_pt{};
      anchor_pt.tag = GHOSTTY_POINT_TAG_SCREEN;
      anchor_pt.value.coordinate = anchor_coord;
      if (ghostty_terminal_grid_ref(impl_->term, anchor_pt, &sel.start) == GHOSTTY_SUCCESS) {
        sel.end = end_ref;
        sel.rectangle = rectangle;
        ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_SELECTION, &sel);
        return;
      }
    }
  }
  start_selection(viewport_col, viewport_row, rectangle);
}

void VtTerminal::select_word_at(int viewport_col, int viewport_row) {
  if (!impl_->term) return;
  const uint16_t cx = static_cast<uint16_t>(std::clamp(viewport_col, 0, impl_->cols - 1));
  const uint32_t cy = static_cast<uint32_t>(std::clamp(viewport_row, 0, impl_->rows - 1));
  GhosttyPoint pt{};
  pt.tag = GHOSTTY_POINT_TAG_VIEWPORT;
  pt.value.coordinate = {cx, cy};
  GhosttyGridRef ref{};
  if (ghostty_terminal_grid_ref(impl_->term, pt, &ref) != GHOSTTY_SUCCESS) return;

  GhosttyTerminalSelectWordOptions opt = GHOSTTY_INIT_SIZED(GhosttyTerminalSelectWordOptions);
  opt.ref = ref;
  GhosttySelection sel{};
  if (ghostty_terminal_select_word(impl_->term, &opt, &sel) == GHOSTTY_SUCCESS) {
    ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_SELECTION, &sel);
  }
}

void VtTerminal::select_line_at(int viewport_col, int viewport_row) {
  if (!impl_->term) return;
  const uint16_t cx = static_cast<uint16_t>(std::clamp(viewport_col, 0, impl_->cols - 1));
  const uint32_t cy = static_cast<uint32_t>(std::clamp(viewport_row, 0, impl_->rows - 1));
  GhosttyPoint pt{};
  pt.tag = GHOSTTY_POINT_TAG_VIEWPORT;
  pt.value.coordinate = {cx, cy};
  GhosttyGridRef ref{};
  if (ghostty_terminal_grid_ref(impl_->term, pt, &ref) != GHOSTTY_SUCCESS) return;

  GhosttyTerminalSelectLineOptions opt = GHOSTTY_INIT_SIZED(GhosttyTerminalSelectLineOptions);
  opt.ref = ref;
  GhosttySelection sel{};
  if (ghostty_terminal_select_line(impl_->term, &opt, &sel) == GHOSTTY_SUCCESS) {
    ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_SELECTION, &sel);
  }
}

void VtTerminal::clear_selection() {
  if (!impl_->term) return;
  if (impl_->sel_anchor) {
    ghostty_tracked_grid_ref_free(impl_->sel_anchor);
    impl_->sel_anchor = nullptr;
  }
  ghostty_terminal_set(impl_->term, GHOSTTY_TERMINAL_OPT_SELECTION, nullptr);
}

bool VtTerminal::has_selection() const {
  if (!impl_->term) return false;
  GhosttySelection sel{};
  return ghostty_terminal_get(impl_->term, GHOSTTY_TERMINAL_DATA_SELECTION, &sel) ==
         GHOSTTY_SUCCESS;
}

std::string VtTerminal::selection_text() const {
  if (!impl_->term) return {};
  GhosttySelection sel{};
  if (ghostty_terminal_get(impl_->term, GHOSTTY_TERMINAL_DATA_SELECTION, &sel) !=
      GHOSTTY_SUCCESS) {
    return {};
  }
  GhosttyFormatter fmt = nullptr;
  if (ghostty_formatter_terminal_new(nullptr, &fmt, impl_->term) != GHOSTTY_SUCCESS) return {};
  GhosttyFormatterFormat emit = GHOSTTY_FORMATTER_FORMAT_PLAIN;
  bool unwrap = true;
  bool trim = false;
  ghostty_formatter_set(fmt, GHOSTTY_FORMATTER_OPT_EMIT, &emit);
  ghostty_formatter_set(fmt, GHOSTTY_FORMATTER_OPT_UNWRAP, &unwrap);
  ghostty_formatter_set(fmt, GHOSTTY_FORMATTER_OPT_TRIM, &trim);
  ghostty_formatter_set(fmt, GHOSTTY_FORMATTER_OPT_SELECTION, &sel);

  uint8_t* buf = nullptr;
  size_t len = 0;
  std::string out;
  if (ghostty_formatter_format_alloc(fmt, nullptr, &buf, &len) == GHOSTTY_SUCCESS && buf) {
    out.assign(reinterpret_cast<const char*>(buf), len);
    ghostty_free(nullptr, buf, len);
  }
  ghostty_formatter_free(fmt);
  return out;
}

void VtTerminal::set_search(std::string_view query) {
  if (!impl_->search) return;
  impl_->search_active = !query.empty();
  if (query.empty()) {
    ghostty_search_set(impl_->search, GHOSTTY_SEARCH_OPT_NEEDLE, nullptr);
    return;
  }
  GhosttyString s{reinterpret_cast<const uint8_t*>(query.data()), query.size()};
  ghostty_search_set(impl_->search, GHOSTTY_SEARCH_OPT_NEEDLE, &s);
  ghostty_search_run(impl_->search);
}

bool VtTerminal::search_next(bool previous) {
  if (!impl_->search || !impl_->search_active) return false;
  const GhosttyResult res = previous ? ghostty_search_select_prev(impl_->search)
                                     : ghostty_search_select_next(impl_->search);
  return res == GHOSTTY_SUCCESS;
}

void VtTerminal::search_counts(size_t& selected_one_based, size_t& total) const {
  selected_one_based = 0;
  total = 0;
  if (!impl_->search || !impl_->search_active) return;
  ghostty_search_get(impl_->search, GHOSTTY_SEARCH_DATA_TOTAL_MATCHES, &total);
  size_t idx = 0;
  if (ghostty_search_get(impl_->search, GHOSTTY_SEARCH_DATA_SELECTED_INDEX, &idx) ==
          GHOSTTY_SUCCESS &&
      total > 0) {
    selected_one_based = idx + 1;
  }
}

void VtTerminal::viewport_search_matches(std::vector<VtSearchHighlight>& out) const {
  out.clear();
  if (!impl_->search || !impl_->term || !impl_->search_active) return;

  GhosttySelectionBuffer buf{};
  GhosttyResult res =
      ghostty_search_get(impl_->search, GHOSTTY_SEARCH_DATA_VIEWPORT_MATCHES, &buf);
  std::vector<GhosttySelection> items;
  if (res == GHOSTTY_OUT_OF_SPACE && buf.len > 0) {
    items.resize(buf.len);
    buf.ptr = items.data();
    buf.cap = items.size();
    res = ghostty_search_get(impl_->search, GHOSTTY_SEARCH_DATA_VIEWPORT_MATCHES, &buf);
  }
  if (res != GHOSTTY_SUCCESS) return;

  GhosttySelection sel_match{};
  const bool has_sel =
      ghostty_search_get(impl_->search, GHOSTTY_SEARCH_DATA_SELECTED_MATCH, &sel_match) ==
      GHOSTTY_SUCCESS;

  for (size_t i = 0; i < buf.len; ++i) {
    GhosttySelection ordered{};
    if (ghostty_terminal_selection_ordered(impl_->term, &buf.ptr[i],
                                           GHOSTTY_SELECTION_ORDER_FORWARD,
                                           &ordered) != GHOSTTY_SUCCESS) {
      ordered = buf.ptr[i];
    }
    GhosttyPointCoordinate c0{};
    GhosttyPointCoordinate c1{};
    if (ghostty_terminal_point_from_grid_ref(impl_->term, &ordered.start,
                                             GHOSTTY_POINT_TAG_VIEWPORT, &c0) != GHOSTTY_SUCCESS ||
        ghostty_terminal_point_from_grid_ref(impl_->term, &ordered.end,
                                             GHOSTTY_POINT_TAG_VIEWPORT, &c1) != GHOSTTY_SUCCESS) {
      continue;
    }
    bool is_sel = false;
    if (has_sel) {
      ghostty_terminal_selection_equal(impl_->term, &buf.ptr[i], &sel_match, &is_sel);
    }
    const int y0 = static_cast<int>(c0.y);
    const int y1 = static_cast<int>(c1.y);
    for (int y = std::max(0, y0); y <= std::min(impl_->rows - 1, y1); ++y) {
      const uint16_t sx = (y == y0) ? c0.x : 0;
      const uint16_t ex = (y == y1) ? c1.x : static_cast<uint16_t>(impl_->cols - 1);
      if (ex >= sx) out.push_back(VtSearchHighlight{y, sx, ex, is_sel});
    }
  }
}

int VtTerminal::cols() const { return impl_->cols; }
int VtTerminal::rows() const { return impl_->rows; }
const std::string& VtTerminal::title() const { return impl_->title; }
const std::string& VtTerminal::cwd() const { return impl_->cwd; }

bool VtTerminal::take_clipboard_write(std::string& utf8) {
  if (!impl_->has_clipboard_write) return false;
  utf8 = std::move(impl_->clipboard_write);
  impl_->clipboard_write.clear();
  impl_->has_clipboard_write = false;
  return true;
}

bool VtTerminal::take_bell() {
  const bool b = impl_->bell;
  impl_->bell = false;
  return b;
}

std::string VtTerminal::screen_text(bool include_scrollback) const {
  if (!impl_->term) return {};
  GhosttyFormatter fmt = nullptr;
  if (ghostty_formatter_terminal_new(nullptr, &fmt, impl_->term) != GHOSTTY_SUCCESS) return {};
  GhosttyFormatterFormat emit = GHOSTTY_FORMATTER_FORMAT_PLAIN;
  bool unwrap = true;
  bool trim = true;
  ghostty_formatter_set(fmt, GHOSTTY_FORMATTER_OPT_EMIT, &emit);
  ghostty_formatter_set(fmt, GHOSTTY_FORMATTER_OPT_UNWRAP, &unwrap);
  ghostty_formatter_set(fmt, GHOSTTY_FORMATTER_OPT_TRIM, &trim);
  if (!include_scrollback) {
    // 只取当前可视区内容
    GhosttyPoint p0{};
    p0.tag = GHOSTTY_POINT_TAG_VIEWPORT;
    p0.value.coordinate = {0, 0};
    GhosttyPoint p1{};
    p1.tag = GHOSTTY_POINT_TAG_VIEWPORT;
    p1.value.coordinate = {static_cast<uint16_t>(std::max(0, impl_->cols - 1)),
                           static_cast<uint16_t>(std::max(0, impl_->rows - 1))};
    GhosttySelection sel{};
    if (ghostty_terminal_grid_ref(impl_->term, p0, &sel.start) == GHOSTTY_SUCCESS &&
        ghostty_terminal_grid_ref(impl_->term, p1, &sel.end) == GHOSTTY_SUCCESS) {
      ghostty_formatter_set(fmt, GHOSTTY_FORMATTER_OPT_SELECTION, &sel);
    }
  }
  uint8_t* buf = nullptr;
  size_t len = 0;
  std::string out;
  if (ghostty_formatter_format_alloc(fmt, nullptr, &buf, &len) == GHOSTTY_SUCCESS && buf) {
    out.assign(reinterpret_cast<const char*>(buf), len);
    ghostty_free(nullptr, buf, len);
  }
  ghostty_formatter_free(fmt);
  return out;
}

std::string VtTerminal::viewport_rows_text() const {
  if (!impl_->term) return {};
  GhosttyFormatter fmt = nullptr;
  if (ghostty_formatter_terminal_new(nullptr, &fmt, impl_->term) != GHOSTTY_SUCCESS) return {};
  GhosttyFormatterFormat emit = GHOSTTY_FORMATTER_FORMAT_PLAIN;
  bool unwrap = false;
  bool trim = true;
  ghostty_formatter_set(fmt, GHOSTTY_FORMATTER_OPT_EMIT, &emit);
  ghostty_formatter_set(fmt, GHOSTTY_FORMATTER_OPT_UNWRAP, &unwrap);
  ghostty_formatter_set(fmt, GHOSTTY_FORMATTER_OPT_TRIM, &trim);
  GhosttyPoint p0{};
  p0.tag = GHOSTTY_POINT_TAG_VIEWPORT;
  p0.value.coordinate = {0, 0};
  GhosttyPoint p1{};
  p1.tag = GHOSTTY_POINT_TAG_VIEWPORT;
  p1.value.coordinate = {static_cast<uint16_t>(std::max(0, impl_->cols - 1)),
                         static_cast<uint16_t>(std::max(0, impl_->rows - 1))};
  GhosttySelection sel{};
  if (ghostty_terminal_grid_ref(impl_->term, p0, &sel.start) == GHOSTTY_SUCCESS &&
      ghostty_terminal_grid_ref(impl_->term, p1, &sel.end) == GHOSTTY_SUCCESS) {
    ghostty_formatter_set(fmt, GHOSTTY_FORMATTER_OPT_SELECTION, &sel);
  }
  uint8_t* buf = nullptr;
  size_t len = 0;
  std::string out;
  if (ghostty_formatter_format_alloc(fmt, nullptr, &buf, &len) == GHOSTTY_SUCCESS && buf) {
    out.assign(reinterpret_cast<const char*>(buf), len);
    ghostty_free(nullptr, buf, len);
  }
  ghostty_formatter_free(fmt);
  return out;
}

bool VtTerminal::render_frame(bool force_all, VtCursor& cursor_out, VtRgb& def_bg_out,
                              VtRgb& def_fg_out,
                              const std::function<void(const VtRowView&)>& visit_row) {
  cursor_out = VtCursor{};
  if (!impl_->term || !impl_->render_state || !impl_->row_iter || !impl_->row_cells) return false;

  if (ghostty_render_state_update(impl_->render_state, impl_->term) != GHOSTTY_SUCCESS) {
    return false;
  }

  GhosttyRenderStateDirty global_dirty = GHOSTTY_RENDER_STATE_DIRTY_FULL;
  ghostty_render_state_get(impl_->render_state, GHOSTTY_RENDER_STATE_DATA_DIRTY, &global_dirty);

  GhosttyRenderStateColors colors = GHOSTTY_INIT_SIZED(GhosttyRenderStateColors);
  ghostty_render_state_get(impl_->render_state, GHOSTTY_RENDER_STATE_DATA_COLORS, &colors);
  def_bg_out = to_vt_rgb(colors.background);
  def_fg_out = to_vt_rgb(colors.foreground);

  GhosttyRenderStateCursor cur = GHOSTTY_INIT_SIZED(GhosttyRenderStateCursor);
  if (ghostty_render_state_get(impl_->render_state, GHOSTTY_RENDER_STATE_DATA_CURSOR, &cur) ==
      GHOSTTY_SUCCESS) {
    cursor_out.viewport_valid = cur.viewport_has_value;
    cursor_out.x = cur.viewport_x;
    cursor_out.y = cur.viewport_y;
    cursor_out.wide_tail = cur.wide_tail;
    cursor_out.visible = cur.visible;
    cursor_out.blinking = cur.blinking;
    cursor_out.style = static_cast<uint8_t>(cur.visual_style);
    cursor_out.has_color = colors.cursor_has_value;
    cursor_out.color = to_vt_rgb(colors.cursor);
  }

  const bool cursor_changed =
      impl_->last_cur_valid != cursor_out.viewport_valid ||
      (cursor_out.viewport_valid &&
       (impl_->last_cur_x != cursor_out.x || impl_->last_cur_y != cursor_out.y ||
        impl_->last_cur_visible != cursor_out.visible ||
        impl_->last_cur_style != cursor_out.style));
  const int prev_cur_y = impl_->last_cur_valid ? static_cast<int>(impl_->last_cur_y) : -1;
  const int cur_cur_y = cursor_out.viewport_valid ? static_cast<int>(cursor_out.y) : -1;

  if (!force_all && global_dirty == GHOSTTY_RENDER_STATE_DIRTY_FALSE && !cursor_changed) {
    return false;
  }

  auto append_cp_utf8 = [](std::string& dst, uint32_t cp) {
    if (cp < 0x80) {
      dst.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      dst.push_back(static_cast<char>(0xC0 | (cp >> 6)));
      dst.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      dst.push_back(static_cast<char>(0xE0 | (cp >> 12)));
      dst.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      dst.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
      dst.push_back(static_cast<char>(0xF0 | (cp >> 18)));
      dst.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      dst.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      dst.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  };

  bool any_visited = false;
  GhosttyRenderStateRowIterator it = impl_->row_iter;
  if (ghostty_render_state_get(impl_->render_state, GHOSTTY_RENDER_STATE_DATA_ROW_ITERATOR, &it) ==
      GHOSTTY_SUCCESS) {
    int y = 0;
    while (ghostty_render_state_row_iterator_next(it)) {
      bool row_dirty = true;
      ghostty_render_state_row_get(it, GHOSTTY_RENDER_STATE_ROW_DATA_DIRTY, &row_dirty);
      const bool cursor_row_touched =
          cursor_changed && (y == prev_cur_y || y == cur_cur_y);
      if (!force_all && global_dirty != GHOSTTY_RENDER_STATE_DIRTY_FULL && !row_dirty &&
          !cursor_row_touched) {
        ++y;
        continue;
      }

      GhosttyRenderStateRowSelection rsel = GHOSTTY_INIT_SIZED(GhosttyRenderStateRowSelection);
      const bool has_sel =
          ghostty_render_state_row_get(it, GHOSTTY_RENDER_STATE_ROW_DATA_SELECTION, &rsel) ==
          GHOSTTY_SUCCESS;

      GhosttyRenderStateRowCells cells = impl_->row_cells;
      ghostty_render_state_row_get(it, GHOSTTY_RENDER_STATE_ROW_DATA_CELLS, &cells);

      impl_->frame_cells.clear();
      impl_->frame_utf8.clear();

      uint16_t col = 0;
      while (ghostty_render_state_row_cells_next(cells)) {
        VtCell out_c{};
        out_c.col = col;
        out_c.selected = has_sel && col >= rsel.start_x && col <= rsel.end_x;

        GhosttyCell raw_cell = 0;
        GhosttyCellContentTag ctag = GHOSTTY_CELL_CONTENT_CODEPOINT;
        if (ghostty_render_state_row_cells_get(cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_RAW,
                                               &raw_cell) == GHOSTTY_SUCCESS) {
          GhosttyCellWide wide = GHOSTTY_CELL_WIDE_NARROW;
          ghostty_cell_get(raw_cell, GHOSTTY_CELL_DATA_WIDE, &wide);
          out_c.width = wide == GHOSTTY_CELL_WIDE_WIDE ? 2 : 1;
          out_c.wide_tail =
              wide == GHOSTTY_CELL_WIDE_SPACER_TAIL || wide == GHOSTTY_CELL_WIDE_SPACER_HEAD;
          ghostty_cell_get(raw_cell, GHOSTTY_CELL_DATA_CONTENT_TAG, &ctag);
        }

        bool has_styling = false;
        ghostty_render_state_row_cells_get(
            cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_HAS_STYLING, &has_styling);
        GhosttyStyle st{};
        if (has_styling &&
            ghostty_render_state_row_cells_get(cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_STYLE,
                                               &st) == GHOSTTY_SUCCESS) {
          out_c.bold = (st.flags & GHOSTTY_STYLE_FLAG_BOLD) != 0;
          out_c.italic = (st.flags & GHOSTTY_STYLE_FLAG_ITALIC) != 0;
          out_c.faint = (st.flags & GHOSTTY_STYLE_FLAG_FAINT) != 0;
          out_c.inverse = (st.flags & GHOSTTY_STYLE_FLAG_INVERSE) != 0;
          out_c.invisible = (st.flags & GHOSTTY_STYLE_FLAG_INVISIBLE) != 0;
          out_c.strikethrough = (st.flags & GHOSTTY_STYLE_FLAG_STRIKETHROUGH) != 0;
          out_c.overline = (st.flags & GHOSTTY_STYLE_FLAG_OVERLINE) != 0;
          out_c.underline = static_cast<uint8_t>(GHOSTTY_STYLE_UNDERLINE(st));
          if (st.underline_color.tag != GHOSTTY_STYLE_COLOR_NONE) {
            out_c.has_underline_color = true;
            out_c.underline_color =
                resolve_style_color(st.underline_color, colors.palette, def_fg_out);
          }
        }

        if (has_styling || ctag == GHOSTTY_CELL_CONTENT_BG_COLOR_PALETTE ||
            ctag == GHOSTTY_CELL_CONTENT_BG_COLOR_RGB) {
          GhosttyColorRgb bg{};
          if (ghostty_render_state_row_cells_get(
                  cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_BG_COLOR, &bg) == GHOSTTY_SUCCESS) {
            out_c.has_bg = true;
            out_c.bg = to_vt_rgb(bg);
          }
        }
        if (has_styling) {
          GhosttyColorRgb fg{};
          if (ghostty_render_state_row_cells_get(
                  cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_FG_COLOR, &fg) == GHOSTTY_SUCCESS) {
            out_c.has_fg = true;
            out_c.fg = to_vt_rgb(fg);
          }
        }

        if (!out_c.wide_tail) {
          if (ctag == GHOSTTY_CELL_CONTENT_CODEPOINT) {
            uint32_t cp = 0;
            ghostty_cell_get(raw_cell, GHOSTTY_CELL_DATA_CODEPOINT, &cp);
            if (cp != 0) {
              out_c.utf8_offset = static_cast<uint32_t>(impl_->frame_utf8.size());
              append_cp_utf8(impl_->frame_utf8, cp);
              out_c.utf8_len =
                  static_cast<uint16_t>(impl_->frame_utf8.size() - out_c.utf8_offset);
            }
          } else if (ctag == GHOSTTY_CELL_CONTENT_CODEPOINT_GRAPHEME) {
            char u8[128];
            GhosttyBuffer gbuf{reinterpret_cast<uint8_t*>(u8), sizeof(u8), 0};
            if (ghostty_render_state_row_cells_get(
                    cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_GRAPHEMES_UTF8, &gbuf) ==
                    GHOSTTY_SUCCESS &&
                gbuf.len > 0) {
              out_c.utf8_offset = static_cast<uint32_t>(impl_->frame_utf8.size());
              out_c.utf8_len = static_cast<uint16_t>(gbuf.len);
              impl_->frame_utf8.append(u8, gbuf.len);
            }
          }
        }

        impl_->frame_cells.push_back(out_c);
        ++col;
      }

      VtRowView rv{};
      rv.viewport_y = y;
      rv.dirty = row_dirty || cursor_row_touched || global_dirty == GHOSTTY_RENDER_STATE_DIRTY_FULL;
      rv.has_selection = has_sel;
      rv.sel_start = rsel.start_x;
      rv.sel_end = rsel.end_x;
      rv.cells = impl_->frame_cells.data();
      rv.cell_count = impl_->frame_cells.size();
      rv.utf8_pool = impl_->frame_utf8;
      visit_row(rv);
      any_visited = true;
      ++y;
    }
  }

  impl_->last_cur_valid = cursor_out.viewport_valid;
  impl_->last_cur_x = cursor_out.x;
  impl_->last_cur_y = cursor_out.y;
  impl_->last_cur_visible = cursor_out.visible;
  impl_->last_cur_style = cursor_out.style;

  ghostty_render_state_clean(impl_->render_state);
  return any_visited || cursor_changed || global_dirty != GHOSTTY_RENDER_STATE_DIRTY_FALSE;
}

}  // namespace core
