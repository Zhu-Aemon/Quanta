#include "platform/win32/clipboard_win32.h"

#include <cairo.h>
#include <windows.h>

#include <cstring>
#include <string>

namespace platform {
namespace {

std::string to_utf8(const std::wstring& w) {
  if (w.empty()) return {};
  const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr,
                                      nullptr);
  if (n <= 0) return {};
  std::string out(static_cast<size_t>(n), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
  return out;
}

std::wstring to_wide(const std::string& utf8) {
  if (utf8.empty()) return {};
  const int n = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  if (n <= 0) return {};
  std::wstring out(static_cast<size_t>(n), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
  return out;
}

/// 剪贴板里是文件（资源管理器复制文件）时，把路径拼成文本——和 X11 的 text/uri-list 对应。
std::string read_file_list() {
  if (!::IsClipboardFormatAvailable(CF_HDROP)) return {};
  HDROP drop = static_cast<HDROP>(::GetClipboardData(CF_HDROP));
  if (drop == nullptr) return {};
  const UINT count = ::DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
  std::string out;
  for (UINT i = 0; i < count; ++i) {
    const UINT len = ::DragQueryFileW(drop, i, nullptr, 0);
    std::wstring path(static_cast<size_t>(len), L'\0');
    if (::DragQueryFileW(drop, i, path.data(), len + 1) == 0) continue;
    if (!out.empty()) out.push_back('\n');
    out += to_utf8(path);
  }
  return out;
}

/// CF_DIB → 预乘 ARGB32 → PNG 字节（定义在本文件末尾）。
std::string dib_to_png(const unsigned char* bits, SIZE_T size);

}  // namespace

std::string ClipboardWin32::get() {
  if (!::OpenClipboard(nullptr)) return {};
  std::string text;
  if (::IsClipboardFormatAvailable(CF_UNICODETEXT)) {
    HANDLE data = ::GetClipboardData(CF_UNICODETEXT);
    if (auto* ptr = static_cast<const wchar_t*>(data ? ::GlobalLock(data) : nullptr)) {
      text = to_utf8(ptr);
      ::GlobalUnlock(data);
    }
  }
  if (text.empty()) text = read_file_list();
  ::CloseClipboard();
  return text;
}

void ClipboardWin32::set(std::string_view text) {
  const std::wstring wide = to_wide(std::string(text));
  if (!::OpenClipboard(nullptr)) return;
  ::EmptyClipboard();
  // +1 给结尾的 NUL：CF_UNICODETEXT 要求以零结尾
  const SIZE_T bytes = (wide.size() + 1) * sizeof(wchar_t);
  if (HANDLE mem = ::GlobalAlloc(GMEM_MOVEABLE, bytes)) {
    if (void* dst = ::GlobalLock(mem)) {
      std::memcpy(dst, wide.c_str(), bytes);
      ::GlobalUnlock(mem);
      if (::SetClipboardData(CF_UNICODETEXT, mem) == nullptr) ::GlobalFree(mem);
    } else {
      ::GlobalFree(mem);
    }
  }
  ::CloseClipboard();
}

/// 图片走 CF_DIB；转成 PNG 才能复用 UI 层「PNG 落盘再插图」那条路。
std::string ClipboardWin32::get_image() {
  if (!::IsClipboardFormatAvailable(CF_DIB)) return {};
  if (!::OpenClipboard(nullptr)) return {};
  std::string png;
  if (HANDLE data = ::GetClipboardData(CF_DIB)) {
    if (auto* bits = static_cast<const unsigned char*>(::GlobalLock(data))) {
      png = dib_to_png(bits, ::GlobalSize(data));
      ::GlobalUnlock(data);
    }
  }
  ::CloseClipboard();
  return png;
}

namespace {

std::string dib_to_png(const unsigned char* bits, SIZE_T size) {
  if (bits == nullptr || size < sizeof(BITMAPINFOHEADER)) return {};
  BITMAPINFOHEADER header{};
  std::memcpy(&header, bits, sizeof(header));
  if (header.biBitCount < 24 || header.biCompression != BI_RGB) return {};
  const int w = static_cast<int>(header.biWidth);
  const int h = std::abs(static_cast<int>(header.biHeight));
  if (w <= 0 || h <= 0) return {};

  const int bpp = header.biBitCount / 8;
  const size_t pixel_bytes = static_cast<size_t>(w) * static_cast<size_t>(bpp);
  const size_t stride = ((pixel_bytes + 3) / 4) * 4;  // DIB 每行按 4 字节对齐
  const size_t offset = sizeof(BITMAPINFOHEADER) + (header.biClrUsed ? header.biClrUsed * 4 : 0);
  if (size < offset + stride * static_cast<size_t>(h)) return {};

  cairo_surface_t* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
  if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy(surface);
    return {};
  }
  cairo_surface_flush(surface);
  auto* out = cairo_image_surface_get_data(surface);
  const int out_stride = cairo_image_surface_get_stride(surface);
  const bool bottom_up = header.biHeight > 0;  // 正高度是自下而上
  for (int y = 0; y < h; ++y) {
    const int src_y = bottom_up ? h - 1 - y : y;
    const unsigned char* src = bits + offset + stride * static_cast<size_t>(src_y);
    auto* dst = out + static_cast<ptrdiff_t>(y) * out_stride;
    for (int x = 0; x < w; ++x) {
      const unsigned char b = src[x * bpp + 0];
      const unsigned char g = src[x * bpp + 1];
      const unsigned char r = src[x * bpp + 2];
      const unsigned char a = bpp == 4 ? src[x * bpp + 3] : 255;
      // cairo ARGB32 是预乘、小端字节序 B,G,R,A
      dst[x * 4 + 0] = static_cast<unsigned char>(b * a / 255);
      dst[x * 4 + 1] = static_cast<unsigned char>(g * a / 255);
      dst[x * 4 + 2] = static_cast<unsigned char>(r * a / 255);
      dst[x * 4 + 3] = a;
    }
  }
  cairo_surface_mark_dirty(surface);

  std::string png;
  cairo_surface_write_to_png_stream(
      surface,
      [](void* closure, const unsigned char* data, unsigned int len) -> cairo_status_t {
        static_cast<std::string*>(closure)->append(reinterpret_cast<const char*>(data), len);
        return CAIRO_STATUS_SUCCESS;
      },
      &png);
  cairo_surface_destroy(surface);
  return png;
}

}  // namespace

}  // namespace platform
