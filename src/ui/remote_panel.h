#pragma once

#include <functional>
#include <string>
#include <vector>

#include "ui/painter.h"
#include "ui/scroll_model.h"
#include "ui/theme.h"

namespace ui {

/// 左侧活动栏专用的“远程开发 (SSH)”面板：
/// 集中展示当前会话状态、SSH 主机列表、各主机历史仓库目录与端口转发，点击即可切仓库或选远端目录。
class RemotePanel {
 public:
  struct HostItem {
    std::string alias;
    std::string detail;
    std::vector<std::string> folders;
    bool expanded = true;
  };

  struct ForwardItem {
    int remote_port = 0;
    int local_port = 0;
  };

  struct Actions {
    std::function<void()> on_add_host;
    std::function<void()> on_refresh;
    std::function<void(const std::string& host, const std::string& folder)> on_connect_host;
    std::function<void(const std::string& host)> on_browse_folder;
    std::function<void()> on_disconnect;
    std::function<void()> on_add_forward;
    std::function<void(int remote_port)> on_remove_forward;
    std::function<void(const std::string& host, const std::string& folder)> on_remove_folder;
  };

  static constexpr double kWidth = 240;
  static constexpr double kHeaderH = 34;

  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void resize(Rect area);
  void set_visible(bool v) { visible_ = v; }
  bool visible() const { return visible_; }

  void set_actions(Actions actions) { actions_ = std::move(actions); }
  const Actions& actions() const { return actions_; }
  void set_connection(std::string host, std::string current_folder, bool connected,
                      bool reconnecting, std::string progress = {});
  void set_hosts(std::vector<HostItem> hosts);
  void set_forwards(std::vector<ForwardItem> forwards);

  void draw(Painter& p, const Theme& t);
  bool mouse_down(double x, double y, bool double_click = false);
  std::string host_at(double x, double y, bool* is_connected = nullptr) const;
  bool mouse_move(double x, double y);
  void mouse_up() {}
  bool scroll(double delta_lines);
  void clear_hover();
  std::string hover_tip(Rect& out_rect) const;

  const Rect& area() const { return area_; }
  double header_h() const { return lh_ > 21.0 ? lh_ + 14.0 : kHeaderH; }
  uint64_t revision() const { return rev_mix(ui_rev_, scroll_.rev); }
  bool animating() const { return scroll_.animating(); }
  void set_anim_dt_ms(double dt_ms) { scroll_.set_dt_ms(dt_ms); }
  void set_smooth_scroll(bool on) {
    scroll_.smooth_enabled = on;
    if (!on) scroll_.reset(scroll_.pos);
  }

 private:
  struct HitBox {
    Rect rect;
    int kind = 0;
    int host_idx = -1;
    int folder_idx = -1;
    int port = 0;
    std::string tip;
  };

  enum HitKind {
    HitNone = 0,
    HitAddHost,
    HitRefresh,
    HitActiveBrowse,
    HitActiveDisconnect,
    HitHostRow,
    HitHostConnect,
    HitHostBrowse,
    HitRepoRow,
    HitRepoRemove,
    HitBrowseHostRow,
    HitAddForward,
    HitRemoveForward,
    HitEmptyConnect,
  };

  double row_h() const { return std::max(26.0, lh_ + 8.0); }
  double content_height() const;
  std::string basename_of(const std::string& path) const;
  std::string parent_of(const std::string& path) const;

  Rect area_;
  bool visible_ = false;
  double adv_ = 9.0;
  double adv_wide_ = 18.0;
  double lh_ = 20.0;
  double asc_ = 15.0;

  std::string connected_host_;
  std::string current_folder_;
  bool connected_ = false;
  bool reconnecting_ = false;
  std::string progress_;
  std::vector<HostItem> hosts_;
  std::vector<ForwardItem> forwards_;
  Actions actions_;

  ScrollModel scroll_;
  std::vector<HitBox> hits_;
  int hot_index_ = -1;
  uint64_t ui_rev_ = 0;
};

}  // namespace ui
