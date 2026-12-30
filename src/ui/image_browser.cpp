#include "ui/image_browser.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include "ui/theme.h"

namespace ui {
namespace {

std::string fit_text(const Painter& p, std::string_view text, double max_w) {
  if (text.empty() || max_w <= 0.0) return {};
  if (p.text_width(text) <= max_w) return std::string(text);
  const std::string ellipsis = "…";
  const double budget = max_w - p.text_width(ellipsis);
  if (budget <= 0.0) return {};
  size_t cut = 0;
  size_t i = 0;
  while (i < text.size()) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    const size_t step = c < 0x80 ? 1 : (c < 0xE0 ? 2 : (c < 0xF0 ? 3 : 4));
    const size_t next = std::min(text.size(), i + step);
    if (p.text_width(text.substr(0, next)) > budget) break;
    cut = next;
    i = next;
  }
  if (cut == 0) return ellipsis;
  return std::string(text.substr(0, cut)) + ellipsis;
}

bool inside(const Rect& r, double x, double y) {
  return x >= r.x && x < r.right() && y >= r.y && y < r.bottom();
}

}  // namespace

ImageBrowserTabContent::ImageBrowserTabContent(std::string key, std::string scope_label,
                                               std::vector<ImageBrowserItem> items,
                                               bool truncated, OpenCallback on_open, bool loading)
    : key_(std::move(key)),
      scope_label_(std::move(scope_label)),
      items_(std::move(items)),
      truncated_(truncated),
      loading_(loading),
      on_open_(std::move(on_open)) {}

void ImageBrowserTabContent::set_items(std::vector<ImageBrowserItem> items, bool truncated,
                                       bool loading) {
  items_ = std::move(items);
  truncated_ = truncated;
  loading_ = loading;
  selected_ = -1;
  hover_ = -1;
  scroll_.reset(0);
  hi_thumbs_.clear();
  thumb_requested_.clear();
  thumb_requests_.clear();
  hi_thumb_bytes_ = 0;
  ++ui_rev_;
  if (!pane_.empty()) relayout(pane_.w);
}

std::vector<ImageBrowserTabContent::ThumbnailRequest>
ImageBrowserTabContent::take_thumbnail_requests() {
  std::vector<ThumbnailRequest> out;
  out.swap(thumb_requests_);
  return out;
}

void ImageBrowserTabContent::put_hi_thumb(const std::string& path,
                                          std::vector<unsigned char>&& pixels, int width,
                                          int height) {
  if (pixels.empty() || width <= 0 || height <= 0) return;
  const size_t bytes = pixels.size();
  if (bytes > kMaxHiThumbBytes) return;
  auto old = hi_thumbs_.find(path);
  if (old != hi_thumbs_.end()) {
    // 并发解码乱序返回时，不拿更小的旧结果覆盖已经拿到的更大结果。
    if (old->second.width >= width && old->second.height >= height) return;
    hi_thumb_bytes_ -= old->second.pixels.size();
    hi_thumbs_.erase(old);
  }
  while (hi_thumb_bytes_ + bytes > kMaxHiThumbBytes && !hi_thumbs_.empty()) {
    auto victim = hi_thumbs_.begin();
    for (auto it = hi_thumbs_.begin(); it != hi_thumbs_.end(); ++it)
      if (it->second.last_used < victim->second.last_used) victim = it;
    thumb_requested_.erase(victim->first);
    hi_thumb_bytes_ -= victim->second.pixels.size();
    hi_thumbs_.erase(victim);
  }
  if (hi_thumb_bytes_ + bytes > kMaxHiThumbBytes) return;
  HiThumb hi;
  hi.pixels = std::move(pixels);
  hi.width = width;
  hi.height = height;
  hi.last_used = ++hi_tick_;
  hi_thumbs_.emplace(path, std::move(hi));
  hi_thumb_bytes_ += bytes;
  ++ui_rev_;
}

void ImageBrowserTabContent::set_item_thumbnail(const std::string& path,
                                                std::vector<unsigned char> pixels, int width,
                                                int height) {
  if (pixels.empty() || width <= 0 || height <= 0) {
    // 解码失败：记住已请求目标宽度，避免同一张坏图在每次重绘时反复入队。
    thumb_requested_[path] = 1 << 30;
    return;
  }
  put_hi_thumb(path, std::move(pixels), width, height);
}

void ImageBrowserTabContent::set_metrics(double advance, double advance_wide, double line_height,
                                          double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void ImageBrowserTabContent::relayout(double width) {
  const double avail = std::max(1.0, width - kPadX * 2.0);
  const double wanted = std::clamp(kDefaultCardW * zoom_, kMinCardW, kMaxCardW);
  int cols = static_cast<int>(std::floor((avail + kGap) / (wanted + kGap)));
  cols = std::clamp(cols, 1, kMaxCols);
  columns_ = std::max(1, std::min(cols, std::max(1, static_cast<int>(items_.size()))));
  card_w_ = std::min(wanted, avail);
  const double grid_w = card_w_ * columns_ + kGap * (columns_ - 1);
  grid_x_ = pane_.x + std::max(kPadX, (pane_.w - grid_w) * 0.5);
  grid_top_ = pane_.y + kHeaderH + 12.0;

  // 缩略图高度随卡片宽度同比放大，不再封顶 160px；否则高倍缩放时缩略图停止变大、
  // 宽卡片里图片两侧出现大片留白。
  thumb_h_ = std::max(88.0, card_w_ * 0.68);
  card_h_ = 8.0 + thumb_h_ + 8.0 + lh_ * 2.0 + 8.0;
  total_rows_ = (static_cast<int>(items_.size()) + columns_ - 1) / columns_;
  scroll_.clamp(total_rows_, visible_rows());
}

void ImageBrowserTabContent::set_thumbnail_zoom(double zoom) {
  const double clamped = std::clamp(zoom, 0.5, 3.0);
  if (std::abs(clamped - zoom_) < 1e-4) return;
  zoom_ = clamped;
  // 缩放变化后旧尺寸的排队请求已过期，清掉让绘制按新尺寸重新按需发起。
  thumb_requests_.clear();
  thumb_requested_.clear();
  ++ui_rev_;
  if (!pane_.empty()) relayout(pane_.w);
}

void ImageBrowserTabContent::zoom_step(int steps) {
  if (steps == 0) return;
  set_thumbnail_zoom(std::round((zoom_ + 0.15 * steps) * 100.0) / 100.0);
}

double ImageBrowserTabContent::visible_rows() const {
  const double body_h = std::max(1.0, pane_.h - kHeaderH - 12.0);
  return std::max(0.2, body_h / row_step());
}

int ImageBrowserTabContent::item_at(double x, double y) const {
  if (pane_.empty() || items_.empty() || y < grid_top_) return -1;
  const double rel_y = y - grid_top_ + scroll_.draw_pos() * row_step();
  if (rel_y < 0.0) return -1;
  const int row = static_cast<int>(std::floor(rel_y / row_step()));
  if (row < 0 || row >= total_rows_) return -1;
  const double rel_x = x - grid_x_;
  if (rel_x < 0.0) return -1;
  int col = -1;
  for (int c = 0; c < columns_; ++c) {
    const double left = c * (card_w_ + kGap);
    if (rel_x >= left && rel_x < left + card_w_) {
      col = c;
      break;
    }
  }
  if (col < 0) return -1;
  const double local_y = rel_y - row * row_step();
  if (local_y >= card_h_) return -1;
  const int index = row * columns_ + col;
  return index >= 0 && index < static_cast<int>(items_.size()) ? index : -1;
}

void ImageBrowserTabContent::scroll_to_item(int index) {
  if (index < 0 || items_.empty()) return;
  const int row = index / columns_;
  scroll_.ensure_visible(row, total_rows_, visible_rows());
}

void ImageBrowserTabContent::select(int index, bool open) {
  if (index < 0 || index >= static_cast<int>(items_.size())) {
    if (selected_ != -1) {
      selected_ = -1;
      ++ui_rev_;
    }
    return;
  }
  if (selected_ != index) {
    selected_ = index;
    ++ui_rev_;
  }
  scroll_to_item(index);
  if (open && on_open_) {
    const std::string path = items_[static_cast<size_t>(index)].path;
    on_open_(path);
  }
}

void ImageBrowserTabContent::draw(Painter& p, const Theme& t, const Rect& pane, bool) {
  pane_ = pane;
  UiFontScope ui_font(p);
  p.save();
  p.clip(pane);
  p.fill(pane, t.window);
  relayout(pane.w);

  p.fill(Rect{pane.x, pane.y, pane.w, kHeaderH}, t.sidebar);
  p.fill(Rect{pane.x, pane.y + kHeaderH - 1.0, pane.w, 1.0}, t.hairline);
  const double title_base = pane.y + 26.0;
  p.text(pane.x + kPadX, title_base, "图片浏览", t.text_primary);
  zoom_out_rect_ = zoom_reset_rect_ = zoom_in_rect_ = Rect{};
  const std::string pct = std::to_string(static_cast<int>(std::lround(zoom_ * 100.0))) + "%";
  const double zoom_btn_w = 26.0;
  const double zoom_gap = 4.0;
  const double reset_w = std::max(50.0, p.text_width(pct) + 14.0);
  const double zoom_total = zoom_btn_w * 2.0 + reset_w + zoom_gap * 2.0;
  const double zoom_y = pane.y + 8.0;
  const double zoom_h = 22.0;
  const double zoom_x = pane.right() - kPadX - zoom_total;
  zoom_out_rect_ = Rect{zoom_x, zoom_y, zoom_btn_w, zoom_h};
  zoom_reset_rect_ = Rect{zoom_x + zoom_btn_w + zoom_gap, zoom_y, reset_w, zoom_h};
  zoom_in_rect_ = Rect{zoom_reset_rect_.right() + zoom_gap, zoom_y, zoom_btn_w, zoom_h};
  const auto draw_zoom = [&](const Rect& r, int id, const std::string& label, bool accent) {
    const bool hot = hover_zoom_ == id;
    p.fill_rounded(r, 4.0, hot ? ui_hover(t) : t.elevated);
    p.frame_rounded(r, 4.0, t.hairline, 1.0);
    p.text(r.x + (r.w - p.text_width(label)) * 0.5,
           r.y + (r.h - lh_) * 0.5 + asc_, label, accent ? t.accent : t.text_secondary);
  };
  draw_zoom(zoom_out_rect_, 0, "-", false);
  draw_zoom(zoom_reset_rect_, 1, pct, false);
  draw_zoom(zoom_in_rect_, 2, "+", true);

  std::string count;
  if (loading_ && items_.empty()) {
    count = "加载中…";
  } else {
    count = std::to_string(items_.size());
    if (truncated_) count += "+";
    count += " 张图片";
  }
  const std::string scope_text = scope_label_.empty() ? std::string("当前文件夹") : scope_label_;
  p.text(pane.x + kPadX, pane.y + 48.0,
         fit_text(p, "范围：" + scope_text + "  ·  " + count,
                  std::max(0.0, pane.w - kPadX * 2.0)),
         t.text_tertiary);

  p.save();
  p.clip(Rect{pane.x, pane.y + kHeaderH, pane.w, std::max(0.0, pane.h - kHeaderH)});
  if (items_.empty()) {
    const double x = pane.x + kPadX;
    const double y = pane.y + kHeaderH + 54.0;
    if (loading_) {
      p.text(x, y, "正在扫描图片…", t.text_primary);
      p.text(x, y + lh_ + 8.0, "缩略图会在后台加载完成后显示", t.text_tertiary);
    } else {
      p.text(x, y, "没有找到可预览的图片", t.text_primary);
      p.text(x, y + lh_ + 8.0, "支持的格式：PNG、JPG、JPEG、WEBP", t.text_tertiary);
    }
  } else {
    const double vis = visible_rows();
    scroll_.clamp(total_rows_, vis);
    scroll_.step_frame();
    const double scroll_pos = scroll_.draw_pos();
    const int first_row = std::max(0, static_cast<int>(std::floor(scroll_pos)) - 1);
    const int last_row = std::min(total_rows_, static_cast<int>(
                                      std::ceil(scroll_pos + vis)) + 1);
    for (int row = first_row; row < last_row; ++row) {
      const double y = grid_top_ + (static_cast<double>(row) - scroll_pos) * row_step();
      for (int col = 0; col < columns_; ++col) {
        const int idx = row * columns_ + col;
        if (idx < 0 || idx >= static_cast<int>(items_.size())) break;
        const ImageBrowserItem& item = items_[static_cast<size_t>(idx)];
        const double x = grid_x_ + static_cast<double>(col) * (card_w_ + kGap);
        const Rect card{x, y, card_w_, card_h_};
        if (card.bottom() < pane.y + kHeaderH || card.y > pane.bottom()) continue;

        const bool selected = idx == selected_;
        const bool hovered = idx == hover_;
        p.fill_rounded(card, 8.0,
                       selected ? ui_active_row(t) : (hovered ? ui_hover(t) : t.panel));
        p.frame_rounded(card, 8.0,
                        selected ? t.accent.with_alpha(0.65) : t.hairline, 1.0);

        const Rect thumb{card.x + 8.0, card.y + 8.0, card.w - 16.0, thumb_h_};
        p.fill_rounded(thumb, 6.0, t.window);
        const std::vector<unsigned char>* thumb_px = &item.thumbnail;
        int thumb_w = item.thumb_width;
        int thumb_h = item.thumb_height;
        if (item.decodable) {
          auto hi = hi_thumbs_.find(item.path);
          if (hi != hi_thumbs_.end()) {
            hi->second.last_used = ++hi_tick_;
            thumb_px = &hi->second.pixels;
            thumb_w = hi->second.width;
            thumb_h = hi->second.height;
          }
          // 按图片当前实际显示尺寸（含 DPR）判断当前缩略图像素是否足够；
          // 不够时请求后台从原图按需重解码更高分辨率。
          const double dpr = std::max(1.0, p.pixel_scale());
          if (thumb_w > 0 && thumb_h > 0 && item.source_width > 0 && item.source_height > 0) {
            const double fit = std::min(thumb.w / static_cast<double>(thumb_w),
                                        thumb.h / static_cast<double>(thumb_h));
            const int need_w = std::max(1, static_cast<int>(std::ceil(thumb_w * fit * dpr)));
            const int need_h = std::max(1, static_cast<int>(std::ceil(thumb_h * fit * dpr)));
            if (need_w > thumb_w || need_h > thumb_h) {
              const int target_w = std::min(need_w, item.source_width);
              const int target_h = std::min(need_h, item.source_height);
              if (target_w > thumb_w || target_h > thumb_h) {
                auto req = thumb_requested_.find(item.path);
                if (req == thumb_requested_.end() || req->second < target_w) {
                  thumb_requested_[item.path] = target_w;
                  thumb_requests_.push_back({item.path, target_w, target_h});
                }
              }
            }
          }
        }
        if (item.decodable && thumb_px && !thumb_px->empty() && thumb_w > 0 && thumb_h > 0) {
          const double scale =
              std::min(thumb.w / static_cast<double>(thumb_w),
                       thumb.h / static_cast<double>(thumb_h));
          const double dw = std::max(1.0, thumb_w * scale);
          const double dh = std::max(1.0, thumb_h * scale);
          const Rect dst{thumb.x + (thumb.w - dw) * 0.5, thumb.y + (thumb.h - dh) * 0.5, dw,
                         dh};
          p.save();
          p.clip(thumb);
          p.image(dst, thumb_px->data(), thumb_w, thumb_h);
          p.restore();
        } else {
          const std::string no_preview = "无法预览";
          p.text(thumb.x + std::max(0.0, (thumb.w - p.text_width(no_preview)) * 0.5),
                 thumb.y + thumb.h * 0.5 + asc_ * 0.5, no_preview, t.text_tertiary);
        }

        const double name_base = thumb.bottom() + 8.0 + asc_;
        p.text(card.x + 10.0, name_base,
               fit_text(p, item.name, std::max(0.0, card.w - 20.0)), t.text_primary);
        std::string meta;
        if (item.decodable)
          meta = std::to_string(item.source_width) + "×" + std::to_string(item.source_height);
        if (!item.relative_path.empty()) {
          if (!meta.empty()) meta += "  ";
          meta += item.relative_path;
        }
        p.text(card.x + 10.0, name_base + lh_,
               fit_text(p, meta, std::max(0.0, card.w - 20.0)), t.text_tertiary);
      }
    }

    if (static_cast<double>(total_rows_) > vis + 0.01) {
      const double area_top = pane.y + kHeaderH + 4.0;
      const double area_h = std::max(0.0, pane.h - kHeaderH - 8.0);
      const double track_h = std::max(0.0, area_h - 6.0);
      const double thumb_h = std::max(24.0, track_h * vis / static_cast<double>(total_rows_));
      const double thumb_y =
          area_top + 3.0 + (track_h - thumb_h) * scroll_.draw_ratio(total_rows_, vis);
      p.fill_rounded(Rect{pane.right() - 7.0, area_top + 3.0, 3.5, track_h}, 1.75,
                     t.text_tertiary.with_alpha(0.08));
      p.fill_rounded(Rect{pane.right() - 7.0, thumb_y, 3.5, thumb_h}, 1.75,
                     t.text_tertiary.with_alpha(0.40));
    }
  }
  p.restore();
  p.restore();
}

void ImageBrowserTabContent::mouse_move(int x, int y) {
  int next_zoom = -1;
  if (inside(zoom_out_rect_, x, y))
    next_zoom = 0;
  else if (inside(zoom_reset_rect_, x, y))
    next_zoom = 1;
  else if (inside(zoom_in_rect_, x, y))
    next_zoom = 2;
  const int next = next_zoom < 0 ? item_at(x, y) : -1;
  if (next == hover_ && next_zoom == hover_zoom_) return;
  hover_ = next;
  hover_zoom_ = next_zoom;
  ++ui_rev_;
}

bool ImageBrowserTabContent::mouse_move_changed(int x, int y) {
  const int before = hover_;
  const int before_zoom = hover_zoom_;
  mouse_move(x, y);
  return hover_ != before || hover_zoom_ != before_zoom;
}

bool ImageBrowserTabContent::mouse_down(int x, int y, bool, bool, bool) {
  if (pane_.empty() || !inside(pane_, x, y)) return false;
  if (inside(zoom_out_rect_, x, y)) {
    zoom_step(-1);
    return true;
  }
  if (inside(zoom_reset_rect_, x, y)) {
    set_thumbnail_zoom(1.0);
    return true;
  }
  if (inside(zoom_in_rect_, x, y)) {
    zoom_step(1);
    return true;
  }
  if (loading_ && items_.empty()) return true;
  const int idx = item_at(x, y);
  if (idx >= 0) {
    select(idx, true);
  } else if (selected_ != -1) {
    selected_ = -1;
    ++ui_rev_;
  }
  return true;
}

bool ImageBrowserTabContent::scroll(double rows, bool horizontal, bool, int, int) {
  if (horizontal || pane_.empty()) return true;
  if (card_h_ <= 0.0) relayout(pane_.w);
  const double before = scroll_.pos;
  scroll_.wheel_by_rows(rows, lh_, row_step(), total_rows_, visible_rows());
  if (scroll_.pos != before) hover_ = -1;
  return true;
}

bool ImageBrowserTabContent::key(const KeyEvent& ev) {
  if (ev.ctrl || ev.alt || ev.super) return false;
  if (ev.text == "+" || ev.text == "=") {
    zoom_step(1);
    return true;
  }
  if (ev.text == "-") {
    zoom_step(-1);
    return true;
  }
  const int n = static_cast<int>(items_.size());
  switch (ev.key) {
    case Key::Up:
      if (n > 0) select(selected_ < 0 ? 0 : std::max(0, selected_ - columns_), false);
      return true;
    case Key::Down:
      if (n > 0) select(selected_ < 0 ? 0 : std::min(n - 1, selected_ + columns_), false);
      return true;
    case Key::Left:
      if (n > 0) select(selected_ < 0 ? 0 : std::max(0, selected_ - 1), false);
      return true;
    case Key::Right:
      if (n > 0) select(selected_ < 0 ? 0 : std::min(n - 1, selected_ + 1), false);
      return true;
    case Key::Home:
      scroll_.scroll_to(0.0, total_rows_, visible_rows());
      return true;
    case Key::End:
      scroll_.scroll_to(1e9, total_rows_, visible_rows());
      return true;
    case Key::PageUp:
      scroll_.scroll_by(-visible_rows(), total_rows_, visible_rows());
      return true;
    case Key::PageDown:
      scroll_.scroll_by(visible_rows(), total_rows_, visible_rows());
      return true;
    case Key::Enter:
      if (n > 0) select(selected_ < 0 ? 0 : selected_, true);
      return true;
    default:
      return true;
  }
}

int ImageBrowserTabContent::hover_cursor(double, double) const {
  return hover_ >= 0 || hover_zoom_ >= 0 ? 4 : 0;
}

void ImageBrowserTabContent::clear_focus() {
  if (hover_ != -1 || hover_zoom_ != -1) {
    hover_ = -1;
    hover_zoom_ = -1;
    ++ui_rev_;
  }
}

std::unique_ptr<TabContent> make_image_browser_tab_content(
    std::string key, std::string scope_label, std::vector<ImageBrowserItem> items,
    bool truncated, ImageBrowserTabContent::OpenCallback on_open, bool loading) {
  return std::make_unique<ImageBrowserTabContent>(std::move(key), std::move(scope_label),
                                                  std::move(items), truncated, std::move(on_open),
                                                  loading);
}

}  // namespace ui
