#include "platform/pdf.h"

#include <CoreGraphics/CoreGraphics.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

namespace platform {
namespace {

class CgPdfDocument final : public core::PdfDocument {
 public:
  explicit CgPdfDocument(std::string bytes) : bytes_(std::move(bytes)) {
    if (bytes_.empty()) return;
    CGDataProviderRef provider =
        CGDataProviderCreateWithData(nullptr, bytes_.data(), bytes_.size(), nullptr);
    if (!provider) return;
    doc_ = CGPDFDocumentCreateWithProvider(provider);
    CGDataProviderRelease(provider);
    if (!doc_ || (CGPDFDocumentIsEncrypted(doc_) && !CGPDFDocumentIsUnlocked(doc_))) {
      if (doc_) {
        CGPDFDocumentRelease(doc_);
        doc_ = nullptr;
      }
      return;
    }
    page_count_ = static_cast<int>(CGPDFDocumentGetNumberOfPages(doc_));
    sizes_.resize(static_cast<size_t>(std::max(0, page_count_)));
    for (int i = 0; i < page_count_; ++i) {
      CGPDFPageRef page = CGPDFDocumentGetPage(doc_, static_cast<size_t>(i + 1));
      if (!page) continue;
      const CGRect box = CGPDFPageGetBoxRect(page, kCGPDFCropBox);
      const int rot = ((CGPDFPageGetRotationAngle(page) % 360) + 360) % 360;
      const bool swap_wh = (rot == 90 || rot == 270);
      const double w = swap_wh ? box.size.height : box.size.width;
      const double h = swap_wh ? box.size.width : box.size.height;
      sizes_[static_cast<size_t>(i)].width_pt = w > 1.0 ? w : 612.0;
      sizes_[static_cast<size_t>(i)].height_pt = h > 1.0 ? h : 792.0;
    }
  }

  ~CgPdfDocument() override {
    if (doc_) CGPDFDocumentRelease(doc_);
  }

  CgPdfDocument(const CgPdfDocument&) = delete;
  CgPdfDocument& operator=(const CgPdfDocument&) = delete;

  bool valid() const { return doc_ != nullptr && page_count_ > 0; }
  int page_count() const override { return page_count_; }

  core::PdfPageSize page_size(int index) const override {
    if (index < 0 || index >= page_count_) return {};
    return sizes_[static_cast<size_t>(index)];
  }

  bool render_page(int index, double scale, std::vector<unsigned char>& argb32, int& out_w,
                   int& out_h) const override {
    argb32.clear();
    out_w = 0;
    out_h = 0;
    if (!doc_ || index < 0 || index >= page_count_) return false;

    std::lock_guard<std::mutex> lk(mu_);
    CGPDFPageRef page = CGPDFDocumentGetPage(doc_, static_cast<size_t>(index + 1));
    if (!page) return false;

    const core::PdfPageSize sz = sizes_[static_cast<size_t>(index)];
    const double eff = core::clamp_pdf_scale(sz, scale);
    const int pw = std::max(1, static_cast<int>(std::lround(sz.width_pt * eff)));
    const int ph = std::max(1, static_cast<int>(std::lround(sz.height_pt * eff)));
    const size_t stride = static_cast<size_t>(pw) * 4;

    argb32.resize(stride * static_cast<size_t>(ph));
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    if (!cs) {
      argb32.clear();
      return false;
    }
    // 小端 BGRA 预乘字节序与 Cairo 的 CAIRO_FORMAT_ARGB32 完全一致，可直接零转换交给 Painter::image。
    const CGBitmapInfo info =
        static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst) | kCGBitmapByteOrder32Little;
    CGContextRef ctx = CGBitmapContextCreate(argb32.data(), static_cast<size_t>(pw),
                                             static_cast<size_t>(ph), 8, stride, cs, info);
    CGColorSpaceRelease(cs);
    if (!ctx) {
      argb32.clear();
      return false;
    }

    CGContextSetRGBFillColor(ctx, 1.0, 1.0, 1.0, 1.0);
    CGContextFillRect(ctx, CGRectMake(0, 0, pw, ph));
    CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
    // CGPDFPageGetDrawingTransform 在目标矩形大于 CropBox 时不会放大页面，会导致 HiDPI/zoom>100%
    // 时内容缩在白底中央；这里显式构造旋转 + 缩放 + 居中矩阵，确保任意倍率都铺满目标画布。
    const CGRect box = CGPDFPageGetBoxRect(page, kCGPDFCropBox);
    const int rot = ((CGPDFPageGetRotationAngle(page) % 360) + 360) % 360;
    const bool swap_wh = (rot == 90 || rot == 270);
    const double bw = std::max(1.0, swap_wh ? box.size.height : box.size.width);
    const double bh = std::max(1.0, swap_wh ? box.size.width : box.size.height);
    const double s = std::min(static_cast<double>(pw) / bw, static_cast<double>(ph) / bh);
    CGContextTranslateCTM(ctx, pw * 0.5, ph * 0.5);
    if (rot != 0) CGContextRotateCTM(ctx, -static_cast<double>(rot) * (M_PI / 180.0));
    CGContextScaleCTM(ctx, s, s);
    CGContextTranslateCTM(ctx, -CGRectGetMidX(box), -CGRectGetMidY(box));
    CGContextClipToRect(ctx, box);
    CGContextDrawPDFPage(ctx, page);
    CGContextRelease(ctx);

    out_w = pw;
    out_h = ph;
    return true;
  }

 private:
  std::string bytes_;
  CGPDFDocumentRef doc_ = nullptr;
  int page_count_ = 0;
  std::vector<core::PdfPageSize> sizes_;
  mutable std::mutex mu_;
};

}  // namespace

core::PdfLoader make_platform_pdf_loader() {
  return [](const std::string& bytes) -> std::unique_ptr<core::PdfDocument> {
    auto doc = std::make_unique<CgPdfDocument>(bytes);
    if (!doc->valid()) return nullptr;
    return doc;
  };
}

void finalize_pdf_process_exit(int) {}

}  // namespace platform
