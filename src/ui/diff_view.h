#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "core/git_model.h"
#include "core/highlight.h"
#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/scroll_model.h"
#include "ui/syntax_paint.h"
#include "ui/theme.h"

namespace ui {

/// 自绘的并排差异视图：左侧旧版本、右侧新版本。
/// 只做行级对齐（公共前缀/后缀 + 中间段逐行配对），够看清改动。
class DiffView {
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
  void draw(Painter& p, const Theme& t);
  /// 返回 true 表示事件被吃掉了。
  bool key(const KeyEvent& ev);
  void scroll(double rows, bool horizontal = false);
  double scroll_pos() const { return vscroll_.pos; }
  uint64_t content_revision() const { return ui_rev_; }
  uint64_t scroll_revision() const { return rev_mix_double(vscroll_.rev, scroll_x_); }
  const std::string& title() const { return title_; }
  bool mouse_down(double x, double y);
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

  void build(const std::string& old_text, const std::string& new_text, core::Lang lang_a,
             core::Lang lang_b);
  void rebuild_wrap(double code_w);
  int total_rows() const;
  double title_height() const;
  int rows_visible() const;
  bool scrollbar_geom(double& top, double& track_h, double& thumb_y, double& thumb_h) const;
  void drag_scrollbar_to(double y);
  void clamp_scroll();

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
  double wrapped_w_ = 0;
  int first_diff_row_ = -1;
  ScrollModel vscroll_;
  bool scroll_drag_ = false;
  double scroll_grab_ = 0.0;
  double scroll_x_ = 0;
  double max_scroll_x_ = 0;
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

  Rect area_;
  double adv_ = 8;
  double adv_wide_ = 16;
  double lh_ = 20;
  double asc_ = 14;
};

}  // namespace ui
