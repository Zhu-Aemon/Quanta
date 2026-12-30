#include "platform/pdf.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <asyncinfo.h>
#include <initguid.h>
#include <roapi.h>
#include <shcore.h>
#include <wincodec.h>
#include <windows.foundation.h>
#include <windows.storage.streams.h>
#include <winstring.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace platform {
namespace win_pdf_abi {

using ABI::Windows::Foundation::IAsyncAction;
using ABI::Windows::Foundation::Size;
using ABI::Windows::Storage::Streams::IRandomAccessStream;

struct ColorAbi {
  BYTE A, R, G, B;
};
struct RectAbi {
  float X, Y, Width, Height;
};

struct IPdfPageRenderOptionsAbi : public IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_SourceRect(RectAbi*) = 0;
  virtual HRESULT STDMETHODCALLTYPE put_SourceRect(RectAbi) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_DestinationWidth(UINT32*) = 0;
  virtual HRESULT STDMETHODCALLTYPE put_DestinationWidth(UINT32) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_DestinationHeight(UINT32*) = 0;
  virtual HRESULT STDMETHODCALLTYPE put_DestinationHeight(UINT32) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_BackgroundColor(ColorAbi*) = 0;
  virtual HRESULT STDMETHODCALLTYPE put_BackgroundColor(ColorAbi) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_IsIgnoringHighContrast(boolean*) = 0;
  virtual HRESULT STDMETHODCALLTYPE put_IsIgnoringHighContrast(boolean) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_BitmapEncoderId(GUID*) = 0;
  virtual HRESULT STDMETHODCALLTYPE put_BitmapEncoderId(GUID) = 0;
};

struct IPdfPageAbi : public IInspectable {
  virtual HRESULT STDMETHODCALLTYPE RenderToStreamAsync(IRandomAccessStream*,
                                                        IAsyncAction**) = 0;
  virtual HRESULT STDMETHODCALLTYPE RenderWithOptionsToStreamAsync(
      IRandomAccessStream*, IPdfPageRenderOptionsAbi*, IAsyncAction**) = 0;
  virtual HRESULT STDMETHODCALLTYPE PreparePageAsync(IAsyncAction**) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Index(UINT32*) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Size(Size*) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Dimensions(IInspectable**) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Rotation(int*) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_PreferredZoom(FLOAT*) = 0;
};

struct IPdfDocumentAbi : public IInspectable {
  virtual HRESULT STDMETHODCALLTYPE GetPage(UINT32, IPdfPageAbi**) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_PageCount(UINT32*) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_IsPasswordProtected(boolean*) = 0;
};

struct IAsyncOpPdfDoc : public IInspectable {
  virtual HRESULT STDMETHODCALLTYPE put_Completed(IUnknown*) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Completed(IUnknown**) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetResults(IPdfDocumentAbi**) = 0;
};

struct IClosableAbi : public IInspectable {
  virtual HRESULT STDMETHODCALLTYPE Close() = 0;
};

struct IPdfDocumentStaticsAbi : public IInspectable {
  virtual HRESULT STDMETHODCALLTYPE LoadFromFileAsync(IInspectable*, IAsyncOpPdfDoc**) = 0;
  virtual HRESULT STDMETHODCALLTYPE LoadFromFileWithPasswordAsync(
      IInspectable*, HSTRING, IAsyncOpPdfDoc**) = 0;
  virtual HRESULT STDMETHODCALLTYPE LoadFromStreamAsync(IRandomAccessStream*,
                                                        IAsyncOpPdfDoc**) = 0;
  virtual HRESULT STDMETHODCALLTYPE LoadFromStreamWithPasswordAsync(
      IRandomAccessStream*, HSTRING, IAsyncOpPdfDoc**) = 0;
};

}  // namespace win_pdf_abi

namespace {

using namespace win_pdf_abi;

const GUID kIidPdfDocumentStatics = {
    0x433a0b5f, 0xc007, 0x4788, {0x90, 0xf2, 0x08, 0x14, 0x3d, 0x92, 0x25, 0x99}};
const GUID kIidPdfPageRenderOptions = {
    0x3c98056f, 0xb7cf, 0x4c29, {0x9a, 0x04, 0x52, 0xd9, 0x02, 0x67, 0xf4, 0x25}};
const GUID kIidClosable = {
    0x30d5a829, 0x7fa4, 0x4026, {0x83, 0xbb, 0xd7, 0x5b, 0xae, 0x4e, 0xa9, 0x9e}};

std::atomic<bool> g_winrt_pdf_used{false};

void close_closable(IUnknown* obj) {
  if (!obj) return;
  void* raw = nullptr;
  if (SUCCEEDED(obj->QueryInterface(kIidClosable, &raw)) && raw) {
    IClosableAbi* cl = static_cast<IClosableAbi*>(raw);
    cl->Close();
    cl->Release();
  }
}

template <typename T>
class ComPtr {
 public:
  ComPtr() = default;
  ~ComPtr() { reset(); }
  ComPtr(const ComPtr&) = delete;
  ComPtr& operator=(const ComPtr&) = delete;
  ComPtr(ComPtr&& o) noexcept : ptr_(o.ptr_) { o.ptr_ = nullptr; }
  ComPtr& operator=(ComPtr&& o) noexcept {
    if (this != &o) {
      reset();
      ptr_ = o.ptr_;
      o.ptr_ = nullptr;
    }
    return *this;
  }
  T* get() const { return ptr_; }
  T* operator->() const { return ptr_; }
  explicit operator bool() const { return ptr_ != nullptr; }
  T** put() {
    reset();
    return &ptr_;
  }
  void attach(T* p) {
    reset();
    ptr_ = p;
  }
  void reset() {
    if (ptr_) {
      ptr_->Release();
      ptr_ = nullptr;
    }
  }

 private:
  T* ptr_ = nullptr;
};

template <typename Fn>
void run_in_mta(Fn&& fn) {
  const HRESULT hr = ::RoInitialize(RO_INIT_MULTITHREADED);
  if (hr == S_OK || hr == S_FALSE) {
    fn();
    ::RoUninitialize();
    return;
  }
  // 调用线程已处于 STA（RPC_E_CHANGED_MODE）：切到 MTA 线程执行，避免 WinRT 异步等待卡死 STA。
  if (hr == RPC_E_CHANGED_MODE) {
    std::thread([&] {
      const HRESULT whr = ::RoInitialize(RO_INIT_MULTITHREADED);
      if (whr == S_OK || whr == S_FALSE) {
        fn();
        ::RoUninitialize();
      }
    }).join();
  }
}

std::mutex& mta_ref_mutex() {
  static std::mutex mu;
  return mu;
}

int& mta_ref_count() {
  static int count = 0;
  return count;
}

CO_MTA_USAGE_COOKIE& mta_cookie() {
  static CO_MTA_USAGE_COOKIE cookie = nullptr;
  return cookie;
}

// 仅在存在活跃 WinPdfDocument 时保持进程级 MTA 存活；最后一个文档析构时归还
// CoDecrementMTAUsage，避免泄漏 MTA 句柄导致 combase/Windows.Data.Pdf 在 ExitProcess 阶段崩溃。
void acquire_mta_ref() {
  std::lock_guard<std::mutex> lk(mta_ref_mutex());
  if (++mta_ref_count() == 1) {
    CO_MTA_USAGE_COOKIE cookie = nullptr;
    if (SUCCEEDED(::CoIncrementMTAUsage(&cookie))) {
      mta_cookie() = cookie;
    }
  }
}

void release_mta_ref() {
  CO_MTA_USAGE_COOKIE to_release = nullptr;
  {
    std::lock_guard<std::mutex> lk(mta_ref_mutex());
    if (mta_ref_count() > 0 && --mta_ref_count() == 0) {
      to_release = mta_cookie();
      mta_cookie() = nullptr;
    }
  }
  if (to_release) {
    ::CoDecrementMTAUsage(to_release);
  }
}

void close_winrt_async(IUnknown* async_obj) {
  if (!async_obj) return;
  void* raw_info = nullptr;
  if (SUCCEEDED(async_obj->QueryInterface(__uuidof(IAsyncInfo), &raw_info)) && raw_info) {
    ComPtr<IAsyncInfo> info;
    info.attach(static_cast<IAsyncInfo*>(raw_info));
    info->Close();
  }
}

bool wait_winrt_async(IUnknown* async_obj) {
  if (!async_obj) return false;
  void* raw_info = nullptr;
  if (FAILED(async_obj->QueryInterface(__uuidof(IAsyncInfo), &raw_info)) || !raw_info)
    return false;
  ComPtr<IAsyncInfo> info;
  info.attach(static_cast<IAsyncInfo*>(raw_info));
  AsyncStatus st = Started;
  for (int i = 0; i < 15000; ++i) {
    if (FAILED(info->get_Status(&st))) return false;
    if (st != Started) break;
    ::Sleep(1);
  }
  return st == Completed;
}

class WinPdfDocument final : public core::PdfDocument {
 public:
  explicit WinPdfDocument(const std::string& bytes) {
    if (bytes.empty()) return;
    acquire_mta_ref();
    mta_held_ = true;
    run_in_mta([&] { init_in_mta(bytes); });
  }

  ~WinPdfDocument() override {
    {
      std::lock_guard<std::mutex> lk(mu_);
      run_in_mta([&] {
        doc_.reset();
        ras_.reset();
      });
    }
    if (mta_held_) release_mta_ref();
  }

  WinPdfDocument(const WinPdfDocument&) = delete;
  WinPdfDocument& operator=(const WinPdfDocument&) = delete;

  bool valid() const { return doc_ && page_count_ > 0; }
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
    bool ok = false;
    run_in_mta([&] { ok = render_in_mta(index, scale, argb32, out_w, out_h); });
    return ok;
  }

 private:
  void init_in_mta(const std::string& bytes) {
    HGLOBAL hg = ::GlobalAlloc(GMEM_MOVEABLE, bytes.size());
    if (!hg) return;
    if (void* mem = ::GlobalLock(hg)) {
      std::memcpy(mem, bytes.data(), bytes.size());
      ::GlobalUnlock(hg);
    } else {
      ::GlobalFree(hg);
      return;
    }
    ComPtr<IStream> istm;
    if (FAILED(::CreateStreamOnHGlobal(hg, TRUE, istm.put())) || !istm) {
      ::GlobalFree(hg);
      return;
    }
    if (FAILED(::CreateRandomAccessStreamOverStream(istm.get(), BSOS_DEFAULT,
                                                    IID_PPV_ARGS(ras_.put()))) ||
        !ras_) {
      return;
    }

    const wchar_t* cname = L"Windows.Data.Pdf.PdfDocument";
    HSTRING cls = nullptr;
    if (FAILED(::WindowsCreateString(cname, static_cast<UINT32>(wcslen(cname)), &cls))) return;
    g_winrt_pdf_used.store(true, std::memory_order_relaxed);
    void* raw_statics = nullptr;
    const HRESULT fhr = ::RoGetActivationFactory(cls, kIidPdfDocumentStatics, &raw_statics);
    ::WindowsDeleteString(cls);
    if (FAILED(fhr) || !raw_statics) return;
    ComPtr<IPdfDocumentStaticsAbi> statics;
    statics.attach(static_cast<IPdfDocumentStaticsAbi*>(raw_statics));

    ComPtr<IAsyncOpPdfDoc> op;
    if (FAILED(statics->LoadFromStreamAsync(ras_.get(), op.put())) || !op) return;
    const bool done = wait_winrt_async(op.get());
    if (done) {
      op->GetResults(doc_.put());
    }
    close_winrt_async(op.get());
    if (!done || !doc_) return;

    boolean protected_pdf = FALSE;
    if (SUCCEEDED(doc_->get_IsPasswordProtected(&protected_pdf)) && protected_pdf) {
      doc_.reset();
      return;
    }
    UINT32 count = 0;
    if (FAILED(doc_->get_PageCount(&count)) || count == 0) {
      doc_.reset();
      return;
    }
    page_count_ = static_cast<int>(count);
    sizes_.resize(static_cast<size_t>(page_count_));
    for (int i = 0; i < page_count_; ++i) {
      ComPtr<IPdfPageAbi> page;
      if (FAILED(doc_->GetPage(static_cast<UINT32>(i), page.put())) || !page) continue;
      Size dip_sz{};
      if (SUCCEEDED(page->get_Size(&dip_sz))) {
        // WinRT PdfPage::Size 返回 96 DPI DIP；转换为与 macOS/Linux 一致的 72 DPI PDF 点。
        const double w_pt = static_cast<double>(dip_sz.Width) * (72.0 / 96.0);
        const double h_pt = static_cast<double>(dip_sz.Height) * (72.0 / 96.0);
        sizes_[static_cast<size_t>(i)] = {w_pt > 1.0 ? w_pt : 612.0,
                                          h_pt > 1.0 ? h_pt : 792.0};
      }
      close_closable(page.get());
    }
  }

  bool render_in_mta(int index, double scale, std::vector<unsigned char>& argb32, int& out_w,
                     int& out_h) const {
    ComPtr<IPdfPageAbi> page;
    if (FAILED(doc_->GetPage(static_cast<UINT32>(index), page.put())) || !page) return false;

    const core::PdfPageSize sz = sizes_[static_cast<size_t>(index)];
    const double eff = core::clamp_pdf_scale(sz, scale);
    const UINT32 pw = std::max<UINT32>(1, static_cast<UINT32>(std::lround(sz.width_pt * eff)));
    const UINT32 ph = std::max<UINT32>(1, static_cast<UINT32>(std::lround(sz.height_pt * eff)));

    const wchar_t* sname = L"Windows.Storage.Streams.InMemoryRandomAccessStream";
    HSTRING scls = nullptr;
    if (FAILED(::WindowsCreateString(sname, static_cast<UINT32>(wcslen(sname)), &scls)))
      return false;
    ComPtr<IInspectable> sins;
    const HRESULT shr = ::RoActivateInstance(scls, sins.put());
    ::WindowsDeleteString(scls);
    if (FAILED(shr) || !sins) return false;
    ComPtr<IRandomAccessStream> out_ras;
    if (FAILED(sins->QueryInterface(IID_PPV_ARGS(out_ras.put()))) || !out_ras) return false;

    const wchar_t* oname = L"Windows.Data.Pdf.PdfPageRenderOptions";
    HSTRING ocls = nullptr;
    if (FAILED(::WindowsCreateString(oname, static_cast<UINT32>(wcslen(oname)), &ocls)))
      return false;
    ComPtr<IInspectable> oins;
    const HRESULT ohr = ::RoActivateInstance(ocls, oins.put());
    ::WindowsDeleteString(ocls);
    if (FAILED(ohr) || !oins) return false;
    void* raw_opts = nullptr;
    const HRESULT qhr = oins->QueryInterface(kIidPdfPageRenderOptions, &raw_opts);
    if (FAILED(qhr) || !raw_opts) return false;
    ComPtr<IPdfPageRenderOptionsAbi> opts;
    opts.attach(static_cast<IPdfPageRenderOptionsAbi*>(raw_opts));

    opts->put_DestinationWidth(pw);
    opts->put_DestinationHeight(ph);
    opts->put_BackgroundColor({255, 255, 255, 255});
    opts->put_IsIgnoringHighContrast(TRUE);
    // 用无压缩内存 BMP 直出，避免 PNG 编解码的 zlib 压缩开销。
    opts->put_BitmapEncoderId(CLSID_WICBmpEncoder);

    ComPtr<IAsyncAction> act;
    if (FAILED(page->RenderWithOptionsToStreamAsync(out_ras.get(), opts.get(), act.put())) ||
        !act) {
      return false;
    }
    const bool done = wait_winrt_async(act.get());
    const HRESULT rhr = done ? act->GetResults() : E_FAIL;
    close_winrt_async(act.get());
    if (!done || FAILED(rhr)) return false;

    ComPtr<IStream> out_istm;
    if (FAILED(::CreateStreamOverRandomAccessStream(out_ras.get(), IID_PPV_ARGS(out_istm.put()))) ||
        !out_istm) {
      return false;
    }
    const LARGE_INTEGER zero{};
    out_istm->Seek(zero, STREAM_SEEK_SET, nullptr);

    ComPtr<IWICImagingFactory> wic;
    if (FAILED(::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(wic.put()))) ||
        !wic) {
      return false;
    }
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(wic->CreateDecoderFromStream(out_istm.get(), nullptr,
                                            WICDecodeMetadataCacheOnDemand, dec.put())) ||
        !dec) {
      return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, frame.put())) || !frame) return false;
    UINT fw = 0;
    UINT fh = 0;
    if (FAILED(frame->GetSize(&fw, &fh)) || fw == 0 || fh == 0) return false;

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(conv.put())) || !conv) return false;
    if (FAILED(conv->Initialize(frame.get(), GUID_WICPixelFormat32bppPBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0,
                                WICBitmapPaletteTypeCustom))) {
      return false;
    }
    const size_t stride = static_cast<size_t>(fw) * 4;
    argb32.resize(stride * static_cast<size_t>(fh));
    if (FAILED(conv->CopyPixels(nullptr, static_cast<UINT>(stride),
                                static_cast<UINT>(argb32.size()), argb32.data()))) {
      argb32.clear();
      return false;
    }
    out_w = static_cast<int>(fw);
    out_h = static_cast<int>(fh);
    close_closable(out_ras.get());
    close_closable(page.get());
    return true;
  }

  ComPtr<IRandomAccessStream> ras_;
  ComPtr<IPdfDocumentAbi> doc_;
  bool mta_held_ = false;
  int page_count_ = 0;
  std::vector<core::PdfPageSize> sizes_;
  mutable std::mutex mu_;
};

}  // namespace

core::PdfLoader make_platform_pdf_loader() {
  return [](const std::string& bytes) -> std::unique_ptr<core::PdfDocument> {
    auto doc = std::make_unique<WinPdfDocument>(bytes);
    if (!doc->valid()) return nullptr;
    return doc;
  };
}

void finalize_pdf_process_exit(int exit_code) {
  if (!g_winrt_pdf_used.load(std::memory_order_relaxed)) return;
  std::fflush(nullptr);
  ::TerminateProcess(::GetCurrentProcess(), static_cast<UINT>(exit_code));
}

}  // namespace platform
