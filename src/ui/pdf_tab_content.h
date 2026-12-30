#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/document.h"
#include "core/pdf.h"
#include "ui/scroll_viewport.h"
#include "ui/tab_content.h"

namespace ui {

/// 轻量 PDF 预览标签页：连续纵向分页流、自适应页宽、HiDPI 矢量重绘与有界 LRU 页面缓存。
/// 继承 ScrollViewport，与 EditorView / DiffView 共享同一套弹簧、像素格对齐与滚轮状态。
class PdfTabContent final : public TabContent, protected ScrollViewport {
 public:
  PdfTabContent(core::Document& doc, std::unique_ptr<core::PdfDocument> pdf,
                std::string error_text = {});
  ~PdfTabContent() override;

  TabKind kind() const override { return TabKind::Pdf; }
  std::string title() const override;
  IconStyle tab_icon(const Theme& t, const std::string& path_hint) const override;
  double scroll_pos() const override { return visual_scroll_pos() + zoom_ * 1e-3; }
  uint64_t content_revision() const override {
    return rev_mix(ui_rev_, ready_visible_gen_.load(std::memory_order_acquire));
  }
  uint64_t scroll_revision() const override {
    return rev_mix_double(viewport_scroll_revision(), zoom_);
  }
  bool animating() const override {
    return ScrollViewport::animating() || in_flight_.load(std::memory_order_acquire);
  }
  void set_anim_dt_ms(double dt_ms) override { ScrollViewport::set_anim_dt_ms(dt_ms); }
  void set_smooth_scroll(bool on) override { ScrollViewport::set_smooth_scroll(on); }
  bool supports_scroll_blit() const override { return true; }
  const FrameUpdate& last_frame_update() const override {
    return ScrollViewport::last_frame_update();
  }
  void set_metrics(double, double, double lh, double) override {
    if (lh > 0.0) lh_ = lh;
  }
  void place(const Rect& pane) override { pane_ = pane; }
  void draw(Painter& p, const Theme& t, const Rect& pane, bool allow_scroll_blit) override;

  bool mouse_down(int x, int y, bool double_click, bool ctrl, bool shift) override;
  void mouse_move(int x, int y) override;
  bool mouse_move_changed(int x, int y) override {
    const bool d = scroll_drag_;
    mouse_move(x, y);
    return d;
  }
  void mouse_up() override { scroll_drag_ = false; }
  bool scroll(double rows, bool horizontal, bool ctrl, int x, int y) override;
  bool key(const KeyEvent& ev) override;

  std::string status_info() const override;
  bool click_status_info() override;

  PdfTabContent* as_pdf() override { return this; }
  const PdfTabContent* as_pdf() const override { return this; }

  void set_async_render(bool on) { async_render_ = on; }
  void zoom_step(int delta);
  int page_count() const { return pdf_ ? pdf_->page_count() : 0; }
  int current_page() const { return current_page_; }

 private:
  struct CachedPage {
    int index = -1;
    double scale = 0.0;
    int width = 0;
    int height = 0;
    std::vector<unsigned char> argb32;
  };

  struct RenderJob {
    int index = -1;
    double scale = 0.0;
    bool visible = false;
  };

  double eff_scale(const Rect& pane) const;
  void ensure_layout(const Rect& pane, double scale) const;
  void clamp_scroll(const Rect& pane, double scale, bool smooth = false);
  const CachedPage* find_cached_page(int index, double render_scale) const;
  const CachedPage* get_page_bitmap_sync(int index, double render_scale) const;
  void insert_cached_page(CachedPage entry) const;
  bool drain_completed(double render_scale, const std::vector<int>& visible_pages) const;
  void schedule_async_renders(const std::vector<int>& visible_pages, double render_scale) const;
  void start_worker_locked() const;
  void worker_loop() const;

  core::Document& doc_;
  std::unique_ptr<core::PdfDocument> pdf_;
  std::string error_text_;

  Rect pane_{};
  double zoom_ = 0.0;  // <= 0 表示自适应页宽
  double lh_ = 20.0;
  int current_page_ = 1;
  uint64_t ui_rev_ = 0;

  bool scroll_drag_ = false;
  double scroll_grab_y_ = 0.0;
  bool async_render_ = true;

  mutable double layout_scale_ = -1.0;
  mutable double total_h_ = 0.0;
  mutable double max_page_w_ = 0.0;
  mutable std::vector<double> page_y_;
  mutable std::vector<double> page_w_;
  mutable std::vector<double> page_h_;
  mutable std::list<CachedPage> cache_;  // LRU，最多保留 8 页位图，兼顾内存与滚动顺滑。
  mutable uint64_t cached_ui_rev_ = 0;
  Rect cached_pane_{};
  double cached_scale_ = -1.0;
  double cached_dpr_ = 1.0;
  double cached_scroll_x_px_ = 0.0;
  bool cached_drag_ = false;

  // 后台单线程异步光栅化与前后 ±2 页预渲染：确保主线程 draw() 永不阻塞在大图页解码上。
  mutable std::mutex async_mu_;
  mutable std::condition_variable async_cv_;
  mutable std::thread worker_;
  mutable bool worker_started_ = false;
  mutable bool stop_worker_ = false;
  mutable double desired_scale_ = 0.0;
  mutable std::vector<RenderJob> desired_jobs_;
  mutable std::vector<int> visible_pages_;
  mutable std::list<CachedPage> completed_;
  mutable std::atomic<bool> in_flight_{false};
  mutable std::atomic<uint64_t> ready_visible_gen_{0};
};

std::unique_ptr<TabContent> make_pdf_tab_content(core::Document& doc,
                                                 std::unique_ptr<core::PdfDocument> pdf,
                                                 std::string error_text = {});

}  // namespace ui
