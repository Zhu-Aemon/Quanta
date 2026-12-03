#pragma once

#include <string>
#include <vector>

#include "ui/painter.h"
#include "ui/theme.h"

namespace ui {

/// 侧栏内嵌的项目搜索视图：输入框 + 结果列表，点结果直接跳转。
class SearchView {
 public:
  struct Hit {
    std::string path;  // 完整路径，用来打开
    std::string rel;   // 相对路径，用来显示
    int line = 0;      // 1 基
    int col = 0;
    std::string text;  // 命中行内容
  };

  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void resize(Rect area) { area_ = area; }
  bool visible() const { return visible_; }
  void set_visible(bool v) {
    visible_ = v;
    if (!v) focus_ = false;
  }
  bool focus() const { return focus_; }
  void set_focus(bool v) { focus_ = v; }

  void text(const std::string& s);
  void backspace();
  const std::string& query() const { return query_; }

  void set_results(std::vector<Hit> hits, std::string note);
  void clear_results();

  size_t hit_count() const { return hits_.size(); }
  const Hit& hit(size_t i) const { return hits_[i]; }

  void draw(Painter& p, const Theme& t);
  /// 返回点中的结果下标；点输入框返回 -2；没命中返回 -1。
  int mouse_down(double x, double y);
  void scroll(double rows);

  static constexpr double kWidth = 240;
  static constexpr double kHeaderH = 34;
  static constexpr double kInputH = 26;

 private:
  Rect input_rect() const;
  double row_h() const { return lh_ * 2 + 2; }

  std::vector<Hit> hits_;
  std::string query_;
  std::string note_;
  Rect area_;
  bool visible_ = false;
  bool focus_ = false;
  int scroll_ = 0;
  int hot_ = -1;
  double adv_ = 9;
  double adv_wide_ = 18;
  double lh_ = 20;
  double asc_ = 15;
};

}  // namespace ui
