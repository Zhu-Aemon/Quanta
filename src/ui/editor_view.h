#pragma once

#include <chrono>
#include <cmath>
#include <cstddef>
#include <map>
#include <set>
#include <string_view>
#include <vector>

#include "core/document.h"
#include "core/git_model.h"
#include "core/highlight.h"
#include "core/text.h"
#include "ui/painter.h"
#include "ui/retained.h"
#include "ui/theme.h"

namespace ui {

/// 编辑区：行号、光标、选区、滚动、语法着色，全部自绘。
/// 不碰窗口系统，只认 Painter，所以能离屏渲成 PNG 做验证。
class EditorView {
 public:
  EditorView(core::Document& doc, const Theme& theme);

  /// 底部状态条高度：WorkSpace 画状态文字时要用同一数值。
  static constexpr double kStatusHeight = 26;
  /// 状态栏里“Spaces: N”这一段的局部矩形，供点击切换缩进用。
  Rect status_ln_rect() const { return ln_rect_; }
  Rect status_indent_rect() const { return indent_rect_; }
  /// 状态栏 "LF/CRLF" 段，点击切行尾风格用。
  Rect status_eol_rect() const { return eol_rect_; }
  /// 状态栏编码段，点击切文件编码用。
  Rect status_encoding_rect() const { return enc_rect_; }
  /// 状态栏语言段，点击切语言模式用。
  Rect status_lang_rect() const { return lang_rect_; }
  /// 行号列（含左侧留白）宽度：点到这一列按 VS Code 习惯切换断点。
  double gutter_width() const { return gutter_; }
  /// 只读换算：视图坐标 → 文档字节偏移（供悬停提示用，不动光标）。
  bool offset_at_point(double x, double y, size_t& offset) const;
  /// 严格正文字符命中：仅在真实落在文字像素范围内（非行号槽、非行尾空白、非文末空区、非空格字符）时返回 true。
  bool text_offset_at_point(double x, double y, size_t& offset) const;

  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void set_theme(const Theme& theme) {
    owned_theme_ = theme;
    bump_ui();
  }
  /// 手动指定语言（状态栏切换语言模式用）；不调用就按扩展名猜。
  void set_lang(core::Lang lang);
  core::Lang lang() const { return lang_set_ ? lang_ : core::lang_of(doc_.path()); }
  /// 当前着色片段（测试/诊断用）。
  const std::vector<core::Span>& spans() const { return spans_; }
  /// 某行行首的括号深度（测试/诊断用）。
  int row_depth_at(int row) const {
    return row >= 0 && static_cast<size_t>(row) < row_depth_.size() ? row_depth_[row] : 0;
  }
  /// 当前折叠区间（start,end 行号，end 不含；测试/诊断用）。
  const std::vector<std::pair<int, int>>& fold_ranges() const { return folds_; }
  /// 大文件编辑后高亮会延后重算；到点后主循环靠这个标志补最后一帧。
  bool needs_highlight() const {
    if (spans_version_ == doc_.version()) return false;
    if (spans_.empty()) return true;
    return std::chrono::steady_clock::now() - span_dirty_at_ >=
           std::chrono::milliseconds(300);
  }
  void resize(int width, int height);
  void draw(Painter& p, bool allow_scroll_blit = false);
  const FrameUpdate& last_frame_update() const { return last_frame_update_; }
  uint64_t content_revision() const {
    uint64_t h = ui_rev_;
    h = rev_mix(h, doc_.version());
    h = rev_mix(h, static_cast<uint64_t>(row_));
    h = rev_mix(h, col_);
    h = rev_mix(h, anchor_);
    h = rev_mix(h, extra_sel_.size());
    h = rev_mix(h, wrap_ ? 1u : 0u);
    h = rev_mix(h, static_cast<uint64_t>(fold_rev_));
    h = rev_mix(h, spans_version_);
    h = rev_mix_str(h, preedit_text_);
    h = rev_mix(h, static_cast<uint64_t>(preedit_cursor_));
    return h;
  }
  uint64_t scroll_revision() const {
    uint64_t h = rev_mix_double(0, visual_scroll_pos());
    h = rev_mix_double(h, scroll_x_);
    h = rev_mix(h, scroll_animating_ ? 1u : 0u);
    return h;
  }
  /// 标记当前滚动缓存失效（当外部覆盖物盖住过编辑器区域时调用）。
  void invalidate_scroll_cache() const { scroll_cache_valid_ = false; }
  /// 独立绘制状态栏到指定窗口区域（工作区把状态栏固定在窗口最底边时使用）。
  void draw_status_bar(Painter& p, double x, double y, double w, double h);

  void insert_text(std::string_view s);
  /// 粘贴：多光标 + 多行剪贴板时按行分发（VS Code 行为），其余情况等同 insert_text。
  void paste_text(std::string_view text);
  /// Workspace 直接修改文档前调用，确保格式化/LSP 编辑也能恢复视图。
  void prepare_edit() { remember_view(); }
  /// 键入单个可见字符：括号和引号自动成对，掠过已有闭合符。
  void type_char(char ch);
  /// 追加 line_comment 前缀（// 或 #），有选区时作用于选中行。
  void toggle_comment(std::string_view prefix);
  /// mode：1 加注释，-1 去注释，0 切换（选中行为整块）。
  void comment_lines(std::string_view prefix, int mode);
  /// 用 open/close 包住选区（没有选区就包当前行）；已经包着就拆掉。
  void comment_block(std::string_view open, std::string_view close);
  void outdent();
  void newline();
  void backspace();
  void delete_forward();
  /// Ctrl+←/→：按词移动；Ctrl+Backspace/Delete：按词删除。
  void move_word(int dir, bool extend);
  void delete_word_backward();
  void delete_word_forward();
  void tab();
  /// 从 at 处的括号找配对位置，跳过字符串与注释里的括号。
  size_t match_bracket(size_t at) const;
  bool undo();
  bool redo();
  bool save();

  void move(int dx, int dy, bool extend);
  void to_line_start(bool extend);
  void to_line_end(bool extend);
  /// Ctrl+Home / Ctrl+End：跳到整个文件的开头或结尾。
  void to_file_start(bool extend);
  void to_file_end(bool extend);
  void page(int direction, bool extend);
  /// Alt+↑/↓：把当前行（或选中的整行块）与相邻行交换，cursor 跟着走。
  void move_lines(int dir);
  /// 增加/减少一级缩进（dir = +1 / -1），作用于选区覆盖的每一行或当前行。
  void indent_lines(int dir);
  /// 去掉整个文件每行末尾的空格与制表符。
  void trim_trailing_whitespace();
  /// 把选中文本（含每个额外选区）转成大写或小写，只动 ASCII 字母。
  void transform_selection(bool upper);
  /// 排序选中的行（或当前行所在的行块）；ascending=false 时降序。
  void sort_lines(bool ascending);
  /// 交换光标前后的两个字符（在行尾时交换光标前的两个）。
  void transpose_chars();
  /// Ctrl+Shift+K：删掉当前行（或选中的整行块）。
  void delete_lines();
  /// Ctrl+Enter / Ctrl+Shift+Enter：在下方或上方插一个空行，光标跟过去。
  void insert_line_below();
  void insert_line_above();
  /// Ctrl+L：选中当前整行。
  void select_current_line();
  /// Ctrl+Shift+L：选中当前单词在整个文件里的所有出现。
  void select_all_occurrences();
  /// Shift+Alt+↑/↓：把当前行（或选区覆盖的整行块）复制一份，向下或向上。
  void duplicate_lines(int dir);
  /// Ctrl+Alt+↑/↓：在相邻行同一列再加一个光标。
  void add_cursor(int dir);
  /// Ctrl+Shift+\\：跳到与光标处（或紧邻的）括号配对的另一个括号。
  void goto_matching_bracket();
  /// Alt+拖动：记住按下点，往下拖时每行同一列各放一个光标（竖列选择）。
  void block_begin();
  void block_extend(double x, double y);
  void select_all();

  void scroll_rows(int rows);
  /// 精确亚行滚动（触控板/惯性像素增量）：直接推进连续视觉行，不叠加缓动动画防止尾段顿挫。
  void scroll_precise(double delta_rows);
  void scroll_horizontal(double pixels);
  int scroll_row() const { return scroll_; }
  double visual_scroll_pos() const { return scroll_animating_ ? draw_scroll_ : scroll_pos_; }
  double horizontal_scroll() const { return scroll_x_; }
  /// 会话恢复专用：直接恢复视口，不再被光标位置强制改写。
  void set_scroll_row(int row);
  /// 滚轮滚动动画是否还在跑：主循环据此继续出帧。
  bool animating() const { return scroll_animating_; }
  /// 注入合成器 VSync 帧间隔（ms，如 Wayland wl_callback.done）；消除高刷下 CPU 时钟抖动。
  void set_anim_dt_ms(double dt_ms) { external_anim_dt_ms_ = dt_ms; }
  /// Alt+Z：过长的行在编辑区宽度内折行显示，不产生换行符。
  void set_word_wrap(bool on);
  bool word_wrap() const { return wrap_; }
  /// 横向滚动条：不折行且当前可视行超出视口时显示在编辑区底部。
  bool horizontal_scrollbar_visible() const;
  Rect horizontal_scrollbar_rect() const;
  Rect horizontal_scrollbar_thumb_rect() const;
  bool on_hscrollbar(double x, double y) const;
  /// 按在横向滑块上时返回相对滑块左端的偏移；按在轨道空白处返回 false。
  bool hscrollbar_grab(double x, double y, double& grab) const;
  /// grab < 0 表示把滑块中心对齐到 x（点击轨道空白处跳转）。
  void hscrollbar_drag_to(double x, double grab);
  /// 滚动条那一条竖带（含右侧留白）；点这里应该滚，不是把光标放过去。
  bool on_scrollbar(double x, double y) const;
  /// 按在滚动条滑块上时返回抓取点相对滑块顶部的偏移；按在轨道空白处返回 false。
  bool scrollbar_grab(double y, double& grab) const;
  /// 按抓取偏移把滑块拖到 y（保持按下时的相对位置，不会一跳到底）。
  void scrollbar_drag_to(double y, double grab);
  static constexpr double kMinimapLineH = 2.0;
  /// 缩略图那一条；点/拖它等价于挪滚动位置。
  bool on_minimap(double x, double y) const;
  /// 计算当前窗口高度与滚动位置下的缩略图视口框和纵向滚动偏移。
  void minimap_geometry(double& vy, double& vh, double& mm_scroll_px) const;
  /// 计算缩略图视口框位置与长文件时的缩略图纵向滚动偏移（供绘制与测试对齐校验）。
  void minimap_geometry(double editor_h, double pos, int total_v, double& vy, double& vh,
                        double& mm_scroll_px) const;
  /// 按在缩略图视口框内时返回相对框顶部的抓取偏移；按在框外时把框居中对齐到鼠标。
  bool minimap_grab(double y, double& grab) const;
  void minimap_drag_to(double y, double grab);
  /// 正文可视高度（不含状态栏），滚动条/缩略图换算比例用。
  double body_height() const {
    return h_ - status_h_ > 0 ? static_cast<double>(h_ - status_h_) : 1.0;
  }
  /// 按比例滚到 0（顶）～1（底）。
  void scroll_to_frac(double f);
  /// 视图菜单里的「缩略图」开关。
  void set_minimap(bool on) {
    if (minimap_on_ == on) return;
    minimap_on_ = on;
    bump_ui();
  }
  bool minimap_on() const { return minimap_on_; }
  /// 视图菜单里的「代码折叠」开关；默认关闭，打开后行号列才出折叠箭头。
  void set_folds(bool on);
  /// 用 LSP foldingRange 的结果（start,end 为行号闭区间）覆盖缩进启发式；
  /// version 必须与当前文档版本一致，编辑后自动退回缩进启发式直到下一次结果。
  void set_folding_ranges(std::vector<std::pair<int, int>> ranges, unsigned version);
  bool folds_on() const { return folds_on_; }
  void set_smooth_scroll(bool on) {
    smooth_scroll_ = on;
    if (!on) cancel_scroll_animation();
  }
  bool smooth_scroll() const { return smooth_scroll_; }
  void click(double x, double y, bool extend, bool add = false);
  void drag(double x, double y);

  int cursor_row() const { return row_; }
  size_t cursor_column() const;
  /// 光标在编辑区本地坐标里的 caret 顶部位置和行高，供 IME 候选框定位。
  bool caret_view_rect(double& x, double& y, double& h) const;
  /// 光标在视图内的像素位置（相对编辑区左上角），补全弹窗要用。
  void cursor_screen(double& x, double& y) const;
  /// 设置或清空当前输入法行内组字串（不修改文档内容，不进撤销栈）。
  void set_ime_preedit(const std::string& text, int cursor_bytes);
  /// 行号槽里的断点（1 基行号）；调试停住的行高亮。
  void set_breakpoints(std::set<int> lines) {
    breakpoints_ = std::move(lines);
    bump_ui();
  }
  /// 设置里的“显示行号”和“缩进宽度”。
  void set_show_numbers(bool on) {
    if (show_numbers_ == on) return;
    show_numbers_ = on;
    bump_ui();
  }
  void set_status_visible(bool on) {
    status_visible_ = on;
    status_h_ = on ? default_status_h() : 0;
  }
  double default_status_h() const {
    return lh_ <= 21 ? kStatusHeight : std::round(lh_ + 10.0);
  }
  double status_h() const { return status_h_; }
  void set_indent_width(int width) {
    const int w = width < 1 ? 1 : width;
    if (indent_width_ == w) return;
    indent_width_ = w;
    bump_ui();
  }
  void set_use_tabs(bool on) {
    if (use_tabs_ == on) return;
    use_tabs_ = on;
    bump_ui();
  }
  /// 选区里是否把空格/制表符画成小点（VS Code 的 renderWhitespace=selection）。
  void toggle_render_whitespace() {
    render_ws_ = !render_ws_;
    bump_ui();
  }
  void set_render_whitespace(bool on) {
    if (render_ws_ == on) return;
    render_ws_ = on;
    bump_ui();
  }
  void set_indent_guides(bool on) {
    if (indent_guides_ == on) return;
    indent_guides_ = on;
    bump_ui();
  }
  void set_debug_row(int row) {
    if (debug_row_ == row) return;
    debug_row_ = row;
    bump_ui();
  }
  /// 面包屑：光标所在的外层作用域，从外到内，最后一项是当前行本身。
  struct Crumb {
    std::string name;
    int row = 0;
  };
  std::vector<Crumb> breadcrumb() const;

  /// 大纲视图用的符号表：文件里所有可识别的类/函数/def。
  struct Symbol {
    std::string name;
    int row = 0;
    int depth = 0;
  };
  std::vector<Symbol> outline() const;

  /// 光标前那段标识符（可能为空），用作补全前缀。
  std::string word_before_caret() const;
  /// 双击：选中光标所在的整词；光标落在符号上时只选那个符号。
  void select_word_at_cursor();
  /// Shift+Alt+←/→：按 词 → 行 → 全文 三级扩选/收缩。
  void expand_selection(int dir);
  /// Tab 展开代码片段：光标前的词匹配上就整词替换成片段正文。
  bool try_expand_snippet(const std::string& ext);
  /// 把光标移到指定行和 UTF-8 字节列（LSP/内部跳转定位用）。
  void goto_position(int row, size_t column);
  /// 同 goto_position，但把目标行放到视口垂直居中位置。
  void goto_position_centered(int row, size_t column);
  /// 把光标移到指定行和用户可见字符列（0 基，供“转到行:列”使用）。
  void goto_character(int row, size_t column);
  /// 外部格式化／WorkspaceEdit 替换全文后，收敛旧光标、选区和折叠状态。
  void sync_to_document();

  // 查找 / 替换 / 剪贴板需要的接口
  size_t caret() const { return doc_.offset(row_, col_); }
  void select_range(size_t begin, size_t end);
  size_t cursor_offset() const { return doc_.offset(row_, col_); }
  bool has_selection() const { return selecting_ && anchor_ != cursor_offset(); }
  /// 选区的另一端（光标本端用 cursor_offset()）。
  size_t selection_anchor() const { return anchor_; }
  std::string selection_text() const;
  /// 多光标/多选区的全部文本，按 VS Code 习惯用换行拼接。
  std::string all_selection_text() const;
  /// 当前所有非空选区的并集范围，供“查找选区内”使用。
  bool selection_bounds(size_t& begin, size_t& end) const;
  void delete_selection();
  size_t find_from(std::string_view q, size_t from, bool case_sensitive, bool forward) const;
  static constexpr size_t kMaxMatchResults = 100000;
  void collect_matches(std::string_view q, bool case_sensitive, bool whole_word, bool regex,
                       std::vector<size_t>& out, std::vector<size_t>& lens,
                       std::vector<std::vector<std::string>>* groups = nullptr,
                       size_t max_results = kMaxMatchResults,
                       bool* truncated = nullptr) const;
  void set_matches(std::vector<size_t> starts, std::vector<size_t> lens, size_t current);
  void clear_matches();

  /// 语言服务器诊断：按文档字节偏移存，随文本编辑失效重设。
  struct Mark {
    int row = 0;
    size_t begin = 0;
    size_t end = 0;
    int severity = 1;  // 1 错误 2 警告 3 提示
    std::string message;
  };
  void set_marks(std::vector<Mark> marks) {
    marks_ = std::move(marks);
    bump_ui();
  }
  /// 行号槽左侧的 Git 标记：'+' 新增，'~' 修改，'-' 删除。
  void set_git_marks(std::map<int, char> marks) {
    git_marks_ = std::move(marks);
    bump_ui();
  }
  double git_bar_x() const;
  bool git_mark_at(double lx, double ly, int& out_row) const;
  void set_hot_git_row(int row) {
    if (hot_git_row_ == row) return;
    hot_git_row_ = row;
    bump_ui();
  }
  int hot_git_row() const { return hot_git_row_; }
  /// Cmd/Ctrl 悬停可跳转符号的下划线高亮范围。
  void set_nav_link(size_t begin, size_t end) {
    if (nav_link_begin_ == begin && nav_link_end_ == end) return;
    nav_link_begin_ = begin;
    nav_link_end_ = end;
    bump_ui();
  }
  void clear_nav_link() { set_nav_link(0, 0); }
  bool has_nav_link() const { return nav_link_end_ > nav_link_begin_; }
  bool word_span_at(size_t off, size_t& begin, size_t& end) const;
  /// Git Blame 边栏数据（1:1 按行索引）。
  void set_blame_lines(std::vector<core::GitBlameLine> lines) {
    blame_lines_ = std::move(lines);
    bump_ui();
    layout();
  }
  void set_blame_visible(bool on) {
    if (blame_visible_ == on) return;
    blame_visible_ = on;
    bump_ui();
    layout();
  }
  bool blame_visible() const { return blame_visible_; }
  double blame_width() const { return blame_w_; }
  const core::GitBlameLine* blame_at_line(int row) const {
    if (row < 0 || static_cast<size_t>(row) >= blame_lines_.size()) return nullptr;
    return blame_lines_[static_cast<size_t>(row)].hash.empty()
               ? nullptr
               : &blame_lines_[static_cast<size_t>(row)];
  }
  int line_at_y(double y) const;
  void clear_marks() {
    if (marks_.empty()) return;
    marks_.clear();
    bump_ui();
  }
  const std::vector<Mark>& marks() const { return marks_; }
  void replace_range(size_t begin, size_t end, std::string_view with);
  /// 折叠（expand=false）或展开（expand=true）光标所在行。
  void fold_current(bool expand);
  /// Ctrl+K Ctrl+0 / Ctrl+K Ctrl+J：把所有可折叠块全部折起来或全部展开。
  void fold_all();
  /// 只展开到第 level 层，更深的块折叠起来（Ctrl+K Ctrl+1..9）。
  void fold_to_level(int level);
  void unfold_all();
  /// Ctrl+D：选中当前词，或再选中下一个相同片段。
  void select_next_occurrence();
  /// 调试暂停时在指定行末尾显示的内联值（按行存，值随每次单步更新）。
  void set_inline_values(std::map<int, std::string> values) {
    if (inline_values_ == values) return;
    inline_values_ = std::move(values);
    ++inline_rev_;
    bump_ui();
  }
  void set_inline_value(int row, std::string text) {
    std::map<int, std::string> values;
    if (!text.empty()) values[row] = std::move(text);
    set_inline_values(std::move(values));
  }
  void clear_inline_value() {
    if (inline_values_.empty()) return;
    inline_values_.clear();
    ++inline_rev_;
    bump_ui();
  }
  void clear_multi() {
    if (extra_sel_.empty()) return;
    extra_sel_.clear();
    bump_ui();
  }
  /// Shift+Alt+I：在选区涉及的每一行末尾各加一个光标。
  void add_cursor_to_line_ends();
  /// Ctrl+Shift+\：光标跳到与之配对的括号（配不上就原地不动）。
  void jump_to_matching_bracket();
  bool has_multi() const { return !extra_sel_.empty(); }

 private:
  Rect ln_rect_;
  Rect indent_rect_;
  Rect eol_rect_;
  Rect lang_rect_;
  Rect enc_rect_;
  bool lang_set_ = false;
  core::Lang lang_ = core::Lang::Plain;
  void set_cursor(int row, size_t col, bool extend);
  void set_cursor_offset(size_t offset, bool extend);
  void ensure_visible();
  void refresh_spans();
  /// 增量重扫成功返回 true；失败时调用方退回全量扫描。
  bool refresh_spans_incremental(unsigned version, const core::Change& change, int old_line_count);
  void update_row_depth_incremental(const core::Change& change, int old_line_count);
  void layout();
  void erase_selection();
  void remember_view();
  void restore_view(uint64_t state);
  void document_insert(size_t offset, std::string_view text);
  void document_erase(size_t offset, size_t length);
  void document_splice(size_t begin, size_t end, std::string_view with);

  double width_between(size_t begin, size_t end) const;
  double hscroll_visible_width() const;
  double hscroll_widest_all() const;
  double hscroll_max_scroll() const;
  size_t column_at(int row, double x) const;
  /// 字节列 ↔ 视觉列（CJK 两格、Tab 按缩进展开）：矩形选择按视觉列对齐才不会被中文弄歪。
  size_t visual_column_at_byte(int row, size_t byte_col) const;
  size_t byte_column_at_visual(int row, size_t visual) const;
  size_t offset_at(size_t begin, size_t end, double x) const;
  core::Document& doc_;
  Theme owned_theme_;
  const Theme* theme_;

  int w_ = 0;
  int h_ = 0;
  double adv_ = 0;
  double adv_wide_ = 0;
  double lh_ = 0;
  double asc_ = 0;
  double gutter_ = 0;
  std::vector<int> fold_parent_;  // folds_ 的父链，嵌套折叠用
  std::set<int> breakpoints_;
  bool show_numbers_ = true;
  bool status_visible_ = true;
  double status_h_ = kStatusHeight;
  bool indent_guides_ = true;
  bool render_ws_ = true;
  int indent_width_ = 4;
  bool use_tabs_ = false;
  int debug_row_ = -1;
  double text_x_ = 0;
  double top_ = 0;
  int rows_ = 1;

  /// 按缩进算可折叠区间：起点行 → 结束行（不含），升序不重叠。
  void refresh_folds();
  /// 该行是否被某个已折叠的区间盖住。
  bool hidden(int row) const;
  /// 可见行的第 index 个对应哪个文件行。
  /// 折行后的视觉行：一个逻辑行可能拆成多段，画和点都按段走。
  struct Seg {
    int row = 0;
    size_t begin = 0;
    size_t end = 0;
  };
  void rebuild_segs() const;
  int visual_total() const { return static_cast<int>(segs_.size()); }
  int visual_index(int row, size_t offset) const;
  /// 从 row 往 dir 方向找下一个可见行。
  int next_visible_row(int row, int dir) const;
  /// 该行是不是一个折叠点（区间起点）。
  bool has_fold(int row) const;
  /// 折叠、展开该行。
  void toggle_fold(int row);
  /// 展开该行所在的折叠：优先该行自身，其次包住它的外层。
  void unfold_at(int row);
  int row() const { return row_; }

  std::vector<std::pair<int, int>> folds_;
  std::vector<std::pair<int, int>> lsp_folds_;
  unsigned lsp_folds_version_ = ~0u;
  std::set<int> folded_;
  size_t folds_version_ = static_cast<size_t>(-1);

  /// 主选区之外的选区（Ctrl+D 累加），按起点升序。
  std::vector<std::pair<size_t, size_t>> extra_sel_;
  int block_row_ = -1;   // Alt+拖动的锚点行，-1 表示没在列选
  size_t block_col_ = 0;

  /// 缩略图宽度：窗口太窄时不画，开关关掉时也不占位。
  double minimap_width() const { return minimap_on_ && w_ > 620 ? 92.0 : 0.0; }
  bool minimap_on_ = true;
  bool folds_on_ = false;  // 自动折叠默认关：不给箭头、不藏行

  struct ViewState {
    size_t cursor = 0;
    size_t anchor = 0;
    std::vector<std::pair<size_t, size_t>> extra;
    bool selecting = false;
    int scroll = 0;
    double scroll_x = 0;
  };
  std::map<uint64_t, ViewState> view_history_;

  int row_ = 0;
  size_t col_ = 0;
  size_t anchor_ = 0;
  std::map<int, std::string> inline_values_;
  uint64_t inline_rev_ = 0;
  std::string preedit_text_;
  int preedit_cursor_ = 0;
  bool selecting_ = false;
  int scroll_ = 0;  // 视口顶端的视觉行号（不折行时等于逻辑行号）
  /// 触控板连续滚动位置（带小数行），离散滚动与光标跳转时同步到 static_cast<double>(scroll_)。
  double scroll_pos_ = 0;
  /// 滚轮动画的绘制位置（带小数行），滚动条和点击仍用整数 scroll_。
  double draw_scroll_ = 0;
  bool scroll_animating_ = false;
  double scroll_vel_ = 0.0;
  double external_anim_dt_ms_ = -1.0;
  bool smooth_scroll_ = true;
  std::chrono::steady_clock::time_point scroll_anim_start_{};
  void cancel_scroll_animation();
  double scroll_x_ = 0;  // 不折行时正文向左移动的像素数。
  bool wrap_ = false;
  mutable std::vector<Seg> segs_;
  mutable std::vector<int> seg_start_;  // 每个逻辑行第一段的段号
  mutable unsigned segs_version_ = ~0u;
  mutable int segs_w_ = -1;
  mutable double segs_adv_ = 0;
  mutable bool segs_wrap_ = false;
  mutable int segs_fold_ = 0;
  struct MinimapBar {
    double ry = 0;
    double x_off = 0;
    double w = 0;
    double h = 0;
    core::Tok tok = core::Tok::Plain;
  };
  mutable std::vector<MinimapBar> minimap_bars_;
  mutable unsigned minimap_doc_ver_ = ~0u;
  mutable unsigned minimap_span_ver_ = ~0u;
  mutable double minimap_h_ = -1;
  mutable double minimap_w_ = -1;
  mutable double minimap_adv_ = -1;
  mutable int minimap_first_row_ = -1;
  mutable int minimap_last_row_ = -1;
  mutable bool scroll_cache_valid_ = false;
  uint64_t ui_rev_ = 0;
  void bump_ui() {
    scroll_cache_valid_ = false;
    ++ui_rev_;
  }
  mutable bool cached_sticky_ = false;
  mutable std::vector<int> cached_sticky_rows_;
  mutable bool sticky_cache_valid_ = false;
  mutable unsigned sticky_cache_doc_ver_ = ~0u;
  mutable unsigned sticky_cache_folds_ver_ = ~0u;
  mutable int sticky_cache_fold_rev_ = -1;
  mutable bool sticky_cache_wrap_ = false;
  mutable int sticky_cache_total_v_ = -1;
  mutable int sticky_cache_w_ = -1;
  mutable int sticky_cache_p0_ = -1;
  mutable int sticky_cache_p1_ = -1;
  mutable int sticky_cache_p2_ = -1;
  mutable std::vector<int> sticky_cache_out_;
  mutable bool mm_cache_valid_ = false;
  mutable double cached_mm_vy_ = -1.0;
  mutable double cached_mm_vh_ = -1.0;
  mutable double cached_mm_scroll_ = -1.0;
  mutable FrameUpdate last_frame_update_;
  mutable int cached_w_ = 0;
  mutable int cached_h_ = 0;
  mutable unsigned cached_doc_ver_ = ~0u;
  mutable unsigned cached_spans_ver_ = ~0u;
  mutable unsigned cached_folds_ver_ = ~0u;
  mutable int cached_fold_rev_ = -1;
  mutable size_t cached_cursor_ = 0;
  mutable size_t cached_anchor_ = 0;
  mutable bool cached_selecting_ = false;
  mutable size_t cached_extra_sel_ = 0;
  mutable bool cached_wrap_ = false;
  mutable double cached_scroll_x_ = 0;
  mutable double cached_scroll_px_ = 0;
  mutable int cached_debug_row_ = -1;
  mutable uint64_t cached_inline_rev_ = 0;
  mutable bool cached_preedit_ = false;
  mutable size_t cached_marks_count_ = 0;
  mutable size_t cached_git_count_ = 0;
  mutable int cached_hot_git_row_ = -1;
  mutable size_t cached_nav_begin_ = 0;
  mutable size_t cached_nav_end_ = 0;
  mutable size_t cached_finds_count_ = 0;
  mutable size_t cached_find_cur_ = static_cast<size_t>(-1);
  mutable size_t cached_bps_ = 0;
  mutable bool cached_render_ws_ = false;
  mutable bool cached_indent_guides_ = false;
  mutable double cached_mm_ = -1;
  mutable int cached_total_v_ = -1;
  int fold_rev_ = 0;

  struct WidthCheckpoint {
    size_t pos = 0;
    double width = 0;
    int depth = 0;
  };
  mutable unsigned width_cache_version_ = ~0u;
  mutable size_t width_cache_line_ = static_cast<size_t>(-1);
  mutable std::vector<WidthCheckpoint> width_cache_;
  mutable double hscroll_widest_ = 0.0;
  mutable unsigned hscroll_widest_ver_ = ~0u;
  mutable double hscroll_widest_adv_ = 0.0;
  mutable int hscroll_widest_fold_ = -1;

  void draw_matches(Painter& p, double y, size_t lb, size_t le, const Theme& t,
                    double offset_x = 0);
  /// 按语法 span 画一行正文（不含选区/光标），供正文和粘性滚动共用。
  void draw_line_text(Painter& p, double y, size_t lb, size_t le, const std::string& text,
                      double offset_x = 0) const;
  /// 单码点像素宽度（全角 2 倍）；Tab 按当前缩进宽度展开。
  double advance_at(const std::string& text, size_t pos) const {
    if (text[pos] == '\t') return adv_ * std::max(1, indent_width_);
    return core::utf8_wide(text, pos) ? adv_wide_ : adv_;
  }
  /// 根据当前视觉滚动位置计算顶部粘性作用域行（最多 3 行）。
  std::vector<int> sticky_rows(double pos) const;
  const std::vector<int>& cached_sticky_rows_at(double pos) const;
  /// 粘性头占用的顶部高度；正文/命中测试统一从 top_ + 该高度开始，避免首行被粘性头裁掉半截。
  double sticky_height_at(double pos) const;

  std::vector<size_t> matches_;
  std::vector<size_t> match_lens_;
  size_t match_len_ = 0;  // 非正则时统一长度
  size_t match_cur_ = static_cast<size_t>(-1);  // 当前匹配下标

  std::vector<Mark> marks_;
  std::map<int, char> git_marks_;
  int hot_git_row_ = -1;
  size_t nav_link_begin_ = 0;
  size_t nav_link_end_ = 0;
  std::vector<core::GitBlameLine> blame_lines_;
  bool blame_visible_ = false;
  double blame_w_ = 0.0;
  std::vector<core::Span> spans_;
  /// 每个逻辑行行首的扫描状态，供增量重扫；和 spans_/spans_line_count_ 同版本。
  std::vector<core::HighlightState> line_states_;
  int spans_line_count_ = 0;
  core::Lang spans_lang_ = core::Lang::Plain;
  unsigned spans_version_ = ~0u;  // 初值必须与 version() 不同，否则首帧不高亮
  mutable unsigned span_dirty_version_ = ~0u;
  mutable std::chrono::steady_clock::time_point span_dirty_at_{};
  /// 括号配对结果缓存：滚动时字符不变，不必每帧重新扫到文件末尾。
  mutable size_t bracket_cache_at_ = static_cast<size_t>(-1);
  mutable size_t bracket_cache_mate_ = static_cast<size_t>(-1);
  mutable unsigned bracket_cache_version_ = ~0u;
  mutable unsigned bracket_cache_spans_ = ~0u;
  /// 每个逻辑行行首的括号嵌套深度，和 spans_ 一起重算，用来给括号按层级上色。
  std::vector<int> row_depth_;
};

}  // namespace ui
