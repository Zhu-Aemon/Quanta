#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "ui/file_icons.h"
#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/retained.h"
#include "ui/theme.h"

namespace core {
class Document;
}

namespace ui {

class DiffView;
class DataPreviewTabContent;
class EditorView;
class GitLogView;
class ImageBrowserTabContent;
class ImageTabContent;
class PdfTabContent;
class RebaseView;
class Settings;

enum class TabKind { Editor, Image, Pdf, Settings, Diff, GitLog, Rebase, DataPreview, ImageBrowser };

/// 标签页主内容区的统一多态协议：
/// Workspace 的绘制、标签栏标题/图标、面包屑、分屏、滚轮、键鼠输入与焦点管理都经此接口分发，
/// 不再在工作区里散落互斥字段与冗长 if/else 分支。
class TabContent {
 public:
  virtual ~TabContent() = default;

  virtual TabKind kind() const = 0;
  virtual std::string key() const { return ""; }
  virtual std::string title() const = 0;
  virtual std::string breadcrumb_title() const { return title(); }
  virtual IconStyle tab_icon(const Theme& t, const std::string& path_hint) const = 0;
  virtual Color tab_icon_color(const Theme& t, const IconStyle& icon) const {
    return is_virtual() ? t.accent : Color::hex(icon.color);
  }

  virtual bool is_virtual() const {
    const TabKind k = kind();
    return k != TabKind::Editor && k != TabKind::Image && k != TabKind::Pdf;
  }
  virtual bool is_dirty() const { return false; }

  virtual bool supports_word_wrap() const { return false; }
  virtual bool word_wrap() const { return false; }
  virtual void set_word_wrap(bool) {}

  virtual double scroll_pos() const { return 0.0; }
  /// 非滚动内容状态版本号（文档/光标/选区/悬停/选项等变化时递增）。
  virtual uint64_t content_revision() const { return 0; }
  /// 视口滚动/缩放/平移版本号（用于区分纯视口平移与内容重绘）。
  virtual uint64_t scroll_revision() const { return 0; }
  /// 组合版本号：任意可视状态变化均在此反映，供工作区按区做 O(1) 脏检查。
  uint64_t revision() const { return rev_mix(content_revision(), scroll_revision()); }
  virtual bool animating() const { return false; }
  /// 注入合成器 VSync 帧间隔（ms），供各标签页自身的平滑滚动器使用。
  virtual void set_anim_dt_ms(double) {}
  /// 统一开关平滑滚动（设置页与测试均可一键同步到全部可滚动视图）。
  virtual void set_smooth_scroll(bool) {}
  virtual bool supports_scroll_blit() const { return false; }
  virtual const FrameUpdate& last_frame_update() const {
    static const FrameUpdate kEmpty{};
    return kEmpty;
  }
  virtual void set_metrics(double, double, double, double) {}
  virtual void place(const Rect&) {}
  virtual void draw(Painter& p, const Theme& t, const Rect& pane, bool allow_scroll_blit) = 0;

  virtual bool mouse_down(int x, int y, bool double_click, bool ctrl, bool shift) { return false; }
  virtual void mouse_move(int x, int y) {}
  virtual bool mouse_move_changed(int x, int y) {
    mouse_move(x, y);
    return false;
  }
  virtual void mouse_up() {}
  virtual bool right_click(int x, int y) { return false; }
  /// 非编辑器的标签页直接处理滚轮/触摸板；返回 false 表示交由工作区继续（例如 EditorView 动画滚屏）。
  virtual bool scroll(double rows, bool horizontal, bool ctrl, int x, int y) { return false; }
  virtual bool key(const KeyEvent& ev) { return false; }
  virtual bool text(std::string_view utf8) { return false; }

  virtual bool wants_close() const { return false; }
  virtual void clear_focus() {}
  virtual bool has_text_focus() const { return false; }
  virtual bool caret_view_rect(double& x, double& y, double& h) const { return false; }
  virtual int hover_cursor(double lx, double ly) const { return 0; }
  virtual std::string status_info() const { return ""; }
  virtual bool click_status_info() { return false; }

  virtual DiffView* as_diff() { return nullptr; }
  virtual const DiffView* as_diff() const { return nullptr; }
  virtual GitLogView* as_git_log() { return nullptr; }
  virtual const GitLogView* as_git_log() const { return nullptr; }
  virtual RebaseView* as_rebase() { return nullptr; }
  virtual const RebaseView* as_rebase() const { return nullptr; }
  virtual ImageTabContent* as_image() { return nullptr; }
  virtual const ImageTabContent* as_image() const { return nullptr; }
  virtual PdfTabContent* as_pdf() { return nullptr; }
  virtual const PdfTabContent* as_pdf() const { return nullptr; }
  virtual DataPreviewTabContent* as_data_preview() { return nullptr; }
  virtual const DataPreviewTabContent* as_data_preview() const { return nullptr; }
  virtual ImageBrowserTabContent* as_image_browser() { return nullptr; }
  virtual const ImageBrowserTabContent* as_image_browser() const { return nullptr; }
};

std::unique_ptr<TabContent> make_editor_tab_content(core::Document& doc, EditorView& view);
std::unique_ptr<TabContent> make_settings_tab_content(Settings& settings,
                                                      std::function<void()> on_applied,
                                                      std::function<double()> work_bottom);
std::unique_ptr<TabContent> make_diff_tab_content(std::string key);
std::unique_ptr<TabContent> make_git_log_tab_content();
std::unique_ptr<TabContent> make_rebase_tab_content();

}  // namespace ui
