#include "platform/win32/win32_surface.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace platform {

namespace {

class Win32DibBackend final : public RenderSurfaceBackend {
 public:
  explicit Win32DibBackend(HWND hwnd) : hwnd_(hwnd) {}
  ~Win32DibBackend() override { teardown_buffers(); }

  const char* name() const override { return "win32_dib"; }
  int max_slots() const override { return 1; }

  bool ensure_buffers(int width, int height, double scale) override {
    (void)scale;
    teardown_buffers();
    if (!hwnd_ || width <= 0 || height <= 0) return false;

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = width;
    bi.bmiHeader.biHeight = -height;  // 负数 = 自顶向下，与 Cairo 行序一致
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    if (!dc_) dc_ = ::GetDC(hwnd_);
    mem_dc_ = ::CreateCompatibleDC(dc_);
    bitmap_ = ::CreateDIBSection(dc_, &bi, DIB_RGB_COLORS, &bits_, nullptr, 0);
    if (!bitmap_ || !bits_) {
      teardown_buffers();
      return false;
    }
    // 32 位 DIBSection 初始为全 0 透明黑；预置不透明 alpha，避免未重绘角落变黑。
    std::memset(bits_, 0xFF, static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
    old_bitmap_ = static_cast<HBITMAP>(::SelectObject(mem_dc_, bitmap_));
    surface_ = cairo_image_surface_create_for_data(static_cast<unsigned char*>(bits_),
                                                   CAIRO_FORMAT_ARGB32, width, height, width * 4);
    width_ = width;
    height_ = height;
    return surface_ != nullptr && cairo_surface_status(surface_) == CAIRO_STATUS_SUCCESS;
  }

  void teardown_buffers() override {
    if (surface_) {
      cairo_surface_destroy(surface_);
      surface_ = nullptr;
    }
    if (mem_dc_ && old_bitmap_) {
      ::SelectObject(mem_dc_, old_bitmap_);
      old_bitmap_ = nullptr;
    }
    if (bitmap_) {
      ::DeleteObject(bitmap_);
      bitmap_ = nullptr;
    }
    if (mem_dc_) {
      ::DeleteDC(mem_dc_);
      mem_dc_ = nullptr;
    }
    bits_ = nullptr;
  }

  int acquire_back_slot(int front_idx) override {
    (void)front_idx;
    return 0;
  }

  cairo_surface_t* slot_surface(int idx) override { return idx == 0 ? surface_ : nullptr; }

  void present(int slot_idx, const ui::FrameUpdate& update, uint64_t& blit_count,
               uint64_t& upload_pixels, ui::Rect& last_rect) override {
    (void)slot_idx;
    if (!dc_ || !mem_dc_) return;
    auto blit_rect = [&](const ui::Rect& r) {
      const int dx = std::clamp(static_cast<int>(std::floor(r.x)), 0, width_);
      const int dy = std::clamp(static_cast<int>(std::floor(r.y)), 0, height_);
      const int dw = std::clamp(static_cast<int>(std::ceil(r.right())) - dx, 0, width_ - dx);
      const int dh = std::clamp(static_cast<int>(std::ceil(r.bottom())) - dy, 0, height_ - dy);
      if (dw > 0 && dh > 0) {
        ::BitBlt(dc_, dx, dy, dw, dh, mem_dc_, dx, dy, SRCCOPY);
        upload_pixels += static_cast<uint64_t>(dw) * static_cast<uint64_t>(dh);
        last_rect = ui::Rect{static_cast<double>(dx), static_cast<double>(dy),
                             static_cast<double>(dw), static_cast<double>(dh)};
      }
    };
    if (!update.has_scroll && !update.dirty_rects.empty()) {
      for (const ui::Rect& dr : update.dirty_rects) blit_rect(dr);
    } else {
      blit_rect(update.bounds);
    }
    ++blit_count;
  }

 private:
  HWND hwnd_ = nullptr;
  HDC dc_ = nullptr;
  HDC mem_dc_ = nullptr;
  HBITMAP bitmap_ = nullptr;
  HBITMAP old_bitmap_ = nullptr;
  void* bits_ = nullptr;
  cairo_surface_t* surface_ = nullptr;
  int width_ = 0;
  int height_ = 0;
};

}  // namespace

void Win32SurfacePresenter::teardown_device() {
  host_.set_backend(nullptr);
}

void Win32SurfacePresenter::make_device(HWND hwnd, ui::Workspace& ws, int width, int height) {
  if (width <= 0 || height <= 0) return;
  if (hwnd_ != hwnd || !host_.backend()) {
    // set_backend -> teardown 会清空 SurfaceHost 的全部状态；自绘标题栏的顶部留白必须在重建后恢复，
    // 否则 Workspace 会从窗口最顶端开始画，被 GDI 标题栏盖住菜单栏（菜单时隐时现）。
    const int content_top = host_.content_top();
    hwnd_ = hwnd;
    host_.set_backend(std::make_unique<Win32DibBackend>(hwnd));
    host_.set_content_top(content_top);
  }
  bool recreated = false;
  host_.ensure_device(&ws, width, height, 1.0, recreated);
}

bool Win32SurfacePresenter::render(ui::Workspace& ws) {
  return host_.render_current(ws);
}

}  // namespace platform
