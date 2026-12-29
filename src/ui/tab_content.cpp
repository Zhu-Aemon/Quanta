#include "ui/tab_content.h"

#include <utility>

#include "core/document.h"
#include "ui/diff_view.h"
#include "ui/editor_view.h"
#include "ui/git_log_view.h"
#include "ui/offset_painter.h"
#include "ui/rebase_view.h"
#include "ui/settings.h"

namespace ui {
namespace {

class EditorTabContent final : public TabContent {
 public:
  EditorTabContent(core::Document& doc, EditorView& view) : doc_(doc), view_(view) {}

  TabKind kind() const override { return TabKind::Editor; }
  std::string title() const override { return doc_.name().empty() ? "未命名" : doc_.name(); }
  IconStyle tab_icon(const Theme&, const std::string&) const override { return icon_for(title()); }
  bool is_dirty() const override { return doc_.dirty(); }
  bool supports_word_wrap() const override { return true; }
  bool word_wrap() const override { return view_.word_wrap(); }
  void set_word_wrap(bool on) override { view_.set_word_wrap(on); }
  double scroll_pos() const override { return view_.visual_scroll_pos(); }
  uint64_t content_revision() const override { return view_.content_revision(); }
  uint64_t scroll_revision() const override { return view_.scroll_revision(); }
  bool animating() const override { return view_.animating(); }
  void set_anim_dt_ms(double dt_ms) override { view_.set_anim_dt_ms(dt_ms); }
  void set_smooth_scroll(bool on) override { view_.set_smooth_scroll(on); }
  bool supports_scroll_blit() const override { return true; }
  const FrameUpdate& last_frame_update() const override { return view_.last_frame_update(); }
  void set_metrics(double adv, double adv_wide, double lh, double asc) override {
    view_.set_metrics(adv, adv_wide, lh, asc);
  }
  void draw(Painter& p, const Theme&, const Rect& pane, bool allow_scroll_blit) override {
    p.save();
    p.clip(pane);
    {
      OffsetPainter op(p, pane.x, pane.y);
      view_.draw(op, allow_scroll_blit);
    }
    p.restore();
  }
  int hover_cursor(double lx, double) const override {
    return lx >= view_.gutter_width() ? 3 : 0;
  }

 private:
  core::Document& doc_;
  EditorView& view_;
};

class SettingsTabContent final : public TabContent {
 public:
  SettingsTabContent(Settings& settings, std::function<void()> on_applied,
                     std::function<double()> work_bottom)
      : settings_(settings),
        on_applied_(std::move(on_applied)),
        work_bottom_(std::move(work_bottom)) {}

  TabKind kind() const override { return TabKind::Settings; }
  std::string key() const override { return "settings"; }
  std::string title() const override { return "设置"; }
  IconStyle tab_icon(const Theme&, const std::string&) const override { return {"\uf3e5", 0}; }
  double scroll_pos() const override { return settings_.scroll_pos(); }
  uint64_t content_revision() const override { return settings_.content_revision(); }
  uint64_t scroll_revision() const override { return settings_.scroll_revision(); }
  bool animating() const override { return settings_.animating(); }
  void set_anim_dt_ms(double dt_ms) override { settings_.set_anim_dt_ms(dt_ms); }
  void set_smooth_scroll(bool on) override { settings_.set_smooth_scroll(on); }
  void place(const Rect& pane) override {
    pane_ = pane;
    settings_.place(pane);
  }
  void draw(Painter& p, const Theme& t, const Rect& pane, bool) override {
    pane_ = pane;
    settings_.place(pane);
    settings_.draw(p, t, p.width(), work_bottom_ ? work_bottom_() : pane.bottom());
  }
  bool mouse_down(int x, int y, bool, bool, bool) override {
    if (!settings_.active()) settings_.open();
    const double h = work_bottom_ ? work_bottom_() : pane_.bottom();
    settings_.mouse_down(x, y, std::max(pane_.right(), 1.0), std::max(h, 1.0));
    if (on_applied_) on_applied_();
    return true;
  }
  bool mouse_move_changed(int x, int y) override { return settings_.mouse_move(x, y); }
  void mouse_up() override { settings_.mouse_up(); }
  bool scroll(double rows, bool horizontal, bool, int, int) override {
    if (!horizontal) settings_.scroll(rows);
    return true;
  }
  bool key(const KeyEvent& ev) override {
    if (ev.ctrl || ev.alt || ev.super) return false;
    settings_.key(ev);
    if (on_applied_) on_applied_();
    return true;
  }
  bool wants_close() const override { return !settings_.active(); }

 private:
  Settings& settings_;
  std::function<void()> on_applied_;
  std::function<double()> work_bottom_;
  Rect pane_{};
};

class DiffTabContent final : public TabContent {
 public:
  explicit DiffTabContent(std::string key) : key_(std::move(key)) { view_.set_show_title(false); }

  TabKind kind() const override { return TabKind::Diff; }
  std::string key() const override { return key_; }
  std::string title() const override { return view_.title(); }
  IconStyle tab_icon(const Theme&, const std::string&) const override { return {"\uf69d", 0}; }
  bool supports_word_wrap() const override { return true; }
  bool word_wrap() const override { return view_.word_wrap(); }
  void set_word_wrap(bool on) override { view_.set_word_wrap(on); }
  double scroll_pos() const override { return view_.scroll_pos(); }
  uint64_t content_revision() const override { return view_.content_revision(); }
  uint64_t scroll_revision() const override { return view_.scroll_revision(); }
  bool animating() const override { return view_.animating(); }
  void set_anim_dt_ms(double dt_ms) override { view_.set_anim_dt_ms(dt_ms); }
  void set_smooth_scroll(bool on) override { view_.set_smooth_scroll(on); }
  bool supports_scroll_blit() const override { return true; }
  const FrameUpdate& last_frame_update() const override { return view_.last_frame_update(); }
  void set_metrics(double adv, double adv_wide, double lh, double asc) override {
    view_.set_metrics(adv, adv_wide, lh, asc);
  }
  void place(const Rect& pane) override { view_.place(pane); }
  void draw(Painter& p, const Theme& t, const Rect& pane, bool allow_scroll_blit) override {
    view_.place(pane);
    view_.draw(p, t, allow_scroll_blit);
  }
  bool mouse_down(int x, int y, bool, bool ctrl, bool) override {
    view_.mouse_down(x, y, ctrl);
    return true;
  }
  void mouse_move(int x, int y) override { view_.mouse_move(x, y); }
  bool mouse_move_changed(int x, int y) override { return view_.mouse_move_changed(x, y); }
  void mouse_up() override { view_.mouse_up(); }
  bool scroll(double rows, bool horizontal, bool, int, int) override {
    view_.scroll(rows, horizontal);
    return true;
  }
  bool key(const KeyEvent& ev) override {
    view_.key(ev);
    return true;
  }
  bool wants_close() const override { return !view_.visible(); }
  DiffView* as_diff() override { return &view_; }
  const DiffView* as_diff() const override { return &view_; }

 private:
  DiffView view_;
  std::string key_;
};

class GitLogTabContent final : public TabContent {
 public:
  TabKind kind() const override { return TabKind::GitLog; }
  std::string key() const override { return "git_log"; }
  std::string title() const override { return "Git 日志"; }
  std::string breadcrumb_title() const override { return "Git 提交图谱"; }
  IconStyle tab_icon(const Theme&, const std::string&) const override { return {"\uf69d", 0}; }
  double scroll_pos() const override { return view_.scroll_pos(); }
  uint64_t content_revision() const override { return view_.content_revision(); }
  uint64_t scroll_revision() const override { return view_.scroll_revision(); }
  bool animating() const override { return view_.animating(); }
  void set_anim_dt_ms(double dt_ms) override { view_.set_anim_dt_ms(dt_ms); }
  void set_smooth_scroll(bool on) override { view_.set_smooth_scroll(on); }
  void set_metrics(double adv, double adv_wide, double lh, double asc) override {
    view_.set_metrics(adv, adv_wide, lh, asc);
  }
  void place(const Rect& pane) override { view_.place(pane); }
  void draw(Painter& p, const Theme& t, const Rect& pane, bool) override {
    view_.place(pane);
    view_.draw(p, t);
  }
  bool mouse_down(int x, int y, bool double_click, bool, bool) override {
    view_.mouse_down(x, y, double_click);
    return true;
  }
  void mouse_move(int x, int y) override { view_.mouse_move(x, y); }
  bool mouse_move_changed(int x, int y) override { return view_.mouse_move_changed(x, y); }
  void mouse_up() override { view_.mouse_up(); }
  bool right_click(int x, int y) override {
    view_.right_click(x, y);
    return true;
  }
  bool scroll(double rows, bool horizontal, bool, int, int) override {
    if (!horizontal) view_.scroll(rows);
    return true;
  }
  bool key(const KeyEvent& ev) override { return view_.key(ev); }
  bool text(std::string_view utf8) override {
    if (!view_.filter_focused()) return false;
    view_.text(std::string(utf8));
    return true;
  }
  void clear_focus() override { view_.clear_focus(); }
  bool has_text_focus() const override { return view_.filter_focused(); }
  bool caret_view_rect(double& x, double& y, double& h) const override {
    return view_.caret_view_rect(x, y, h);
  }
  GitLogView* as_git_log() override { return &view_; }
  const GitLogView* as_git_log() const override { return &view_; }

 private:
  GitLogView view_;
};

class RebaseTabContent final : public TabContent {
 public:
  TabKind kind() const override { return TabKind::Rebase; }
  std::string key() const override { return "rebase"; }
  std::string title() const override { return view_.title(); }
  IconStyle tab_icon(const Theme&, const std::string&) const override { return {"\uf69d", 0}; }
  double scroll_pos() const override { return view_.scroll_pos(); }
  uint64_t content_revision() const override { return view_.content_revision(); }
  uint64_t scroll_revision() const override { return view_.scroll_revision(); }
  bool animating() const override { return view_.animating(); }
  void set_anim_dt_ms(double dt_ms) override { view_.set_anim_dt_ms(dt_ms); }
  void set_smooth_scroll(bool on) override { view_.set_smooth_scroll(on); }
  void set_metrics(double adv, double adv_wide, double lh, double asc) override {
    view_.set_metrics(adv, adv_wide, lh, asc);
  }
  void place(const Rect& pane) override { view_.place(pane); }
  void draw(Painter& p, const Theme& t, const Rect& pane, bool) override {
    view_.place(pane);
    view_.draw(p, t);
  }
  bool mouse_down(int x, int y, bool, bool, bool) override {
    view_.mouse_down(x, y);
    return true;
  }
  void mouse_move(int x, int y) override { view_.mouse_move(x, y); }
  bool mouse_move_changed(int x, int y) override { return view_.mouse_move_changed(x, y); }
  bool scroll(double rows, bool horizontal, bool, int, int) override {
    if (!horizontal) view_.scroll(rows);
    return true;
  }
  bool key(const KeyEvent& ev) override { return view_.key(ev); }
  RebaseView* as_rebase() override { return &view_; }
  const RebaseView* as_rebase() const override { return &view_; }

 private:
  RebaseView view_;
};

}  // namespace

std::unique_ptr<TabContent> make_editor_tab_content(core::Document& doc, EditorView& view) {
  return std::make_unique<EditorTabContent>(doc, view);
}

std::unique_ptr<TabContent> make_settings_tab_content(Settings& settings,
                                                      std::function<void()> on_applied,
                                                      std::function<double()> work_bottom) {
  return std::make_unique<SettingsTabContent>(settings, std::move(on_applied),
                                              std::move(work_bottom));
}

std::unique_ptr<TabContent> make_diff_tab_content(std::string key) {
  return std::make_unique<DiffTabContent>(std::move(key));
}

std::unique_ptr<TabContent> make_git_log_tab_content() {
  return std::make_unique<GitLogTabContent>();
}

std::unique_ptr<TabContent> make_rebase_tab_content() {
  return std::make_unique<RebaseTabContent>();
}

}  // namespace ui
