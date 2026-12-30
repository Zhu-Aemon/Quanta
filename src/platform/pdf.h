#pragma once

#include "core/pdf.h"

namespace platform {

/// 创建当前操作系统的轻量内存 PDF 加载器（macOS CoreGraphics / Linux poppler / Windows WinRT）。
/// 当前构建未启用任何 PDF 后端时返回空函数。
core::PdfLoader make_platform_pdf_loader();

/// 在应用完成自身全部状态保存与资源释放后调用：Windows 上若本进程激活过 Windows.Data.Pdf
///（其内部拉起的 D2D/D3D11/显卡驱动或 WARP 在 ExitProcess 的 DLL_PROCESS_DETACH 阶段可能崩溃），
/// 则刷新标准流并以 exit_code 快速结束进程；其他平台或未打开过 PDF 时为空操作。
void finalize_pdf_process_exit(int exit_code);

}  // namespace platform
