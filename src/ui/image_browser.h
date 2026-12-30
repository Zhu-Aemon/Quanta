#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "ui/painter.h"
#include "ui/scroll_model.h"
#include "ui/tab_content.h"

namespace ui {

/// 图片浏览器中的一张已解码缩略图。thumbnail 是预乘 ARGB32，供 Painter::image 直接绘制。
struct ImageBrowserItem {
  std::string path;
  std::string name;
  std::string relative_path;
  int source_width = 0;
  int source_height = 0;
  std::vector<unsigned char> thumbnail;
  int thumb_width = 0;
  int thumb_height = 0;
  bool decodable = false;
};

/// 文件树「图片浏览」打开的缩略图网格标签页。点击任一缩略图交由工作区打开原图。
class ImageBrowserTabContent final : public TabContent {
 public:
  using OpenCallback = std::function<void(const std::string& path)>;

  ImageBrowserTabContent(std::string key, std::string scope_label,
                         std::vector<ImageBrowserItem> items, bool truncated,
                         OpenCallback on_open, bool loading = false);

  /// 后台扫描完成后替换条目 / 结束加载态。
  void set_items(std::vector<ImageBrowserItem> items, bool truncated, bool loading);
  /// 高清缩略图请求：高倍缩放或 HiDPI 下当前小缩略图不够清晰时由绘制产生，交给后台重解码。
  struct ThumbnailRequest {
    std::string path;
    int width = 0;
    int height = 0;
  };
  std::vector<ThumbnailRequest> take_thumbnail_requests();
  /// 后台按请求尺寸重解码完成的高清缩略图（空像素表示失败，避免重复请求）。
  void set_item_thumbnail(const std::string& path, std::vector<unsigned char> pixels, int width,
                          int height);
  bool loading() const { return loading_; }
  ImageBrowserTabContent* as_image_browser() override { return this; }
  const ImageBrowserTabContent* as_image_browser() const override { return this; }

  TabKind kind() const override { return TabKind::ImageBrowser; }
  std::string key() const override { return key_; }
  std::string title() const override { return "图片浏览"; }
  std::string breadcrumb_title() const override { return "图片浏览"; }
  IconStyle tab_icon(const Theme&, const std::string&) const override {
    return {"\uf36d", 0xA074C4};
  }
  double scroll_pos() const override { return scroll_.pos; }
  uint64_t content_revision() const override { return ui_rev_; }
  uint64_t scroll_revision() const override { return scroll_.rev; }
  bool animating() const override { return scroll_.animating(); }
  void set_anim_dt_ms(double dt_ms) override { scroll_.set_dt_ms(dt_ms); }
  void set_smooth_scroll(bool on) override {
    scroll_.smooth_enabled = on;
    if (!on) scroll_.reset(scroll_.pos);
  }
  void set_metrics(double advance, double advance_wide, double line_height,
                   double ascent) override;
  void place(const Rect& pane) override { pane_ = pane; }
  void draw(Painter& p, const Theme& t, const Rect& pane, bool allow_scroll_blit) override;
  bool mouse_down(int x, int y, bool double_click, bool ctrl, bool shift) override;
  void mouse_move(int x, int y) override;
  bool mouse_move_changed(int x, int y) override;
  bool scroll(double rows, bool horizontal, bool ctrl, int x, int y) override;
  bool key(const KeyEvent& ev) override;
  int hover_cursor(double lx, double ly) const override;
  void clear_focus() override;
  double thumbnail_zoom() const { return zoom_; }
  void set_thumbnail_zoom(double zoom);
  void zoom_step(int steps);

 private:
  struct HiThumb {
    std::vector<unsigned char> pixels;
    int width = 0;
    int height = 0;
    uint64_t last_used = 0;
  };
  void relayout(double width);
  void put_hi_thumb(const std::string& path, std::vector<unsigned char>&& pixels, int width,
                    int height);
  int item_at(double x, double y) const;
  void select(int index, bool open);
  void scroll_to_item(int index);
  double visible_rows() const;
  double row_step() const { return card_h_ + kGap; }

  static constexpr double kHeaderH = 62.0;
  static constexpr double kPadX = 20.0;
  static constexpr double kGap = 14.0;
  static constexpr double kDefaultCardW = 178.0;
  static constexpr double kMinCardW = 96.0;
  static constexpr double kMaxCardW = 640.0;
  static constexpr int kMaxCols = 8;

  std::string key_;
  std::string scope_label_;
  std::vector<ImageBrowserItem> items_;
  bool truncated_ = false;
  bool loading_ = false;
  OpenCallback on_open_;
  std::unordered_map<std::string, HiThumb> hi_thumbs_;
  std::unordered_map<std::string, int> thumb_requested_;
  std::vector<ThumbnailRequest> thumb_requests_;
  size_t hi_thumb_bytes_ = 0;
  uint64_t hi_tick_ = 0;
  static constexpr size_t kMaxHiThumbBytes = 32ull * 1024ull * 1024ull;
  Rect pane_;
  ScrollModel scroll_;
  int hover_ = -1;
  int selected_ = -1;
  int columns_ = 1;
  int total_rows_ = 0;
  double card_w_ = 0.0;
  double card_h_ = 0.0;
  double thumb_h_ = 0.0;
  double grid_x_ = 0.0;
  double grid_top_ = 0.0;
  double zoom_ = 1.0;
  Rect zoom_out_rect_{};
  Rect zoom_reset_rect_{};
  Rect zoom_in_rect_{};
  int hover_zoom_ = -1;
  double adv_ = 9.0;
  double adv_wide_ = 18.0;
  double lh_ = 20.0;
  double asc_ = 15.0;
  uint64_t ui_rev_ = 0;
};

std::unique_ptr<TabContent> make_image_browser_tab_content(
    std::string key, std::string scope_label, std::vector<ImageBrowserItem> items,
    bool truncated, ImageBrowserTabContent::OpenCallback on_open, bool loading = false);

}  // namespace ui
