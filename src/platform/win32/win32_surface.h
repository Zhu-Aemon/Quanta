#pragma once

#include <windows.h>

#include "platform/surface_host.h"
#include "ui/workspace.h"

namespace platform {

/// Win32 GDI DIBSection + BitBlt 后端适配器，接入统一的 SurfaceHost 纯 CPU 主干。
class Win32SurfacePresenter {
 public:
  Win32SurfacePresenter() = default;
  ~Win32SurfacePresenter() { teardown_device(); }

  Win32SurfacePresenter(const Win32SurfacePresenter&) = delete;
  Win32SurfacePresenter& operator=(const Win32SurfacePresenter&) = delete;

  void make_device(HWND hwnd, ui::Workspace& ws, int width, int height);
  void teardown_device();
  bool render(ui::Workspace& ws);

  int width() const { return host_.width(); }
  int height() const { return host_.height(); }

 private:
  HWND hwnd_ = nullptr;
  SurfaceHost host_;
};

}  // namespace platform
