#include "ui/popup.h"

#include <algorithm>
#include <cctype>

#include "core/text.h"
#include "ui/clipboard.h"

namespace ui {
namespace {

constexpr double kPadX = 16;
constexpr double kPadY = 6;

double run_width(std::string_view s, double adv, double adv_wide) {
  double w = 0;
  for (size_t i = 0; i < s.size();) {
    const unsigned char lead = static_cast<unsigned char>(s[i]);
    w += core::utf8_wide(s, i) ? adv_wide : adv;
    i += std::max<size_t>(1, core::utf8_len(lead));
  }
  return w;
}

bool inside_box(const Rect& r, double x, double y) {
  return r.w > 0 && r.h > 0 && x >= r.x && x < r.right() && y >= r.y && y < r.bottom();
}

std::string clip_ui_text(Painter& p, const std::string& text, double max_w) {
  if (max_w <= 8.0 || text.empty()) return {};
  if (p.text_width(text) <= max_w) return text;
  if (p.text_width("…") >= max_w) return "…";
  size_t pos = 0;
  std::string out;
  while (pos < text.size()) {
    const size_t next = core::utf8_next(text, pos);
    if (p.text_width(text.substr(0, next) + "…") > max_w) break;
    out = text.substr(0, next);
    pos = next;
  }
  return out + "…";
}

}  // namespace

void ContextMenu::open(double x, double y, std::vector<Item> items) {
  if (items.empty()) return;
  items_ = std::move(items);
  hot_ = -1;
  for (size_t i = 0; i < items_.size(); ++i) {
    if (!items_[i].separator && items_[i].run) {
      hot_ = static_cast<int>(i);
      break;
    }
  }
  first_ = 0;
  active_ = true;
  const Rect b = box();
  // 贴边时往回收；内容超过可用高度时由滚动视口承接。
  x_ = std::clamp(x, area_.x, std::max(area_.x, area_.right() - b.w));
  y_ = std::clamp(y, area_.y, std::max(area_.y, area_.bottom() - b.h));
  ensure_hot_visible();
}

void ContextMenu::close() {
  active_ = false;
  items_.clear();
  hot_ = -1;
  first_ = 0;
}

void ContextMenu::scroll(double rows) {
  if (!active_ || max_first() <= 0) return;
  const int step = rows > 0 ? 3 : (rows < 0 ? -3 : 0);
  first_ = std::clamp(first_ + step, 0, max_first());
}

bool ContextMenu::hit(double x, double y) const {
  if (!active_) return false;
  const Rect b = box();
  return x >= b.x && x <= b.right() && y >= b.y && y <= b.bottom();
}

void ContextMenu::ensure_hot_visible() {
  if (hot_ < 0) return;
  if (hot_ < first_) first_ = hot_;
  while (first_ < hot_ && hot_ >= last_visible(first_)) ++first_;
  first_ = std::clamp(first_, 0, max_first());
}

void ContextMenu::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

int ContextMenu::last_visible(int start) const {
  const int count = static_cast<int>(items_.size());
  if (area_.h <= 0) return count;  // 未注入窗口区域时保留原来的无界行为。
  const double avail = std::max(0.0, area_.h - kPadY * 2);
  const int first = std::clamp(start, 0, std::max(0, count - 1));
  double used = 0;
  int i = first;
  for (; i < count; ++i) {
    const double ih = item_h(items_[static_cast<size_t>(i)]);
    if (i > first && used + ih > avail) break;
    if (ih > avail && i == first) break;
    used += ih;
  }
  return i;
}

int ContextMenu::max_first() const {
  const int count = static_cast<int>(items_.size());
  if (area_.h <= 0 || count == 0) return 0;
  const double avail = std::max(0.0, area_.h - kPadY * 2);
  double sum = 0;
  int first = count;
  while (first > 0) {
    const double ih = item_h(items_[static_cast<size_t>(first - 1)]);
    if (sum + ih > avail && first < count) break;
    sum += ih;
    --first;
  }
  return first;
}

Rect ContextMenu::box() const {
  double w = 0;
  for (const Item& it : items_) {
    if (it.separator) continue;
    double row_w = run_width(it.label, adv_, adv_wide_);
    if (!it.shortcut.empty()) row_w += 32.0 + run_width(it.shortcut, adv_, adv_wide_);
    w = std::max(w, row_w);
  }
  w = std::max(220.0, w + kPadX * 2 + 20.0);
  if (area_.w > 0) w = std::min(w, area_.w);
  const int first = std::clamp(first_, 0, max_first());
  const int end = last_visible(first);
  double h = kPadY * 2;
  for (int i = first; i < end; ++i) h += item_h(items_[static_cast<size_t>(i)]);
  if (area_.h > 0 && h > area_.h) h = area_.h;
  return {x_, y_, w, h};
}

int ContextMenu::row_at(double x, double y) const {
  const Rect b = box();
  if (x < b.x || x > b.right() || y < b.y + kPadY || y > b.bottom() - kPadY) return -1;
  const int first = std::clamp(first_, 0, max_first());
  const int end = last_visible(first);
  double cur = b.y + kPadY;
  for (int i = first; i < end; ++i) {
    const double ih = item_h(items_[static_cast<size_t>(i)]);
    if (y >= cur && y < cur + ih) return i;
    cur += ih;
  }
  return -1;
}

void ContextMenu::draw(Painter& p, const Theme& t) {
  if (!active_) return;
  UiFontScope ui_font(p);
  const Rect b = box();
  first_ = std::clamp(first_, 0, max_first());
  p.save();
  draw_soft_shadow(p, b, 9);
  p.fill_rounded(b, 9, t.elevated);
  p.frame_rounded(b, 9, t.border, 1);
  p.clip(b);
  const int end = last_visible(first_);
  double y = b.y + kPadY;
  for (int i = first_; i < end; ++i) {
    const Item& item = items_[static_cast<size_t>(i)];
    const double ih = item_h(item);
    if (item.separator) {
      p.fill({b.x + 12.0, y + ih / 2.0, b.w - 24.0, 1.0}, t.hairline);
      y += ih;
      continue;
    }
    if (i == hot_) p.fill_rounded({b.x + 6, y + 1, b.w - 12, ih - 2}, 6, ui_active_row(t));
    const double base = y + (ih - lh_) / 2.0 + asc_;
    double max_lbl = b.w - kPadX * 2;
    if (!item.shortcut.empty()) {
      const double sw = p.text_width(item.shortcut);
      p.text(b.right() - kPadX - sw, base, item.shortcut, t.text_tertiary);
      max_lbl = std::max(24.0, max_lbl - sw - 24.0);
    }
    p.save();
    p.clip({b.x + kPadX, y, max_lbl, ih});
    p.text(b.x + kPadX, base, item.label, i == hot_ ? t.text_primary : t.text_secondary);
    p.restore();
    y += ih;
  }
  if (max_first() > 0) {
    const double track_h = std::max(1.0, b.h - 12);
    const int shown = std::max(1, last_visible(first_) - first_);
    const double thumb_h =
        std::min(track_h, std::max(18.0, track_h * shown / static_cast<double>(items_.size())));
    const double fraction = static_cast<double>(first_) / max_first();
    p.fill_rounded({b.right() - 5, b.y + 6, 3, track_h}, 1.5, t.text_tertiary.with_alpha(0.10));
    p.fill_rounded({b.right() - 5, b.y + 6 + (track_h - thumb_h) * fraction, 3, thumb_h}, 1.5,
                   t.text_tertiary.with_alpha(0.5));
  }
  p.restore();
}

bool ContextMenu::mouse_down(double x, double y) {
  if (!active_) return false;
  const int i = row_at(x, y);
  if (i >= 0 && (items_[static_cast<size_t>(i)].separator || !items_[static_cast<size_t>(i)].run))
    return true;  // 分隔线不是命令，误点不应把菜单关掉。
  // 回调里可能再开一个菜单（删除确认），所以先把状态收干净再回调
  std::function<void()> run = i >= 0 ? items_[static_cast<size_t>(i)].run : nullptr;
  close();
  if (run) run();
  return true;
}

void ContextMenu::mouse_move(double x, double y) {
  if (!active_) return;
  const int i = row_at(x, y);
  hot_ = i >= 0 && !items_[static_cast<size_t>(i)].separator && items_[static_cast<size_t>(i)].run
             ? i
             : -1;
}

bool ContextMenu::key(const KeyEvent& ev) {
  if (!active_) return false;
  if (ev.key == Key::Escape) {
    close();
    return true;
  }
  if (ev.key == Key::Up || ev.key == Key::Down) {
    const int step = ev.key == Key::Down ? 1 : -1;
    const int n = static_cast<int>(items_.size());
    int i = hot_;
    // 与主菜单一致：循环导航，并跳过分隔线和不可执行条目。
    for (int count = 0; count < n; ++count) {
      i = (i + step + n) % n;
      if (!items_[static_cast<size_t>(i)].separator && items_[static_cast<size_t>(i)].run) {
        hot_ = i;
        break;
      }
    }
    ensure_hot_visible();
    return true;
  }
  if (ev.key == Key::Enter) {
    const int i = hot_;
    if (i < 0 || items_[static_cast<size_t>(i)].separator || !items_[static_cast<size_t>(i)].run)
      return true;
    std::function<void()> run = items_[static_cast<size_t>(i)].run;
    close();
    run();
    return true;
  }
  return true;
}

void Prompt::open(std::string title, std::string value, std::function<void(const std::string&)> submit) {
  title_ = std::move(title);
  value_ = std::move(value);
  submit_ = std::move(submit);
  cancel_ = nullptr;
  active_ = true;
  auth_mode_ = false;
  confirm_mode_ = false;
  masked_ = false;
  allow_empty_ = false;
  dragging_ = false;
  hot_btn_ = 0;
  cursor_ = value_.size();
  anchor_ = value_.empty() ? cursor_ : 0;  // 重命名时保留原文本，但首次输入可整体替换。
  scroll_x_ = 0;
}

void Prompt::open_auth(std::string title, bool masked,
                       std::function<void(const std::string&)> submit,
                       std::function<void()> cancel) {
  title_ = std::move(title);
  value_.clear();
  submit_ = std::move(submit);
  cancel_ = std::move(cancel);
  active_ = true;
  auth_mode_ = true;
  confirm_mode_ = false;
  masked_ = masked;
  allow_empty_ = true;
  dragging_ = false;
  hot_btn_ = 0;
  cursor_ = 0;
  anchor_ = 0;
  scroll_x_ = 0;
}

void Prompt::open_confirm(std::string title, std::string message, std::vector<Choice> choices,
                          int cancel_index) {
  title_ = std::move(title);
  message_ = std::move(message);
  choices_ = std::move(choices);
  value_.clear();
  submit_ = nullptr;
  cancel_ = nullptr;
  active_ = true;
  auth_mode_ = false;
  confirm_mode_ = true;
  masked_ = false;
  allow_empty_ = false;
  dragging_ = false;
  hot_btn_ = 0;
  cursor_ = 0;
  anchor_ = 0;
  scroll_x_ = 0;
  cancel_choice_ = std::clamp(cancel_index, 0, std::max(0, static_cast<int>(choices_.size()) - 1));
  hot_choice_ = cancel_choice_;
  for (size_t i = 0; i < choices_.size(); ++i)
    if (choices_[i].primary) hot_choice_ = static_cast<int>(i);
}

void Prompt::close() {
  active_ = false;
  auth_mode_ = false;
  confirm_mode_ = false;
  title_.clear();
  message_.clear();
  choices_.clear();
  hot_choice_ = 0;
  cancel_choice_ = 0;
  value_.clear();
  submit_ = nullptr;
  cancel_ = nullptr;
  masked_ = false;
  allow_empty_ = false;
  dragging_ = false;
  hot_btn_ = 0;
  cursor_ = 0;
  anchor_ = 0;
  scroll_x_ = 0;
}

void Prompt::run_choice(int index) {
  if (index < 0 || index >= static_cast<int>(choices_.size())) return;
  std::vector<Choice> choices = std::move(choices_);
  close();
  if (choices[static_cast<size_t>(index)].run) choices[static_cast<size_t>(index)].run();
}

void Prompt::submit_and_close() {
  const std::string v = value_;
  const bool allow_empty = allow_empty_;
  std::function<void(const std::string&)> submit = submit_;
  std::function<void()> cancel = cancel_;
  close();
  if (submit && (allow_empty || !v.empty()))
    submit(v);
  else if (cancel)
    cancel();
}

void Prompt::cancel_and_close() {
  std::function<void()> cancel = cancel_;
  close();
  if (cancel) cancel();
}

std::string Prompt::display_text(size_t max_bytes) const {
  const size_t limit = std::min(max_bytes, value_.size());
  if (!masked_) return value_.substr(0, limit);
  std::string out;
  for (size_t pos = 0; pos < limit; pos = core::next_codepoint(value_, pos)) out += "•";
  return out;
}

std::string Prompt::auth_headline() const {
  std::string low;
  low.reserve(title_.size());
  for (unsigned char c : title_) low.push_back(static_cast<char>(std::tolower(c)));
  if (low.find("passphrase") != std::string::npos) {
    const size_t q1 = title_.find('\'');
    const size_t q2 = q1 != std::string::npos ? title_.find('\'', q1 + 1) : std::string::npos;
    if (q1 != std::string::npos && q2 != std::string::npos && q2 > q1 + 1) {
      const std::string full_key = title_.substr(q1 + 1, q2 - q1 - 1);
      const size_t slash = full_key.find_last_of("/\\");
      const std::string base = slash == std::string::npos ? full_key : full_key.substr(slash + 1);
      return "输入私钥口令：" + base;
    }
    return "输入 SSH 私钥口令";
  }
  if (low.find("yes/no") != std::string::npos || low.find("fingerprint") != std::string::npos) {
    return "确认远端主机密钥指纹";
  }
  if (low.find("password") != std::string::npos) return "输入远端服务器密码";
  if (low.find("verification") != std::string::npos || low.find("otp") != std::string::npos) {
    return "输入二次验证码";
  }
  return "SSH 身份验证";
}

void Prompt::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

Rect Prompt::box() const {
  if (confirm_mode_) {
    const double w = std::min(480.0, std::max(300.0, area_.w - 80.0));
    const double pad = 20.0;
    const double title_h = lh_ + 12.0;
    const auto lines = confirm_lines();
    const double msg_h = std::max<size_t>(1, lines.size()) * (lh_ + 4.0);
    const double btn_h = std::max(30.0, lh_ + 10.0);
    const double total_h = pad + title_h + msg_h + 16.0 + btn_h + pad;
    const double x = area_.x + (area_.w - w) / 2.0;
    const double y = area_.y + std::max(48.0, (area_.h - total_h) / 2.0);
    return {x, y, w, total_h};
  }
  if (auth_mode_) {
    const double w = std::min(500.0, std::max(300.0, area_.w - 80.0));
    const double pad = 20.0;
    const double head_h = lh_ + 8.0;
    const double sub_h = lh_ + 8.0;
    const double in_h = std::max(34.0, lh_ + 14.0);
    const double btn_h = std::max(28.0, lh_ + 8.0);
    const double total_h = pad + head_h + sub_h + 6.0 + in_h + 14.0 + btn_h + pad;
    const double top = area_.y + std::clamp(area_.h * 0.16, 48.0, 120.0);
    return {area_.x + (area_.w - w) / 2.0, top, w, total_h};
  }
  if (lh_ <= 21.0) {
    const double w = std::min(520.0, std::max(240.0, area_.w - 120));
    return {area_.x + (area_.w - w) / 2, area_.y + 110, w, 78};
  }
  const double w = std::min(std::round(lh_ * 24.0), std::max(280.0, area_.w - 120));
  const double title_h = std::round(lh_ + 14.0);
  const double in_h = std::round(lh_ + 12.0);
  return {area_.x + (area_.w - w) / 2, area_.y + 110, w, title_h + in_h + 14.0};
}

Rect Prompt::input_box() const {
  if (confirm_mode_) return {};
  const Rect b = box();
  if (auth_mode_) {
    const double pad = 20.0;
    const double head_h = lh_ + 8.0;
    const double sub_h = lh_ + 8.0;
    const double in_h = std::max(34.0, lh_ + 14.0);
    return {b.x + pad, b.y + pad + head_h + sub_h + 6.0, b.w - pad * 2.0, in_h};
  }
  if (lh_ <= 21.0) return {b.x + 16, b.y + 38, b.w - 32, 30};
  const double title_h = std::round(lh_ + 14.0);
  const double in_h = std::round(lh_ + 12.0);
  return {b.x + 16, b.y + title_h, b.w - 32, in_h};
}

Rect Prompt::ok_btn_box() const {
  if (!auth_mode_) return {};
  const Rect b = box();
  const double pad = 20.0;
  const double btn_h = std::max(28.0, lh_ + 8.0);
  const double btn_w = std::max(84.0, lh_ * 4.2);
  return {b.right() - pad - btn_w, b.bottom() - pad - btn_h, btn_w, btn_h};
}

Rect Prompt::cancel_btn_box() const {
  if (!auth_mode_) return {};
  const Rect ok = ok_btn_box();
  return {ok.x - 10.0 - ok.w, ok.y, ok.w, ok.h};
}

std::vector<std::string> Prompt::confirm_lines() const {
  const double w = std::min(480.0, std::max(300.0, area_.w - 80.0));
  const double max_w = std::max(80.0, w - 40.0);
  std::vector<std::string> out;
  std::string cur;
  auto flush = [&] {
    out.push_back(cur);
    cur.clear();
  };
  for (size_t pos = 0; pos < message_.size();) {
    if (message_[pos] == '\n') {
      flush();
      ++pos;
      continue;
    }
    const size_t next = core::next_codepoint(message_, pos);
    const std::string token = message_.substr(pos, next - pos);
    if (!cur.empty() && run_width(cur + token, adv_, adv_wide_) > max_w) flush();
    cur += token;
    pos = next;
  }
  if (!cur.empty() || out.empty()) out.push_back(cur);
  return out;
}

std::vector<Rect> Prompt::confirm_button_boxes() const {
  std::vector<Rect> boxes(choices_.size());
  const Rect b = box();
  const double pad = 20.0;
  const double btn_h = std::max(30.0, lh_ + 10.0);
  const double y = b.bottom() - pad - btn_h;
  double x = b.right() - pad;
  for (size_t i = choices_.size(); i-- > 0;) {
    const double bw =
        std::max(88.0, run_width(choices_[i].label, adv_, adv_wide_) + 28.0);
    x -= bw;
    boxes[i] = Rect{x, y, bw, btn_h};
    x -= 10.0;
  }
  return boxes;
}

bool Prompt::hit(double x, double y) const {
  if (!active_) return false;
  const Rect b = box();
  return x >= b.x && x <= b.right() && y >= b.y && y <= b.bottom();
}

bool Prompt::hit_input(double x, double y) const {
  if (!active_) return false;
  if (confirm_mode_) return false;
  return inside_box(input_box(), x, y);
}

size_t Prompt::offset_at(double x) const {
  const Rect input = input_box();
  const double target = x - (input.x + 10 - scroll_x_);
  double pen = 0;
  size_t pos = 0;
  while (pos < value_.size()) {
    const size_t next = core::next_codepoint(value_, pos);
    const double width =
        masked_ ? adv_ : run_width(std::string_view(value_).substr(pos, next - pos), adv_, adv_wide_);
    if (target < pen + width / 2) return pos;
    pen += width;
    pos = next;
  }
  return value_.size();
}

void Prompt::mouse_down(double x, double y, bool shift) {
  if (!active_) return;
  if (confirm_mode_) {
    const auto boxes = confirm_button_boxes();
    for (size_t i = 0; i < boxes.size(); ++i) {
      if (inside_box(boxes[i], x, y)) {
        run_choice(static_cast<int>(i));
        return;
      }
    }
    return;
  }
  if (auth_mode_) {
    if (inside_box(ok_btn_box(), x, y)) {
      submit_and_close();
      return;
    }
    if (inside_box(cancel_btn_box(), x, y)) {
      cancel_and_close();
      return;
    }
    // SSH 认证弹窗不因点外部误关闭，防止失手打断认证流程
    const Rect input = input_box();
    if (!inside_box(input, x, y)) return;
    move_cursor(offset_at(x), shift);
    dragging_ = true;
    return;
  }
  if (!hit(x, y)) {
    cancel_and_close();
    return;
  }
  const Rect input = input_box();
  if (x < input.x || x > input.right() || y < input.y || y > input.bottom()) return;
  move_cursor(offset_at(x), shift);
  dragging_ = true;
}

void Prompt::mouse_move(double x, double y) {
  if (!active_) return;
  if (confirm_mode_) {
    const auto boxes = confirm_button_boxes();
    for (size_t i = 0; i < boxes.size(); ++i) {
      if (inside_box(boxes[i], x, y)) {
        hot_choice_ = static_cast<int>(i);
        break;
      }
    }
    return;
  }
  if (auth_mode_) {
    if (inside_box(ok_btn_box(), x, y)) hot_btn_ = 1;
    else if (inside_box(cancel_btn_box(), x, y)) hot_btn_ = 2;
    else hot_btn_ = 0;
  }
  if (dragging_) move_cursor(offset_at(x), true);
}

void Prompt::mouse_up() { dragging_ = false; }

bool Prompt::caret_view_rect(double& x, double& y, double& h) const {
  if (!active_ || confirm_mode_) return false;
  const Rect input = input_box();
  const double caret = run_width(display_text(cursor_), adv_, adv_wide_);
  const double view_w = std::max(1.0, input.w - 20);
  // IME 可能先于下一帧查询位置，因此用局部滚动值计算，不等 draw() 更新状态。
  double scroll_x = scroll_x_;
  if (caret < scroll_x) scroll_x = caret;
  if (caret > scroll_x + view_w - 2) scroll_x = caret - view_w + 2;
  const double max_scroll = std::max(0.0, run_width(display_text(), adv_, adv_wide_) - view_w + 2);
  scroll_x = std::clamp(scroll_x, 0.0, max_scroll);
  x = input.x + 10 - scroll_x + caret + 1;
  y = input.y + 4;
  h = input.h - 8;
  return true;
}

void Prompt::selection_range(size_t& begin, size_t& end) const {
  begin = std::min(anchor_, cursor_);
  end = std::max(anchor_, cursor_);
}

std::string Prompt::selected_text() const {
  size_t begin = 0;
  size_t end = 0;
  selection_range(begin, end);
  return value_.substr(begin, end - begin);
}

void Prompt::replace_selection(std::string_view text) {
  size_t begin = 0;
  size_t end = 0;
  selection_range(begin, end);
  value_.replace(begin, end - begin, text);
  cursor_ = begin + text.size();
  anchor_ = cursor_;
}

void Prompt::move_cursor(size_t pos, bool selecting) {
  cursor_ = std::min(pos, value_.size());
  if (!selecting) anchor_ = cursor_;
}

void Prompt::draw(Painter& p, const Theme& t) {
  if (!active_) return;
  const Rect b = box();
  p.save();
  draw_soft_shadow(p, b, 10.0);
  p.fill_rounded(b, 10.0, t.elevated);
  p.frame_rounded(b, 10.0, t.border, 1.0);

  if (confirm_mode_) {
    UiFontScope ui_font(p);
    const double pad = 20.0;
    p.text(b.x + pad, b.y + pad + asc_, clip_ui_text(p, title_, b.w - pad * 2.0),
           t.text_primary);
    const auto lines = confirm_lines();
    double y = b.y + pad + lh_ + 12.0;
    for (const std::string& line : lines) {
      p.text(b.x + pad, y + asc_, line, t.text_secondary);
      y += lh_ + 4.0;
    }
    const auto boxes = confirm_button_boxes();
    for (size_t i = 0; i < boxes.size() && i < choices_.size(); ++i) {
      const Rect& r = boxes[i];
      const bool hot = static_cast<int>(i) == hot_choice_;
      if (choices_[i].primary) {
        const Color base = choices_[i].danger ? t.syntax_error : t.accent;
        p.fill_rounded(r, 6.0, hot ? base : base.with_alpha(0.86));
        p.text(r.x + (r.w - p.text_width(choices_[i].label)) / 2.0,
               r.y + (r.h - lh_) / 2.0 + asc_, choices_[i].label, Color::hex(0xFFFFFF));
      } else {
        p.fill_rounded(r, 6.0, hot ? ui_hover(t) : t.panel);
        p.frame_rounded(r, 6.0, t.border, 1.0);
        p.text(r.x + (r.w - p.text_width(choices_[i].label)) / 2.0,
               r.y + (r.h - lh_) / 2.0 + asc_, choices_[i].label,
               hot ? t.text_primary : t.text_secondary);
      }
    }
    p.restore();
    return;
  }

  if (auth_mode_) {
    UiFontScope ui_font(p);
    const double pad = 20.0;
    const std::string badge = "SSH";
    const double badge_w = p.text_width(badge) + 14.0;
    const double badge_h = lh_ + 2.0;
    const Rect badge_r{b.x + pad, b.y + pad, badge_w, badge_h};
    p.fill_rounded(badge_r, 5.0, t.accent.with_alpha(0.16));
    p.text(badge_r.x + 7.0, badge_r.y + (badge_h - lh_) / 2.0 + asc_, badge, t.accent);

    const std::string head = auth_headline();
    const double head_x = badge_r.right() + 10.0;
    p.text(head_x, badge_r.y + (badge_h - lh_) / 2.0 + asc_,
           clip_ui_text(p, head, std::max(40.0, b.right() - pad - head_x)), t.text_primary);

    const double sub_y = b.y + pad + lh_ + 10.0;
    {
      UiCompactScope compact(p);
      p.text(b.x + pad, sub_y + p.compact_ascent(),
             clip_ui_text(p, title_, b.w - pad * 2.0), t.text_tertiary);
    }
  } else {
    UiFontScope ui_font(p);
    const std::string hint = "Enter 确认 · Esc 取消";
    const double hint_w = p.text_width(hint);
    const double title_avail = std::max(40.0, b.w - 36.0 - hint_w - 12.0);
    p.text(b.x + 16.0, b.y + 10.0 + asc_, clip_ui_text(p, title_, title_avail),
           t.text_primary);
    {
      UiCompactScope compact(p);
      p.text(b.right() - 16.0 - p.text_width(hint), b.y + 12.0 + p.compact_ascent(), hint,
             t.text_tertiary);
    }
  }

  const Rect input = input_box();
  p.fill_rounded(input, 7.0, t.window);
  p.frame_rounded(input, 7.0, t.accent, 1.5);
  p.save();
  p.clip({input.x + 6, input.y, input.w - 12, input.h});

  const std::string shown = display_text();
  const auto width_to = [&](size_t pos) {
    return run_width(display_text(pos), adv_, adv_wide_);
  };
  const double view_w = std::max(1.0, input.w - 20);
  const double caret_offset = width_to(cursor_);
  if (caret_offset < scroll_x_) scroll_x_ = caret_offset;
  if (caret_offset > scroll_x_ + view_w - 2) scroll_x_ = caret_offset - view_w + 2;
  const double max_scroll = std::max(0.0, run_width(shown, adv_, adv_wide_) - view_w + 2);
  scroll_x_ = std::clamp(scroll_x_, 0.0, max_scroll);
  const double text_x = input.x + 10 - scroll_x_;

  if (value_.empty()) {
    UiFontScope ui_font(p);
    const std::string ph =
        auth_mode_ ? (masked_ ? "请输入密钥口令 / 密码…" : "输入 yes 或 no…") : "输入内容…";
    p.text(input.x + 10.0, input.y + (input.h - lh_) / 2.0 + asc_, ph, t.text_tertiary);
  }
  if (has_selection()) {
    size_t begin = 0;
    size_t end = 0;
    selection_range(begin, end);
    const double selection_x = text_x + width_to(begin);
    p.fill({selection_x, input.y + 4, width_to(end) - width_to(begin), input.h - 8},
           t.accent.with_alpha(0.35));
  }
  if (!shown.empty()) {
    p.text(text_x, input.y + (input.h - lh_) / 2 + asc_, shown, t.text_primary);
  }
  p.fill({text_x + caret_offset + 1, input.y + 6, 1.5, input.h - 12}, t.accent);
  p.restore();

  if (auth_mode_) {
    UiFontScope ui_font(p);
    const Rect ok_r = ok_btn_box();
    const Rect can_r = cancel_btn_box();
    p.fill_rounded(can_r, 6.0, hot_btn_ == 2 ? ui_hover(t) : t.panel);
    p.frame_rounded(can_r, 6.0, t.border, 1.0);
    const std::string clbl = "取消";
    p.text(can_r.x + (can_r.w - p.text_width(clbl)) / 2.0,
           can_r.y + (can_r.h - lh_) / 2.0 + asc_, clbl,
           hot_btn_ == 2 ? t.text_primary : t.text_secondary);

    p.fill_rounded(ok_r, 6.0, hot_btn_ == 1 ? t.accent.with_alpha(0.88) : t.accent);
    const std::string olbl = "确认";
    p.text(ok_r.x + (ok_r.w - p.text_width(olbl)) / 2.0,
           ok_r.y + (ok_r.h - lh_) / 2.0 + asc_, olbl, Color::hex(0xFFFFFF));
  }
  p.restore();
}

void Prompt::text(std::string_view s) {
  if (active_ && !confirm_mode_) replace_selection(s);
}

bool Prompt::key(const KeyEvent& ev) {
  if (!active_) return false;
  if (confirm_mode_) {
    if (ev.key == Key::Escape) {
      run_choice(cancel_choice_);
      return true;
    }
    if (ev.key == Key::Enter) {
      run_choice(hot_choice_);
      return true;
    }
    const int n = static_cast<int>(choices_.size());
    if (n > 0 && (ev.key == Key::Left || ev.key == Key::Up ||
                  ev.key == Key::Right || ev.key == Key::Down || ev.key == Key::Tab)) {
      const int delta =
          (ev.key == Key::Left || ev.key == Key::Up || (ev.key == Key::Tab && ev.shift)) ? -1 : 1;
      hot_choice_ = (hot_choice_ + delta + n) % n;
    }
    return true;
  }
  if (ev.key == Key::Escape) {
    cancel_and_close();
    return true;
  }
  if (ev.ctrl && !ev.alt) {
    const char code = ev.code >= 'A' && ev.code <= 'Z' ? ev.code - 'A' + 'a' : ev.code;
    if (code == 'a') {
      anchor_ = 0;
      cursor_ = value_.size();
      return true;
    }
    if ((code == 'c' || code == 'x') && clipboard_ && has_selection() && !masked_) {
      clipboard_->set(selected_text());
      if (code == 'x') replace_selection("");
      return true;
    }
    if (code == 'v' && clipboard_) {
      const std::string pasted = clipboard_->get();
      std::string clean;
      clean.reserve(pasted.size());
      for (size_t i = 0; i < pasted.size(); ++i) {
        if (pasted[i] == '\r' || pasted[i] == '\n') {
          if (pasted[i] == '\r' && i + 1 < pasted.size() && pasted[i + 1] == '\n') ++i;
          clean.push_back(' ');  // 单行输入框不能把多行剪贴板内容原样带进文件名。
        } else {
          clean.push_back(pasted[i]);
        }
      }
      if (!clean.empty()) replace_selection(clean);
      return true;
    }
  }
  if (ev.key == Key::Left || ev.key == Key::Right) {
    size_t begin = 0;
    size_t end = 0;
    selection_range(begin, end);
    if (has_selection() && !ev.shift) {
      move_cursor(ev.key == Key::Left ? begin : end, false);
    } else {
      const size_t pos = ev.key == Key::Left ? core::prev_codepoint(value_, cursor_)
                                             : core::next_codepoint(value_, cursor_);
      move_cursor(pos, ev.shift);
    }
    return true;
  }
  if (ev.key == Key::Home || ev.key == Key::End) {
    move_cursor(ev.key == Key::Home ? 0 : value_.size(), ev.shift);
    return true;
  }
  if (ev.key == Key::Backspace || ev.key == Key::Delete) {
    if (has_selection()) {
      replace_selection("");
    } else if (ev.key == Key::Backspace && cursor_ > 0) {
      const size_t begin = core::prev_codepoint(value_, cursor_);
      value_.erase(begin, cursor_ - begin);
      cursor_ = begin;
      anchor_ = begin;
    } else if (ev.key == Key::Delete && cursor_ < value_.size()) {
      value_.erase(cursor_, core::next_codepoint(value_, cursor_) - cursor_);
    }
    return true;
  }
  if (ev.key == Key::Enter) {
    submit_and_close();
    return true;
  }
  return true;
}

}  // namespace ui
