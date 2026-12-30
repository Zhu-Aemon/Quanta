#include "ui/pdf_tab_content.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace ui {
namespace {

constexpr double kPagePadX = 24.0;
constexpr double kPagePadY = 20.0;
constexpr double kPageGap = 16.0;
constexpr double kScrollbarW = 10.0;
constexpr double kMinZoom = 0.35;
constexpr double kMaxZoom = 3.5;
constexpr size_t kMaxCachedPages = 8;

/// PDF 页面是不透明实心矩形：只绘制页面外缘四条薄阴影带，
/// 避免把整张 2000x2800 的页面内部重复 alpha 混合 16 遍（实测 22.7ms -> <0.3ms）。
void draw_page_shadow(Painter& p, const Rect& r) {
  constexpr int kLayers = 6;
  for (int i = kLayers; i >= 1; --i) {
    const double t = static_cast<double>(i) / static_cast<double>(kLayers);
    const double sp = t * 6.0;
    const double oy = 1.0 + t * 2.0;
    const double alpha = 0.012 + 0.032 * std::pow(1.0 - t, 2.0);
    const Color c = Color::hex(0x000000, alpha);
    const double lx = r.x - sp;
    const double rx = r.right();
    const double ty = r.y + oy - sp;
    const double by = r.bottom();
    p.fill(Rect{lx, ty, r.w + sp * 2.0, std::max(0.0, r.y - ty)}, c);
    p.fill(Rect{lx, by, r.w + sp * 2.0, std::max(0.0, by + oy + sp - by)}, c);
    p.fill(Rect{lx, r.y, sp, r.h}, c);
    p.fill(Rect{rx, r.y, sp, r.h}, c);
  }
}

}  // namespace

PdfTabContent::PdfTabContent(core::Document& doc, std::unique_ptr<core::PdfDocument> pdf,
                             std::string error_text)
    : doc_(doc), pdf_(std::move(pdf)), error_text_(std::move(error_text)) {}

PdfTabContent::~PdfTabContent() {
  bool need_join = false;
  {
    std::lock_guard<std::mutex> lk(async_mu_);
    stop_worker_ = true;
    desired_jobs_.clear();
    need_join = worker_started_;
  }
  async_cv_.notify_all();
  if (need_join && worker_.joinable()) worker_.join();
}

std::string PdfTabContent::title() const {
  return doc_.name().empty() ? "PDF 文档" : doc_.name();
}

IconStyle PdfTabContent::tab_icon(const Theme&, const std::string&) const {
  return icon_for(title());
}

double PdfTabContent::eff_scale(const Rect& pane) const {
  if (zoom_ > 0.0) return std::clamp(zoom_, kMinZoom, kMaxZoom);
  if (!pdf_ || pdf_->page_count() <= 0) return 1.0;
  double max_pt_w = 1.0;
  const int sample = std::min(pdf_->page_count(), 16);
  for (int i = 0; i < sample; ++i) {
    max_pt_w = std::max(max_pt_w, pdf_->page_size(i).width_pt);
  }
  const double avail_w = std::max(120.0, pane.w - kPagePadX * 2.0 - kScrollbarW - 8.0);
  // 限制自适应初倍，避免宽屏下 1 页放太大；同时保留清晰可读尺寸。
  return std::clamp(avail_w / max_pt_w, kMinZoom, 2.2);
}

void PdfTabContent::ensure_layout(const Rect&, double scale) const {
  if (!pdf_ || pdf_->page_count() <= 0) {
    page_y_.clear();
    page_w_.clear();
    page_h_.clear();
    total_h_ = 0.0;
    max_page_w_ = 0.0;
    layout_scale_ = scale;
    return;
  }
  if (std::abs(layout_scale_ - scale) < 1e-4 &&
      static_cast<int>(page_y_.size()) == pdf_->page_count()) {
    return;
  }
  const int n = pdf_->page_count();
  page_y_.resize(static_cast<size_t>(n));
  page_w_.resize(static_cast<size_t>(n));
  page_h_.resize(static_cast<size_t>(n));
  double y = kPagePadY;
  double widest = 0.0;
  for (int i = 0; i < n; ++i) {
    const core::PdfPageSize sz = pdf_->page_size(i);
    const double pw = std::max(1.0, std::round(sz.width_pt * scale));
    const double ph = std::max(1.0, std::round(sz.height_pt * scale));
    page_y_[static_cast<size_t>(i)] = y;
    page_w_[static_cast<size_t>(i)] = pw;
    page_h_[static_cast<size_t>(i)] = ph;
    widest = std::max(widest, pw);
    y += ph + kPageGap;
  }
  total_h_ = y - kPageGap + kPagePadY;
  max_page_w_ = widest;
  layout_scale_ = scale;
}

void PdfTabContent::clamp_scroll(const Rect& pane, double scale, bool smooth) {
  ensure_layout(pane, scale);
  const double max_y = std::max(0.0, total_h_ - pane.h);
  const double max_x = std::max(0.0, max_page_w_ + kPagePadX * 2.0 - (pane.w - kScrollbarW));
  if (smooth) {
    vscroll_.clamp_range(max_y);
  } else {
    vscroll_.scroll_to_range(vscroll_.pos, max_y);
  }
  hscroll_.clamp_range(max_x);
  if (!page_y_.empty()) {
    const double mid = vscroll_.draw_pos() + pane.h * 0.45;
    int cur = 1;
    for (size_t i = 0; i < page_y_.size(); ++i) {
      if (page_y_[i] <= mid) cur = static_cast<int>(i) + 1;
      else break;
    }
    current_page_ = cur;
  }
}

const PdfTabContent::CachedPage* PdfTabContent::find_cached_page(int index,
                                                                 double render_scale) const {
  for (auto it = cache_.begin(); it != cache_.end(); ++it) {
    if (it->index == index && std::abs(it->scale - render_scale) < 0.01) {
      if (it != cache_.begin()) cache_.splice(cache_.begin(), cache_, it);
      return &cache_.front();
    }
  }
  return nullptr;
}

void PdfTabContent::insert_cached_page(CachedPage entry) const {
  for (auto it = cache_.begin(); it != cache_.end(); ++it) {
    if (it->index == entry.index && std::abs(it->scale - entry.scale) < 0.01) {
      *it = std::move(entry);
      if (it != cache_.begin()) cache_.splice(cache_.begin(), cache_, it);
      return;
    }
  }
  cache_.push_front(std::move(entry));
  while (cache_.size() > kMaxCachedPages) cache_.pop_back();
}

const PdfTabContent::CachedPage* PdfTabContent::get_page_bitmap_sync(int index,
                                                                     double render_scale) const {
  if (!pdf_) return nullptr;
  if (const CachedPage* hit = find_cached_page(index, render_scale)) return hit;
  CachedPage entry;
  entry.index = index;
  entry.scale = render_scale;
  if (!pdf_->render_page(index, render_scale, entry.argb32, entry.width, entry.height)) {
    return nullptr;
  }
  insert_cached_page(std::move(entry));
  return &cache_.front();
}

bool PdfTabContent::drain_completed(double render_scale,
                                    const std::vector<int>& visible_pages) const {
  std::list<CachedPage> ready;
  {
    std::lock_guard<std::mutex> lk(async_mu_);
    if (completed_.empty()) return false;
    ready.swap(completed_);
  }
  bool touched_visible = false;
  for (auto& entry : ready) {
    if (std::abs(entry.scale - render_scale) >= 0.01) continue;
    const int idx = entry.index;
    insert_cached_page(std::move(entry));
    for (int v : visible_pages) {
      if (v == idx) {
        touched_visible = true;
        break;
      }
    }
  }
  return touched_visible;
}

void PdfTabContent::start_worker_locked() const {
  if (worker_started_ || stop_worker_ || !pdf_) return;
  worker_started_ = true;
  worker_ = std::thread([this] { worker_loop(); });
}

void PdfTabContent::worker_loop() const {
  while (true) {
    RenderJob job{};
    {
      std::unique_lock<std::mutex> lk(async_mu_);
      async_cv_.wait(lk, [this] { return stop_worker_ || !desired_jobs_.empty(); });
      if (stop_worker_) {
        in_flight_.store(false, std::memory_order_release);
        return;
      }
      job = desired_jobs_.front();
      desired_jobs_.erase(desired_jobs_.begin());
      in_flight_.store(true, std::memory_order_release);
    }

    CachedPage entry;
    entry.index = job.index;
    entry.scale = job.scale;
    const bool ok =
        pdf_ && pdf_->render_page(job.index, job.scale, entry.argb32, entry.width, entry.height);

    {
      std::lock_guard<std::mutex> lk(async_mu_);
      if (stop_worker_) {
        in_flight_.store(false, std::memory_order_release);
        return;
      }
      const bool scale_ok = std::abs(job.scale - desired_scale_) < 0.01;
      if (ok && scale_ok) {
        bool is_vis = false;
        for (int v : visible_pages_) {
          if (v == job.index) {
            is_vis = true;
            break;
          }
        }
        // 只保留当前倍率的结果，避免快速缩放或甩页时过期位图挤掉有效缓存。
        completed_.push_back(std::move(entry));
        while (completed_.size() > kMaxCachedPages) completed_.pop_front();
        if (is_vis) ready_visible_gen_.fetch_add(1, std::memory_order_release);
      }
      if (desired_jobs_.empty()) {
        in_flight_.store(false, std::memory_order_release);
      }
    }
  }
}

void PdfTabContent::schedule_async_renders(const std::vector<int>& visible_pages,
                                           double render_scale) const {
  if (!pdf_ || pdf_->page_count() <= 0) return;
  const int n = pdf_->page_count();

  // 先排当前可见页，再按 ±2 预渲染相邻页；总上限受 kMaxCachedPages 约束，防止预取挤掉可见页。
  std::vector<RenderJob> next_jobs;
  auto push_unique = [&](int idx, bool vis) {
    if (idx < 0 || idx >= n) return;
    if (next_jobs.size() >= kMaxCachedPages) return;
    for (const auto& j : next_jobs) {
      if (j.index == idx) return;
    }
    if (find_cached_page(idx, render_scale)) return;
    next_jobs.push_back(RenderJob{idx, render_scale, vis});
  };
  for (int idx : visible_pages) push_unique(idx, true);
  if (!visible_pages.empty()) {
    const int first = visible_pages.front();
    const int last = visible_pages.back();
    push_unique(last + 1, false);
    push_unique(first - 1, false);
    push_unique(last + 2, false);
    push_unique(first - 2, false);
  }

  {
    std::lock_guard<std::mutex> lk(async_mu_);
    desired_scale_ = render_scale;
    visible_pages_ = visible_pages;
    // 若完成队列里已有同页同倍率结果，避免重复排队光栅化。
    std::vector<RenderJob> filtered;
    filtered.reserve(next_jobs.size());
    for (const auto& j : next_jobs) {
      bool done = false;
      for (const auto& c : completed_) {
        if (c.index == j.index && std::abs(c.scale - render_scale) < 0.01) {
          done = true;
          break;
        }
      }
      if (!done) filtered.push_back(j);
    }
    desired_jobs_.swap(filtered);
    if (!desired_jobs_.empty()) {
      start_worker_locked();
      in_flight_.store(true, std::memory_order_release);
      async_cv_.notify_one();
    }
  }
}

void PdfTabContent::draw(Painter& p, const Theme& t, const Rect& pane, bool allow_scroll_blit) {
  pane_ = pane;
  if (!pdf_ || pdf_->page_count() <= 0) {
    invalidate_scroll_blit();
    p.save();
    p.clip(pane);
    p.fill(pane, t.sidebar);
    UiFontScope ui_font(p);
    const std::string msg =
        error_text_.empty() ? "无法预览该 PDF 文件" : error_text_;
    const double tw = p.text_width(msg);
    p.text(pane.x + std::max(16.0, (pane.w - tw) / 2.0),
           pane.y + pane.h / 2.0 + p.ascent() * 0.4, msg, t.text_secondary);
    p.restore();
    return;
  }

  const double scale = eff_scale(pane);
  const double dpr = std::max(1.0, p.pixel_scale());
  const double render_scale = scale * dpr;
  ensure_layout(pane, scale);
  const double max_y = std::max(0.0, total_h_ - pane.h);
  const bool need_bar = total_h_ > pane.h + 1.0;
  const double bar_w = need_bar ? kScrollbarW : 0.0;
  const Rect scroll_box{pane.x, pane.y, std::max(0.0, pane.w - bar_w), pane.h};
  const Rect bar_rect{pane.right() - bar_w, pane.y, bar_w, pane.h};

  const double draw_y_raw = vscroll_.step_frame();
  const double draw_x_raw = hscroll_.step_frame();
  clamp_scroll(pane, scale, ScrollViewport::animating());
  const double draw_y = std::round(std::clamp(draw_y_raw, 0.0, max_y) * dpr) / dpr;
  const double draw_x = std::round(draw_x_raw * dpr) / dpr;

  const int n = pdf_->page_count();
  std::vector<int> visible_pages;
  for (int i = 0; i < n; ++i) {
    const double py = pane.y + page_y_[static_cast<size_t>(i)] - draw_y;
    const double ph = page_h_[static_cast<size_t>(i)];
    if (py + ph < pane.y - 32.0) continue;
    if (py > pane.bottom() + 32.0) break;
    visible_pages.push_back(i);
  }

  const uint64_t cur_content_rev = content_revision();
  const bool pulled_ready = drain_completed(render_scale, visible_pages);
  const bool state_unchanged =
      blit_valid_ && !pulled_ready && cached_ui_rev_ == cur_content_rev &&
      cached_pane_.x == pane.x && cached_pane_.y == pane.y && cached_pane_.w == pane.w &&
      cached_pane_.h == pane.h && std::abs(cached_scale_ - scale) < 1e-4 &&
      cached_dpr_ == dpr && cached_scroll_x_px_ == draw_x && cached_drag_ == scroll_drag_ &&
      !hscroll_.animating();
  const double dy_px = blit_scroll_px_ - draw_y;
  bool blit_mode = false;
  Rect dirty_strip{};
  if (allow_scroll_blit && state_unchanged && scroll_box.h > 4.0 &&
      std::abs(dy_px) < scroll_box.h - 4.0) {
    if (dy_px == 0.0) {
      last_frame_update_ = FrameUpdate{};
      if (async_render_) schedule_async_renders(visible_pages, render_scale);
      return;
    }
    if (p.scroll_copy(scroll_box, dy_px)) {
      blit_mode = true;
      if (dy_px < 0.0) {
        const double sh = std::min(scroll_box.h, std::abs(dy_px) + 2.0);
        dirty_strip = Rect{scroll_box.x, scroll_box.bottom() - sh, scroll_box.w, sh};
      } else {
        const double sh = std::min(scroll_box.h, std::abs(dy_px) + 2.0);
        dirty_strip = Rect{scroll_box.x, scroll_box.y, scroll_box.w, sh};
      }
    }
  }

  p.save();
  p.clip(blit_mode ? dirty_strip : scroll_box);
  p.fill(blit_mode ? dirty_strip : scroll_box, t.sidebar);

  const double content_w = std::max(pane.w - kScrollbarW, max_page_w_ + kPagePadX * 2.0);
  for (int i : visible_pages) {
    const double py = pane.y + page_y_[static_cast<size_t>(i)] - draw_y;
    const double ph = page_h_[static_cast<size_t>(i)];
    const double pw = page_w_[static_cast<size_t>(i)];
    const double px =
        std::round((pane.x + (content_w - pw) * 0.5 - draw_x) * dpr) / dpr;
    const double spy = std::round(py * dpr) / dpr;
    const Rect page_rect{px, spy, pw, ph};
    if (blit_mode &&
        (page_rect.bottom() + 10.0 < dirty_strip.y || page_rect.y - 10.0 > dirty_strip.bottom())) {
      continue;
    }
    draw_page_shadow(p, page_rect);

    const CachedPage* bmp =
        async_render_ ? find_cached_page(i, render_scale)
                      : get_page_bitmap_sync(i, render_scale);
    if (bmp) {
      p.image_opaque(page_rect, bmp->argb32.data(), bmp->width, bmp->height);
    } else {
      p.fill(page_rect, Color::hex(0xFFFFFF));
    }
    p.frame(page_rect, t.hairline, 1.0);
  }
  p.restore();
  if (async_render_) schedule_async_renders(visible_pages, render_scale);

  // 右侧薄滚动条
  if (need_bar) {
    p.save();
    p.clip(bar_rect);
    p.fill(bar_rect, t.sidebar);
    const double track_x = pane.right() - kScrollbarW + 2.0;
    const double track_h = std::max(1.0, pane.h - 8.0);
    const double thumb_h = std::clamp(track_h * (pane.h / total_h_), 28.0, track_h);
    const double ratio = draw_y / std::max(1.0, total_h_ - pane.h);
    const double thumb_y = pane.y + 4.0 + ratio * (track_h - thumb_h);
    p.fill_rounded(Rect{track_x, thumb_y, 6.0, thumb_h}, 3.0,
                   t.text_tertiary.with_alpha(scroll_drag_ ? 0.58 : 0.34));
    p.restore();
  }

  cached_ui_rev_ = cur_content_rev;
  cached_pane_ = pane;
  cached_scale_ = scale;
  cached_dpr_ = dpr;
  cached_scroll_x_px_ = draw_x;
  cached_drag_ = scroll_drag_;

  BlitFrame bf;
  bf.mode = blit_mode ? BlitFrame::Mode::Blit : BlitFrame::Mode::Full;
  bf.snapped_px = draw_y;
  bf.dy_px = dy_px;
  bf.scroll_box = scroll_box;
  bf.dirty_strip = dirty_strip;
  finish_scroll_blit_frame(bf, pane, bar_rect, need_bar);
}

bool PdfTabContent::mouse_down(int x, int y, bool, bool, bool) {
  if (pane_.empty() || !pdf_ || total_h_ <= pane_.h + 1.0) return false;
  if (x >= pane_.right() - kScrollbarW - 4.0 && x <= pane_.right() && y >= pane_.y &&
      y <= pane_.bottom()) {
    const double track_h = std::max(1.0, pane_.h - 8.0);
    const double thumb_h = std::clamp(track_h * (pane_.h / total_h_), 28.0, track_h);
    const double ratio = vscroll_.draw_pos() / std::max(1.0, total_h_ - pane_.h);
    const double thumb_y = pane_.y + 4.0 + ratio * (track_h - thumb_h);
    if (y >= thumb_y && y <= thumb_y + thumb_h) {
      scroll_grab_y_ = y - thumb_y;
    } else {
      scroll_grab_y_ = thumb_h * 0.5;
      const double next_ratio =
          std::clamp((y - pane_.y - 4.0 - scroll_grab_y_) / std::max(1.0, track_h - thumb_h), 0.0,
                     1.0);
      vscroll_.scroll_to_range(next_ratio * (total_h_ - pane_.h), total_h_ - pane_.h);
      clamp_scroll(pane_, eff_scale(pane_), false);
    }
    scroll_drag_ = true;
    ++ui_rev_;
    return true;
  }
  return false;
}

void PdfTabContent::mouse_move(int, int y) {
  if (!scroll_drag_ || pane_.empty() || total_h_ <= pane_.h + 1.0) return;
  const double track_h = std::max(1.0, pane_.h - 8.0);
  const double thumb_h = std::clamp(track_h * (pane_.h / total_h_), 28.0, track_h);
  const double ratio =
      std::clamp((y - pane_.y - 4.0 - scroll_grab_y_) / std::max(1.0, track_h - thumb_h), 0.0,
                 1.0);
  vscroll_.scroll_to_range(ratio * (total_h_ - pane_.h), total_h_ - pane_.h);
  clamp_scroll(pane_, eff_scale(pane_), false);
}

bool PdfTabContent::scroll(double rows, bool horizontal, bool ctrl, int, int) {
  if (!pdf_ || pdf_->page_count() <= 0) return false;
  if (ctrl) {
    zoom_step(rows < 0.0 ? 1 : -1);
    return true;
  }
  const double scale = eff_scale(pane_);
  ensure_layout(pane_, scale);
  if (horizontal) {
    const double max_x = std::max(0.0, max_page_w_ + kPagePadX * 2.0 - (pane_.w - kScrollbarW));
    hscroll_.wheel_by_px(rows, lh_, max_x);
    clamp_scroll(pane_, scale, ScrollViewport::animating());
  } else {
    const double max_y = std::max(0.0, total_h_ - pane_.h);
    // 与编辑器共用统一物理像素换算（base_lh=lh_）与 0.15px/1.5px·s⁻¹ 收敛阈值。
    vscroll_.wheel_by_px(rows, lh_, max_y);
    clamp_scroll(pane_, scale, vscroll_.animating());
  }
  return true;
}

bool PdfTabContent::key(const KeyEvent& ev) {
  if (!pdf_ || pdf_->page_count() <= 0) return false;
  const double scale = eff_scale(pane_);
  ensure_layout(pane_, scale);
  const double max_y = std::max(0.0, total_h_ - pane_.h);
  const double step = std::max(40.0, pane_.h * 0.85);
  if (ev.ctrl && (ev.code == '=' || ev.code == '+')) {
    zoom_step(1);
    return true;
  }
  if (ev.ctrl && ev.code == '-') {
    zoom_step(-1);
    return true;
  }
  if (ev.ctrl && ev.code == '0') {
    zoom_ = 0.0;
    clamp_scroll(pane_, eff_scale(pane_), false);
    ++ui_rev_;
    return true;
  }
  if (ev.key == Key::PageDown || ev.code == ' ') {
    vscroll_.smooth_to_range(vscroll_.pos + step, max_y, 0.15, 1.5);
    clamp_scroll(pane_, scale, true);
    return true;
  }
  if (ev.key == Key::PageUp) {
    vscroll_.smooth_to_range(vscroll_.pos - step, max_y, 0.15, 1.5);
    clamp_scroll(pane_, scale, true);
    return true;
  }
  if (ev.key == Key::Down) {
    vscroll_.smooth_to_range(vscroll_.pos + lh_ * 2.0, max_y, 0.15, 1.5);
    clamp_scroll(pane_, scale, true);
    return true;
  }
  if (ev.key == Key::Up) {
    vscroll_.smooth_to_range(vscroll_.pos - lh_ * 2.0, max_y, 0.15, 1.5);
    clamp_scroll(pane_, scale, true);
    return true;
  }
  if (ev.key == Key::Home) {
    vscroll_.smooth_to_range(0.0, max_y, 0.15, 1.5);
    clamp_scroll(pane_, scale, true);
    return true;
  }
  if (ev.key == Key::End) {
    vscroll_.smooth_to_range(max_y, max_y, 0.15, 1.5);
    clamp_scroll(pane_, scale, true);
    return true;
  }
  return false;
}

void PdfTabContent::zoom_step(int delta) {
  if (!pdf_ || pdf_->page_count() <= 0 || delta == 0) return;
  const double old_scale = eff_scale(pane_);
  const double factor = delta > 0 ? 1.15 : (1.0 / 1.15);
  const double next_scale = std::clamp(old_scale * factor, kMinZoom, kMaxZoom);
  const double anchor_ratio =
      total_h_ > 1.0 ? (vscroll_.pos + pane_.h * 0.5) / total_h_ : 0.0;
  zoom_ = next_scale;
  ensure_layout(pane_, next_scale);
  vscroll_.scroll_to_range(anchor_ratio * total_h_ - pane_.h * 0.5, total_h_ - pane_.h);
  clamp_scroll(pane_, next_scale, false);
  ++ui_rev_;
}

std::string PdfTabContent::status_info() const {
  if (!pdf_ || pdf_->page_count() <= 0) return "PDF";
  const int pct = static_cast<int>(std::lround(eff_scale(pane_) * 100.0));
  char buf[64];
  std::snprintf(buf, sizeof(buf), "第 %d/%d 页 · %d%%", current_page_, pdf_->page_count(), pct);
  return buf;
}

bool PdfTabContent::click_status_info() {
  if (!pdf_ || pdf_->page_count() <= 0) return false;
  zoom_ = zoom_ > 0.0 ? 0.0 : 1.0;
  clamp_scroll(pane_, eff_scale(pane_), false);
  ++ui_rev_;
  return true;
}

std::unique_ptr<TabContent> make_pdf_tab_content(core::Document& doc,
                                                 std::unique_ptr<core::PdfDocument> pdf,
                                                 std::string error_text) {
  return std::make_unique<PdfTabContent>(doc, std::move(pdf), std::move(error_text));
}

}  // namespace ui
