#pragma once

#include "core/pdf.h"

namespace platform {

/// 创建当前操作系统的轻量内存 PDF 加载器（macOS CoreGraphics / Linux poppler / Windows WinRT）。
/// 当前构建未启用任何 PDF 后端时返回空函数。
core::PdfLoader make_platform_pdf_loader();

}  // namespace platform
