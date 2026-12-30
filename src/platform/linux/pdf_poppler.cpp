#include "platform/pdf.h"

#include <cairo.h>
#include <dlfcn.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace platform {
namespace {

struct GBytes;
struct GError {
  unsigned int domain;
  int code;
  char* message;
};
struct PopplerDocument;
struct PopplerPage;

// 通过 dlopen 按需加载 libpoppler-glib：不给发行版二进制引入编译期或启动期硬依赖，
// 装了 poppler-glib 的机器自动启用 PDF 预览，未装的机器优雅退回提示而不崩。
struct PopplerApi {
  using BytesNewStaticFn = GBytes* (*)(const void*, std::size_t);
  using BytesUnrefFn = void (*)(GBytes*);
  using ObjectUnrefFn = void (*)(void*);
  using ErrorFreeFn = void (*)(GError*);
  using DocNewFromBytesFn = PopplerDocument* (*)(GBytes*, const char*, GError**);
  using DocGetNPagesFn = int (*)(PopplerDocument*);
  using DocGetPageFn = PopplerPage* (*)(PopplerDocument*, int);
  using PageGetSizeFn = void (*)(PopplerPage*, double*, double*);
  using PageRenderFn = void (*)(PopplerPage*, cairo_t*);

  void* handle = nullptr;
  BytesNewStaticFn bytes_new_static = nullptr;
  BytesUnrefFn bytes_unref = nullptr;
  ObjectUnrefFn object_unref = nullptr;
  ErrorFreeFn error_free = nullptr;
  DocNewFromBytesFn doc_new_from_bytes = nullptr;
  DocGetNPagesFn doc_get_n_pages = nullptr;
  DocGetPageFn doc_get_page = nullptr;
  PageGetSizeFn page_get_size = nullptr;
  PageRenderFn page_render = nullptr;

  bool ready() const {
    return bytes_new_static && bytes_unref && object_unref && error_free && doc_new_from_bytes &&
           doc_get_n_pages && doc_get_page && page_get_size && page_render;
  }
};

template <typename Fn>
bool resolve_sym(void* handle, const char* name, Fn& out) {
  void* sym = dlsym(handle, name);
  if (!sym) sym = dlsym(RTLD_DEFAULT, name);
  if (!sym) return false;
  out = reinterpret_cast<Fn>(sym);
  return true;
}

const PopplerApi* poppler_api() {
  static const PopplerApi api = [] {
    PopplerApi a;
    constexpr const char* kCandidates[] = {"libpoppler-glib.so.8", "libpoppler-glib.so"};
    for (const char* name : kCandidates) {
      void* h = dlopen(name, RTLD_LAZY | RTLD_LOCAL);
      if (!h) continue;
      if (resolve_sym(h, "g_bytes_new_static", a.bytes_new_static) &&
          resolve_sym(h, "g_bytes_unref", a.bytes_unref) &&
          resolve_sym(h, "g_object_unref", a.object_unref) &&
          resolve_sym(h, "g_error_free", a.error_free) &&
          resolve_sym(h, "poppler_document_new_from_bytes", a.doc_new_from_bytes) &&
          resolve_sym(h, "poppler_document_get_n_pages", a.doc_get_n_pages) &&
          resolve_sym(h, "poppler_document_get_page", a.doc_get_page) &&
          resolve_sym(h, "poppler_page_get_size", a.page_get_size) &&
          resolve_sym(h, "poppler_page_render", a.page_render)) {
        a.handle = h;
        break;
      }
      dlclose(h);
      a = PopplerApi{};
    }
    return a;
  }();
  return api.ready() ? &api : nullptr;
}

class PopplerPdfDocument final : public core::PdfDocument {
 public:
  PopplerPdfDocument(const PopplerApi* api, std::string bytes, PopplerDocument* doc)
      : api_(api), bytes_(std::move(bytes)), doc_(doc) {
    if (!api_ || !doc_) return;
    page_count_ = api_->doc_get_n_pages(doc_);
    sizes_.resize(static_cast<size_t>(std::max(0, page_count_)));
    for (int i = 0; i < page_count_; ++i) {
      PopplerPage* page = api_->doc_get_page(doc_, i);
      if (!page) continue;
      double pw = 612.0;
      double ph = 792.0;
      api_->page_get_size(page, &pw, &ph);
      sizes_[static_cast<size_t>(i)] = {std::max(1.0, pw), std::max(1.0, ph)};
      api_->object_unref(page);
    }
  }

  ~PopplerPdfDocument() override {
    if (api_ && doc_) api_->object_unref(doc_);
  }

  PopplerPdfDocument(const PopplerPdfDocument&) = delete;
  PopplerPdfDocument& operator=(const PopplerPdfDocument&) = delete;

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
    if (!api_ || !doc_ || index < 0 || index >= page_count_) return false;

    std::lock_guard<std::mutex> lk(mu_);
    const core::PdfPageSize sz = sizes_[static_cast<size_t>(index)];
    const double eff = core::clamp_pdf_scale(sz, scale);
    const int pw = std::max(1, static_cast<int>(std::lround(sz.width_pt * eff)));
    const int ph = std::max(1, static_cast<int>(std::lround(sz.height_pt * eff)));

    PopplerPage* page = api_->doc_get_page(doc_, index);
    if (!page) return false;

    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
      cairo_surface_destroy(surf);
      api_->object_unref(page);
      return false;
    }
    cairo_t* cr = cairo_create(surf);
    cairo_set_source_rgb(cr, 1.0, 1.0, 1.0);
    cairo_paint(cr);
    cairo_scale(cr, eff, eff);
    api_->page_render(page, cr);
    cairo_destroy(cr);
    cairo_surface_flush(surf);

    const int stride = cairo_image_surface_get_stride(surf);
    const unsigned char* src = cairo_image_surface_get_data(surf);
    bool ok = false;
    if (src && stride >= pw * 4) {
      argb32.resize(static_cast<size_t>(pw) * static_cast<size_t>(ph) * 4);
      for (int y = 0; y < ph; ++y) {
        std::memcpy(argb32.data() + static_cast<size_t>(y) * static_cast<size_t>(pw) * 4,
                    src + static_cast<size_t>(y) * static_cast<size_t>(stride),
                    static_cast<size_t>(pw) * 4);
      }
      out_w = pw;
      out_h = ph;
      ok = true;
    }

    cairo_surface_destroy(surf);
    api_->object_unref(page);
    return ok;
  }

 private:
  const PopplerApi* api_ = nullptr;
  // poppler_document_new_from_bytes 会持有底层字节直到文档销毁。
  std::string bytes_;
  PopplerDocument* doc_ = nullptr;
  int page_count_ = 0;
  std::vector<core::PdfPageSize> sizes_;
  mutable std::mutex mu_;
};

}  // namespace

core::PdfLoader make_platform_pdf_loader() {
  const PopplerApi* api = poppler_api();
  if (!api) return {};
  return [api](const std::string& bytes) -> std::unique_ptr<core::PdfDocument> {
    if (bytes.empty()) return nullptr;
    std::string owned = bytes;
    GBytes* gbytes = api->bytes_new_static(owned.data(), owned.size());
    if (!gbytes) return nullptr;
    GError* err = nullptr;
    PopplerDocument* doc = api->doc_new_from_bytes(gbytes, nullptr, &err);
    api->bytes_unref(gbytes);
    if (!doc) {
      if (err) {
        std::fprintf(stderr, "pdf: 无法解析 PDF：%s\n", err->message ? err->message : "unknown");
        api->error_free(err);
      }
      return nullptr;
    }
    return std::make_unique<PopplerPdfDocument>(api, std::move(owned), doc);
  };
}

void finalize_pdf_process_exit(int) {}

}  // namespace platform
