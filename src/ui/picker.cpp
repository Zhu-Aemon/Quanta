#include "ui/picker.h"

#include <algorithm>
#include <cctype>

namespace ui {

namespace {

constexpr double kRowH = 20;
constexpr int kMaxRows = 12;
constexpr double kInputH = 30;
constexpr double kBoxW = 660;

int lower(int c) { return std::tolower(c); }

/// 子序列匹配：needle 的字符按顺序出现在 hay 里即命中，连续和词首加分。
bool fuzzy(const std::string& hay, const std::string& needle, long& score) {
  score = 0;
  if (needle.empty()) return true;
  size_t h = 0;
  size_t prev = std::string::npos;
  for (const char nc : needle) {
    const int c = lower(static_cast<unsigned char>(nc));
    size_t found = std::string::npos;
    for (size_t i = h; i < hay.size(); ++i) {
      if (lower(static_cast<unsigned char>(hay[i])) == c) {
        found = i;
        break;
      }
    }
    if (found == std::string::npos) return false;
    score += 1;
    if (prev != std::string::npos && found == prev + 1) score += 6;
    if (found == 0) {
      score += 6;
    } else {
      const char b = hay[found - 1];
      if (b == '/' || b == '\\' || b == '_' || b == '-' || b == ' ' || b == '.') score += 4;
    }
    prev = found;
    h = found + 1;
  }
  score -= static_cast<long>(hay.size() / 10);  // 越短越靠前
  return true;
}

}  // namespace

void Picker::open(std::string title, std::vector<Item> items) {
  active_ = true;
  submit_ = nullptr;  // 上一次的提交模式和提示都不带进来
  on_query_ = nullptr;
  prefix_chars_.clear();
  prompt_.clear();
  title_ = std::move(title);
  items_ = std::move(items);
  query_.clear();
  selected_ = 0;
  first_ = 0;
  refilter();
}

void Picker::close() {
  active_ = false;
  query_.clear();
  hits_.clear();
  items_.clear();
}

void Picker::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

std::string Picker::needle() const {
  if (!query_.empty() && query_.front() != 0 &&
      prefix_chars_.find(query_.front()) != std::string::npos)
    return query_.substr(1);
  return query_;
}

void Picker::set_items(std::vector<Item> items) {
  items_ = std::move(items);
  refilter();
}

void Picker::refilter() {
  std::vector<std::pair<long, size_t>> scored;
  scored.reserve(items_.size());
  const std::string q = needle();
  for (size_t i = 0; i < items_.size(); ++i) {
    long score = 0;
    if (fuzzy(items_[i].label, q, score)) {
      scored.emplace_back(score, i);
    } else if (!items_[i].detail.empty() && fuzzy(items_[i].detail, q, score)) {
      scored.emplace_back(score - 3, i);  // 只在说明里命中的排后面
    }
  }
  std::stable_sort(scored.begin(), scored.end(),
                   [](const auto& a, const auto& b) { return a.first > b.first; });
  hits_.clear();
  hits_.reserve(scored.size());
  for (const auto& s : scored) hits_.push_back(s.second);
  selected_ = 0;
  first_ = 0;
}

Rect Picker::box() const {
  const int rows = std::min<int>(kMaxRows, static_cast<int>(hits_.size()));
  const double height = kInputH + 6 + std::max(1, rows) * kRowH + 6;
  double x = area_.x + (area_.w - kBoxW) / 2;
  if (x < area_.x + 8) x = area_.x + 8;
  return Rect{x, area_.y + 44, kBoxW, height};
}

int Picker::row_at(double y) const {
  const Rect b = box();
  const double top = b.y + kInputH + 6;
  if (y < top) return -1;
  const int row = static_cast<int>((y - top) / kRowH);
  const int visible = std::min<int>(kMaxRows, static_cast<int>(hits_.size()));
  if (row < 0 || row >= visible) return -1;
  return first_ + row;
}

void Picker::draw(Painter& p, const Theme& t) {
  if (!active_) return;
  const Rect b = box();
  p.fill(b, t.elevated);
  p.frame(b, t.accent, 1);

  // 输入行：左侧是模式名，右侧是输入的查询串和竖线光标
  const double in_y = b.y + (kInputH - lh_) / 2 + asc_;
  double x = b.x + 12;
  p.text(x, in_y, title_, t.text_tertiary);
  x += p.text_width(title_) + 10;
  const double qx = x;
  p.save();
  p.clip(Rect{qx, b.y + 2, b.w - (qx - b.x) - 14, kInputH - 4});
  const std::string shown = needle();
  p.text(qx, in_y, shown, t.text_primary);
  const double cx = qx + p.text_width(shown);
  p.fill(Rect{cx + 1, b.y + 8, 1.5, kInputH - 16}, t.accent);
  p.restore();
  p.fill(Rect{b.x + 1, b.y + kInputH, b.w - 2, 1}, t.hairline);

  const int visible = std::min<int>(kMaxRows, static_cast<int>(hits_.size()));
  if (hits_.empty()) {
    p.text(b.x + 12, b.y + kInputH + 6 + (kRowH - lh_) / 2 + asc_,
           items_.empty() ? (prompt_.empty() ? "输入关键字后回车" : prompt_) : "没有匹配项",
           t.text_tertiary);
    return;
  }
  const double top = b.y + kInputH + 6;
  for (int i = 0; i < visible; ++i) {
    const size_t index = hits_[static_cast<size_t>(first_ + i)];
    const double ry = top + i * kRowH;
    if (first_ + i == selected_) p.fill(Rect{b.x + 1, ry, b.w - 2, kRowH}, t.selection);
    const Item& item = items_[index];
    const double baseline = ry + (kRowH - lh_) / 2 + asc_;
    double label_w = b.w - 24;
    if (!item.detail.empty()) {
      const double dw = p.text_width(item.detail);
      label_w -= dw + 16;
      p.text(b.x + b.w - 12 - dw, baseline, item.detail,
             (first_ + i == selected_) ? t.text_primary : t.text_tertiary);
    }
    p.save();
    p.clip(Rect{b.x + 1, ry, label_w, kRowH});
    p.text(b.x + 12, baseline, item.label, t.text_primary);
    p.restore();
  }
}

bool Picker::key(const KeyEvent& ev) {
  if (!active_) return false;
  switch (ev.key) {
    case Key::Escape:
      close();
      return true;
    case Key::Enter: {
      if (submit_) {
        auto submit = submit_;
        const std::string q = query_;
        close();  // 提交型面板先收起，回调里要重开也没问题
        if (!q.empty() && submit) submit(q);
        return true;
      }
      std::function<void()> run;
      if (!hits_.empty() && selected_ >= 0 && selected_ < static_cast<int>(hits_.size()))
        run = items_[hits_[static_cast<size_t>(selected_)]].run;
      close();
      if (run) run();
      return true;
    }
    case Key::Up:
      if (selected_ > 0) --selected_;
      if (selected_ < first_) first_ = selected_;
      return true;
    case Key::Down:
      if (selected_ + 1 < static_cast<int>(hits_.size())) ++selected_;
      if (selected_ >= first_ + kMaxRows) first_ = selected_ - kMaxRows + 1;
      return true;
    case Key::PageUp:
      selected_ = std::max(0, selected_ - kMaxRows);
      first_ = std::max(0, first_ - kMaxRows);
      return true;
    case Key::PageDown:
      if (!hits_.empty()) {
        selected_ = std::min<int>(static_cast<int>(hits_.size()) - 1, selected_ + kMaxRows);
        first_ = std::max(0, selected_ - kMaxRows + 1);
      }
      return true;
    case Key::Backspace:
      if (!query_.empty()) {
        query_.pop_back();
        refilter();
        if (on_query_) on_query_(query_);
      }
      return true;
    default:
      return false;
  }
}

void Picker::text(std::string_view s) {
  if (!active_ || s.empty()) return;
  query_ += std::string(s);
  refilter();
  if (on_query_) on_query_(query_);
}

void Picker::mouse_move(double x, double y) {
  if (!active_) return;
  const int row = row_at(y);
  if (row < 0) return;
  selected_ = row;
  (void)x;
}

void Picker::mouse_down(double x, double y) {
  if (!active_) return;
  const Rect b = box();
  if (x < b.x || x > b.x + b.w || y < b.y || y > b.y + b.h) {
    close();
    return;
  }
  const int row = row_at(y);
  if (row < 0) return;  // 点在输入行：不动
  selected_ = row;
  std::function<void()> run = items_[hits_[static_cast<size_t>(row)]].run;
  close();
  if (run) run();
}

}  // namespace ui
