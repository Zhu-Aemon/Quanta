#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/git_model.h"
#include "core/highlight.h"
#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/scroll_viewport.h"
#include "ui/syntax_paint.h"
#include "ui/theme.h"

namespace ui {

/// 自绘的并排差异视图：左侧旧版本、右侧新版本。
/// 继承 ScrollViewport，与 EditorView 共享同一套弹簧、像素格对齐与 scroll_blit 增量搬运骨架。
class DiffView : public ScrollViewport {
 public:
  struct HunkActions {
    bool staged = false;
    std::string rel_path;
    std::vector<core::GitDiffHunk> hunks;
    std::string file_header;
    std::function<void(int hunk_idx)> on_toggle_hunk;
    std::function<void(int hunk_idx)> on_discard_hunk;
    std::function<void()> on_toggle_file;
    std::function<void()> on_open_file;
  };

  /// 打开比较；title 用于标题栏展示。两边内容都按 LF 切行。
  void open(std::string title, const std::string& old_text, const std::string& new_text,
            core::Lang lang = core::Lang::Plain);
  void open(std::string title, const std::string& old_text, const std::string& new_text,
            core::Lang lang_a, core::Lang lang_b);
  void set_hunk_actions(std::optional<HunkActions> actions);
  void close() { visible_ = false; }
  bool visible() const { return visible_; }

  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void place(Rect area) { area_ = area; }
  void set_show_title(bool on) {
    if (show_title_ == on) return;
    show_title_ = on;
    ++ui_rev_;
  }
  void set_word_wrap(bool on);
  bool word_wrap() const { return wrap_; }
  /// 点击右上角关闭或按 Esc 时走这个回调（由 Workspace 弹确认）；未设置时保持原行为。
  void set_close_request(std::function<void()> cb) { close_request_ = std::move(cb); }
  /// Ctrl+悬停下划线 / Ctrl+点击跳转定义所需的目标信息。
  struct NavTarget {
    bool new_side = true;
    int line = 0;        // 该侧原始文件的 0 基行号
    size_t raw_col = 0;  // 原始行内的字节偏移
    std::string word;
  };
  void set_on_goto_definition(std::function<void(const NavTarget&)> cb) {
    on_goto_definition_ = std::move(cb);
  }
  void set_nav_paths(std::string old_path, std::string new_path);
  bool has_nav_link() const { return nav_row_ >= 0; }
  /// 中轴（左右对比分隔线）命中：供 Workspace 切换横向拖拽光标。
  bool on_divider(double x, double y) const;
  bool over_text(double x, double y) const;
  void update_nav_hover(double x, double y);
  void clear_nav_link();
  const std::string& raw_text(bool new_side) const { return new_side ? new_raw_ : old_raw_; }
  const std::string& source_path(bool new_side) const {
    return new_side ? new_path_ : old_path_;
  }
  std::string_view raw_line(bool new_side, int line) const;
  uint64_t open_serial() const { return open_serial_; }
  bool has_selection() const;
  std::string selection_text() const;
  void clear_selection();
  void search_set(std::string query, bool case_sensitive, bool whole_word, bool regex,
                  bool focus);
  void search_step(int direction);
  void search_focus_current();
  void search_clear();
  int search_count() const { return static_cast<int>(search_hits_.size()); }
  int search_current() const {
    return search_cur_ == static_cast<size_t>(-1) ? -1 : static_cast<int>(search_cur_);
  }
  bool search_truncated() const { return search_truncated_; }
  void draw(Painter& p, const Theme& t, bool allow_scroll_blit = false);
  /// 返回 true 表示事件被吃掉了。
  bool key(const KeyEvent& ev);
  void scroll(double rows, bool horizontal = false);
  double scroll_pos() const { return vscroll_.pos; }
  uint64_t content_revision() const { return ui_rev_; }
  uint64_t scroll_revision() const { return viewport_scroll_revision(); }
  const std::string& title() const { return title_; }
  bool mouse_down(double x, double y, bool ctrl = false);
  void mouse_move(double x, double y);
  bool mouse_move_changed(double x, double y);
  void mouse_up();

 private:
  enum class Kind { Same, Del, Add, Change };
  struct Row {
    Kind kind = Kind::Same;
    int a = -1;  // 左侧行号（0 基），-1 表示空行
    int b = -1;
    int hunk_idx = -1;
    bool hunk_head = false;
    std::string text_a;
    std::string text_b;
    size_t diff_a_off = 0;
    size_t diff_a_len = 0;
    size_t diff_b_off = 0;
    size_t diff_b_len = 0;
    std::vector<SyntaxSpan> spans_a;
    std::vector<SyntaxSpan> spans_b;
  };
  struct VisualRow {
    int row = 0;
    size_t a_off = 0;
    size_t a_len = 0;
    size_t b_off = 0;
    size_t b_len = 0;
    bool head = true;
  };
  enum class SelSide { NoSide, Left, Right };
  struct TextPos {
    int row = 0;
    size_t off = 0;
    bool operator==(const TextPos& o) const { return row == o.row && off == o.off; }
  };
  struct LayoutCache {
    Rect left_pane{};
    Rect right_pane{};
    double top = 0;
    double body_h = 0;
    double gutter_w = 0;
    double code_w = 0;
    double frac_y = 0;
    int first = 0;
    int count = 0;
    int vis = 0;
    bool valid = false;
  };
  struct MapBlock {
    Rect box;
    int row = 0;
  };
  struct SearchHit {
    SelSide side = SelSide::NoSide;
    int row = 0;
    size_t off = 0;
    size_t len = 0;
  };

  void build(const std::string& old_text, const std::string& new_text, core::Lang lang_a,
             core::Lang lang_b);
  void rebuild_wrap(double left_w, double right_w);
  int total_rows() const;
  double title_height() const;
  int rows_visible() const;
  void drag_scrollbar_to(double y);
  void drag_hscroll_to(double x);
  void drag_divider_to(double x);
  double left_pane_width() const;
  double divider_x() const;
  void recompute_max_line_w();
  void clamp_scroll();
  void request_close();
  bool row_has_text(int row, SelSide side) const;
  int nearest_row_with_text(int row, SelSide side) const;
  bool selection_row_range(int row, SelSide side, size_t& lo, size_t& hi) const;
  const std::string& side_row_text(int row, SelSide side) const;
  bool hit_text(double x, double y, SelSide side_hint, SelSide& out_side, TextPos& out_pos) const;
  bool nav_target_at(double x, double y, NavTarget& target, int& out_row, size_t& out_lo,
                     size_t& out_hi) const;
  void update_selection_to(double x, double y);

  std::string title_;
  bool show_title_ = true;
  std::vector<Row> rows_;
  std::vector<VisualRow> wrapped_;
  bool visible_ = false;
  uint64_t ui_rev_ = 0;
  bool wrap_ = false;
  bool wrap_dirty_ = true;
  bool pending_jump_diff_ = false;
  int pending_anchor_row_ = -1;
  int pending_anchor_seg_ = 0;
  double pending_anchor_frac_ = 0.0;
  double wrapped_w_ = 0;
  double wrapped_rw_ = 0;
  int first_diff_row_ = -1;
  bool scroll_drag_ = false;
  double scroll_grab_ = 0.0;
  bool hscroll_drag_ = false;
  double hscroll_grab_ = 0.0;
  bool split_drag_ = false;
  double split_frac_ = 0.5;
  double max_scroll_x_ = 0;
  double max_line_w_ = 0;
  Rect hbar_track_;
  Rect hbar_thumb_;
  double cached_scroll_x_px_ = 0.0;
  double cached_split_frac_ = 0.5;
  uint64_t cached_ui_rev_ = 0;
  Rect cached_area_{};
  double cached_dpr_ = 1.0;
  bool cached_wrap_ = false;
  int cached_count_ = 0;
  int cached_hot_hunk_ = -1;
  int cached_hover_hunk_ = -1;
  bool cached_hot_close_ = false;
  int added_ = 0;
  int removed_ = 0;
  int max_line_ = 1;
  Rect close_box_;
  bool hot_close_ = false;

  std::optional<HunkActions> hunk_actions_;
  struct HunkBtnHit {
    Rect box;
    int hunk_idx = -1;
    int action = 0;  // 1=toggle_hunk, 2=discard_hunk, 3=toggle_file, 4=open_file
  };
  std::vector<HunkBtnHit> hunk_hits_;
  int hot_hunk_btn_ = -1;
  int hover_hunk_row_ = -1;
  bool hover_known_ = false;
  bool hover_ever_ = false;
  SelSide sel_side_ = SelSide::NoSide;
  TextPos sel_anchor_{};
  TextPos sel_cursor_{};
  bool selecting_ = false;
  std::function<void()> close_request_;
  std::function<void(const NavTarget&)> on_goto_definition_;
  std::string old_raw_;
  std::string new_raw_;
  std::string old_path_;
  std::string new_path_;
  std::vector<size_t> old_line_off_;
  std::vector<size_t> new_line_off_;
  uint64_t open_serial_ = 0;
  bool nav_side_new_ = true;
  int nav_row_ = -1;
  size_t nav_lo_ = 0;
  size_t nav_hi_ = 0;
  LayoutCache layout_;
  std::vector<MapBlock> map_blocks_;
  std::vector<SearchHit> search_hits_;
  size_t search_cur_ = static_cast<size_t>(-1);
  std::string search_query_;
  bool search_cs_ = false;
  bool search_whole_ = false;
  bool search_regex_ = false;
  bool search_truncated_ = false;

  Rect area_;
  double adv_ = 8;
  double adv_wide_ = 16;
  double lh_ = 20;
  double asc_ = 14;
};

}  // namespace ui
