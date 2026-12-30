#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace core {

inline constexpr double kMaxPdfDimPx = 4096.0;
inline constexpr double kMinPdfScale = 0.1;

struct PdfPageSize {
  double width_pt = 612.0;
  double height_pt = 792.0;
};

/// 跨后端统一的 PDF 缩放限幅：避免超大页面或高倍率下光栅化位图突破 4096px 边长上限。
inline double clamp_pdf_scale(PdfPageSize size, double scale) {
  double eff = scale < kMinPdfScale ? kMinPdfScale : scale;
  if (size.width_pt > 0.0 && size.width_pt * eff > kMaxPdfDimPx)
    eff = kMaxPdfDimPx / size.width_pt;
  if (size.height_pt > 0.0 && size.height_pt * eff > kMaxPdfDimPx)
    eff = kMaxPdfDimPx / size.height_pt;
  return eff;
}

/// 轻量只读 PDF 文档抽象：渲染后端在 platform 层实现（CG / poppler / WinRT），
/// core 与 ui 层不依赖任何第三方 PDF/OS 头文件。
/// 线程安全契约：`render_page()` 可由 UI 或后台工作线程调用，实现必须线程安全（至少内部串行化）。
class PdfDocument {
 public:
  virtual ~PdfDocument() = default;

  virtual int page_count() const = 0;
  virtual PdfPageSize page_size(int index) const = 0;
  /// 按像素缩放系数渲染单页到白底预乘 ARGB32（Cairo 小端 BGRA 字节序）。
  virtual bool render_page(int index, double scale, std::vector<unsigned char>& argb32, int& out_w,
                           int& out_h) const = 0;
};

/// 从内存字节流加载 PDF（同时兼容本地与远端 SSH VFS）；失败时返回 nullptr。
using PdfLoader = std::function<std::unique_ptr<PdfDocument>(const std::string& bytes)>;

}  // namespace core
