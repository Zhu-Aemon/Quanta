// 轻量 UI 状态自测：右键菜单键盘/鼠标行为和输入框 UTF-8 编辑。
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "core/file.h"
#include "core/json.h"
#include "core/vfs.h"
#include "ui/clipboard.h"
#include "ui/diff_peek.h"
#include "ui/diff_view.h"
#include "ui/editor_view.h"
#include "ui/file_dialog.h"
#include "ui/find_bar.h"
#include "ui/git_log_view.h"
#include "ui/image_browser.h"
#include "ui/md_preview.h"
#include "ui/menu_bar.h"
#include "ui/outline.h"
#include "ui/output_panel.h"
#include "ui/picker.h"
#include "ui/popup.h"
#include "ui/problems.h"
#include "ui/ref_popup.h"
#include "ui/rebase_view.h"
#include "ui/remote_panel.h"
#include "ui/scm.h"
#include "ui/search_view.h"
#include "ui/settings.h"
#include "ui/sidebar.h"
#include "ui/terminal.h"

namespace {

int g_failed = 0;

void check(bool ok, const char* what) {
  std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
  if (!ok) ++g_failed;
}

ui::KeyEvent key(ui::Key value, bool ctrl = false, bool shift = false) {
  ui::KeyEvent ev;
  ev.key = value;
  ev.ctrl = ctrl;
  ev.shift = shift;
  return ev;
}

class RecordingPainter : public ui::Painter {
 public:
  int width() const override { return 800; }
  int height() const override { return 600; }
  double pixel_scale() const override { return dpr; }
  void save() override {}
  void restore() override {}
  void clip(ui::Rect r) override { clips.push_back(r); }
  void fill(ui::Rect r, ui::Color c) override {
    fills.push_back(r);
    fill_colors.push_back(c);
  }
  void fill_powerline(ui::Rect r, char32_t cp, ui::Color c) override {
    powerlines.push_back({r, cp, c});
  }
  void frame(ui::Rect r, ui::Color, double) override { frames.push_back(r); }
  void image(ui::Rect, const unsigned char*, int, int) override {}
  void text(double x, double y, std::string_view text, ui::Color color) override {
    texts.emplace_back(text);
    text_colors.push_back(color);
    text_xs.push_back(x);
    text_ys.push_back(y);
  }
  double text_width(std::string_view text) const override {
    return static_cast<double>(text.size()) * 8;
  }
  void icon(double, double, std::string_view, double, ui::Color) override {}
  double icon_width(std::string_view, double size) const override { return size; }
  double advance() const override { return 8; }
  double line_height() const override { return 20; }
  double ascent() const override { return 14; }

  struct PowerlineCall {
    ui::Rect r;
    char32_t cp;
    ui::Color c;
  };
  double dpr = 1.0;
  std::vector<ui::Rect> fills;
  std::vector<ui::Color> fill_colors;
  std::vector<PowerlineCall> powerlines;
  std::vector<ui::Rect> frames;
  std::vector<ui::Rect> clips;
  std::vector<std::string> texts;
  std::vector<ui::Color> text_colors;
  std::vector<double> text_xs;
  std::vector<double> text_ys;
};

class MemoryClipboard : public ui::Clipboard {
 public:
  std::string get() override { return value; }
  void set(std::string_view text) override { value = text; }

  std::string value;
};

struct MenuFixture {
  ui::ContextMenu menu;
  int first = 0;
  int second = 0;

  MenuFixture() { menu.place({0, 0, 400, 400}); }

  std::vector<ui::ContextMenu::Item> items() {
    return {{"", nullptr, true},
            {"First", [this] { ++first; }},
            {"Separator", nullptr, true},
            {"Second", [this] { ++second; }}};
  }

  void open() { menu.open(10, 10, items()); }
};

void test_initial_selection_skips_separator() {
  MenuFixture f;
  f.open();
  f.menu.key(key(ui::Key::Enter));
  check(f.first == 1 && f.second == 0, "右键菜单初始选中首个可执行项");
  check(!f.menu.active(), "执行命令后关闭右键菜单");
}

void test_keyboard_navigation_wraps_and_skips() {
  MenuFixture down;
  down.open();
  down.menu.key(key(ui::Key::Down));
  down.menu.key(key(ui::Key::Enter));
  check(down.first == 0 && down.second == 1, "向下键跳过分隔线");

  MenuFixture up;
  up.open();
  up.menu.key(key(ui::Key::Up));
  up.menu.key(key(ui::Key::Enter));
  check(up.first == 0 && up.second == 1, "向上键从首项循环到末项");
}

void test_separator_mouse_click_is_inert() {
  MenuFixture f;
  f.open();
  f.menu.mouse_down(20, 20);  // 第一条分隔线
  check(f.menu.active() && f.first == 0 && f.second == 0, "点击分隔线不执行也不关闭菜单");
  f.menu.mouse_down(20, 32);  // First 所在行（kPadY=6 + sep=9）
  check(!f.menu.active() && f.first == 1, "点击实际命令仍正常执行");
}

void test_hover_separator_cannot_submit() {
  MenuFixture f;
  f.open();
  f.menu.mouse_move(20, 58);  // 第二条分隔线（kPadY=6 + sep=9 + row=29）
  f.menu.key(key(ui::Key::Enter));
  check(f.menu.active() && f.first == 0 && f.second == 0, "悬停分隔线时回车不会误执行");
  f.menu.key(key(ui::Key::Escape));
  check(!f.menu.active(), "Esc 关闭右键菜单");
}

void test_small_menu_scroll_and_selection() {
  ui::ContextMenu menu;
  menu.place({0, 0, 400, 100});
  std::vector<int> calls(6, 0);
  auto items = [&calls] {
    std::vector<ui::ContextMenu::Item> result;
    for (int i = 0; i < 6; ++i) {
      result.push_back({"Item " + std::to_string(i), [&calls, i] {
                          ++calls[static_cast<size_t>(i)];
                        }});
    }
    return result;
  };

  menu.open(10, 90, items());
  check(menu.hit(20, 23) && !menu.hit(20, 105), "小窗口右键菜单命中范围限制在可视区域");
  menu.scroll(1);
  menu.mouse_down(20, 23);
  check(calls[3] == 1, "滚轮滚动后点击命中正确的菜单项");

  menu.open(10, 90, items());
  for (int i = 0; i < 4; ++i) menu.key(key(ui::Key::Down));
  menu.mouse_down(20, 81);
  check(calls[4] == 1, "向下导航自动滚动并执行选中项");

  menu.open(10, 90, items());
  menu.key(key(ui::Key::Up));
  menu.mouse_down(20, 81);
  check(calls[5] == 1, "向上循环到末项后自动滚动到底部");
}

void test_menu_bar_navigation_and_scrolling() {
  ui::MenuBar menu;
  int first = 0;
  int last = 0;
  int other = 0;
  ui::Menu file{"File", {}};
  file.entries.push_back({"Disabled", "", {}, false, false});
  file.entries.push_back({"", "", {}, true});
  for (int i = 0; i < 5; ++i) {
    file.entries.push_back({"Item " + std::to_string(i), "", [&, i] {
                              if (i == 0) ++first;
                              if (i == 4) ++last;
                            }});
  }
  menu.add(std::move(file));
  menu.add({"Other", {{"Run other", "", [&] { ++other; }}}});
  RecordingPainter painter;
  menu.open_index(0);
  menu.draw(painter, ui::Theme{}, 800, 100);
  menu.mouse_down(20, 48);
  check(menu.open() && first == 0 && last == 0, "点击顶部菜单禁用项不执行也不关闭");
  menu.key(key(ui::Key::Escape));
  menu.draw(painter, ui::Theme{}, 800, 100);
  menu.mouse_down(20, 15);
  menu.key(key(ui::Key::Down));
  menu.key(key(ui::Key::Enter));
  check(first == 1 && !menu.open(), "顶部菜单跳过禁用项和分隔线执行首项");

  menu.open_index(0);
  menu.draw(painter, ui::Theme{}, 800, 100);
  menu.key(key(ui::Key::Up));
  menu.key(key(ui::Key::Enter));
  check(last == 1 && !menu.open(), "顶部菜单向上循环并自动滚到末项");

  menu.open_index(0);
  menu.draw(painter, ui::Theme{}, 800, 100);
  menu.scroll(1);
  menu.scroll(1);
  menu.draw(painter, ui::Theme{}, 800, 100);
  menu.mouse_down(20, 48);
  check(last == 2, "顶部菜单滚动后点击命中实际末项");

  menu.open_index(0);
  menu.draw(painter, ui::Theme{}, 800, 100);
  menu.mouse_move(90, 15);
  menu.draw(painter, ui::Theme{}, 800, 100);
  menu.mouse_down(80, 48);
  check(other == 1 && !menu.open(), "顶部菜单悬停切换后执行新菜单命令");
}

void test_menu_bar_headers_and_palette_only() {
  ui::MenuBar menu;
  int header_runs = 0;
  int normal_runs = 0;
  int palette_runs = 0;
  int second_runs = 0;
  ui::Menu file{"File", {}};
  file.entries.push_back({"Group", "", [&] { ++header_runs; }, false, true, true});
  file.entries.push_back({"Normal", "", [&] { ++normal_runs; }});
  file.entries.push_back({"Hidden", "", [&] { ++palette_runs; }, false, true, false, true});
  file.entries.push_back({"", "", {}, true});
  file.entries.push_back({"Second", "", [&] { ++second_runs; }});
  file.entries.push_back({"TailHidden", "", [&] { ++palette_runs; }, false, true, false, true});
  menu.add(std::move(file));

  ui::Theme theme{};
  theme.text_primary = ui::Color{1, 0, 0, 1};
  theme.text_tertiary = ui::Color{0, 0, 1, 1};

  RecordingPainter painter;
  menu.open_index(0);
  menu.draw(painter, theme, 800, 400);
  bool saw_header = false, saw_normal = false, saw_hidden = false, saw_second = false;
  bool header_tertiary = false, normal_primary = false;
  for (size_t i = 0; i < painter.texts.size(); ++i) {
    if (painter.texts[i] == "Group") {
      saw_header = true;
      header_tertiary = painter.text_colors[i].b == 1.0 && painter.text_colors[i].r == 0.0;
    }
    if (painter.texts[i] == "Normal") {
      saw_normal = true;
      normal_primary = painter.text_colors[i].r == 1.0 && painter.text_colors[i].b == 0.0;
    }
    if (painter.texts[i] == "Hidden" || painter.texts[i] == "TailHidden") saw_hidden = true;
    if (painter.texts[i] == "Second") saw_second = true;
  }
  check(saw_header && header_tertiary, "分组标题按下拉小号标题绘制并使用 tertiary 色");
  check(saw_normal && normal_primary && saw_second, "普通条目照常绘制");
  check(!saw_hidden, "palette_only 条目不出现在下拉里");

  // header(30) + normal(28) + separator(10) + second(28) + 上下内边距(16) = 112；
  // popup 从 y=32 开始到 y=144 结束；若 palette_only 占高度会拖到 y=172。
  check(menu.hit(20, 140) && !menu.hit(20, 150), "palette_only 不计入下拉内容高度");
  menu.mouse_down(20, 55);
  check(menu.open() && header_runs == 0, "点击分组标题不执行也不关闭菜单");
  menu.mouse_down(20, 120);
  check(!menu.open() && second_runs == 1 && palette_runs == 0,
        "palette_only 不占行，点击落到后续普通项");

  menu.open_index(0);
  menu.draw(painter, theme, 800, 400);
  menu.key(key(ui::Key::Down));
  menu.key(key(ui::Key::Enter));
  check(normal_runs == 1 && palette_runs == 0 && header_runs == 0 && !menu.open(),
        "键盘向下跳过 header 与 palette_only 执行首个普通项");

  menu.open_index(0);
  menu.draw(painter, theme, 800, 400);
  menu.key(key(ui::Key::Down));
  menu.key(key(ui::Key::Down));
  menu.key(key(ui::Key::Enter));
  check(second_runs == 2 && palette_runs == 0 && !menu.open(),
        "键盘向下跳过 palette_only 与分隔线选择下一普通项");

  menu.open_index(0);
  menu.draw(painter, theme, 800, 400);
  menu.key(key(ui::Key::Up));
  menu.key(key(ui::Key::Enter));
  check(second_runs == 3 && palette_runs == 0 && !menu.open(),
        "键盘向上循环跳过尾部 palette_only");
}

void test_prompt_utf8_backspace() {
  ui::Prompt prompt;
  std::string submitted;
  prompt.open("测试", "", [&](const std::string& value) { submitted = value; });
  prompt.text("A中B");
  prompt.key(key(ui::Key::Backspace));
  prompt.key(key(ui::Key::Enter));
  check(submitted == "A中", "输入框退格只删除一个完整 UTF-8 字符");

  prompt.open("测试", "old", [&](const std::string& value) { submitted = value; });
  prompt.text("新");
  prompt.key(key(ui::Key::Enter));
  check(submitted == "新", "带初始值打开时首次输入整体替换");
}

void test_prompt_cursor_and_delete() {
  ui::Prompt prompt;
  std::string submitted;
  prompt.open("测试", "", [&](const std::string& value) { submitted = value; });
  prompt.text("A中B");
  prompt.key(key(ui::Key::Left));
  prompt.text("X");
  prompt.key(key(ui::Key::Backspace));
  prompt.key(key(ui::Key::Delete));
  prompt.key(key(ui::Key::Enter));
  check(submitted == "A中", "光标可在 UTF-8 字符之间插入并向前删除");

  prompt.open("测试", "abc", [&](const std::string& value) { submitted = value; });
  prompt.key(key(ui::Key::Left));
  prompt.key(key(ui::Key::Delete));
  prompt.key(key(ui::Key::End));
  prompt.text("中");
  prompt.key(key(ui::Key::Home));
  prompt.text("A");
  prompt.key(key(ui::Key::Enter));
  check(submitted == "Abc中", "左键折叠全选且 Home/End 移动到首尾");

  prompt.open("测试", "abc", [&](const std::string& value) { submitted = value; });
  prompt.key(key(ui::Key::Right));
  prompt.key(key(ui::Key::Backspace));
  prompt.key(key(ui::Key::Enter));
  check(submitted == "ab", "右键把全选折叠到末尾而不删文本");
}

void test_prompt_selection_and_hit_testing() {
  ui::Prompt prompt;
  std::string submitted;
  prompt.place({0, 0, 800, 600});
  prompt.open("测试", "", [&](const std::string& value) { submitted = value; });
  prompt.text("A中BC");
  prompt.key(key(ui::Key::Home));
  prompt.key(key(ui::Key::Right, false, true));
  prompt.key(key(ui::Key::Right, false, true));
  prompt.text("X");
  prompt.key(key(ui::Key::Left, false, true));
  prompt.key(key(ui::Key::Backspace));
  prompt.key(key(ui::Key::Enter));
  check(submitted == "BC", "Shift 方向键选择完整 UTF-8 字符并替换");

  prompt.open("测试", "", [&](const std::string& value) { submitted = value; });
  prompt.text("abc中");
  prompt.key(key(ui::Key::Home, false, true));
  prompt.key(key(ui::Key::Delete));
  prompt.text("ok");
  check(prompt.hit(200, 150) && !prompt.hit(100, 150), "输入框浮层命中范围正确");
  prompt.key(key(ui::Key::Enter));
  check(submitted == "ok", "Shift+Home 选择到开头且 Delete 删除选区");

  prompt.open("测试", "", [&](const std::string& value) { submitted = value; });
  prompt.text("abc");
  prompt.key(key(ui::Key::Home));
  prompt.key(key(ui::Key::Right));
  ui::KeyEvent select_all = key(ui::Key::Unknown, true);
  select_all.code = 'a';
  prompt.key(select_all);
  prompt.key(key(ui::Key::Backspace));
  prompt.text("新");
  prompt.key(key(ui::Key::Enter));
  check(submitted == "新", "Ctrl+A 可从任意光标位置选择全部文本");
}

void test_prompt_draw_keeps_caret_visible() {
  ui::Prompt prompt;
  prompt.place({0, 0, 400, 300});
  prompt.open("测试", "", [](const std::string&) {});
  prompt.text(std::string(80, 'x'));
  double ime_x = 0;
  double ime_y = 0;
  double ime_h = 0;
  const bool has_ime_caret = prompt.caret_view_rect(ime_x, ime_y, ime_h);
  RecordingPainter painter;
  ui::Theme theme{};
  prompt.draw(painter, theme);
  check(has_ime_caret && ime_x == painter.fills.back().x && ime_h > 0,
        "IME 在重绘前也能取得一致的长文本光标位置");
  auto caret_visible = [&painter] {
    const ui::Rect caret = painter.fills.back();
    const ui::Rect clip = painter.clips.back();
    return caret.x >= clip.x && caret.right() <= clip.right();
  };
  check(caret_visible(), "长文本末尾光标自动滚动到可视区域");

  prompt.key(key(ui::Key::Home));
  prompt.draw(painter, theme);
  check(caret_visible(), "Home 后长文本光标回到可视区域开头");

  prompt.key(key(ui::Key::Right, false, true));
  prompt.draw(painter, theme);
  const ui::Rect selection = painter.fills[painter.fills.size() - 2];
  check(selection.w == 8 && selection.x >= painter.clips.back().x,
        "绘制选择区使用实际光标范围");
}

void test_prompt_mouse_position_and_drag() {
  ui::Prompt prompt;
  std::string submitted;
  prompt.place({0, 0, 800, 600});
  prompt.open("测试", "", [&](const std::string& value) { submitted = value; });
  prompt.text("A中BC");
  prompt.mouse_down(191, 160, false);
  prompt.text("X");
  prompt.key(key(ui::Key::Enter));
  check(submitted == "A中XBC", "鼠标按字形中点定位到 UTF-8 字符边界");

  prompt.open("测试", "", [&](const std::string& value) { submitted = value; });
  prompt.text("A中BC");
  prompt.mouse_down(166, 160, false);
  prompt.mouse_move(191, 160);
  prompt.mouse_up();
  prompt.text("X");
  prompt.mouse_move(206, 160);
  prompt.key(key(ui::Key::Backspace));
  prompt.key(key(ui::Key::Enter));
  check(submitted == "BC", "鼠标拖选可替换且释放后停止框选");

  prompt.open("测试", "abc", [&](const std::string& value) { submitted = value; });
  prompt.mouse_down(200, 120, false);
  check(prompt.active(), "点击输入框标题区域不会关闭浮层");
  prompt.mouse_down(10, 10, false);
  check(!prompt.active(), "点击输入框外部关闭浮层");
}

void test_prompt_clipboard_shortcuts() {
  ui::Prompt prompt;
  MemoryClipboard clipboard;
  prompt.set_clipboard(&clipboard);
  std::string submitted;
  auto chord = [](char code) {
    ui::KeyEvent ev = key(ui::Key::Unknown, true);
    ev.code = code;
    return ev;
  };
  auto select_prefix = [&] {
    prompt.key(key(ui::Key::Home));
    prompt.key(key(ui::Key::Right, false, true));
    prompt.key(key(ui::Key::Right, false, true));
  };

  prompt.open("测试", "", [&](const std::string& value) { submitted = value; });
  prompt.text("A中BC");
  select_prefix();
  prompt.key(chord('c'));
  prompt.key(key(ui::Key::Enter));
  check(clipboard.value == "A中" && submitted == "A中BC", "Ctrl+C 复制选区且不修改原文");

  prompt.open("测试", "", [&](const std::string& value) { submitted = value; });
  prompt.text("A中BC");
  select_prefix();
  prompt.key(chord('x'));
  prompt.key(key(ui::Key::Enter));
  check(clipboard.value == "A中" && submitted == "BC", "Ctrl+X 复制并删除选区");

  prompt.open("测试", "", [&](const std::string& value) { submitted = value; });
  prompt.key(chord('v'));
  prompt.key(key(ui::Key::Enter));
  check(submitted == "A中", "Ctrl+V 粘贴完整 UTF-8 文本");

  clipboard.value = "a\r\nb\nc";
  prompt.open("测试", "", [&](const std::string& value) { submitted = value; });
  prompt.key(chord('v'));
  prompt.key(key(ui::Key::Enter));
  check(submitted == "a b c", "单行输入框粘贴时归一化 CRLF 和换行");
}

void test_file_dialog_navigation_and_cancel() {
  namespace fs = std::filesystem;
  const fs::path root = fs::temp_directory_path() /
                        ("quanta-dialog-" + std::to_string(
                            std::chrono::steady_clock::now().time_since_epoch().count()));
  const fs::path folder = root / core::to_path("中文目录");
  const fs::path file = folder / core::to_path("中文文件.cpp");
  fs::create_directories(folder);
  std::ofstream(file) << "int main() {}\n";
  ui::FileDialog dialog;
  dialog.open(ui::FileMode::Open, root, "");
  RecordingPainter painter;
  dialog.draw(painter, ui::Theme{}, 800, 600);
  dialog.key(key(ui::Key::Down));
  dialog.key(key(ui::Key::Enter));
  dialog.key(key(ui::Key::Down));
  dialog.key(key(ui::Key::Enter));
  check(dialog.has_result() && fs::equivalent(dialog.take_result(), file),
        "回退文件选择器可进入中文目录并打开文件");

  dialog.open(ui::FileMode::Folder, root, "");
  dialog.draw(painter, ui::Theme{}, 800, 600);
  dialog.key(key(ui::Key::Down));
  dialog.key(key(ui::Key::Enter));
  check(dialog.has_result() && fs::equivalent(dialog.take_result(), folder),
        "回退文件夹选择器返回选中的中文目录");

  dialog.open(ui::FileMode::Open, root, "");
  dialog.key(key(ui::Key::Escape));
  check(!dialog.active() && !dialog.has_result(), "回退文件选择器取消不产生结果");

  dialog.open(ui::FileMode::Open, folder, "");
  ui::KeyEvent text;
  text.text = "missing.cpp";
  dialog.key(text);
  dialog.key(key(ui::Key::Enter));
  dialog.draw(painter, ui::Theme{}, 800, 600);
  check(std::any_of(painter.texts.begin(), painter.texts.end(), [](const std::string& value) {
          return value.find("不是文件") != std::string::npos;
        }),
        "不存在的文件会显示错误提示");
  ui::KeyEvent select_all;
  select_all.ctrl = true;
  select_all.code = 'a';
  dialog.key(select_all);
  text.text = "中文文件.cpp";
  dialog.key(text);
  painter.texts.clear();
  dialog.draw(painter, ui::Theme{}, 800, 600);
  check(std::none_of(painter.texts.begin(), painter.texts.end(), [](const std::string& value) {
          return value.find("不是文件") != std::string::npos;
        }),
        "修正文件名后清除过期错误提示");
  dialog.key(key(ui::Key::Enter));
  check(dialog.has_result() && fs::equivalent(dialog.take_result(), file),
        "清除错误后可正常打开修正后的文件");

  dialog.open(ui::FileMode::Open, folder, "中文文件.cpp");
  RecordingPainter small;
  dialog.draw(small, ui::Theme{}, 500, 300);
  const ui::Rect open_button = small.fills[small.fills.size() - 2];
  check(open_button.x >= 0 && open_button.right() <= 500 && open_button.bottom() <= 300,
        "小窗口文件选择器的打开按钮保持可见");
  if (open_button.x >= 0 && open_button.right() <= 500 && open_button.bottom() <= 300) {
    dialog.mouse_down(open_button.x + open_button.w / 2, open_button.y + open_button.h / 2);
    check(dialog.has_result() && fs::equivalent(dialog.take_result(), file),
          "小窗口中可点击打开按钮完成操作");
  }
  fs::remove_all(root);
}

void test_file_dialog_utf8_editing() {
  ui::FileDialog dialog;
  const std::filesystem::path cwd = std::filesystem::current_path();
  auto text = [&dialog](std::string_view value) {
    ui::KeyEvent ev;
    ev.text = value;
    dialog.key(ev);
  };
  auto finish = [&dialog] {
    dialog.key(key(ui::Key::Enter));
    return dialog.take_result().filename().string();
  };

  dialog.open(ui::FileMode::Save, cwd, "");
  text("A中B");
  dialog.key(key(ui::Key::Backspace));
  check(finish() == "A中", "另存对话框退格删除完整 UTF-8 字符");

  dialog.open(ui::FileMode::Save, cwd, "A中B");
  dialog.key(key(ui::Key::Left));
  text("X");
  dialog.key(key(ui::Key::Backspace));
  dialog.key(key(ui::Key::Delete));
  check(finish() == "A中", "另存对话框支持中间插入和向前删除");

  dialog.open(ui::FileMode::Save, cwd, "bc");
  dialog.key(key(ui::Key::Home));
  text("A");
  dialog.key(key(ui::Key::End));
  text("中");
  check(finish() == "Abc中", "另存对话框 Home/End 移动到文本首尾");
}

void test_file_dialog_caret_visible() {
  ui::FileDialog dialog;
  dialog.open(ui::FileMode::Save, std::filesystem::current_path(), std::string(160, 'x'));
  RecordingPainter painter;
  ui::Theme theme{};
  auto caret_visible = [&painter] {
    for (auto it = painter.fills.rbegin(); it != painter.fills.rend(); ++it) {
      if (it->w != 1.5) continue;
      const ui::Rect clip = painter.clips.back();
      return it->x >= clip.x && it->right() <= clip.right();
    }
    return false;
  };
  dialog.draw(painter, theme, 800, 600);
  check(caret_visible(), "超长文件名末尾光标保持在可视区域");
  double ime_x = 0;
  double ime_y = 0;
  double ime_h = 0;
  const ui::Rect input_clip = painter.clips.back();
  check(dialog.caret_view_rect(ime_x, ime_y, ime_h) && ime_x >= input_clip.x &&
            ime_x <= input_clip.right() && ime_h > 0,
        "文件对话框 IME 候选框跟随可视光标");
  dialog.key(key(ui::Key::Home));
  dialog.draw(painter, theme, 800, 600);
  check(caret_visible(), "超长文件名 Home 后光标回到可视区域");
}

void test_file_dialog_mouse_selection() {
  ui::FileDialog dialog;
  const std::filesystem::path cwd = std::filesystem::current_path();
  RecordingPainter painter;
  ui::Theme theme{};
  auto text = [&dialog](std::string_view value) {
    ui::KeyEvent ev;
    ev.text = value;
    dialog.key(ev);
  };
  auto finish = [&dialog] {
    dialog.key(key(ui::Key::Enter));
    return dialog.take_result().filename().string();
  };

  dialog.open(ui::FileMode::Save, cwd, "");
  dialog.draw(painter, theme, 800, 600);
  text("A中BC");
  dialog.mouse_down(75, 530);
  text("X");
  check(finish() == "A中XBC", "文件对话框鼠标按字形中点定位 UTF-8 光标");

  dialog.open(ui::FileMode::Save, cwd, "");
  dialog.draw(painter, theme, 800, 600);
  text("A中BC");
  dialog.mouse_down(42, 530);
  dialog.mouse_move(75, 530);
  dialog.mouse_up();
  text("X");
  dialog.mouse_move(90, 530);
  dialog.key(key(ui::Key::Backspace));
  check(finish() == "BC", "文件对话框拖选替换且释放后停止框选");

  dialog.open(ui::FileMode::Save, cwd, "abc");
  dialog.draw(painter, theme, 800, 600);
  dialog.key(key(ui::Key::Home));
  dialog.mouse_down(50, 530, true);
  text("X");
  check(finish() == "Xbc", "文件对话框 Shift 点击扩展文本选区");
}

void test_file_dialog_clipboard() {
  ui::FileDialog dialog;
  MemoryClipboard clipboard;
  dialog.set_clipboard(&clipboard);
  const std::filesystem::path cwd = std::filesystem::current_path();
  auto text = [&dialog](std::string_view value) {
    ui::KeyEvent ev;
    ev.text = value;
    dialog.key(ev);
  };
  auto chord = [](char code) {
    ui::KeyEvent ev = key(ui::Key::Unknown, true);
    ev.code = code;
    return ev;
  };
  auto finish = [&dialog] {
    dialog.key(key(ui::Key::Enter));
    return dialog.take_result().filename().string();
  };
  auto select_prefix = [&dialog] {
    dialog.key(key(ui::Key::Home));
    dialog.key(key(ui::Key::Right, false, true));
    dialog.key(key(ui::Key::Right, false, true));
  };

  dialog.open(ui::FileMode::Save, cwd, "A中BC");
  select_prefix();
  dialog.key(chord('c'));
  check(clipboard.value == "A中" && finish() == "A中BC", "文件对话框复制选区不修改文件名");

  dialog.open(ui::FileMode::Save, cwd, "A中BC");
  select_prefix();
  dialog.key(chord('x'));
  check(clipboard.value == "A中" && finish() == "BC", "文件对话框剪切删除选区");

  dialog.open(ui::FileMode::Save, cwd, "");
  dialog.key(chord('v'));
  check(finish() == "A中", "文件对话框粘贴 UTF-8 剪贴板内容");

  dialog.open(ui::FileMode::Save, cwd, "abc");
  dialog.key(key(ui::Key::Home));
  dialog.key(chord('a'));
  text("新");
  check(finish() == "新", "文件对话框 Ctrl+A 选择全部文件名");

  clipboard.value = "a\r\nb\nc";
  dialog.open(ui::FileMode::Save, cwd, "");
  dialog.key(chord('v'));
  check(finish() == "a b c", "文件对话框粘贴时清理多行文本");
}

void test_picker_wheel_selection() {
  ui::Picker picker;
  std::vector<int> calls(30, 0);
  std::vector<ui::Picker::Item> items;
  for (int i = 0; i < 30; ++i)
    items.push_back({"Item " + std::to_string(i), "", [&, i] { ++calls[static_cast<size_t>(i)]; }});
  picker.place({0, 0, 800, 600});
  picker.open("测试", std::move(items));
  RecordingPainter painter;
  picker.draw(painter, ui::Theme{});
  const double initial_y = painter.fills.back().y;
  picker.scroll(0.5);
  picker.draw(painter, ui::Theme{});
  const double scrolled_y = painter.fills.back().y;
  check(scrolled_y == initial_y - 15.0 &&
            std::all_of(calls.begin(), calls.end(), [](int count) { return count == 0; }),
        "候选滚轮支持亚行平滑滚动且不擅自改选或执行命令");
  picker.scroll(0.5);
  picker.draw(painter, ui::Theme{});
  picker.mouse_down(100, initial_y + 2 * 30.0 + 10.0);
  check(calls[3] == 1 && !picker.active(), "平滑滚动后点击仍命中对应候选");
  picker.open("测试", {});
  picker.scroll(-1);
  check(picker.active(), "空候选滚轮不会改变面板状态");
  picker.place({0, 0, 500, 300});
  painter.fills.clear();
  picker.draw(painter, ui::Theme{});
  check(!painter.fills.empty() && painter.fills.front().x >= 0 &&
            painter.fills.front().right() <= 500,
        "窄窗口命令面板不会超出可视区域");
}

void test_picker_utf8_editing() {
  ui::Picker picker;
  std::string submitted;
  auto open = [&picker, &submitted] {
    picker.open("搜索", {});
    picker.set_submit([&submitted](const std::string& value) { submitted = value; });
  };

  open();
  picker.text("A中B");
  picker.key(key(ui::Key::Backspace));
  picker.key(key(ui::Key::Enter));
  check(submitted == "A中", "命令选择器退格删除完整 UTF-8 字符");

  open();
  picker.text("A中B");
  picker.key(key(ui::Key::Left));
  picker.text("X");
  picker.key(key(ui::Key::Backspace));
  picker.key(key(ui::Key::Delete));
  picker.key(key(ui::Key::Enter));
  check(submitted == "A中", "命令选择器支持中间插入和向前删除");

  open();
  picker.text("bc");
  picker.key(key(ui::Key::Home));
  picker.text("A");
  picker.key(key(ui::Key::End));
  picker.text("中");
  picker.key(key(ui::Key::Enter));
  check(submitted == "Abc中", "命令选择器 Home/End 移动到查询首尾");

  int empty_calls = 0;
  picker.open("普通查询", {});
  picker.set_submit([&empty_calls](const std::string&) { ++empty_calls; });
  picker.key(key(ui::Key::Enter));
  check(empty_calls == 0, "命令选择器默认忽略空查询提交");

  std::string empty_value = "not-empty";
  picker.open("替换内容", {});
  picker.set_submit([&empty_value](const std::string& value) { empty_value = value; }, true);
  picker.key(key(ui::Key::Enter));
  check(empty_value.empty(), "替换内容允许提交空字符串");
}

void test_picker_clipboard_shortcuts() {
  ui::Picker picker;
  MemoryClipboard clipboard;
  picker.set_clipboard(&clipboard);
  std::string submitted;
  auto open = [&picker, &submitted] {
    picker.open("搜索", {});
    picker.set_submit([&submitted](const std::string& value) { submitted = value; });
    picker.set_prefix_chars(">");
  };
  auto chord = [](char code) {
    ui::KeyEvent ev = key(ui::Key::Unknown, true);
    ev.code = code;
    return ev;
  };
  auto select_prefix = [&picker] {
    picker.key(key(ui::Key::Home));
    picker.key(key(ui::Key::Right));  // 跳过不参与显示的模式前缀
    picker.key(key(ui::Key::Right, false, true));
    picker.key(key(ui::Key::Right, false, true));
  };
  auto finish = [&picker] { picker.key(key(ui::Key::Enter)); };

  open();
  picker.text(">A中BC");
  select_prefix();
  picker.key(chord('c'));
  finish();
  check(clipboard.value == "A中" && submitted == ">A中BC", "选择器复制选区不改查询或前缀");
  picker.place({0, 0, 800, 600});
  open();
  picker.text(">A中BC");
  select_prefix();
  RecordingPainter painter;
  ui::Theme theme{};
  picker.draw(painter, theme);
  const auto selected = std::find_if(painter.fills.begin(), painter.fills.end(), [](const ui::Rect& r) {
    return r.w == 32 && r.h == 24;
  });
  check(selected != painter.fills.end(), "选择器高亮不包含隐藏模式前缀");

  open();
  picker.text(">A中BC");
  select_prefix();
  picker.key(chord('x'));
  finish();
  check(clipboard.value == "A中" && submitted == ">BC", "选择器剪切选区仍保留模式前缀");

  open();
  picker.text(">");
  picker.key(chord('v'));
  finish();
  check(submitted == ">A中", "选择器在模式前缀后粘贴 UTF-8 文本");

  open();
  picker.text(">abc");
  picker.key(key(ui::Key::Home));
  picker.key(chord('a'));
  picker.text("新");
  finish();
  check(submitted == "新", "选择器 Ctrl+A 可替换查询和模式前缀");

  clipboard.value = "a\r\nb\nc";
  open();
  picker.text(">");
  picker.key(chord('v'));
  finish();
  check(submitted == ">a b c", "选择器粘贴时归一化 CRLF 和换行");
}

void test_find_bar_utf8_editing() {
  ui::FindBar find;
  find.open(false, "");
  find.text("A中B");
  find.key(key(ui::Key::Backspace));
  check(find.query() == "A中", "查找框退格删除完整 UTF-8 字符");

  find.open(false, "");
  find.text("A中B");
  find.key(key(ui::Key::Left));
  find.text("X");
  find.key(key(ui::Key::Backspace));
  find.key(key(ui::Key::Delete));
  check(find.query() == "A中", "查找框支持中间插入和向前删除");

  find.open(false, "bc");
  find.key(key(ui::Key::Left));
  find.text("A");
  find.key(key(ui::Key::End));
  find.text("中");
  check(find.query() == "Abc中", "查找框全选可由方向键折叠并定位首尾");

  find.open(false, "abc");
  find.key(key(ui::Key::Right));
  find.key(key(ui::Key::Backspace));
  check(find.query() == "ab", "查找框右键折叠全选到末尾");

  find.open(true, "查找");
  find.key(key(ui::Key::Tab));
  find.text("A中B");
  find.key(key(ui::Key::Left));
  find.text("X");
  find.key(key(ui::Key::Backspace));
  find.key(key(ui::Key::Delete));
  check(find.replacement() == "A中" && find.query() == "查找",
        "替换框独立维护 UTF-8 光标且不修改查询");
}

void test_find_bar_clipboard_shortcuts() {
  ui::FindBar find;
  MemoryClipboard clipboard;
  find.set_clipboard(&clipboard);
  auto chord = [](char code) {
    ui::KeyEvent ev = key(ui::Key::Unknown, true);
    ev.code = code;
    return ev;
  };
  auto select_prefix = [&find] {
    find.key(key(ui::Key::Home));
    find.key(key(ui::Key::Right, false, true));
    find.key(key(ui::Key::Right, false, true));
  };

  find.open(false, "");
  find.text("A中BC");
  select_prefix();
  find.key(chord('c'));
  check(clipboard.value == "A中" && find.query() == "A中BC", "查找框复制选区不修改查询");
  find.place({0, 0, 800, 600});
  RecordingPainter painter;
  ui::Theme theme{};
  find.draw(painter, theme);
  const auto selected = std::find_if(painter.fills.begin(), painter.fills.end(), [](const ui::Rect& r) {
    return r.w == 32 && r.h == 20;
  });
  check(selected != painter.fills.end(), "查找框按实际 UTF-8 选区绘制高亮");

  find.open(false, "");
  find.text("A中BC");
  select_prefix();
  find.key(chord('x'));
  check(clipboard.value == "A中" && find.query() == "BC", "查找框剪切删除 UTF-8 选区");

  find.open(false, "");
  find.key(chord('v'));
  check(find.query() == "A中", "查找框粘贴完整 UTF-8 文本");

  find.open(false, "abc");
  find.key(key(ui::Key::Home));
  find.key(chord('a'));
  find.text("新");
  check(find.query() == "新", "查找框 Ctrl+A 可从任意光标位置全选");

  clipboard.value = "a\r\nb\nc";
  find.open(false, "");
  find.key(chord('v'));
  check(find.query() == "a b c", "查找框粘贴时归一化 CRLF 和换行");
}

void test_picker_find_caret_draw() {
  RecordingPainter painter;
  ui::Theme theme{};
  auto caret_x = [&painter] {
    for (auto it = painter.fills.rbegin(); it != painter.fills.rend(); ++it) {
      if (it->w == 1.5) return it->x;
    }
    return -1.0;
  };

  ui::Picker picker;
  picker.place({0, 0, 800, 600});
  picker.open("搜索", {});
  picker.text("A中B");
  picker.draw(painter, theme);
  const double picker_end = caret_x();
  picker.key(key(ui::Key::Left));
  picker.draw(painter, theme);
  check(picker_end - caret_x() == 8, "命令选择器绘制光标跟随实际编辑位置");

  ui::FindBar find;
  find.place({0, 0, 800, 600});
  find.open(false, "");
  find.text("A中B");
  find.draw(painter, theme);
  const double find_end = caret_x();
  find.key(key(ui::Key::Left));
  find.draw(painter, theme);
  check(find_end - caret_x() == 8, "查找框绘制光标跟随实际编辑位置");
}

void test_find_bar_preserve_case_toggle() {
  RecordingPainter painter;
  ui::Theme theme{};
  ui::FindBar find;
  find.set_metrics(8, 16);
  find.open(true, "target");
  find.place({0, 0, 800, 600});
  check(!find.preserve_case(), "查找替换默认不保留大小写");
  ui::KeyEvent alt_p = key(ui::Key::Unknown);
  alt_p.alt = true;
  alt_p.code = 'p';
  check(find.key(alt_p) == ui::FindAction::Nothing && find.preserve_case(),
        "Alt+P 切换保留大小写且不需要重搜");
  find.draw(painter, theme);
  bool drawn = false;
  for (const std::string& text : painter.texts)
    if (text == "AB") drawn = true;
  check(drawn, "替换行显示保留大小写按钮");

  // 点击第二行最左边的 AB 按钮；坐标来自 place() 的固定布局。
  const double box_x = 800 - 468 - 18;
  check(find.mouse_down(box_x + 10 + 10, 8 + 10 + 26 + 6 + 10) == ui::FindAction::Nothing &&
            !find.preserve_case(),
        "点击保留大小写按钮可以关闭");
  ui::FindBar plain;
  plain.place({0, 0, 800, 600});
  plain.open(false, "target");
  plain.draw(painter, theme);
  check(!plain.preserve_case(), "纯查找模式不启用保留大小写");

  ui::FindBar tips;
  tips.set_metrics(8, 16, 20, 14);
  tips.place({0, 0, 800, 600});
  tips.open(false, "target");
  tips.draw(painter, theme);
  auto drawn_text_contains = [&painter](const std::string& needle) {
    return std::any_of(painter.texts.begin(), painter.texts.end(), [&](const std::string& s) {
      return s.find(needle) != std::string::npos;
    });
  };
  // Aa / ab / .* / 选 按钮悬停提示：坐标来自 place() 的固定布局。
  tips.mouse_move(665, 30);
  painter.texts.clear();
  tips.draw(painter, theme);
  check(drawn_text_contains("区分大小写") && drawn_text_contains("忽略大小写"),
        "查找栏 Aa 按钮悬停提示说明区分大小写及当前状态");
  tips.mouse_move(625, 30);
  painter.texts.clear();
  tips.draw(painter, theme);
  check(drawn_text_contains("全词匹配"), "查找栏 ab 按钮悬停提示说明全词匹配");
  tips.mouse_move(585, 30);
  painter.texts.clear();
  tips.draw(painter, theme);
  check(drawn_text_contains("正则表达式"), "查找栏 .* 按钮悬停提示说明正则表达式");
  tips.mouse_move(545, 30);
  painter.texts.clear();
  tips.draw(painter, theme);
  check(drawn_text_contains("仅在选区内查找"), "查找栏 选 按钮悬停提示说明选区内查找");
}

void test_picker_find_long_query() {
  RecordingPainter painter;
  ui::Theme theme{};
  auto caret_visible = [&painter] {
    for (auto it = painter.fills.rbegin(); it != painter.fills.rend(); ++it) {
      if (it->w != 1.5) continue;
      const ui::Rect clip = painter.clips.back();
      return it->x >= clip.x && it->right() <= clip.right();
    }
    return false;
  };
  auto drawn_caret_x = [&painter] {
    for (auto it = painter.fills.rbegin(); it != painter.fills.rend(); ++it) {
      if (it->w == 1.5) return it->x;
    }
    return -1.0;
  };

  ui::Picker picker;
  picker.set_metrics(8, 16, 20, 14);
  picker.place({0, 0, 400, 300});
  picker.open("Search", {});
  picker.text(std::string(160, 'x'));
  double ime_x = 0;
  double ime_y = 0;
  double ime_h = 0;
  bool has_ime = picker.caret_view_rect(ime_x, ime_y, ime_h);
  picker.draw(painter, theme);
  check(has_ime && ime_h > 0 && caret_visible() && ime_x == drawn_caret_x(),
        "选择器长查询光标可见且重绘前 IME 坐标一致");
  picker.key(key(ui::Key::Home));
  picker.draw(painter, theme);
  check(caret_visible(), "选择器长查询 Home 后光标回到可视开头");

  ui::FindBar find;
  find.set_metrics(8, 16);
  find.place({0, 0, 800, 600});
  find.open(false, "");
  find.text(std::string(160, 'x'));
  has_ime = find.caret_view_rect(ime_x, ime_y, ime_h);
  find.draw(painter, theme);
  check(has_ime && ime_h > 0 && caret_visible() && ime_x == drawn_caret_x(),
        "查找框长查询光标可见且重绘前 IME 坐标一致");
  find.key(key(ui::Key::Home));
  find.draw(painter, theme);
  check(caret_visible(), "查找框长查询 Home 后光标回到可视开头");
}

void test_picker_find_mouse_selection() {
  RecordingPainter painter;
  ui::Theme theme{};

  ui::Picker picker;
  picker.set_metrics(8, 16, 20, 14);
  picker.place({0, 0, 800, 600});
  std::string submitted;
  auto open_picker = [&] {
    picker.open("搜索", {});
    picker.set_prefix_chars(">");
    picker.set_submit([&](const std::string& value) { submitted = value; });
  };

  open_picker();
  picker.text(">A中BC");
  picker.draw(painter, theme);
  picker.mouse_down(128, 62);  // box_w=720 时可见文本原点 102，点击「中」之后的边界。
  picker.text("X");
  picker.key(key(ui::Key::Enter));
  check(submitted == ">A中XBC", "选择器鼠标定位扣除隐藏前缀并按 UTF-8 中点命中");

  open_picker();
  picker.text(">A中BC");
  picker.draw(painter, theme);
  picker.mouse_down(104, 62);
  picker.mouse_move(128, 62);
  picker.mouse_up();
  picker.text("X");
  picker.mouse_move(160, 62);
  picker.key(key(ui::Key::Backspace));
  picker.key(key(ui::Key::Enter));
  check(submitted == ">BC", "选择器拖选可替换且释放后停止框选");

  open_picker();
  picker.text("abc");
  picker.draw(painter, theme);
  picker.key(key(ui::Key::Home));
  picker.mouse_down(112, 62, true);
  picker.text("X");
  picker.key(key(ui::Key::Enter));
  check(submitted == "Xbc", "选择器 Shift 点击扩展文本选区");

  ui::FindBar find;
  find.set_metrics(8, 16);
  find.place({0, 0, 800, 600});
  find.open(false, "");
  find.text("A中BC");
  find.draw(painter, theme);
  find.mouse_down(358, 30);  // 输入文本原点 332，点击「中」之后。
  find.text("X");
  check(find.query() == "A中XBC", "查找框鼠标按 UTF-8 字形中点定位");

  find.open(false, "");
  find.text("A中BC");
  find.draw(painter, theme);
  find.mouse_down(334, 30);
  find.mouse_move(358, 30);
  find.mouse_up();
  find.text("X");
  find.mouse_move(380, 30);
  find.key(key(ui::Key::Backspace));
  check(find.query() == "BC", "查找框拖选可替换且释放后停止框选");

  find.open(false, "abc");
  find.draw(painter, theme);
  find.key(key(ui::Key::Home));
  find.mouse_down(342, 30, true);
  find.text("X");
  check(find.query() == "Xbc", "查找框 Shift 点击扩展文本选区");

  find.open(true, "查找");
  find.place({0, 0, 800, 600});
  find.key(key(ui::Key::Tab));
  find.text("A中BC");
  find.draw(painter, theme);
  // 替换框原点右移到 AB 开关之后：366 + 8，点击「中」之后（8+8 像素中点）。
  find.mouse_down(391, 62);
  find.text("X");
  check(find.replacement() == "A中XBC" && find.query() == "查找",
        "替换框独立支持鼠标定位且不修改查询");

  find.open(false, "");
  find.text(std::string(160, 'x'));
  find.draw(painter, theme);
  find.mouse_down(342, 30);
  double ime_x = 0;
  double ime_y = 0;
  double ime_h = 0;
  const bool has_caret = find.caret_view_rect(ime_x, ime_y, ime_h);
  check(has_caret && ime_x >= 334 && ime_x <= 350,
        "长查找串鼠标定位计入当前横向滚动");
}

void test_problems_filter_and_scroll_stability() {
  ui::Problems panel;
  panel.set_metrics(8, 16, 20, 14);
  panel.set_visible(true);
  panel.resize({0, 100, 600, 100});
  check(panel.row_for(0).message.empty(), "空问题列表读取行时返回安全空行");

  std::vector<ui::Problems::Row> rows;
  for (int i = 0; i < 10; ++i) {
    rows.push_back({"file.cpp", "file.cpp", i, 0, 1, "problem " + std::to_string(i)});
  }
  // 统一行高为 round(20 * 1.32) = 26，kHeaderH = 30；display_[0] 为文件分组头。
  const double row_h = 26.0;
  const double first_item_y = 100.0 + ui::Problems::kHeaderH + row_h + 6.0;
  panel.set_rows(rows);
  panel.set_smooth_scroll(false);
  panel.scroll(3);  // display 偏移 3 行：第 0 个可见项为诊断 #2
  panel.mouse_move(30, 100.0 + ui::Problems::kHeaderH + 6.0);
  panel.set_rows(rows);
  check(panel.mouse_down(30, 100.0 + ui::Problems::kHeaderH + 6.0) == 2,
        "相同诊断重复刷新不会重置列表滚动");
  rows[0].message = "changed";
  panel.set_rows(rows);
  check(panel.mouse_down(30, first_item_y) == 0, "诊断实际变化后列表从最新开头重建");

  ui::Problems filter;
  filter.set_metrics(8, 16, 20, 14);
  filter.set_visible(true);
  filter.resize({0, 0, 600, 200});
  filter.set_rows({{"a.cpp", "a.cpp", 0, 0, 1, "Bad Value"},
                   {"b.py", "b.py", 1, 0, 1, "中文 错误"}});
  filter.set_filter_focus(true);
  filter.filter_text("bad");
  check(filter.shown_count() == 1 && filter.row_for(0).path == "a.cpp",
        "问题筛选忽略 ASCII 大小写");
  filter.filter_clear();
  filter.filter_text("中文");
  check(filter.shown_count() == 1 && filter.row_for(0).path == "b.py",
        "问题筛选支持 UTF-8 文本");

  filter.filter_clear();
  filter.filter_text("A中BC");
  filter.filter_key(key(ui::Key::Left));
  filter.filter_text("X");
  filter.filter_backspace();
  filter.filter_key(key(ui::Key::Delete));
  check(filter.filter() == "A中B", "问题筛选支持 UTF-8 中间插入、退格和 Delete");
  filter.filter_key(key(ui::Key::Home));
  filter.filter_key(key(ui::Key::Delete));
  check(filter.filter() == "中B", "问题筛选 Home 后从开头删除完整字符");

  RecordingPainter painter;
  ui::Theme theme{};
  filter.filter_clear();
  filter.filter_text("A中BC");
  filter.draw_filter(painter, theme);
  const double text_x = filter.filter_rect().x + 28.0;
  filter.filter_mouse_down(text_x + 26);
  filter.filter_text("X");
  check(filter.filter() == "A中XBC", "问题筛选鼠标按 UTF-8 字形中点定位");

  filter.filter_clear();
  filter.filter_text(std::string(160, 'x'));
  double ime_x = 0;
  double ime_y = 0;
  double ime_h = 0;
  const bool has_ime = filter.caret_view_rect(ime_x, ime_y, ime_h);
  filter.draw_filter(painter, theme);
  const ui::Rect caret = painter.fills.back();
  const ui::Rect clip = painter.clips.back();
  check(has_ime && ime_x == caret.x && caret.x >= clip.x && caret.right() <= clip.right(),
        "问题筛选长文本光标可见且 IME 坐标一致");
}

void test_problems_selection_and_list_key() {
  ui::Problems filter;
  MemoryClipboard clipboard;
  filter.set_clipboard(&clipboard);
  filter.set_metrics(8, 16, 20, 14);
  filter.set_visible(true);
  filter.resize({0, 0, 600, 200});
  filter.set_filter_focus(true);
  auto chord = [](char code) {
    ui::KeyEvent ev = key(ui::Key::Unknown, true);
    ev.code = code;
    return ev;
  };

  filter.filter_text("A中BC");
  filter.filter_key(key(ui::Key::Home));
  filter.filter_key(key(ui::Key::Right, false, true));
  filter.filter_key(key(ui::Key::Right, false, true));
  filter.filter_key(chord('c'));
  check(clipboard.value == "A中" && filter.filter() == "A中BC",
        "问题筛选 Shift 选区可复制且不修改文本");
  filter.filter_key(chord('x'));
  check(filter.filter() == "BC", "问题筛选剪切删除完整 UTF-8 选区");

  clipboard.value = "a\r\nb\nc";
  filter.filter_key(chord('a'));
  filter.filter_key(chord('v'));
  check(filter.filter() == "a b c", "问题筛选全选粘贴并清理多行文本");

  RecordingPainter painter;
  ui::Theme theme{};
  filter.filter_clear();
  filter.filter_text("A中BC");
  filter.draw_filter(painter, theme);
  const double text_x = filter.filter_rect().x + 28.0;
  filter.filter_mouse_down(text_x + 2);
  filter.filter_mouse_move(text_x + 26);
  filter.filter_mouse_up();
  filter.filter_text("X");
  filter.filter_mouse_move(text_x + 40);
  filter.filter_backspace();
  check(filter.filter() == "BC", "问题筛选拖选替换且释放后停止框选");

  filter.filter_clear();
  filter.filter_text("abc");
  filter.filter_key(key(ui::Key::Home));
  filter.filter_mouse_down(text_x + 10, true);
  filter.filter_text("X");
  check(filter.filter() == "Xbc", "问题筛选 Shift 点击扩展选区");

  ui::Problems list;
  list.set_metrics(8, 16, 20, 14);
  list.set_visible(true);
  list.resize({0, 100, 600, 100});
  std::vector<ui::Problems::Row> rows;
  for (int i = 0; i < 10; ++i)
    rows.push_back({"file.cpp", "file.cpp", i, 0, 1, std::to_string(i)});
  const double row_h = 26.0;
  const double list_y0 = 100.0 + ui::Problems::kHeaderH + 6.0;
  list.set_rows(rows);
  list.set_smooth_scroll(false);
  list.scroll(3);  // 第 0 个可见项为诊断 #2
  list.set_filter_focus(false);
  check(list.mouse_down(30, list_y0) == 2 && list.selected_row() == 2 && list.list_focus(),
        "滚动后点击问题行不会先重置列表位置");

  int open_row = -1;
  list.list_key(key(ui::Key::Down), open_row);
  list.list_key(key(ui::Key::Enter), open_row);
  check(open_row == 3, "问题列表方向键移动后回车返回当前行");
  list.list_key(key(ui::Key::End), open_row);
  check(list.selected_row() == 9, "End 选中末行并自动滚动到可视区域");
  list.list_key(key(ui::Key::PageUp), open_row);
  list.list_key(key(ui::Key::Enter), open_row);
  check(open_row == 7, "问题列表 PageUp 按可视行数翻页");
  list.list_key(key(ui::Key::Home), open_row);
  list.list_key(key(ui::Key::Enter), open_row);
  check(open_row == 0, "问题列表 Home 后回车打开首行");
  list.list_key(key(ui::Key::Escape), open_row);
  check(!list.list_focus(), "Esc 释放问题列表键盘焦点");
  filter.set_visible(false);
  check(!filter.filter_focus(), "隐藏问题面板时清理筛选焦点");

  ui::Problems narrow;
  narrow.set_visible(true);
  narrow.resize({0, 0, 320, 100});
  narrow.set_rows({{"very-long-file-name-for-narrow-panel-check.cpp",
                    "very-long-file-name-for-narrow-panel-check.cpp", 11, 33, 1,
                    "甲甲甲甲甲甲"}});
  RecordingPainter text_painter;
  ui::Theme text_theme{};
  narrow.draw(text_painter, text_theme);
  const bool elided_name = std::any_of(
      text_painter.texts.begin(), text_painter.texts.end(),
      [](const std::string& tx) { return tx.find("…") != std::string::npos && tx.find("very") == 0; });
  const bool has_loc_tag = std::any_of(
      text_painter.texts.begin(), text_painter.texts.end(),
      [](const std::string& tx) { return tx == "[Ln 12, Col 34]"; });
  check(elided_name && has_loc_tag,
        "问题分组头按像素省略长文件名且诊断行展示 [Ln X, Col Y]");
  check(!text_painter.clips.empty() && text_painter.clips.back().x == 0 &&
            text_painter.clips.back().y == ui::Problems::kHeaderH &&
            text_painter.clips.back().right() == 320 &&
            text_painter.clips.back().bottom() == 100,
        "问题列表正文限制在面板裁剪区域");

  // 底部标签栏模式：VS Code 风格文件分组折叠/展开 + 点击长报错行展开多行全文且无左镶边。
  {
    ui::Problems modern;
    modern.set_metrics(8, 16, 20, 14);
    modern.set_show_header(false);
    modern.set_visible(true);
    modern.resize({0, 0, 560, 220});
    const std::string long_msg =
        "Argument to constructor float.__new__ is incorrect: Expected str or Buffer or "
        "SupportsFloat or SupportsIndex, found float | Decimal | date | omitted union";
    modern.set_rows({{"/repo/sub/exp.py", "exp.py", 10, 4, 1, long_msg},
                     {"/repo/sub/exp.py", "exp.py", 20, 2, 2, "Unused variable tmp"}});
    RecordingPainter mp;
    ui::Theme mt = ui::resolve_theme("Solarized Light");
    modern.draw(mp, mt);
    const double first_diag_y = ui::Problems::kFilterH + row_h + 10.0;
    // 点击分组头折叠，再点展开
    check(modern.mouse_down(100, ui::Problems::kFilterH + 10.0) == -1,
          "点击文件分组头折叠分组且不误跳行");
    check(modern.mouse_down(100, first_diag_y) == -1,
          "分组折叠后原诊断行不再可点击");
    check(modern.mouse_down(100, ui::Problems::kFilterH + 10.0) == -1,
          "再次点击分组头恢复展开");
    // 点第一条诊断行展开全文
    check(modern.mouse_down(100, first_diag_y) == 0 && modern.expanded_row() == 0,
          "问题面板点击长报错行展开显示全文");
    RecordingPainter mp_exp;
    modern.draw(mp_exp, mt);
    bool has_left_stripe = false;
    for (const ui::Rect& r : mp_exp.fills) {
      if (std::abs(r.w - 2.5) < 0.2 && r.h > 10.0) has_left_stripe = true;
    }
    check(!has_left_stripe, "问题面板选中行禁止左侧竖条镶边");
    const size_t msg_lines = std::count_if(
        mp_exp.texts.begin(), mp_exp.texts.end(),
        [](const std::string& tx) { return tx.find("SupportsFloat") != std::string::npos ||
                                           tx.find("omitted union") != std::string::npos; });
    check(msg_lines >= 1, "问题面板展开行渲染完整错误消息尾部内容");
    // 再点第一条诊断行收起
    check(modern.mouse_down(100, first_diag_y) == 0 && modern.expanded_row() == -1,
          "问题面板再次点击已展开行收起");
    // 顶部去掉错误/警告筛选胶囊，只展示简洁汇总文字；单条行尾不再重复文件名。
    const bool has_summary = std::any_of(
        mp_exp.texts.begin(), mp_exp.texts.end(),
        [](const std::string& tx) { return tx.find("2 个问题 · 1 个文件") != std::string::npos; });
    const bool has_err_pill = std::any_of(
        mp_exp.texts.begin(), mp_exp.texts.end(),
        [](const std::string& tx) { return tx.find("× 1 错误") != std::string::npos; });
    const int exp_name_hits = static_cast<int>(std::count_if(
        mp_exp.texts.begin(), mp_exp.texts.end(),
        [](const std::string& tx) { return tx == "exp.py"; }));
    check(has_summary && !has_err_pill && exp_name_hits == 1,
          "问题面板顶部简洁汇总、无错误胶囊且文件名只在分组头出现一次");
  }

  const std::vector<ui::Problems::Row> navigation{
      {"a.cpp", "a.cpp", 2, 4, 1, "a1"},
      {"a.cpp", "a.cpp", 2, 7, 2, "a2"},
      {"a.cpp", "a.cpp", 8, 0, 2, "a3"},
      {"b.py", "b.py", 1, 2, 1, "b1"},
      {"b.py", "b.py", 4, 0, 3, "hint"},
      {"c.cpp", "c.cpp", 0, 0, 1, "c1"}};
  check(ui::Problems::next_problem(navigation, "a.cpp", 2, 4, 1) == 1 &&
            ui::Problems::next_problem(navigation, "a.cpp", 2, 7, 1) == 2,
        "F8 在同一行内也按列前进");
  check(ui::Problems::next_problem(navigation, "a.cpp", 8, 0, 1) == 3 &&
            ui::Problems::next_problem(navigation, "b.py", 1, 2, 1) == 5,
        "F8 跨文件导航并跳过提示级诊断");
  check(ui::Problems::next_problem(navigation, "c.cpp", 0, 0, 1) == 0 &&
            ui::Problems::next_problem(navigation, "a.cpp", 0, 0, -1) == 5,
        "问题导航在首尾循环");
  check(ui::Problems::next_problem(navigation, "", 0, 0, 1) == 0 &&
            ui::Problems::next_problem(navigation, "", 0, 0, -1) == 5 &&
            ui::Problems::next_problem({}, "", 0, 0, 1) == -1,
        "无活动编辑器时仍可进入全局问题导航");
}

void test_search_view_editing() {
  ui::SearchView search;
  MemoryClipboard clipboard;
  search.set_clipboard(&clipboard);
  search.set_metrics(8, 16, 20, 14);
  search.resize({0, 0, 240, 500});
  search.set_visible(true);
  search.set_focus(true);
  auto chord = [](char code) {
    ui::KeyEvent ev = key(ui::Key::Unknown, true);
    ev.code = code;
    return ev;
  };

  search.text("A中BC");
  search.key(key(ui::Key::Left));
  search.text("X");
  search.backspace();
  search.key(key(ui::Key::Delete));
  check(search.query() == "A中B", "全局搜索支持 UTF-8 中间插入、退格和 Delete");
  search.key(key(ui::Key::Home));
  search.key(key(ui::Key::Delete));
  check(search.query() == "中B", "全局搜索 Home 后删除完整首字符");

  search.key(chord('a'));
  search.text("A中BC");
  search.key(key(ui::Key::Home));
  search.key(key(ui::Key::Right, false, true));
  search.key(key(ui::Key::Right, false, true));
  search.key(chord('c'));
  check(clipboard.value == "A中" && search.query() == "A中BC",
        "全局搜索 Shift 选区可复制且不修改查询");
  search.key(chord('x'));
  check(search.query() == "BC", "全局搜索剪切删除完整 UTF-8 选区");
  clipboard.value = "a\r\nb\nc";
  search.key(chord('a'));
  search.key(chord('v'));
  check(search.query() == "a b c", "全局搜索全选粘贴并清理多行文本");

  RecordingPainter painter;
  ui::Theme theme{};
  search.key(chord('a'));
  search.text("A中BC");
  search.draw(painter, theme);
  constexpr double text_x = 21;
  search.mouse_down(text_x + 2, 56);
  search.mouse_move(text_x + 26, 56);
  search.mouse_up();
  search.text("X");
  search.mouse_move(text_x + 40, 56);
  search.backspace();
  check(search.query() == "BC", "全局搜索拖选替换且释放后停止框选");

  search.key(chord('a'));
  search.text("abc");
  search.key(key(ui::Key::Home));
  search.mouse_down(text_x + 10, 56, true);
  search.text("X");
  check(search.query() == "Xbc", "全局搜索 Shift 点击扩展选区");

  search.key(chord('a'));
  search.text(std::string(160, 'x'));
  double ime_x = 0;
  double ime_y = 0;
  double ime_h = 0;
  const bool has_ime = search.caret_view_rect(ime_x, ime_y, ime_h);
  search.draw(painter, theme);
  const auto caret_it = std::find_if(painter.fills.rbegin(), painter.fills.rend(),
                                     [](const ui::Rect& rect) { return rect.w == 1; });
  const ui::Rect caret = caret_it == painter.fills.rend() ? ui::Rect{} : *caret_it;
  const ui::Rect clip = painter.clips.back();
  check(has_ime && caret_it != painter.fills.rend() && ime_x == caret.x && caret.x >= clip.x &&
            caret.right() <= clip.right(),
        "全局搜索长查询光标可见且 IME 坐标一致");
  search.mouse_down(20, 200);
  check(!search.focus() && !search.caret_view_rect(ime_x, ime_y, ime_h),
        "点击搜索框外清理焦点与 IME 定位");
  search.set_visible(false);
  check(!search.focus(), "隐藏全局搜索时清理输入焦点");

  ui::SearchView results;
  results.set_metrics(8, 16, 20, 14);
  results.resize({0, 0, 240, 260});  // 结果区只放得下一行，便于验证自动滚动。
  results.set_visible(true);
  results.set_focus(true);
  results.text("q");
  std::vector<ui::SearchView::Hit> hits;
  for (int i = 0; i < 4; ++i)
    hits.push_back({std::to_string(i) + ".cpp", std::to_string(i) + ".cpp", i + 1, 0, "q", 0,
                    std::string::npos, "q", {}});
  results.set_results(hits, "q");
  results.key(key(ui::Key::Down));
  results.key(key(ui::Key::Down));
  results.key(key(ui::Key::Down));
  check(results.selected_hit() == 2, "搜索结果上下键移动选中项");
  results.key(key(ui::Key::Up));
  results.key(key(ui::Key::Down));
  check(results.mouse_down(20, 234) == 2 && results.selected_hit() == 2,
        "键盘选中项自动滚动且鼠标命中保持一致");
  results.set_focus(true);
  results.text("x");
  check(results.selected_hit() == -1, "修改查询后清理旧结果选中状态");
  results.clear_results();
  check(results.key(key(ui::Key::Up)) && results.selected_hit() == -1,
        "无搜索结果时方向键不会漏到后台编辑器");
  results.set_results(hits, "q");
  check(!results.searching() && results.result_query() == "q" && results.hits().size() == 4,
        "搜索结果记录对应查询串与完整结果列表");
  results.set_searching("q");
  check(results.searching() && results.result_query().empty(), "搜索开始时清空结果对应查询");
  results.set_results(hits, "q");
  results.key(key(ui::Key::PageDown));
  results.key(key(ui::Key::PageDown));
  check(results.selected_hit() == 1, "搜索结果 PageDown 按可视行数移动");
  results.set_results(hits, "q", true);
  results.resize({0, 0, 400, 190});
  painter.texts.clear();
  results.draw(painter, theme);
  const auto has_text = [&painter](std::string_view needle) {
    return std::any_of(painter.texts.begin(), painter.texts.end(), [&](const std::string& text) {
      return text.find(needle) != std::string::npos;
    });
  };
  check(results.truncated() && has_text("已达显示上限"),
        "搜索截断结果明确显示上限而不是普通总数");
  results.clear_results();
  check(!results.truncated(), "清空搜索结果时重置截断状态");
  results.set_searching("q");
  painter.texts.clear();
  results.draw(painter, theme);
  check(has_text("正在搜索"), "后台搜索期间显示进行状态而不是误报无匹配");
  auto alt = [](char code) {
    ui::KeyEvent ev = key(ui::Key::Unknown);
    ev.alt = true;
    ev.code = code;
    return ev;
  };
  check(!results.options().case_sensitive, "搜索默认不区分大小写");
  results.key(alt('c'));
  check(results.options().case_sensitive && results.take_options_changed() &&
            !results.take_options_changed(),
        "Alt+C 切换大小写并只发出一次重搜通知");
  results.key(alt('w'));
  check(results.options().whole_word, "Alt+W 启用全词匹配");
  results.resize({0, 0, 240, 190});
  check(results.mouse_down(105, 179) == -3 && !results.options().case_sensitive,
        "搜索选项按钮与快捷键共用切换状态");
  check(!results.options().preserve_case && results.mouse_down(210, 179) == -3 &&
            results.options().preserve_case,
        "替换时的保留大小写有独立开关");
  check(results.mouse_down(210, 179) == -3 && !results.options().preserve_case,
        "保留大小写开关可以再次关闭");
  painter.texts.clear();
  results.mouse_move(105, 179);
  results.draw(painter, theme);
  check(has_text("区分大小写"), "选项按钮悬停显示文字说明而不是只有图标");

  ui::SearchView filters;
  filters.set_metrics(8, 16, 20, 14);
  filters.resize({0, 0, 240, 320});
  filters.set_visible(true);
  filters.set_focus(true);
  filters.text("needle");
  check(filters.mouse_down(20, 124) == -2, "点击「包含」过滤框取得焦点");
  filters.text("*.cpp");
  check(filters.query() == "needle" && filters.include_text() == "*.cpp" &&
            filters.take_options_changed(),
        "包含过滤框独立编辑并触发重搜");
  filters.mouse_down(20, 152);
  filters.text("build, *.min.js");
  check(filters.exclude_globs().size() == 2 && filters.exclude_globs()[1] == "*.min.js" &&
            filters.include_globs().size() == 1,
        "排除过滤框按逗号拆成多条 glob 且不影响包含框");
  check(filters.caret_view_rect(ime_x, ime_y, ime_h) && ime_y > 100,
        "焦点在排除框时 IME 候选窗跟着这个框走");
  filters.take_options_changed();
  check(filters.mouse_down(20, 90) == -2, "点击「替换为」输入框取得焦点");
  filters.text("replacement");
  check(filters.replacement() == "replacement" && !filters.take_options_changed(),
        "编辑替换内容不触发重新搜索");
  check(filters.mouse_down(170, 90) == -4, "点击「全部替换」按钮发出替换请求");
  check(filters.mouse_down(120, 90) == -5, "点击「替换」按钮发出逐个替换请求");
  results.key(alt('p'));
  check(results.options().preserve_case && results.take_options_changed(),
        "Alt+P 打开保留大小写并触发重搜");
  results.key(alt('p'));
  results.key(alt('r'));
  check(results.options().regex && results.take_options_changed(), "Alt+R 启用正则并触发重搜");
  results.set_results({}, "q", false, "bad regex");
  painter.texts.clear();
  results.draw(painter, theme);
  check(has_text("正则错误"), "无效正则在侧栏显示错误而不是无匹配");

  ui::SearchView highlight;
  highlight.set_metrics(8, 16, 20, 14);
  highlight.resize({0, 0, 400, 200});
  highlight.set_visible(true);
  highlight.set_focus(true);
  highlight.text("target");
  highlight.set_focus(false);
  ui::SearchView::Hit hit{"multi.cpp", "multi.cpp", 1, 7, "target target", 6, 7, "target", {}};
  highlight.set_results({hit}, "target");
  theme.accent = ui::Color::hex(0x123456);
  painter.texts.clear();
  painter.text_colors.clear();
  highlight.draw(painter, theme);
  bool accent_match = false;
  for (size_t i = 0; i < painter.texts.size(); ++i) {
    if (painter.texts[i] == "target" && painter.text_colors[i].r == theme.accent.r &&
        painter.text_colors[i].g == theme.accent.g && painter.text_colors[i].b == theme.accent.b)
      accent_match = true;
  }
  check(accent_match, "搜索结果按预览列号只高亮对应命中片段");
}

void test_settings_editor_display_toggles() {
  ui::Settings settings;
  core::Json j = core::Json::object();
  j.set("indent_guides", core::Json(false));
  j.set("render_whitespace", core::Json(false));
  settings.load(j);
  check(!settings.indent_guides() && !settings.render_whitespace(),
        "设置加载缩进参考线/空白字符开关");
  const core::Json saved = settings.save();
  const core::Json* guides = saved.find("indent_guides");
  const core::Json* spaces = saved.find("render_whitespace");
  check(guides && guides->is_bool() && !guides->boolean() && spaces && spaces->is_bool() &&
            !spaces->boolean(),
        "设置保存缩进参考线/空白字符开关");

  check(settings.ipython_plot_mode() == "inline", "默认 IPython 绘图模式为内嵌");
  {
    core::Json plot_mode = core::Json::object();
    plot_mode.set("ipython_plot_mode", core::Json("popup"));
    settings.load(plot_mode);
    const core::Json saved_mode_json = settings.save();
    const core::Json* saved_mode = saved_mode_json.find("ipython_plot_mode");
    check(settings.ipython_plot_mode() == "popup" && saved_mode && saved_mode->is_string() &&
              saved_mode->str() == "popup",
          "设置加载并保存 IPython 绘图模式 popup");
    plot_mode.set("ipython_plot_mode", core::Json("invalid-mode"));
    settings.load(plot_mode);
    check(settings.ipython_plot_mode() == "inline", "IPython 绘图模式非法值回退 inline");
  }

  // 窄面板下长说明自动换行而不撞上右侧开关；后 5 项开关各自反映自身布尔状态（不误读 smooth_scroll_）。
  settings.open();
  RecordingPainter narrow;
  ui::Theme theme = ui::resolve_theme("Quanta Light");
  settings.draw(narrow, theme, 480, 900);
  int wrapped_desc_chunks = 0;
  for (size_t i = 0; i + 2 < narrow.texts.size(); ++i) {
    if (narrow.texts[i] == "平滑滚动" &&
        narrow.texts[i + 1].find("滚轮滚动时平滑") != std::string::npos &&
        narrow.texts[i + 2] != "开" && narrow.texts[i + 2] != "关") {
      wrapped_desc_chunks = 2;
      break;
    }
  }
  check(wrapped_desc_chunks >= 2, "设置页窄宽度下超长说明自动换行避免碰撞右侧开关");

  int accent_tracks = 0;
  for (size_t i = 0; i < narrow.fills.size(); ++i) {
    const ui::Rect& r = narrow.fills[i];
    const ui::Color& c = narrow.fill_colors[i];
    if (std::abs(r.w - 38.0) < 0.5 && std::abs(r.h - 20.0) < 0.5 &&
        std::abs(c.r - theme.accent.r) < 0.02 && std::abs(c.g - theme.accent.g) < 0.02) {
      ++accent_tracks;
    }
  }
  // 默认仅 行号(1)、平滑滚动(7) 与 Jedi 补全辅助(18) 为开启状态。
  check(accent_tracks == 3, "设置页开关各自独立反映自身状态");

  class TallPainter : public RecordingPainter {
   public:
    double line_height() const override { return 32; }
    double ascent() const override { return 25; }
  } tall;
  settings.draw(tall, theme, 1500, 1200);
  double max_card_w = 0;
  for (const ui::Rect& r : tall.fills) {
    if (r.h > 70.0 && r.w > max_card_w && r.w < 1490.0) max_card_w = r.w;
  }
  check(max_card_w > 900.0, "设置页大字号宽屏下按行高比例放宽卡片列宽");

  settings.set_glyph_mode_default(ui::GlyphRasterMode::SubpixelQuantized);
  check(settings.glyph_mode() == "auto" &&
            settings.resolved_glyph_mode() == ui::GlyphRasterMode::SubpixelQuantized,
        "glyph_mode=auto 遵循平台注入默认值");

  check(!settings.tab_wrap(), "默认关闭标签栏自动换行（与 VS Code 一致走横向滚动）");
  core::Json jtw = core::Json::object();
  jtw.set("tab_wrap", core::Json(true));
  settings.load(jtw);
  const core::Json saved_tab_wrap = settings.save();
  check(settings.tab_wrap() && saved_tab_wrap.find("tab_wrap")->boolean(),
        "设置加载与保存 tab_wrap 开关");

  check(settings.ui_scale() == 0.0, "默认界面缩放为自动（0.0）");
  {
    core::Json jsc = core::Json::object();
    jsc.set("ui_scale", core::Json("150%"));
    settings.load(jsc);
    check(std::abs(settings.ui_scale() - 1.5) < 1e-4, "设置加载百分比字符串 150% 解析为 1.5");
    jsc.set("ui_scale", core::Json(2.0));
    settings.load(jsc);
    const core::Json saved_scale_2x = settings.save();
    check(std::abs(settings.ui_scale() - 2.0) < 1e-4 &&
              std::abs(saved_scale_2x.find("ui_scale")->number() - 2.0) < 1e-4,
          "设置加载与保存数值倍率 2.0");
    jsc.set("ui_scale", core::Json("auto"));
    settings.load(jsc);
    const core::Json saved_scale_auto = settings.save();
    check(settings.ui_scale() == 0.0 && saved_scale_auto.find("ui_scale")->str() == "auto",
          "设置加载与保存 auto 回退为 0.0");
  }

  ui::DiffView diff_tab;
  diff_tab.set_metrics(8, 16, 20, 14);
  diff_tab.place({0, 0, 800, 300});
  diff_tab.set_show_title(false);
  diff_tab.open("9e5b094  demo.cpp  (提交对比)", "old\n", "new\n");
  RecordingPainter dp_notitle;
  diff_tab.draw(dp_notitle, theme);
  bool has_before = false, has_after = false, has_dup_title = false;
  for (const std::string& txt : dp_notitle.texts) {
    if (txt == "修改前") has_before = true;
    if (txt == "修改后") has_after = true;
    if (txt.find("9e5b094") != std::string::npos) has_dup_title = true;
  }
  check(has_before && has_after && !has_dup_title,
        "DiffView 托管标签时不再重复渲染标题文字而改标修改前/修改后");
  check(!diff_tab.mouse_move_changed(120, 120),
        "DiffView 鼠标在代码区空闲移动时不触发无效悬停重绘");
  check(diff_tab.mouse_move_changed(782, 14) && !diff_tab.mouse_move_changed(783, 14),
        "DiffView 悬停关闭按钮只在进入/离开瞬间触发重绘");

  ui::DiffView diff_inline;
  diff_inline.set_metrics(8, 16, 20, 14);
  diff_inline.place({0, 0, 800, 300});
  diff_inline.open("inline", "int alpha = 1;\n", "int beta = 1;\n");
  RecordingPainter dp_inline;
  diff_inline.draw(dp_inline, theme);
  bool has_green_bar = false, has_red_bar = false;
  for (size_t i = 0; i < dp_inline.fills.size(); ++i) {
    if (std::abs(dp_inline.fills[i].w - 3.0) < 0.1) {
      if (dp_inline.fill_colors[i].g > dp_inline.fill_colors[i].r) has_green_bar = true;
      if (dp_inline.fill_colors[i].r > dp_inline.fill_colors[i].g) has_red_bar = true;
    }
  }
  check(has_green_bar && has_red_bar,
        "DiffView 采用 Rebased/VS Code 风格红删绿增 3px 边条与配色");
  core::Json j2 = core::Json::object();
  j2.set("glyph_mode", core::Json("default"));
  settings.load(j2);
  check(settings.glyph_mode() == "default" &&
            settings.resolved_glyph_mode() == ui::GlyphRasterMode::Default,
        "glyph_mode=default 可强制保留标准抗锯齿");
  j2.set("glyph_mode", core::Json("subpixel_quantized"));
  settings.load(j2);
  check(settings.glyph_mode() == "subpixel_quantized" &&
            settings.resolved_glyph_mode() == ui::GlyphRasterMode::SubpixelQuantized,
        "glyph_mode=subpixel_quantized 正确解析");
  core::Json legacy = core::Json::object();
  legacy.set("vnc_glyph_mode", core::Json("quantized"));
  settings.load(legacy);
  check(settings.glyph_mode() == "subpixel_quantized" &&
            settings.resolved_glyph_mode() == ui::GlyphRasterMode::SubpixelQuantized,
        "旧配置 vnc_glyph_mode=quantized 向后兼容迁移到 subpixel_quantized");
  j2.set("glyph_mode", core::Json("aliased"));
  settings.load(j2);
  const core::Json s2 = settings.save();
  const core::Json* gm = s2.find("glyph_mode");
  check(gm && gm->is_string() && gm->str() == "aliased" &&
            settings.resolved_glyph_mode() == ui::GlyphRasterMode::Aliased,
        "glyph_mode=aliased 正确解析并持久化");
}

void test_image_browser_gallery() {
  std::vector<ui::ImageBrowserItem> items;
  for (int i = 0; i < 20; ++i) {
    ui::ImageBrowserItem item;
    item.name = "img" + std::to_string(i) + ".png";
    item.path = "/gallery/" + item.name;
    item.relative_path = "images/" + item.name;
    item.source_width = 640;
    item.source_height = 480;
    item.thumbnail.assign(16, 255);
    item.thumb_width = 2;
    item.thumb_height = 2;
    item.decodable = true;
    items.push_back(std::move(item));
  }
  std::string opened;
  ui::ImageBrowserTabContent browser(
      "image-browser:/gallery", "gallery", std::move(items), false,
      [&](const std::string& path) { opened = path; });
  browser.set_metrics(8.0, 16.0, 20.0, 15.0);
  browser.set_smooth_scroll(false);
  browser.place({0, 0, 800, 600});
  const ui::Theme theme = ui::resolve_theme("Quanta Light");
  RecordingPainter p;
  browser.draw(p, theme, {0, 0, 800, 600}, false);
  auto has_text = [&](std::string_view needle) {
    return std::any_of(
        p.texts.begin(), p.texts.end(),
        [&](const std::string& text) { return text.find(needle) != std::string::npos; });
  };
  check(browser.kind() == ui::TabKind::ImageBrowser && browser.title() == "图片浏览" &&
            browser.key() == "image-browser:/gallery",
        "图片浏览：标签类型、标题与 key 正确");
  check(has_text("20 张图片") && has_text("img0.png") && has_text("gallery"),
        "图片浏览：绘制图片数、缩略图文件名与范围");

  auto click_control = [&](const std::string& label) {
    for (size_t i = 0; i < p.texts.size(); ++i) {
      if (p.texts[i] != label) continue;
      const double x = p.text_xs[i] + 2.0;
      const double y = p.text_ys[i] - p.ascent() + p.line_height() / 2.0;
      browser.mouse_move(static_cast<int>(x), static_cast<int>(y));
      browser.mouse_down(static_cast<int>(x), static_cast<int>(y), false, false, false);
      return true;
    }
    return false;
  };
  const double zoom_before = browser.thumbnail_zoom();
  check(zoom_before == 1.0 && click_control("+") && browser.thumbnail_zoom() > zoom_before,
        "图片浏览：点击 + 放大缩略图");
  p.texts.clear();
  p.text_xs.clear();
  p.text_ys.clear();
  browser.draw(p, theme, {0, 0, 800, 600}, false);
  check(has_text("115%"), "图片浏览：缩放百分比随按钮更新");
  check(click_control("-") && std::abs(browser.thumbnail_zoom() - zoom_before) < 0.001,
        "图片浏览：点击 - 缩小缩略图");
  ui::KeyEvent plus_key;
  plus_key.text = "+";
  browser.key(plus_key);
  check(browser.thumbnail_zoom() > zoom_before, "图片浏览：按 + 放大缩略图");
  const double zoom_after_plus = browser.thumbnail_zoom();
  browser.scroll(1.0, false, true, 400, 300);
  check(std::abs(browser.thumbnail_zoom() - zoom_after_plus) < 0.001,
        "图片浏览：Ctrl+滚轮不改变缩略图缩放（留给全局界面缩放）");
  browser.set_thumbnail_zoom(1.0);
  p.texts.clear();
  p.text_xs.clear();
  p.text_ys.clear();
  browser.draw(p, theme, {0, 0, 800, 600}, false);

  browser.scroll(3.0, false, false, 400, 300);
  check(browser.scroll_pos() > 0.0, "图片浏览：滚轮可滚动画廊网格");
  p.texts.clear();
  p.text_xs.clear();
  p.text_ys.clear();
  browser.draw(p, theme, {0, 0, 800, 600}, false);
  int entry = -1;
  for (size_t i = 0; i < p.texts.size(); ++i) {
    if (p.texts[i].rfind("img", 0) == 0 && p.texts[i].find(".png") != std::string::npos &&
        p.text_ys[i] > 100.0 && p.text_ys[i] < 580.0) {
      entry = static_cast<int>(i);
      break;
    }
  }
  check(entry >= 0, "图片浏览：滚动后仍有可见的缩略图项");
  if (entry >= 0) {
    const double x = p.text_xs[static_cast<size_t>(entry)] + 4.0;
    const double y = p.text_ys[static_cast<size_t>(entry)] - p.ascent() +
                     p.line_height() / 2.0;
    browser.mouse_move(static_cast<int>(x), static_cast<int>(y));
    check(browser.hover_cursor(0, 0) == 4, "图片浏览：悬停缩略图显示可点击手型");
    browser.mouse_down(static_cast<int>(x), static_cast<int>(y), false, false, false);
    check(!opened.empty() && opened.find(p.texts[static_cast<size_t>(entry)]) !=
                                 std::string::npos,
          "图片浏览：点击滚动后的缩略图打开对应图片");
  }
  browser.scroll(100.0, false, false, 400, 300);
  p.texts.clear();
  browser.draw(p, theme, {0, 0, 800, 600}, false);
  check(has_text("img19.png") && !has_text("img0.png"),
        "图片浏览：滚动到底部显示最后一行缩略图");

  // 高倍缩放（225% → 300%）缩略图应继续放大，不再被卡片/缩略图高度上限卡住。
  struct ThumbPainter : public RecordingPainter {
    void image(ui::Rect dst, const unsigned char*, int sw, int sh) override {
      rects.push_back(dst);
      srcs.emplace_back(sw, sh);
    }
    std::vector<ui::Rect> rects;
    std::vector<std::pair<int, int>> srcs;
  };
  const auto max_thumb_w = [&](double zoom) {
    browser.set_thumbnail_zoom(zoom);
    ThumbPainter tp;
    browser.draw(tp, theme, {0, 0, 800, 600}, false);
    double best = 0.0;
    for (const ui::Rect& r : tp.rects) best = std::max(best, r.w);
    return best;
  };
  const double thumb_225 = max_thumb_w(2.25);
  const double thumb_300 = max_thumb_w(3.0);
  check(thumb_225 > 200.0 && thumb_300 > thumb_225 * 1.2,
        "图片浏览：225%→300% 缩略图继续等比放大而非停在上限");

  // 高清缩略图按需请求：高倍缩放时生成更大分辨率请求，替换后以高清源尺寸绘制且不重复请求。
  browser.set_thumbnail_zoom(3.0);
  ThumbPainter before_hi;
  browser.draw(before_hi, theme, {0, 0, 800, 600}, false);
  const auto hi_requests = browser.take_thumbnail_requests();
  check(!hi_requests.empty() && hi_requests[0].width > 200 && hi_requests[0].height > 100,
        "图片浏览：高倍缩放时生成高清缩略图请求");
  if (!hi_requests.empty()) {
    const auto req = hi_requests[0];
    std::vector<unsigned char> hi(static_cast<size_t>(req.width) * req.height * 4, 0xdd);
    browser.set_item_thumbnail(req.path, std::move(hi), req.width, req.height);
    ThumbPainter after_hi;
    browser.draw(after_hi, theme, {0, 0, 800, 600}, false);
    bool used_hi = false;
    for (const auto& src : after_hi.srcs)
      if (src.first == req.width && src.second == req.height) used_hi = true;
    check(used_hi, "图片浏览：高清缩略图替换后以更高分辨率绘制");
    check(browser.take_thumbnail_requests().empty(),
          "图片浏览：已有足够分辨率后不重复发起缩略图请求");
  }
}

void test_lsp_folding_ranges_override_indent() {
  core::Document doc = core::Document::blank();
  doc.insert(0, "alpha\n  beta\n  gamma\ndelta\n");
  ui::Theme theme{};
  ui::EditorView view(doc, theme);
  view.set_metrics(8, 16, 20, 15);
  view.resize(800, 600);
  view.set_folds(true);
  RecordingPainter painter;
  view.draw(painter);
  const auto has_range = [&](int start, int end) {
    return std::find(view.fold_ranges().begin(), view.fold_ranges().end(),
                     std::make_pair(start, end)) != view.fold_ranges().end();
  };
  view.set_folding_ranges({{0, 3}}, doc.version());
  view.draw(painter);
  check(has_range(0, 3), "LSP 折叠区间覆盖缩进启发式");
  doc.insert(0, "// top\n");
  view.draw(painter);
  check(!has_range(0, 3), "文档版本变化后 LSP 折叠区间自动失效");
  view.set_folding_ranges({{0, 5}}, doc.version());
  view.draw(painter);
  check(has_range(0, 5), "新版本 LSP 折叠区间生效");
}

void test_incremental_highlight_matches_full() {
  const std::string code =
      "#include <vector>\n"
      "int main() {\n"
      "  int x = 1; /* block\n"
      "     continuation */\n"
      "  const char* s = \"str\";\n"
      "  // line comment\n"
      "  return x;\n"
      "}\n";
  core::Document doc = core::Document::blank();
  doc.insert(0, code);
  ui::Theme theme{};
  ui::EditorView view(doc, theme);
  view.set_lang(core::Lang::Cpp);
  view.set_metrics(8, 16, 20, 15);
  view.resize(900, 600);
  RecordingPainter painter;
  const auto same_as_full = [&] {
    std::vector<core::Span> full;
    core::highlight(doc.text(), view.lang(), full);
    return view.spans() == full;
  };
  const auto depth_same_as_full = [&] {
    std::vector<core::Span> full;
    core::highlight(doc.text(), view.lang(), full);
    const std::string& text = doc.text();
    size_t sp = 0;
    int depth = 0;
    for (int row = 0; row < doc.line_count(); ++row) {
      if (view.row_depth_at(row) != depth) return false;
      const size_t lb = doc.line_begin(row);
      const size_t le = doc.line_end(row);
      for (size_t i = lb; i < le; ++i) {
        while (sp < full.size() && full[sp].end <= i) ++sp;
        const bool skip = sp < full.size() && full[sp].begin <= i &&
                          (full[sp].tok == core::Tok::String || full[sp].tok == core::Tok::Comment ||
                           full[sp].tok == core::Tok::Preproc);
        if (skip) continue;
        const char c = text[i];
        if (c == '(' || c == '[' || c == '{') ++depth;
        else if ((c == ')' || c == ']' || c == '}') && depth > 0) --depth;
      }
    }
    return view.row_depth_at(doc.line_count()) == depth;
  };
  view.draw(painter);
  check(same_as_full(), "增量高亮初始扫描与全量一致");
  check(depth_same_as_full(), "增量括号深度初始扫描与全量一致");

  size_t pos = doc.text().find("x = 1") + 4;
  doc.insert(pos, "23");
  view.draw(painter);
  check(same_as_full(), "行内插入后增量高亮与全量一致");

  pos = doc.text().find("continuation") + 3;
  doc.insert(pos, "XYZ");
  view.draw(painter);
  check(same_as_full(), "块注释内编辑后增量高亮与全量一致");

  pos = doc.text().find("const char");
  doc.insert(pos, "\n");
  view.draw(painter);
  check(same_as_full(), "插入换行后增量高亮与全量一致");

  const size_t comment = doc.text().find(" continuation */");
  if (comment != std::string::npos) {
    const size_t end = doc.text().find('\n', comment);
    doc.splice(comment, end == std::string::npos ? doc.text().size() : end + 1, "");
    view.draw(painter);
    check(same_as_full(), "删除块注释续行后增量高亮与全量一致");
  }

  pos = doc.text().rfind('}');
  doc.insert(pos, "  int y = 2;\n");
  view.draw(painter);
  check(same_as_full(), "注释之后继续编辑增量高亮与全量一致");

  std::vector<core::Edit> edits;
  edits.push_back({0, 0, "// top\n"});
  edits.push_back({doc.text().size(), doc.text().size(), "\n// end\n"});
  doc.apply_edits(std::move(edits));
  view.draw(painter);
  check(same_as_full(), "批量编辑回退全量后高亮一致");

  core::Document py = core::Document::blank();
  py.insert(0, "x = 1\ns = \"\"\"multi\nline\"\"\"\nprint(x)\n");
  ui::EditorView py_view(py, theme);
  py_view.set_lang(core::Lang::Python);
  py_view.set_metrics(8, 16, 20, 15);
  py_view.resize(900, 600);
  py_view.draw(painter);
  const auto py_same = [&] {
    std::vector<core::Span> full;
    core::highlight(py.text(), py_view.lang(), full);
    return py_view.spans() == full;
  };
  check(py_same(), "Python 三引号初始扫描与全量一致");
  pos = py.text().find("line") + 2;
  py.insert(pos, "ADDED");
  py_view.draw(painter);
  check(py_same(), "三引号字符串内编辑后增量高亮与全量一致");
  pos = py.text().find("print");
  py.insert(pos, "y = 2\n");
  py_view.draw(painter);
  check(py_same(), "三引号之后编辑增量高亮与全量一致");

  // 随机编辑压力：每步都和全量高亮逐片段比对，覆盖换行、引号、注释符、花括号等。
  std::mt19937 rng(1234567);
  const std::string alphabet = "ab c/*\"'\n`{}[]()#";
  bool random_ok = true;
  for (int iteration = 0; iteration < 300 && random_ok; ++iteration) {
    const std::string& text = doc.text();
    const size_t at = text.empty() ? 0 : static_cast<size_t>(rng() % (text.size() + 1));
    if ((rng() % 4) == 0 && at < text.size()) {
      const size_t len = 1 + static_cast<size_t>(rng() % std::min<size_t>(8, text.size() - at));
      doc.splice(at, at + len, "");
    } else {
      std::string inserted;
      const int count = static_cast<int>(rng() % 5);
      for (int k = 0; k < count; ++k)
        inserted.push_back(alphabet[static_cast<size_t>(rng() % alphabet.size())]);
      doc.insert(at, inserted);
    }
    view.draw(painter);
    if (!same_as_full() || !depth_same_as_full()) {
      random_ok = false;
      std::printf("增量高亮在随机编辑 #%d 后与全量不一致（pos=%zu）\n", iteration, at);
    }
  }
  check(random_ok, "随机编辑 300 次后增量高亮始终与全量一致");

  core::Document md = core::Document::blank();
  md.insert(0, "# 标题\n```cpp\nint x = 1;\n```\n[链接](x)\n");
  ui::EditorView md_view(md, theme);
  md_view.set_lang(core::Lang::Markdown);
  md_view.set_metrics(8, 16, 20, 15);
  md_view.resize(900, 600);
  md_view.draw(painter);
  const auto md_same = [&] {
    std::vector<core::Span> full;
    core::highlight(md.text(), md_view.lang(), full);
    return md_view.spans() == full;
  };
  check(md_same(), "Markdown 代码块初始扫描与全量一致");
  pos = md.text().find("int x");
  md.insert(pos, "y");
  md_view.draw(painter);
  check(md_same(), "Markdown 代码块内编辑后增量高亮与全量一致");
  pos = md.text().find("[链接]");
  md.insert(pos, "说明\n");
  md_view.draw(painter);
  check(md_same(), "Markdown 代码块之后编辑增量高亮与全量一致");

  core::Document html = core::Document::blank();
  html.insert(0, "<div>\n<!-- 注释\n继续 -->\n<p>x</p>\n");
  ui::EditorView html_view(html, theme);
  html_view.set_lang(core::Lang::Html);
  html_view.set_metrics(8, 16, 20, 15);
  html_view.resize(900, 600);
  html_view.draw(painter);
  const auto html_same = [&] {
    std::vector<core::Span> full;
    core::highlight(html.text(), html_view.lang(), full);
    return html_view.spans() == full;
  };
  check(html_same(), "HTML 注释初始扫描与全量一致");
  pos = html.text().find("继续");
  html.insert(pos, "再");
  html_view.draw(painter);
  check(html_same(), "HTML 注释内编辑后增量高亮与全量一致");
  pos = html.text().find("<p>");
  html.insert(pos, "<span>加</span>\n");
  html_view.draw(painter);
  check(html_same(), "HTML 注释之后编辑增量高亮与全量一致");
}

void test_zero_length_first_match_still_highlights() {
  core::Document doc = core::Document::blank();
  doc.insert(0, "alpha\nbeta\n");
  ui::Theme theme{};
  ui::EditorView view(doc, theme);
  view.set_metrics(8, 16, 20, 15);
  view.resize(800, 600);
  RecordingPainter before;
  view.draw(before);
  std::vector<size_t> starts;
  std::vector<size_t> lens;
  view.collect_matches("^", true, false, true, starts, lens);
  const bool has_zero_length = !lens.empty() && lens.front() == 0;
  view.set_matches(starts, lens, 0);
  RecordingPainter after;
  view.draw(after);
  check(has_zero_length && after.fills.size() >= before.fills.size() + starts.size(),
        "首个命中为零长度的正则（^）仍然画出全部命中高亮");
}

void test_block_selection_cjk_visual_columns() {
  core::Document doc = core::Document::blank();
  doc.insert(0, "中文AB\n中文ab\n");
  ui::Theme theme{};
  ui::EditorView view(doc, theme);
  view.set_metrics(8, 16, 20, 15);
  view.resize(800, 600);
  view.goto_position(0, 0);
  double x0 = 0;
  double y0 = 0;
  double h = 0;
  view.caret_view_rect(x0, y0, h);
  view.goto_position(0, 6);  // 「中文」之后（视觉第 4 列）
  view.block_begin();
  view.block_extend(x0 + 6 * 8.0, y0 + 20.0 * 1.5);
  check(view.has_multi() && view.all_selection_text() == "AB\nab",
        "矩形选择按视觉列对齐：中文行的列选不会把块选歪");
  view.paste_text("1\n2");
  check(doc.text() == "中文1\n中文2\n", "多行剪贴板按行分发给每个光标（块粘贴不再整块塞进每行）");
  check(view.undo() && doc.text() == "中文AB\n中文ab\n", "块粘贴按行分发只占一步撤销");
}

void test_editor_word_delete_cjk() {
  core::Document doc = core::Document::blank();
  doc.insert(0, "# 计算因子权重\nvalue = 1\n");
  ui::Theme theme{};
  ui::EditorView view(doc, theme);
  view.goto_position(0, 20);
  view.delete_word_backward();
  check(doc.text() == "# \nvalue = 1\n", "中文行尾 Ctrl+Backspace 只删中文词，不吞整行");
  view.goto_position(1, 0);
  view.delete_word_backward();
  check(doc.text() == "# \nvalue = 1\n", "行首按词退格不会跨行删掉上一行");
  view.goto_position(1, 0);
  view.move_word(-1, false);
  check(view.cursor_offset() == 0, "Ctrl+Left 可以从下一行行首跨行回到上一行词首");
}

void test_editor_unicode_word_selection() {
  core::Document doc = core::Document::blank();
  doc.insert(0, "，👨‍👩‍👧‍👦 word");
  ui::Theme theme{};
  ui::EditorView view(doc, theme);
  view.goto_position(0, 0);
  view.select_word_at_cursor();
  check(view.selection_text() == "，", "选择单词不会切断中文标点 UTF-8 字符");
  view.goto_position(0, 3);
  view.select_word_at_cursor();
  check(view.selection_text() == "👨‍👩‍👧‍👦", "选择单词保留完整 Emoji 家庭字素簇");
  view.goto_position(0, std::string("，👨‍👩‍👧‍👦 ").size());
  view.select_word_at_cursor();
  check(view.selection_text() == "word", "普通英文单词选择行为保持不变");
}

void test_editor_bom_status() {
  namespace fs = std::filesystem;
  const fs::path file = fs::current_path() / "build" / "agent" /
      ("quanta-bom-status-" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".txt");
  std::error_code create_ec;
  fs::create_directories(file.parent_path(), create_ec);
  const std::string bytes = "\xEF\xBB\xBF" "text\n";
  if (!core::write_all(core::from_path(file), bytes)) {
    check(false, "BOM 状态测试创建临时文件");
    return;
  }
  core::Document doc = core::Document::open(core::from_path(file));
  ui::Theme theme{};
  ui::EditorView view(doc, theme);
  view.set_metrics(8, 16, 20, 14);
  view.resize(800, 600);
  RecordingPainter painter;
  view.draw(painter);
  const bool shown = std::any_of(painter.texts.begin(), painter.texts.end(), [](const auto& text) {
    return text.find("UTF-8 BOM") != std::string::npos;
  });
  check(shown, "状态栏明确显示 UTF-8 BOM");
  std::error_code ec;
  fs::remove(file, ec);
}

void test_editor_emoji_cursor_graphemes() {
  const std::string family = "👨‍👩‍👧‍👦";
  core::Document doc = core::Document::blank();
  doc.insert(0, family + "x");
  ui::Theme theme{};
  ui::EditorView view(doc, theme);
  view.set_metrics(8, 16, 20, 14);
  view.resize(800, 600);
  view.move(1, 0, false);
  check(view.cursor_offset() == family.size(), "右键一次越过整个家庭 Emoji");
  view.move(1, 0, false);
  view.backspace();
  check(doc.text() == family, "字素簇导航后 Backspace 先删除普通后缀");
  view.backspace();
  check(doc.text().empty(), "Backspace 一次删除完整家庭 Emoji");
  doc.insert(0, family + "x");
  view.goto_position(0, 0);
  view.delete_forward();
  check(doc.text() == "x", "Delete 一次删除完整家庭 Emoji 并保留后缀");

  doc.insert(1, family);
  view.goto_position(0, 1);
  double x0 = 0;
  double y0 = 0;
  double height = 0;
  view.caret_view_rect(x0, y0, height);
  size_t hit = 0;
  view.offset_at_point(x0 + 20, y0, hit);
  check(hit == 1, "点击家庭 Emoji 前半段吸附到字素簇开头");
  view.offset_at_point(x0 + 50, y0, hit);
  check(hit == 1 + family.size(), "点击家庭 Emoji 后半段吸附到字素簇末尾");
}

void test_editor_vertical_utf8_boundary() {
  core::Document doc = core::Document::blank();
  doc.insert(0, "ab\n中文\n");
  ui::Theme theme{};
  ui::EditorView view(doc, theme);
  view.set_metrics(8, 16, 20, 14);
  view.goto_position(0, 2);
  view.move(0, 1, false);
  check(view.cursor_offset() == doc.line_begin(1) + 3,
        "英文行垂直移动到中文行时保持视觉列并落在完整字符后");
  view.delete_forward();
  check(doc.text() == "ab\n中\n", "视觉列导航后 Delete 删除完整中文而不是残留字节");
  core::Document ascii = core::Document::blank();
  ascii.insert(0, "ab\nxy\n");
  ui::EditorView ascii_view(ascii, theme);
  ascii_view.set_metrics(8, 16, 20, 14);
  ascii_view.goto_position(0, 1);
  ascii_view.move(0, 1, false);
  check(ascii_view.cursor_offset() == ascii.line_begin(1) + 1,
        "等宽 ASCII 行之间的垂直列位置保持不变");
  core::Document scrolled = core::Document::blank();
  scrolled.insert(0, std::string(200, 'a') + "\n" + std::string(200, 'b'));
  ui::EditorView scrolled_view(scrolled, theme);
  scrolled_view.set_metrics(8, 16, 20, 14);
  scrolled_view.resize(800, 600);
  scrolled_view.to_line_end(false);
  for (int i = 0; i < 100; ++i) scrolled_view.move(-1, 0, false);
  const bool was_scrolled = scrolled_view.horizontal_scroll() > 0;
  scrolled_view.move(0, 1, false);
  check(was_scrolled && scrolled_view.cursor_offset() == scrolled.line_begin(1) + 100,
        "水平滚动时垂直导航不会重复计算滚动偏移");
}

void test_editor_tab_width() {
  core::Document doc = core::Document::blank();
  doc.insert(0, "\tX\n");
  ui::Theme theme{};
  ui::EditorView view(doc, theme);
  view.set_metrics(8, 16, 20, 14);
  view.resize(800, 600);
  view.goto_position(0, 0);
  double x0 = 0;
  double y0 = 0;
  double height = 0;
  view.caret_view_rect(x0, y0, height);
  view.goto_position(0, 2);
  double x1 = 0;
  double y1 = 0;
  view.caret_view_rect(x1, y1, height);
  check(x1 - x0 == 40, "Tab 与后续字符按四个缩进空格计算光标位置");
  RecordingPainter painter;
  view.draw(painter);
  check(std::find(painter.texts.begin(), painter.texts.end(), "    X") != painter.texts.end() &&
            std::none_of(painter.texts.begin(), painter.texts.end(), [](const std::string& text) {
              return text.find('\t') != std::string::npos;
            }),
        "编辑器绘制展开 Tab 而不是把控制字符交给 Cairo");
  core::Document vertical = core::Document::blank();
  vertical.insert(0, "ab\n\tb");
  ui::EditorView vertical_view(vertical, theme);
  vertical_view.set_metrics(8, 16, 20, 14);
  vertical_view.resize(800, 600);
  vertical_view.goto_position(0, 2);
  vertical_view.move(0, 1, false);
  check(vertical_view.cursor_offset() == vertical.line_begin(1) + 1,
        "垂直导航在 Tab 中点映射到合法边界");
}

void test_editor_newline_indent_width() {
  core::Document doc = core::Document::blank();
  doc.insert(0, "if (ready) {");
  ui::Theme theme{};
  ui::EditorView view(doc, theme);
  view.set_indent_width(2);
  view.goto_position(0, doc.line_end(0));
  view.newline();
  check(doc.text() == "if (ready) {\n  ", "自动换行按当前设置增加两个空格缩进");
  core::Document braces = core::Document::blank();
  braces.insert(0, "{}");
  ui::EditorView braces_view(braces, theme);
  braces_view.set_indent_width(2);
  braces_view.goto_position(0, 1);
  braces_view.newline();
  check(braces.text() == "{\n  \n}" && braces_view.cursor_offset() == 4,
        "花括号之间换行按当前缩进宽度放置光标");
  core::Document plain = core::Document::blank();
  plain.insert(0, "  value");
  ui::EditorView plain_view(plain, theme);
  plain_view.set_indent_width(2);
  plain_view.goto_position(0, plain.line_end(0));
  plain_view.newline();
  check(plain.text() == "  value\n  ", "普通换行只继承原缩进而不额外增加一级");
  core::Document tabbed = core::Document::blank();
  ui::EditorView tabbed_view(tabbed, theme);
  tabbed_view.set_use_tabs(true);
  tabbed_view.tab();
  check(tabbed.text() == "\t", "启用使用 Tab 缩进后 Tab 键插入制表符");
  tabbed_view.insert_text("{");
  tabbed_view.newline();
  check(tabbed.text() == "\t{\n\t\t", "Tab 模式下自动换行沿用并增加一级 Tab 缩进");
  core::Document indented = core::Document::blank();
  indented.insert(0, "x");
  ui::EditorView indent_view(indented, theme);
  indent_view.set_use_tabs(true);
  indent_view.indent_lines(1);
  check(indented.text() == "\tx", "Tab 模式下批量增加缩进插入 Tab");
}

void test_editor_line_end_cursors() {
  core::Document doc = core::Document::blank();
  doc.insert(0, "a\nb\nc\n");
  ui::Theme theme{};
  ui::EditorView view(doc, theme);
  view.set_metrics(8, 16, 20, 14);
  view.resize(800, 600);
  view.select_range(doc.line_begin(0), doc.line_begin(2));
  view.add_cursor_to_line_ends();
  view.insert_text(";");
  check(doc.text() == "a;\nb;\nc\n",
        "多行选区结束于行首时不会给未选中的下一行添加光标");
}

void test_editor_overlapping_selections() {
  core::Document doc = core::Document::blank();
  doc.insert(0, "ab--abTAIL");
  ui::Theme theme{};
  ui::EditorView view(doc, theme);
  view.select_range(0, 2);
  view.select_next_occurrence();
  view.select_range(1, 6);  // 等价于 Shift 扩展主选区后与首个匹配项重叠。
  check(view.all_selection_text() == "ab--ab", "重叠多选区复制不会重复包含相同文本");
  view.insert_text("Q");
  check(doc.text() == "QTAIL", "重叠多选区批量替换只插入一次且保留后缀");
  view.undo();
  check(doc.text() == "ab--abTAIL" && view.all_selection_text() == "ab--ab",
        "重叠选区批量替换一次撤销并恢复多选");
}

void test_editor_single_selection_undo() {
  const std::string original = "value = \"旧文本\"\nprint(value)\n";
  const std::string replaced = "替换后的完整内容\n";
  core::Document doc = core::Document::blank();
  doc.insert(0, original);
  ui::Theme theme{};
  ui::EditorView view(doc, theme);
  view.select_all();
  view.insert_text(replaced);
  check(doc.text() == replaced, "单选区粘贴替换完整原文");
  check(view.undo() && doc.text() == original && view.selection_text() == original &&
            view.cursor_offset() == original.size(),
        "单选区替换一次撤销恢复原文和原始全选");
  check(view.redo() && doc.text() == replaced && !view.has_selection() &&
            view.cursor_offset() == replaced.size(),
        "单选区替换重做恢复插入后的光标");
  view.to_file_start(false);
  view.type_char('Z');
  check(view.cursor_offset() == 1, "普通输入后光标位于新字符之后");
  check(view.undo() && view.cursor_offset() == 0, "普通插入撤销恢复输入前光标");
  check(view.redo() && view.cursor_offset() == 1, "普通插入重做恢复输入后光标");
}

void test_editor_unicode_next_occurrence() {
  core::Document doc = core::Document::blank();
  doc.insert(0, "中 x 中");
  ui::Theme theme{};
  ui::EditorView view(doc, theme);
  view.select_next_occurrence();
  check(view.selection_text() == "中", "Ctrl+D 首次选择完整中文 UTF-8 字符");
  view.select_next_occurrence();
  check(view.has_multi(), "Ctrl+D 再次执行加入下一个中文匹配项");
  view.insert_text("文");
  check(doc.text() == "文 x 文", "中文匹配项可通过多光标同时替换");
  view.undo();
  check(doc.text() == "中 x 中" && view.has_multi() && view.all_selection_text() == "中\n中",
        "中文多处匹配替换一次撤销并恢复多光标选区");
}

void test_editor_external_history_isolation() {
  namespace fs = std::filesystem;
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path root = fs::temp_directory_path() / ("quanta-reload-view-" + std::to_string(stamp));
  fs::create_directories(root);
  const fs::path path = root / "reload.txt";
  core::write_all(core::from_path(path), "old\n");
  core::Document doc = core::Document::open(core::from_path(path));
  ui::Theme theme{};
  ui::EditorView view(doc, theme);
  view.select_all();
  view.insert_text("before reload\n");
  core::write_all(core::from_path(path), "external\n");
  doc.reload();
  view.sync_to_document();
  check(doc.text() == "external\n" && !view.has_selection() && !view.has_multi(),
        "外部重载同步清理旧主选区和多光标");
  check(!view.undo() && doc.text() == "external\n", "外部重载后不能撤销回旧文档");
  view.insert_text("N");
  check(view.undo() && doc.text() == "external\n" && !doc.dirty(),
        "重载后的编辑只撤销到本次外部基线");
  view.redo();
  view.undo();  // 先回到干净状态：只有干净文档切编码才会重新解码并清空历史

  core::write_all(core::from_path(path), "encoded\n");
  core::Document::set_codec([](const std::string&, const std::string& data, bool) { return data; });
  doc.set_encoding("GBK");
  view.sync_to_document();
  core::Document::set_codec(nullptr);
  check(doc.text() == "encoded\n" && !view.undo() && doc.text() == "encoded\n",
        "编码切换后旧撤销历史同样隔离");
  view.insert_text("E");
  check(view.undo() && doc.text() == "encoded\n" && !doc.dirty(),
        "编码切换后的编辑只回到新编码基线");
  // 脏文档切编码不能拿磁盘内容覆盖未保存修改（这是数据安全回归）。
  view.insert_text("KEEP");
  doc.set_encoding("UTF-8");
  check(doc.text().find("KEEP") != std::string::npos && doc.dirty(),
        "脏文档切换显示编码时保留未保存编辑");
  std::error_code ec;
  fs::remove_all(root, ec);
}

void test_editor_view_history_scroll_and_limit() {
  ui::Theme theme{};
  std::string lines;
  for (int i = 0; i < 220; ++i) lines += "line " + std::to_string(i) + "\n";
  core::Document doc = core::Document::blank();
  doc.insert(0, lines);
  ui::EditorView view(doc, theme);
  view.set_metrics(8, 16, 20, 14);
  view.resize(800, 220);
  view.goto_position(180, 0);
  const int old_scroll = view.scroll_row();
  const size_t old_cursor = view.cursor_offset();
  check(old_scroll > 0, "长文档撤销测试建立非零滚动位置");
  view.type_char('X');
  view.scroll_rows(-100);
  check(view.undo() && view.scroll_row() == old_scroll && view.cursor_offset() == old_cursor,
        "长文档撤销恢复编辑前滚动位置和光标");
  check(view.redo() && view.cursor_offset() == old_cursor + 1 &&
            doc.text().substr(old_cursor, 1) == "X",
        "长文档重做恢复编辑后的光标和内容");

  core::Document capped_doc = core::Document::blank();
  ui::EditorView capped(capped_doc, theme);
  for (int i = 0; i < 260; ++i) {
    capped.type_char('x');
    capped_doc.end_undo_group();
  }
  int undone = 0;
  while (capped.undo()) ++undone;
  check(undone == 200 && capped_doc.text() == std::string(60, 'x') &&
            capped.cursor_offset() == 60,
        "超过历史上限后文本和光标保留一致的两百步撤销");
  for (int i = 0; i < undone; ++i) capped.redo();
  check(capped_doc.text() == std::string(260, 'x') && capped.cursor_offset() == 260,
        "达到历史上限后仍能完整重做所有保留步骤");
}

void test_editor_horizontal_scroll() {
  core::Document doc = core::Document::blank();
  doc.insert(0, std::string(1000, 'a'));
  ui::Theme theme{};
  ui::EditorView view(doc, theme);
  view.set_metrics(8, 16, 20, 14);
  view.resize(800, 600);
  view.to_line_end(false);
  view.move(-1, 0, false);
  check(view.horizontal_scroll() > 0, "长行末尾光标触发水平滚动");
  double x = 0;
  double y = 0;
  double h = 0;
  check(view.caret_view_rect(x, y, h) && x > 400 && x < 720,
        "水平滚动后光标保持在可视编辑区");
  size_t hit = 0;
  check(view.offset_at_point(x, y, hit) && hit == 999,
        "水平滚动后的鼠标命中映射到原文字节偏移");
  check(!view.text_offset_at_point(x + 200, y, hit) && !view.text_offset_at_point(4, y, hit) &&
            !view.text_offset_at_point(x - 4, y + 60, hit),
        "text_offset_at_point 在行尾空白/行号槽/文末空区不触发虚构代码命中");
  double screen_x = 0;
  double screen_y = 0;
  view.cursor_screen(screen_x, screen_y);
  check(screen_x == x && screen_y == y, "IME 与光标共用水平滚动坐标");
  view.goto_position(0, 0);
  check(view.horizontal_scroll() == 0, "回到行首后水平滚动归零");
  view.scroll_horizontal(400);
  check(view.horizontal_scroll() == 400 && view.cursor_offset() == 0,
        "手动水平滚动不移动文本光标");
  view.scroll_horizontal(-100);
  check(view.horizontal_scroll() == 300, "手动水平滚动支持向左回退");
  {
    RecordingPainter painter;
    view.draw(painter);
    const ui::Rect track = view.horizontal_scrollbar_rect();
    const ui::Rect thumb = view.horizontal_scrollbar_thumb_rect();
    check(view.horizontal_scrollbar_visible() && track.w > 50.0 && thumb.w >= 28.0 &&
              thumb.x >= track.x - 0.1 && thumb.x + thumb.w <= track.x + track.w + 0.1,
          "长行不折行时显示横向滚动条与滑块");
    check(view.on_hscrollbar(track.x + track.w / 2.0, track.y + track.h / 2.0),
          "横向滚动条轨道可命中");
    double grab = -1.0;
    check(view.hscrollbar_grab(thumb.x + 5.0, thumb.y + thumb.h / 2.0, grab) &&
              std::abs(grab - 5.0) < 0.01,
          "按住横向滑块能记录抓取偏移");
    view.hscrollbar_drag_to(track.x + track.w + 100.0, 0.0);
    check(view.horizontal_scroll() > 4000.0, "拖动横向滚动条可看到长行最右侧");
    view.hscrollbar_drag_to(track.x - 100.0, 0.0);
    check(view.horizontal_scroll() == 0, "拖动横向滚动条回到最左侧");
    view.hscrollbar_drag_to(track.x + track.w * 0.5, -1.0);
    check(view.horizontal_scroll() > 0 && view.horizontal_scroll() < 8000,
          "点击横向轨道空白处按滑块居中跳转");
  }
  view.scroll_horizontal(1000000);
  check(view.horizontal_scroll() <= 8000, "手动水平滚动不会进入无限空白");
  view.scroll_horizontal(-1000000);
  check(view.horizontal_scroll() == 0, "手动水平滚动最小值限制为零");
  view.goto_position(0, 999);
  check(view.horizontal_scroll() == 0, "任意跳转默认横向左对齐，水平滚动条回到最左端");
  view.set_word_wrap(true);
  check(view.horizontal_scroll() == 0 && !view.horizontal_scrollbar_visible(),
        "开启折行后清除水平滚动并隐藏横向滚动条");
  view.set_word_wrap(false);
  view.scroll_horizontal(400);
  view.goto_position_centered(0, 5);
  check(view.horizontal_scroll() == 0, "跳转居中定位时横向回到左对齐");

  {
    core::Document multi = core::Document::blank();
    std::string body = std::string(1000, 'a') + "\n";
    for (int i = 0; i < 80; ++i) body += "x\n";
    multi.insert(0, body);
    ui::EditorView mv(multi, theme);
    mv.set_metrics(8, 16, 20, 14);
    mv.resize(800, 600);
    mv.scroll_horizontal(400);
    mv.scroll_rows(30);
    RecordingPainter mp;
    mv.draw(mp);
    check(mv.horizontal_scroll() == 400 && mv.horizontal_scrollbar_visible(),
          "编辑器垂直滚动到短行后横向滚动位置与横向滚动条保持不变");
  }
}

void test_editor_inline_values_on_long_lines() {
  core::Document doc = core::Document::blank();
  doc.insert(0, std::string(200, 'a') + "\n");
  ui::Theme theme{};
  ui::EditorView view(doc, theme);
  view.set_metrics(8, 16, 20, 14);
  view.resize(800, 600);
  view.set_inline_values({{0, "x = 42"}});
  const auto shown = [&]() {
    RecordingPainter painter;
    view.draw(painter);
    for (const std::string& text : painter.texts)
      if (text.find("x = 42") != std::string::npos) return true;
    return false;
  };
  check(shown(), "超长非折行行的行内变量标签仍可见");
  view.set_word_wrap(true);
  check(shown(), "开启自动换行后超长行的行内变量标签仍可见");
  view.set_word_wrap(false);
  view.set_inline_values({});
  check(!shown(), "清空行内值后超长行不再显示变量标签");
}

void test_editor_long_line_draw_limit() {
  core::Document doc = core::Document::blank();
  doc.insert(0, std::string(1024 * 1024, 'a'));
  ui::Theme theme{};
  ui::EditorView view(doc, theme);
  view.set_metrics(8, 16, 20, 14);
  view.resize(800, 600);
  RecordingPainter painter;
  view.draw(painter);
  size_t draw_bytes = 0;
  for (const std::string& text : painter.texts) draw_bytes += text.size();
  check(draw_bytes < 4096, "编辑器超长行只提交可见前缀绘制");
  const bool bounded_frames = std::all_of(
      painter.frames.begin(), painter.frames.end(), [](const ui::Rect& rect) { return rect.w < 2000; });
  check(bounded_frames, "超长标识符不会产生整行高亮框");

  const auto begin = std::chrono::steady_clock::now();
  for (int i = 0; i < 20; ++i) view.draw(painter);
  const double ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - begin).count();
  std::printf("     1 MiB 长行连续绘制 20 帧耗时=%.2f ms\n", ms);
}

void test_match_result_limit() {
  core::Document doc = core::Document::blank();
  doc.insert(0, "aaaa");
  ui::Theme theme{};
  ui::EditorView view(doc, theme);
  std::vector<size_t> hits;
  std::vector<size_t> lens;
  std::vector<std::vector<std::string>> groups;
  bool truncated = false;
  view.collect_matches("x*", true, false, true, hits, lens, &groups, 3, &truncated);
  check(hits.size() == 3 && lens.size() == 3 && groups.size() == 3 && truncated &&
            hits[0] == 0 && hits[1] == 1 && hits[2] == 2,
        "正则命中超限时停止且捕获组保持对齐");

  view.collect_matches("a", true, false, false, hits, lens, nullptr, 4, &truncated);
  check(hits.size() == 4 && !truncated, "恰好达到命中上限不会误报截断");
  view.collect_matches("a", true, false, false, hits, lens, nullptr, 3, &truncated);
  check(hits.size() == 3 && truncated, "普通查找超过上限也会截断");

  ui::FindBar find;
  find.set_metrics(8, 16);
  find.place({0, 0, 800, 600});
  find.open(false, "x");
  find.set_status(1, 100000, true);
  RecordingPainter painter;
  find.draw(painter, theme);
  check(std::find(painter.texts.begin(), painter.texts.end(), "1/100000+") !=
            painter.texts.end(),
        "查找计数明确显示结果已截断");
}

void test_editor_highlight_version_cache() {
  core::Document doc = core::Document::blank();
  doc.insert(0, "int main() { return 0; }\n");
  ui::Theme theme{};
  ui::EditorView view(doc, theme);
  view.set_metrics(8, 16, 20, 14);
  view.resize(800, 600);
  RecordingPainter painter;
  view.draw(painter);
  check(!view.needs_highlight(), "初始高亮后文档版本缓存已对齐");

  doc.insert(0, "// changed\n");
  std::this_thread::sleep_for(std::chrono::milliseconds(320));
  check(view.needs_highlight(), "超过防抖期限后标记高亮待更新");
  view.draw(painter);
  check(!view.needs_highlight(), "重绘后高亮缓存重新对齐新版本");
}

void test_terminal_inline_image_adaptive() {
  class ImgPainter : public RecordingPainter {
   public:
    void image(ui::Rect r, const unsigned char*, int, int) override { images.push_back(r); }
    std::vector<ui::Rect> images;
  };
  ui::Theme theme{};
  ui::Terminal term;
  term.set_visible(true);
  term.set_metrics(9, 18, 20, 15);
  term.set_show_header(false);
  term.resize({0, 0, 380, 460});
  term.feed("In [1]: df.plot()\r\nOut[1]: <Axes>\r\n");
  std::vector<unsigned char> pixels(200 * 100 * 4, 0x7f);
  term.add_inline_image("figures/fig_0001.png", pixels, 200, 100);
  const auto aspect_ok = [](const ui::Rect& r) {
    return r.w > 0 && r.h > 0 && std::abs(r.w / r.h - 2.0) < 0.03;
  };
  ImgPainter p1;
  term.draw(p1, theme);
  check(p1.images.size() == 1 && aspect_ok(p1.images[0]) && p1.images[0].w <= 368.5,
        "终端内嵌图：按控制台宽度等比绘制");
  const ui::Rect r1 = p1.images[0];
  // 仅上下调整高度（宽度不变）：图片尺寸不能跟着缩放，只按视口裁剪。
  term.resize({0, 0, 380, 240});
  ImgPainter p_height;
  term.draw(p_height, theme);
  check(p_height.images.size() == 1 && aspect_ok(p_height.images[0]) &&
            std::abs(p_height.images[0].w - r1.w) < 0.5 &&
            std::abs(p_height.images[0].h - r1.h) < 0.5,
        "终端内嵌图：上下调整面板高度不改变图片尺寸");
  // 上下滚动：图片随文本滚动并裁剪，尺寸不变。
  term.key(key(ui::Key::PageUp, false, true));
  ImgPainter p_scrolled;
  term.draw(p_scrolled, theme);
  check(p_scrolled.images.size() == 1 && aspect_ok(p_scrolled.images[0]) &&
            std::abs(p_scrolled.images[0].w - r1.w) < 0.5 &&
            std::abs(p_scrolled.images[0].h - r1.h) < 0.5,
        "终端内嵌图：上下滚动不改变图片尺寸");
  term.key(key(ui::Key::PageDown, false, true));
  term.resize({0, 0, 380, 460});
  // 宽度变化：图片按面板宽度等比缩放。
  term.resize({0, 0, 260, 300});
  ImgPainter p2;
  term.draw(p2, theme);
  check(p2.images.size() == 1 && aspect_ok(p2.images[0]) && p2.images[0].w <= 228.5 &&
            std::abs(p2.images[0].w - 228.0) < 1.0,
        "终端内嵌图：面板变窄后按宽度等比缩小");
  term.resize({0, 0, 520, 500});
  ImgPainter p3;
  term.draw(p3, theme);
  check(p3.images.size() == 1 && aspect_ok(p3.images[0]) && p3.images[0].w <= 508.5 &&
            p3.images[0].w >= r1.w - 0.5,
        "终端内嵌图：面板变宽后保持比例并随宽度放大");
  // 又窄又矮：图片按宽度确定尺寸，不因可见高度变小而再次缩小。
  term.resize({0, 0, 260, 200});
  ImgPainter p4;
  term.draw(p4, theme);
  check(p4.images.size() == 1 && aspect_ok(p4.images[0]) &&
            std::abs(p4.images[0].w - 228.0) < 1.0 &&
            std::abs(p4.images[0].h - 114.0) < 1.0,
        "终端内嵌图：面板变矮不额外缩放图片，仅裁剪超出视口部分");
}

void test_terminal_trim_preserves_view_state() {
  const auto output = [](int begin, int end) {
    std::string text;
    for (int i = begin; i < end; ++i) text += "line" + std::to_string(i) + "\r\n";
    return text;
  };
  ui::Theme theme{};
  ui::Terminal terminal;
  terminal.set_visible(true);
  terminal.set_metrics(9, 18, 20, 15);
  terminal.resize({0, 0, 500, 100});
  terminal.feed(output(0, 6000));
  terminal.open_search();
  terminal.search_text("line5990");
  terminal.search_key(key(ui::Key::Enter));
  terminal.feed("line6000\r\n");
  RecordingPainter painter;
  terminal.draw(painter, theme);
  const int visible_match = static_cast<int>(
      std::count(painter.texts.begin(), painter.texts.end(), "line5990"));
  check(visible_match == 2 &&
            std::find(painter.texts.begin(), painter.texts.end(), "line6000") ==
                painter.texts.end(),
        "终端收到新输出后保持回滚搜索视口不乱跳");

  ui::Terminal selection(4096);
  selection.set_visible(true);
  selection.set_metrics(9, 18, 20, 15);
  selection.resize({0, 0, 500, 100});
  selection.feed(output(0, 20));
  selection.mouse_down(16, 56);
  selection.mouse_move(52, 56);
  selection.mouse_up();
  check(selection.selection_text() == "line", "终端裁剪测试建立初始选区");
  for (int i = 20; i < 3000; ++i) {
    selection.feed("row-" + std::to_string(i) + "-" + std::string(40, 'x') + "\r\n");
  }
  check(!selection.has_selection() || selection.selection_text() != "line",
        "终端回滚超限裁剪后清理指向旧内容的选区");
  selection.mouse_down(16, 56);
  selection.mouse_move(52, 56);
  selection.mouse_up();
  selection.clear();
  check(!selection.has_selection(), "终端清屏同步清理文本选区");
}

void test_terminal_utf8_selection() {
  ui::Terminal terminal;
  terminal.set_visible(true);
  terminal.set_metrics(10, 20, 20, 15);
  terminal.resize({0, 0, 500, 100});
  terminal.feed("A中B\n");
  terminal.mouse_down(16, 40);
  terminal.mouse_move(46, 40);  // A + 一个双宽中文字符的右边界。
  terminal.mouse_up();
  check(terminal.selection_text() == "A中", "终端按实际字形宽度选择完整 UTF-8 中文字符");
  terminal.clear_selection();
  terminal.mouse_down(26, 40);
  terminal.mouse_move(46, 40);
  terminal.mouse_up();
  check(terminal.selection_text() == "中", "终端可从 ASCII 与中文之间精确拖选");
  terminal.clear_selection();
  terminal.mouse_down(16, 40);
  terminal.mouse_move(16, 40);
  terminal.mouse_up();
  check(terminal.selection_text().empty(), "终端零宽选区仍安全返回空文本");
}

void test_terminal_wide_cursor_controls() {
  auto screen_of = [](std::string_view input) {
    ui::Terminal terminal;
    terminal.set_visible(true);
    terminal.set_metrics(10, 20, 20, 15);
    terminal.resize({0, 0, 500, 100});
    terminal.feed(input);
    return terminal.screen_text(false);
  };
  const std::string cha = screen_of("中A\033[4G!");
  check(cha.find("中A!") != std::string::npos,
        "CHA 在中文提示符后按显示列而不是 UTF-8 字节定位");
  const std::string cup = screen_of("中A\033[1;4H!");
  check(cup.find("中A!") != std::string::npos,
        "CUP 在中文提示符后按显示列定位");
  const std::string backspace = screen_of("中\b!");
  check(backspace.find('!') != std::string::npos &&
            backspace.find("\xEF\xBF\xBD") == std::string::npos,
        "中文后的 Backspace 不会切断 UTF-8 字符");
  const std::string clear_all = screen_of("abc\033[2Kx");
  check(clear_all.find("abc") == std::string::npos && clear_all.find('x') != std::string::npos,
        "CSI 2K 在光标位于行尾时也清除整行");
  {
    ui::Terminal terminal;
    terminal.set_visible(true);
    terminal.set_metrics(10, 20, 20, 15);
    terminal.resize({0, 0, 500, 100});
    terminal.feed("abc\033[2G\033[1K");
    RecordingPainter painter;
    terminal.draw(painter, ui::Theme{});
    auto it = std::find(painter.texts.begin(), painter.texts.end(), "c");
    check(it != painter.texts.end() &&
              painter.text_xs[static_cast<size_t>(it - painter.texts.begin())] == 36.0 &&
              std::find(painter.texts.begin(), painter.texts.end(), "a") == painter.texts.end(),
          "CSI 1K 清除行首到光标并保留后缀位置");
  }
  const std::string clear_end = screen_of("abc\033[2G\033[K");
  check(clear_end.find('a') != std::string::npos && clear_end.find("bc") == std::string::npos,
        "CSI 0K 清除光标到行尾");
}

void test_terminal_search_cache_updates() {
  ui::Terminal terminal;
  terminal.set_visible(true);
  terminal.set_metrics(9, 18, 20, 15);
  terminal.resize({0, 0, 500, 100});
  terminal.feed("needle-zero\r\n");
  terminal.open_search();
  terminal.search_text("needle");
  terminal.search_key(key(ui::Key::Enter));
  RecordingPainter painter;
  ui::Theme theme{};
  terminal.draw(painter, theme);
  check(std::find(painter.texts.begin(), painter.texts.end(), "1/1") != painter.texts.end(),
        "终端搜索缓存显示初始命中");

  terminal.feed("needle-one\r\n");
  painter.texts.clear();
  terminal.draw(painter, theme);
  check(std::any_of(painter.texts.begin(), painter.texts.end(),
                    [](const std::string& s) { return s.ends_with("/2"); }),
        "新输出后终端搜索缓存按新命中更新");
  terminal.clear();
  painter.texts.clear();
  terminal.draw(painter, theme);
  check(std::find(painter.texts.begin(), painter.texts.end(), "无匹配") != painter.texts.end(),
        "清屏后终端搜索缓存同步清空");
}

void test_terminal_total_buffer_limit() {
  ui::Terminal terminal;
  terminal.set_visible(true);
  terminal.set_metrics(9, 18, 20, 15);
  terminal.resize({0, 0, 500, 100});
  for (int i = 0; i < 70; ++i) {
    terminal.feed("line" + std::to_string(i) + ":" +
                  std::string(ui::Terminal::kMaxLineBytes, 'a') + "\n");
  }
  check(terminal.buffered_bytes() <= ui::Terminal::kMaxBufferBytes,
        "终端大量长行受总字节预算约束");

  ui::Theme theme{};
  RecordingPainter painter;
  terminal.open_search();
  terminal.search_text("line0:");
  terminal.search_key(key(ui::Key::Enter));
  terminal.draw(painter, theme);
  check(std::find(painter.texts.begin(), painter.texts.end(), "无匹配") != painter.texts.end(),
        "总字节超限后最旧终端行已裁剪");

  terminal.close_search();
  terminal.open_search();
  terminal.search_text("line69:");
  terminal.search_key(key(ui::Key::Enter));
  painter.texts.clear();
  terminal.draw(painter, theme);
  check(std::find(painter.texts.begin(), painter.texts.end(), "1/1") != painter.texts.end(),
        "总字节裁剪保留最新终端行可搜索");
  terminal.clear();
  check(terminal.buffered_bytes() == 0, "终端清屏同步清空字节计数");
}

void test_terminal_long_line_limit() {
  const auto make_terminal = [] {
    ui::Terminal terminal;
    terminal.set_visible(true);
    terminal.set_metrics(9, 18, 20, 15);
    terminal.resize({0, 0, 500, 100});
    return terminal;
  };
  ui::Theme theme{};
  const std::string excessive(ui::Terminal::kMaxLineBytes + 100, 'a');
  ui::Terminal terminal = make_terminal();
  terminal.feed(excessive + "TAIL\r\n");
  check(terminal.screen_text(false).find("TAIL") != std::string::npos,
        "终端超长输出自动折行并保留最新可见后缀");
  RecordingPainter painter;
  terminal.draw(painter, theme);
  size_t draw_bytes = 0;
  for (const std::string& text : painter.texts) draw_bytes += text.size();
  check(draw_bytes < 1024, "终端长行只提交可见视口单元格进行绘制");

  ui::Terminal rewrite = make_terminal();
  rewrite.feed(std::string(40, 'a') + "\rX\r\n");
  check(rewrite.screen_text(false).starts_with("X"),
        "回车重写当前行按新内容覆盖显示");

  ui::Terminal unicode = make_terminal();
  unicode.feed(std::string(unicode.cols() - 1, 'a') + "中\r\n");
  const std::string u_text = unicode.screen_text(false);
  check(u_text.find("中") != std::string::npos && u_text.find("\xEF\xBF\xBD") == std::string::npos,
        "行末折行不会切断 UTF-8 多字节宽字符");
}

void test_terminal_split_ansi_sequences() {
  ui::Terminal terminal;
  terminal.set_visible(true);
  terminal.set_metrics(9, 18, 20, 15);
  terminal.resize({0, 0, 500, 160});
  const auto feed_bytes = [&terminal](std::string_view bytes) {
    for (const char c : bytes) terminal.feed(std::string_view(&c, 1));
  };
  feed_bytes("\x1b[31mred\x1b[0m\n");
  feed_bytes("abc\x1b]0;title\007def\n");
  feed_bytes("st\x1b]0;other\x1b\\-ok\n");
  RecordingPainter painter;
  ui::Theme theme{};
  theme.panel = ui::Color::hex(0xFAFBFC);  // 终端 16 色按面板明暗分两套，浅底才用 0xcd3131 当红
  terminal.draw(painter, theme);
  bool red = false;
  for (size_t i = 0; i < painter.texts.size(); ++i) {
    const ui::Color& color = painter.text_colors[i];
    if (painter.texts[i] == "red" && color.r == ui::Color::hex(0xcd3131).r &&
        color.g == ui::Color::hex(0xcd3131).g && color.b == ui::Color::hex(0xcd3131).b)
      red = true;
  }
  check(red, "逐字节分片的 ANSI 颜色序列保持完整");
  check(std::find(painter.texts.begin(), painter.texts.end(), "abcdef") != painter.texts.end(),
        "跨数据包 OSC BEL 标题不会漏到正文");
  check(std::find(painter.texts.begin(), painter.texts.end(), "st-ok") != painter.texts.end(),
        "跨数据包 OSC ST 标题不会漏到正文");
}

void test_terminal_search_utf8_and_empty_query() {
  ui::Terminal terminal;
  terminal.open_search();
  terminal.search_text("A中");
  terminal.search_key(key(ui::Key::Backspace));
  check(terminal.search_query() == "A", "终端搜索退格删除完整 UTF-8 字符");
  terminal.search_key(key(ui::Key::Backspace));
  check(terminal.search_query().empty(), "终端搜索可清空整个查询串");

  ui::Terminal view;
  view.set_visible(true);
  view.resize({0, 0, 300, 100});
  for (int i = 0; i < 40; ++i) view.feed("line" + std::to_string(i) + "\r\n");
  view.open_search();
  view.search_key(key(ui::Key::Enter));
  view.mouse_down(16, 33);
  view.mouse_move(1000, 33);
  view.mouse_up();
  check(view.selection_text() == "line38", "空搜索不会把终端视口跳到首行");
}

void test_terminal_search_reverse() {
  ui::Terminal terminal;
  terminal.set_visible(true);
  terminal.set_metrics(10, 20, 20, 15);
  terminal.resize({0, 0, 500, 120});
  terminal.feed("needle-zero\nother\nneedle-one\nneedle-two\n");
  terminal.open_search();
  terminal.search_text("needle");
  ui::KeyEvent reverse = key(ui::Key::Enter);
  reverse.shift = true;
  auto shows = [&](const std::string& count) {
    RecordingPainter painter;
    terminal.draw(painter, ui::Theme{});
    return std::find(painter.texts.begin(), painter.texts.end(), count) != painter.texts.end();
  };
  terminal.search_key(reverse);
  check(shows("3/3"), "终端搜索首次 Shift+Enter 从最后一个命中开始");
  terminal.search_key(key(ui::Key::Enter));
  terminal.search_key(key(ui::Key::Enter));
  check(shows("2/3"), "终端搜索 Enter 正向循环到第二个命中");
  terminal.search_key(reverse);
  check(shows("1/3"), "终端搜索 Shift+Enter 返回上一个命中");
}

void test_terminal_search_editing() {
  ui::Terminal terminal;
  MemoryClipboard clipboard;
  terminal.set_clipboard(&clipboard);
  terminal.open_search();
  const auto ctrl = [](char c) {
    ui::KeyEvent event;
    event.ctrl = true;
    event.code = c;
    return event;
  };
  terminal.search_text("A中");
  terminal.search_key(key(ui::Key::Left));
  terminal.search_text("B");
  check(terminal.search_query() == "AB中", "终端搜索可在 UTF-8 字符中间插入");
  terminal.search_key(key(ui::Key::Delete));
  check(terminal.search_query() == "AB", "终端搜索 Delete 删除光标后的完整中文");
  terminal.search_key(key(ui::Key::Home));
  ui::KeyEvent right = key(ui::Key::Right);
  right.shift = true;
  terminal.search_key(right);
  terminal.search_text("中");
  terminal.search_key(key(ui::Key::End));
  terminal.search_key(key(ui::Key::Backspace));
  check(terminal.search_query() == "中", "终端搜索支持 Home/End 和 Shift 选区替换");
  terminal.search_key(ctrl('a'));
  terminal.search_key(ctrl('c'));
  check(clipboard.value == "中" && terminal.search_query() == "中",
        "终端搜索复制完整中文选区且不修改查询");
  terminal.search_key(ctrl('x'));
  check(clipboard.value == "中" && terminal.search_query().empty(),
        "终端搜索剪切删除完整选区");
  terminal.search_key(ctrl('v'));
  check(terminal.search_query() == "中", "终端搜索粘贴中文内容");
  clipboard.value = "a\r\nb\nc";
  terminal.search_key(ctrl('a'));
  terminal.search_key(ctrl('v'));
  check(terminal.search_query() == "a b c", "终端搜索粘贴时清理 CRLF 和换行");
}

void test_terminal_search_mouse_and_scroll() {
  ui::Terminal terminal;
  MemoryClipboard clipboard;
  terminal.set_clipboard(&clipboard);
  terminal.set_visible(true);
  terminal.set_metrics(10, 20, 20, 15);
  terminal.resize({0, 0, 500, 120});
  terminal.feed("A中B\n");
  terminal.open_search();
  terminal.search_text("A中B");
  terminal.mouse_down(258, 20);
  terminal.mouse_move(288, 20);
  terminal.mouse_up();
  ui::KeyEvent copy;
  copy.ctrl = true;
  copy.code = 'c';
  terminal.search_key(copy);
  check(clipboard.value == "A中" && !terminal.has_selection(),
        "终端搜索鼠标按中英文字形拖选且不误选正文");
  terminal.mouse_down(298, 20);
  terminal.mouse_up();
  terminal.search_key(key(ui::Key::Backspace));
  check(terminal.search_query() == "A中", "终端搜索点击字符边界后向后删除正确");
  terminal.mouse_down(258, 20);
  terminal.mouse_up();
  terminal.mouse_down(288, 20, true);
  terminal.mouse_up();
  terminal.search_key(copy);
  check(clipboard.value == "A中", "终端搜索 Shift 点击扩展已有选区");

  ui::Terminal long_query;
  long_query.set_visible(true);
  long_query.set_metrics(10, 20, 20, 15);
  long_query.resize({0, 0, 300, 100});
  long_query.open_search();
  long_query.search_text(std::string(40, 'x'));
  RecordingPainter painter;
  long_query.draw(painter, ui::Theme{});
  const double caret_at_end = painter.fills.back().x;
  long_query.search_key(key(ui::Key::Home));
  painter.fills.clear();
  long_query.draw(painter, ui::Theme{});
  check(caret_at_end > 58 && painter.fills.back().x == 58,
        "终端长查询跟随末尾光标滚动并在 Home 后回到开头");
}

void test_sidebar_reload_selection() {
  namespace fs = std::filesystem;
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path root = fs::temp_directory_path() / ("quanta-sidebar-" + std::to_string(stamp));
  fs::create_directories(root);
  core::write_all(core::from_path(root / "a.txt"), "a");
  core::write_all(core::from_path(root / "b.txt"), "b");
  core::write_all(core::from_path(root / "c.txt"), "c");

  ui::Sidebar sidebar;
  sidebar.set_metrics(8, 16, 20, 14);
  sidebar.resize({0, 30, 240, 800});
  sidebar.set_root(core::from_path(root));
  const auto click = [&](int row, bool ctrl = false, bool shift = false) {
    std::string opened;
    return sidebar.mouse_down(40, 30 + ui::Sidebar::kHeaderH + 27 * row + 5, opened,
                              ctrl, shift);
  };
  check(click(0) &&
            sidebar.selection() == std::vector<std::string>{core::from_path(root / "a.txt")},
        "文件树刷新测试建立初始选择和锚点");

  core::write_all(core::from_path(root / "0-new.txt"), "new");
  check(sidebar.sync_disk(), "文件树检测到前方插入的新文件");
  click(3, false, true);
  const std::vector<std::string> range{core::from_path(root / "a.txt"),
                                       core::from_path(root / "b.txt"),
                                       core::from_path(root / "c.txt")};
  check(sidebar.selection() == range, "刷新插入新行后 Shift 仍从原路径锚点连选");

  std::error_code ec;
  fs::remove(root / "b.txt", ec);
  check(!ec && sidebar.sync_disk(), "文件树检测到选中文件被外部删除");
  const std::vector<std::string> remaining{core::from_path(root / "a.txt"),
                                           core::from_path(root / "c.txt")};
  check(sidebar.selection() == remaining, "刷新后多选列表不再保留已删除路径");

  click(1);  // a.txt 成为锚点，然后删除锚点本身。
  fs::remove(root / "a.txt", ec);
  check(!ec && sidebar.sync_disk(), "文件树检测到连选锚点被删除");
  click(0, false, true);
  check(sidebar.selection() ==
            std::vector<std::string>{core::from_path(root / "0-new.txt")},
        "锚点删除后 Shift 连选不会扩展到无关文件");
  fs::remove_all(root, ec);
}

void test_sidebar_filter_selection() {
  namespace fs = std::filesystem;
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path root = fs::temp_directory_path() / ("quanta-filter-" + std::to_string(stamp));
  const fs::path nested = root / "nested";
  fs::create_directories(nested);
  core::write_all(core::from_path(root / "a.cpp"), "a");
  core::write_all(core::from_path(root / "b.cpp"), "b");
  core::write_all(core::from_path(root / "c.txt"), "c");
  core::write_all(core::from_path(nested / "match.py"), "old");

  ui::Sidebar sidebar;
  sidebar.set_metrics(8, 16, 20, 14);
  sidebar.resize({0, 30, 240, 800});
  sidebar.set_root(core::from_path(root));
  const auto click = [&](int row, bool ctrl = false) {
    std::string opened;
    return sidebar.mouse_down(40, 30 + ui::Sidebar::kHeaderH + 27 * row + 5, opened, ctrl);
  };
  click(0);
  click(1, true);
  check(sidebar.selection().size() == 2, "文件树筛选测试建立多选");
  sidebar.set_filter("txt");
  check(sidebar.selection().empty(), "修改文件树筛选后清空不可见的旧多选");
  sidebar.set_focused(true);
  sidebar.focus_row();
  check(sidebar.selection() == std::vector<std::string>{core::from_path(root / "c.txt")},
        "筛选后的键盘焦点只选择可见文件");

  core::write_all(core::from_path(root / "c-new.txt"), "new");
  check(sidebar.sync_disk() &&
            sidebar.selection() == std::vector<std::string>{core::from_path(root / "c.txt")},
        "筛选状态自动刷新保留仍存在的可见选择");
  std::error_code ec;
  fs::remove(root / "c.txt", ec);
  check(!ec && sidebar.sync_disk() && sidebar.selection().empty(),
        "筛选状态外部删除同步清理选择");

  sidebar.set_filter("match");
  sidebar.focus_row();
  const fs::path added = nested / "match-new.py";
  core::write_all(core::from_path(added), "new");
  check(sidebar.sync_disk(), "筛选状态检测到嵌套目录新增匹配文件");
  click(1);
  std::string focused;
  bool is_dir = true;
  check(sidebar.focused_target(focused, is_dir) && !is_dir &&
            fs::equivalent(core::to_path(focused), added, ec) && !ec,
        "筛选结果操作返回真实嵌套文件路径");
  fs::remove_all(root, ec);
}

void test_sidebar_collapse_and_root_selection() {
  namespace fs = std::filesystem;
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path root = fs::temp_directory_path() / ("quanta-collapse-" + std::to_string(stamp));
  const fs::path folder = root / "folder";
  const fs::path other = root.parent_path() /
                         ("quanta-collapse-other-" + std::to_string(stamp));
  fs::create_directories(folder);
  fs::create_directories(other);
  core::write_all(core::from_path(folder / "a.txt"), "a");
  core::write_all(core::from_path(folder / "b.txt"), "b");
  core::write_all(core::from_path(other / "unique.txt"), "unique");

  ui::Sidebar sidebar;
  sidebar.set_metrics(8, 16, 20, 14);
  sidebar.resize({0, 30, 240, 800});
  sidebar.set_root(core::from_path(root));
  const auto click = [&](int row, bool ctrl = false) {
    std::string opened;
    return sidebar.mouse_down(40, 30 + ui::Sidebar::kHeaderH + 27 * row + 5, opened, ctrl);
  };
  click(0);
  click(1, true);
  check(sidebar.selection().size() == 2, "折叠测试建立目录和子文件多选");
  sidebar.collapse_all();
  std::string focused;
  bool is_dir = false;
  check(sidebar.selection().empty() && !sidebar.focused_target(focused, is_dir),
        "全部折叠清理不可见多选和旧焦点");
  sidebar.set_focused(true);
  sidebar.focus_row();
  check(sidebar.selection() == std::vector<std::string>{core::from_path(folder)},
        "折叠后键盘只重新选择可见顶层目录");

  sidebar.set_root(core::from_path(other));
  check(sidebar.selection().empty() && !sidebar.focused_target(focused, is_dir),
        "切换根目录清理旧工作区选择和焦点");
  sidebar.focus_row();
  check(sidebar.selection() == std::vector<std::string>{core::from_path(other / "unique.txt")},
        "切换根目录后焦点属于新目录");

  sidebar.set_roots({core::from_path(root), core::from_path(other)});
  check(sidebar.selection().empty() && !sidebar.focused_target(focused, is_dir),
        "切换多根布局清理单根旧选择");
  sidebar.focus_row();
  check(sidebar.selection() == std::vector<std::string>{core::from_path(root)},
        "多根布局重新从当前真实根节点建立选择");
  std::error_code ec;
  fs::remove_all(root, ec);
  fs::remove_all(other, ec);
}

void test_sidebar_keyboard_paging() {
  namespace fs = std::filesystem;
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path root = fs::temp_directory_path() / ("quanta-tree-key-" + std::to_string(stamp));
  fs::create_directories(root);
  for (int i = 0; i < 40; ++i) {
    char name[32];
    std::snprintf(name, sizeof(name), "f%02d.txt", i);
    core::write_all(core::from_path(root / name), "x");
  }

  ui::Sidebar sidebar;
  sidebar.set_metrics(8, 16, 20, 14);
  sidebar.resize({0, 30, 240, 300});  // 文件树每页 9 行。
  sidebar.set_root(core::from_path(root));
  sidebar.set_focused(true);
  const auto press = [&](ui::Key value) {
    std::string opened;
    return sidebar.key(key(value), opened);
  };
  const auto focused_name = [&] {
    std::string path;
    bool is_dir = false;
    return sidebar.focused_target(path, is_dir)
               ? core::from_path(fs::path(core::to_path(path)).filename())
               : std::string();
  };
  const auto first_visible_name = [&] {
    std::string path;
    bool is_dir = false;
    return sidebar.hit(40, 30 + ui::Sidebar::kHeaderH + 5, path, is_dir)
               ? core::from_path(fs::path(core::to_path(path)).filename())
               : std::string();
  };

  check(press(ui::Key::Home) && focused_name() == "f00.txt",
        "文件树 Home 选择首行");
  check(press(ui::Key::End) && focused_name() == "f39.txt" && first_visible_name() == "f31.txt",
        "文件树 End 选择末行并自动滚动到底部");
  check(press(ui::Key::PageUp) && focused_name() == "f30.txt",
        "文件树 PageUp 按九个可视行向上移动");
  check(press(ui::Key::Home) && first_visible_name() == "f00.txt",
        "文件树 Home 同时回到顶部滚动位置");
  check(press(ui::Key::PageDown) && focused_name() == "f09.txt" &&
            first_visible_name() == "f01.txt",
        "文件树 PageDown 移动焦点并保持鼠标命中一致");
  press(ui::Key::Home);
  check(press(ui::Key::PageUp) && focused_name() == "f00.txt",
        "文件树首页继续 PageUp 不越界");
  press(ui::Key::End);
  check(press(ui::Key::PageDown) && focused_name() == "f39.txt",
        "文件树末页继续 PageDown 不越界");
  std::error_code ec;
  fs::remove_all(root, ec);
}

void test_sidebar_hierarchy_keys() {
  namespace fs = std::filesystem;
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path root = fs::temp_directory_path() / ("quanta-tree-level-" + std::to_string(stamp));
  const fs::path folder = root / "folder";
  const fs::path empty_root = root / "empty-root";
  fs::create_directories(folder);
  fs::create_directories(empty_root / "empty");
  core::write_all(core::from_path(folder / "a.txt"), "a");
  core::write_all(core::from_path(folder / "b.txt"), "b");
  core::write_all(core::from_path(root / "z.txt"), "z");

  ui::Sidebar sidebar;
  sidebar.set_metrics(8, 16, 20, 14);
  sidebar.resize({0, 30, 240, 500});
  sidebar.set_root(core::from_path(root));
  sidebar.set_focused(true);
  const auto press = [&](ui::Key value) {
    std::string opened;
    return sidebar.key(key(value), opened);
  };
  const auto focused_name = [&] {
    std::string path;
    bool is_dir = false;
    return sidebar.focused_target(path, is_dir) ? core::from_path(core::to_path(path).filename())
                                                : std::string();
  };

  press(ui::Key::Home);
  press(ui::Key::Down);  // empty-root 排在前面，folder 是第二个顶层节点。
  check(press(ui::Key::Right) && focused_name() == "folder",
        "文件树右键先展开折叠目录且不移走焦点");
  check(press(ui::Key::Right) && focused_name() == "a.txt",
        "文件树右键再次进入已展开目录的首个子项");
  check(press(ui::Key::Right) && focused_name() == "a.txt",
        "文件树在文件上按右键不会进入无关项");
  check(press(ui::Key::Left) && focused_name() == "folder",
        "文件树在子文件上按左键返回父目录");
  check(press(ui::Key::Left) && focused_name() == "folder",
        "文件树左键折叠当前目录且保留其焦点");
  check(press(ui::Key::Left) && focused_name() == "folder",
        "文件树顶层折叠目录按左键不越界");
  press(ui::Key::Right);
  press(ui::Key::Right);
  press(ui::Key::Down);
  check(focused_name() == "b.txt" && press(ui::Key::Left) && focused_name() == "folder",
        "文件树从后续子项也能返回同一父目录");

  sidebar.set_root(core::from_path(empty_root));
  press(ui::Key::Home);
  check(press(ui::Key::Right) && focused_name() == "empty" && press(ui::Key::Right) &&
            focused_name() == "empty",
        "文件树空目录展开后右键不会进入兄弟节点");
  check(press(ui::Key::Left) && press(ui::Key::Left) && focused_name() == "empty",
        "文件树空目录折叠后左键保持在顶层边界");
  std::error_code ec;
  fs::remove_all(root, ec);
}

void test_sidebar_unicode_typeahead() {
  namespace fs = std::filesystem;
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path root = fs::temp_directory_path() / ("quanta-typeahead-" + std::to_string(stamp));
  fs::create_directories(root);
  const char* names[] = {"Alpha.txt", "alpha2.txt", "中一.txt", "中二.txt",
                         "不一.txt", "个一.txt", "其他.txt", "z.txt"};
  for (const char* name : names) core::write_all(core::from_path(root / core::to_path(name)), "x");
  for (int i = 0; i < 20; ++i) {
    char name[32];
    std::snprintf(name, sizeof(name), "f%02d.txt", i);
    core::write_all(core::from_path(root / name), "x");
  }

  ui::Sidebar sidebar;
  sidebar.set_metrics(8, 16, 20, 14);
  sidebar.resize({0, 30, 240, 300});
  sidebar.set_root(core::from_path(root));
  sidebar.set_focused(true);
  const auto focused_name = [&] {
    std::string path;
    bool is_dir = false;
    return sidebar.focused_target(path, is_dir) ? core::from_path(core::to_path(path).filename())
                                                : std::string();
  };
  sidebar.jump_to_letter("a");
  check(focused_name() == "Alpha.txt", "文件树键入 ASCII 保留大小写不敏感匹配");
  sidebar.jump_to_letter("a");
  check(focused_name() == "alpha2.txt", "文件树相同前缀循环到下一项");
  sidebar.jump_to_letter("a");
  check(focused_name() == "Alpha.txt", "文件树前缀匹配在末尾循环回首项");

  sidebar.jump_to_letter("中");
  check(focused_name() == "中一.txt", "文件树中文前缀跳过共享 UTF-8 首字节的其他字");
  sidebar.jump_to_letter("中");
  check(focused_name() == "中二.txt", "文件树中文相同前缀循环选择完整匹配项");
  sidebar.jump_to_letter("中");
  check(focused_name() == "中一.txt", "文件树中文循环不会误入‘不’或‘个’文件");
  sidebar.jump_to_letter("中二");
  check(focused_name() == "中二.txt", "文件树支持多个中文字符的完整前缀");
  sidebar.jump_to_letter("不存在");
  check(focused_name() == "中二.txt", "文件树未命中前缀时保留原选择");

  sidebar.jump_to_letter("其");
  std::string visible_path;
  bool is_dir = false;
  const bool visible = sidebar.hit(40, 30 + ui::Sidebar::kHeaderH + 27 * 8 + 5,
                                   visible_path, is_dir);
  check(focused_name() == "其他.txt" && visible &&
            core::to_path(visible_path).filename() == core::to_path("其他.txt"),
        "文件树键入跳转把屏幕外目标滚动到可见区域");
  std::error_code ec;
  fs::remove_all(root, ec);
}

void test_editor_ime_preedit() {
  core::Document doc = core::Document::blank();
  doc.insert(0, "hello world\n");
  ui::Theme theme;
  ui::EditorView view(doc, theme);
  view.set_metrics(8, 16, 20, 14);
  view.resize(400, 120);
  view.move(5, 0, false);  // 光标停在 "hello" 与 " world" 之间
  const unsigned ver = doc.version();
  view.set_ime_preedit("ni hao", 6);
  RecordingPainter painter;
  view.draw(painter);
  bool saw_preedit = false;
  for (const std::string& text : painter.texts) {
    if (text == "ni hao") saw_preedit = true;
  }
  check(saw_preedit, "编辑器行内绘制输入法组字串");
  check(doc.text() == "hello world\n" && doc.version() == ver, "行内组字不会修改文档内容或版本号");
  view.set_ime_preedit({}, 0);
  painter.texts.clear();
  view.draw(painter);
  saw_preedit = false;
  for (const std::string& text : painter.texts) {
    if (text == "ni hao") saw_preedit = true;
  }
  check(!saw_preedit, "清空组字串后恢复正常行绘制");
}

void test_diff_view_clip_and_scroll() {
  struct DiffPainter : public ui::Painter {
    struct Entry {
      double x = 0;
      double baseline = 0;
      std::string text;
      ui::Rect clip_now;
      ui::Color color;
    };
    int width() const override { return 800; }
    int height() const override { return 400; }
    void save() override { stack.push_back(current_clip); }
    void restore() override {
      if (!stack.empty()) {
        current_clip = stack.back();
        stack.pop_back();
      }
    }
    void clip(ui::Rect r) override {
      current_clip = r;
      clips.push_back(r);
    }
    void fill(ui::Rect r, ui::Color c) override {
      fills.push_back(r);
      fill_colors.push_back(c);
    }
    void frame(ui::Rect, ui::Color, double) override {}
    void image(ui::Rect, const unsigned char*, int, int) override {}
    void text(double x, double baseline, std::string_view t, ui::Color c) override {
      entries.push_back({x, baseline, std::string(t), current_clip, c});
    }
    double text_width(std::string_view t) const override {
      return static_cast<double>(t.size()) * 8.0;
    }
    void icon(double, double, std::string_view, double, ui::Color) override {}
    double icon_width(std::string_view, double s) const override { return s; }
    double advance() const override { return 8; }
    double line_height() const override { return 20; }
    double ascent() const override { return 14; }

    ui::Rect current_clip{0, 0, 800, 400};
    std::vector<ui::Rect> stack;
    std::vector<ui::Rect> clips;
    std::vector<Entry> entries;
    std::vector<ui::Rect> fills;
    std::vector<ui::Color> fill_colors;
  };

  std::string old_text;
  std::string new_text;
  for (int i = 1; i <= 125; ++i) {
    if (i == 120) {
      old_text += std::string(120, 'L') + "\n";
      new_text += "RIGHT_ONLY_LINE\n";
    } else {
      old_text += "same line " + std::to_string(i) + "\n";
      new_text += "same line " + std::to_string(i) + "\n";
    }
  }
  ui::DiffView diff;
  ui::Theme theme;
  diff.set_metrics(8, 16, 20, 14);
  diff.place({0, 0, 800, 400});
  diff.open("demo.cpp  (提交对比)", old_text, new_text);

  DiffPainter painter;
  diff.draw(painter, theme);
  double left_num_right = 0;
  double left_code_x = 0;
  ui::Rect left_clip{};
  ui::Rect right_clip{};
  double close_x = 0;
  double close_y = 0;
  for (const auto& e : painter.entries) {
    if (e.text == "120" && e.x < 400) left_num_right = e.x + painter.text_width(e.text);
    if (e.text.rfind("LLLL", 0) == 0) {
      left_code_x = e.x;
      left_clip = e.clip_now;
    }
    if (e.text == "RIGHT_ONLY_LINE") {
      right_clip = e.clip_now;
    }
    if (e.text == "×") {
      close_x = e.x + 2;
      close_y = 14;
    }
  }
  check(left_num_right > 0 && left_code_x > left_num_right + 4,
        "DiffView 三位数行号与正文保持充足间距不重叠");
  check(left_clip.w > 0 && left_clip.right() <= 400 && right_clip.x >= 400,
        "DiffView 左右栏各自独立裁剪，长行不会越过中线覆盖对侧");

  diff.key(key(ui::Key::Right));
  DiffPainter p2;
  diff.draw(p2, theme);
  double scrolled_code_x = left_code_x;
  for (const auto& e : p2.entries)
    if (e.text.rfind("LLLL", 0) == 0) scrolled_code_x = e.x;
  check(scrolled_code_x < left_code_x, "DiffView 支持水平滚动查看长行右侧内容");

  bool has_wrap_button = false;
  for (const auto& e : p2.entries) {
    if (e.text == "Word Wrap") has_wrap_button = true;
  }
  check(!has_wrap_button, "DiffView 标题栏不再单独显示 Word Wrap 按钮");

  diff.set_word_wrap(true);
  DiffPainter p3;
  diff.draw(p3, theme);
  int left_slices = 0;
  int line120_nums = 0;
  for (const auto& e : p3.entries) {
    if (e.text == "120" && e.x < 400) ++line120_nums;
    if (e.text.find("LLLL") != std::string::npos) {
      ++left_slices;
      check(e.x + static_cast<double>(e.text.size()) * 8.0 <= left_clip.right() + 1.0,
            "DiffView 开启 Word Wrap 后长行切分不越出左栏可视区");
    }
  }
  check(left_slices >= 3 && line120_nums == 1,
        "DiffView 开启 Word Wrap 后长行折成多行且仅首行显示行号");
  diff.set_word_wrap(false);

  // 惯性亚行连续滚动：每次 0.25 行平滑推进绘制基线，不能等攒满一整行才跳变。
  diff.set_smooth_scroll(false);
  diff.scroll(-2.0, false);
  const double before_frac_pos = diff.scroll_pos();
  DiffPainter p_before_frac;
  diff.draw(p_before_frac, theme);
  double base_y0 = -1;
  for (const auto& e : p_before_frac.entries) {
    if (e.text.rfind("LLLL", 0) == 0) base_y0 = e.baseline;
  }
  diff.scroll(0.25, false);
  DiffPainter p_after_frac;
  diff.draw(p_after_frac, theme);
  double base_y1 = -1;
  for (const auto& e : p_after_frac.entries) {
    if (e.text.rfind("LLLL", 0) == 0) base_y1 = e.baseline;
  }
  check(std::abs(diff.scroll_pos() - (before_frac_pos + 0.25)) < 1e-6 && base_y0 > 0 &&
            std::abs((base_y0 - base_y1) - 5.0) < 1e-6,
        "DiffView 支持连续亚行滚动以消除触控板惯性滚动顿挫");

  // 回归：DiffView 纵向滚动支持 scroll_blit（has_scroll=true）与横向滚动平滑弹簧。
  {
    ui::DiffView db;
    db.set_metrics(8, 16, 20, 14);
    db.place({0, 0, 800, 400});
    std::string a, b;
    for (int i = 0; i < 80; ++i) {
      a += "line " + std::to_string(i) + " " + std::string(120, 'x') + "\n";
      b += "line " + std::to_string(i) + " " + std::string(120, 'y') + "\n";
    }
    db.open("blit.cpp", a, b);
    struct BlitPainter : DiffPainter {
      int scroll_calls = 0;
      bool scroll_copy(ui::Rect, double) override {
        ++scroll_calls;
        return true;
      }
    } bp;
    db.draw(bp, theme, true);
    db.scroll(3.0, false);
    db.set_anim_dt_ms(16.0);
    db.draw(bp, theme, true);
    check(bp.scroll_calls == 1 && db.last_frame_update().has_scroll,
          "DiffView 与编辑器一样走 scroll_blit 增量搬运通道");
    db.scroll(2.0, true);
    check(db.animating(), "DiffView 横向离散滚轮同样走 ScrollModel 平滑弹簧");
  }

  {
    // 滚动条滑块可拖动：从顶部拖到下方，滚动位置明显前进。
    ui::DiffView sb;
    sb.set_metrics(8, 16, 20, 14);
    sb.place({0, 0, 800, 400});
    std::string a, b;
    for (int i = 0; i < 100; ++i) {
      a += "line " + std::to_string(i) + "\n";
      b += "line " + std::to_string(i) + "\n";
    }
    sb.open("scroll.cpp", a, b);
    DiffPainter p_sb;
    sb.draw(p_sb, theme);
    check(sb.scroll_pos() == 0.0, "DiffView 初始滚动位置在顶部");
    sb.mouse_down(795, 50);
    sb.mouse_move(795, 330);
    sb.mouse_up();
    check(sb.scroll_pos() > 50.0, "DiffView 滚动条滑块可按住拖动");
  }

  bool close_requested = false;
  diff.set_close_request([&] { close_requested = true; });
  check(diff.mouse_down(close_x, close_y) && close_requested && diff.visible(),
        "DiffView 点击标题栏关闭按钮先请求确认而不直接关闭");
  close_requested = false;
  diff.key(key(ui::Key::Escape));
  check(close_requested && diff.visible(), "DiffView 按 Esc 也先请求确认而不直接关闭");

  {
    ui::DiffView sel;
    sel.set_metrics(8, 16, 20, 14);
    sel.place({0, 0, 800, 300});
    sel.open("sel.cpp", "alpha one\ngamma delta\n", "alpha BET\ngamma delta\n",
             core::Lang::Plain);
    DiffPainter sp;
    sel.draw(sp, theme);
    double x0 = -1, y0 = -1, x1 = -1, y1 = -1;
    for (const auto& e : sp.entries) {
      if (e.text == "alpha BET") {
        x0 = e.x;
        y0 = e.baseline;
      }
      if (e.text == "gamma delta") {
        x1 = e.x;
        y1 = e.baseline;
      }
    }
    sel.mouse_down(x0 + 6 * 8 + 1, y0 - 7);
    sel.mouse_move_changed(x1 + 5 * 8 + 1, y1 - 7);
    sel.mouse_up();
    check(sel.has_selection() && sel.selection_text() == "BET\ngamma",
          "DiffView 支持鼠标跨行拖选左右文本并生成选区文本");
    DiffPainter sp2;
    sel.draw(sp2, theme);
    bool has_sel_fill = false;
    for (size_t i = 0; i < sp2.fills.size(); ++i) {
      const ui::Color c = sp2.fill_colors[i];
      if (c.r == theme.selection.r && c.g == theme.selection.g && c.b == theme.selection.b &&
          sp2.fills[i].w > 0 && sp2.fills[i].h >= 19.0)
        has_sel_fill = true;
    }
    check(has_sel_fill, "DiffView 选中文本绘制可见选区高亮");
  }

  {
    ui::DiffView mapv;
    mapv.set_metrics(8, 16, 20, 14);
    mapv.place({0, 0, 800, 400});
    std::string a;
    std::string b;
    for (int i = 0; i < 400; ++i) {
      const std::string line = "line " + std::to_string(i) + "\n";
      a += line;
      b += i == 380 ? "line 380 CHANGED\n" : line;
    }
    mapv.open("map.cpp", a, b);
    DiffPainter mp;
    mapv.draw(mp, theme);
    bool has_block = false;
    ui::Rect block{};
    for (size_t i = 0; i < mp.fills.size(); ++i) {
      const ui::Color c = mp.fill_colors[i];
      const ui::Rect r = mp.fills[i];
      if (r.x > 770 && r.w >= 5.0 && r.h >= 4.5 &&
          (c.r > c.g + 0.15 || c.g > c.r + 0.15)) {
        has_block = true;
        block = r;
      }
    }
    check(has_block, "DiffView 右侧 code map 用连续红绿块醒目标出改动区间");
    mapv.scroll(-10000.0, false);
    const double before = mapv.scroll_pos();
    mapv.mouse_down(block.x + block.w / 2, block.y + block.h / 2);
    mapv.mouse_up();
    check(before == 0.0 && mapv.scroll_pos() > 300.0,
          "DiffView 点击右侧改动色块可跳到对应改动位置");
  }

  {
    ui::DiffView split;
    split.set_metrics(8, 16, 20, 14);
    split.place({0, 0, 800, 400});
    split.open("split.cpp", "left\n", "right\n", core::Lang::Plain);
    DiffPainter b0;
    split.draw(b0, theme);
    double right_before = -1;
    for (const auto& e : b0.entries)
      if (e.text == "right") right_before = e.x;
    check(split.on_divider(400, 100), "DiffView 中轴可命中拖拽区域");
    split.mouse_down(400, 100);
    split.mouse_move_changed(600, 100);
    split.mouse_up();
    DiffPainter b1;
    split.draw(b1, theme);
    double right_after = -1;
    for (const auto& e : b1.entries)
      if (e.text == "right") right_after = e.x;
    check(right_before > 0 && right_after > right_before + 100 &&
              split.on_divider(600, 100),
          "DiffView 中轴支持横向拖拽调整左右栏宽度");
  }

  {
    ui::DiffView hs;
    hs.set_metrics(8, 16, 20, 14);
    hs.place({0, 0, 800, 400});
    hs.open("hscroll.cpp", "short\n", std::string(2000, 'a') + "\n", core::Lang::Plain);
    DiffPainter h0;
    hs.draw(h0, theme);
    bool has_hbar = false;
    for (const auto& r : h0.fills)
      if (r.x > 0 && r.right() < 800 && r.y > 385 && r.h <= 6.5 && r.w > 100) has_hbar = true;
    check(has_hbar, "DiffView 底部绘制横向滚动条");
    double text_before = -1;
    for (const auto& e : h0.entries)
      if (!e.text.empty() && e.text[0] == 'a') text_before = e.x;
    hs.mouse_down(700, 393);
    hs.mouse_up();
    DiffPainter h1;
    hs.draw(h1, theme);
    double text_after = -1;
    for (const auto& e : h1.entries)
      if (!e.text.empty() && e.text[0] == 'a') text_after = e.x;
    check(text_before > 0 && text_after < text_before - 1000,
          "DiffView 点击底部横向滚动条可横向滚动代码");
  }

  {
    ui::DiffView wv;
    wv.set_metrics(8, 16, 20, 14);
    wv.place({0, 0, 800, 400});
    std::string wa;
    std::string wb;
    for (int i = 0; i < 120; ++i) {
      const std::string line =
          "int line_" + std::to_string(i) + " = " + std::string(80, 'x') + ";";
      wa += line + "\n";
      wb += (i == 0 ? "int changed = 1;" + std::string(80, 'y') + ";" : line) + "\n";
    }
    wv.set_word_wrap(true);
    wv.open("wrap.cpp", wa, wb, core::Lang::Plain);
    const auto top_line = [&](const DiffPainter& p) {
      std::string best;
      double best_y = 1e9;
      for (const auto& e : p.entries) {
        if (e.text.find("line_") == std::string::npos) continue;
        if (e.baseline < 40 || e.baseline > 390) continue;
        if (e.baseline < best_y) {
          best_y = e.baseline;
          best = e.text;
        }
      }
      return best;
    };
    DiffPainter w0;
    wv.draw(w0, theme);  // 先生成 wrapped_，否则折行模式下行数未知
    wv.scroll(40.0, false);
    DiffPainter w1;
    wv.draw(w1, theme);
    const std::string before = top_line(w1);
    wv.mouse_down(400, 150);
    wv.mouse_move_changed(260, 150);
    DiffPainter w2;
    wv.draw(w2, theme);
    const std::string after = top_line(w2);
    check(!before.empty() && before == after,
          "DiffView 换行模式下拖中轴重排时保持顶部源行不跳");
  }

  {
    ui::DiffView wv;
    wv.set_metrics(8, 16, 20, 14);
    wv.place({0, 0, 800, 400});
    const std::string long_line = "L " + std::string(120, 'z') + "\n";
    wv.set_word_wrap(true);
    wv.open("wrap2.cpp", long_line, long_line, core::Lang::Plain);
    DiffPainter w0;
    wv.draw(w0, theme);
    wv.mouse_down(400, 150);
    wv.mouse_move_changed(260, 150);
    DiffPainter w1;
    wv.draw(w1, theme);
    size_t left_len = 0;
    size_t right_len = 0;
    double best_y = 1e9;
    for (const auto& e : w1.entries) {
      if (e.text.find('z') == std::string::npos) continue;
      if (e.baseline < 40 || e.baseline > 390) continue;
      if (e.baseline < best_y) {
        best_y = e.baseline;
        left_len = right_len = 0;
      }
      if (std::abs(e.baseline - best_y) < 0.01) {
        if (e.x < 260) left_len = e.text.size();
        else right_len = e.text.size();
      }
    }
    check(left_len > 0 && right_len > left_len,
          "DiffView 换行模式下左栏拖窄后右栏按自身宽度折行不被挤窄");
  }

  {
    ui::DiffView s;
    s.set_metrics(8, 16, 20, 14);
    s.place({0, 0, 800, 300});
    s.open("search.cpp", "int alpha = 1;\nint beta = 2;\n", "int alpha = 1;\nint gamma = 3;\n",
           core::Lang::Plain);
    DiffPainter sp;
    s.draw(sp, theme);
    s.search_set("alpha", false, false, false, true);
    check(s.search_count() == 1 && s.search_current() == 0,
          "DiffView 支持查找且相同内容行不重复计数");
    DiffPainter sp2;
    s.draw(sp2, theme);
    bool has_match_fill = false;
    for (size_t i = 0; i < sp2.fills.size(); ++i) {
      const ui::Color c = sp2.fill_colors[i];
      if (std::abs(c.a - 0.55) < 0.01 && sp2.fills[i].h >= 19.0 && sp2.fills[i].w > 0)
        has_match_fill = true;
    }
    check(has_match_fill, "DiffView 查找命中绘制高亮底色");
    s.search_set("int", false, false, false, true);
    check(s.search_count() == 3, "DiffView 查找覆盖两侧差异行且同内容行去重");
    s.search_step(1);
    check(s.search_current() == 1, "DiffView 查找可跳到下一个匹配");
    s.search_step(-1);
    check(s.search_current() == 0, "DiffView 查找可回到上一个匹配");
    s.search_clear();
    check(s.search_count() == 0, "DiffView 清空查找会移除命中");
  }

  {
    ui::DiffView nav;
    nav.set_metrics(8, 16, 20, 14);
    nav.place({0, 0, 800, 300});
    nav.open("nav.cpp", "  old_fn\n", "  helper_fn\n", core::Lang::Plain);
    DiffPainter np;
    nav.draw(np, theme);
    double old_x = -1, old_y = -1, new_x = -1, new_y = -1;
    for (const auto& e : np.entries) {
      if (e.text == "  old_fn") {
        old_x = e.x;
        old_y = e.baseline;
      }
      if (e.text == "  helper_fn") {
        new_x = e.x;
        new_y = e.baseline;
      }
    }
    nav.update_nav_hover(new_x + 2 * 8 + 1, new_y - 7);
    check(nav.has_nav_link(), "DiffView 鼠标瞄准函数/变量时自动进入可跳转链接状态");
    DiffPainter np2;
    nav.draw(np2, theme);
    bool has_underline = false;
    for (size_t i = 0; i < np2.fills.size(); ++i) {
      const ui::Color c = np2.fill_colors[i];
      const ui::Rect r = np2.fills[i];
      if (c.r == theme.accent.r && c.g == theme.accent.g && c.b == theme.accent.b &&
          r.h > 1.0 && r.h < 1.5 && r.w >= 4.0)
        has_underline = true;
    }
    check(has_underline, "DiffView 鼠标瞄准符号时自动在下方绘制下划线");
    ui::DiffView::NavTarget got;
    bool clicked = false;
    nav.set_on_goto_definition([&](const ui::DiffView::NavTarget& t) {
      got = t;
      clicked = true;
    });
    nav.mouse_down(new_x + 2 * 8 + 1, new_y - 7, true);
    check(clicked && got.new_side && got.line == 0 && got.raw_col == 2 &&
              got.word == "helper_fn",
          "DiffView Ctrl+点击右侧符号回调定义跳转目标");
    clicked = false;
    nav.mouse_down(old_x + 2 * 8 + 1, old_y - 7, true);
    check(clicked && !got.new_side && got.line == 0 && got.raw_col == 2 && got.word == "old_fn",
          "DiffView Ctrl+点击左侧符号回调定义跳转目标");
  }

  ui::DiffView hl_diff;
  hl_diff.set_metrics(8, 16, 20, 14);
  hl_diff.place({0, 0, 800, 400});
  hl_diff.open("sample.cpp  (提交对比)", "int x = 1; // old\n",
               "return \"ok\";\n", core::Lang::Cpp);
  DiffPainter p4;
  hl_diff.draw(p4, theme);
  auto same_color = [](ui::Color a, ui::Color b) {
    return a.r == b.r && a.g == b.g && a.b == b.b;
  };
  bool got_kw = false;
  bool got_comment = false;
  bool got_str = false;
  for (const auto& e : p4.entries) {
    if (e.text == "int" && same_color(e.color, theme.syntax_keyword)) got_kw = true;
    if (e.text == "// old" && same_color(e.color, theme.syntax_comment)) got_comment = true;
    if (e.text == "\"ok\"" && same_color(e.color, theme.syntax_string)) got_str = true;
  }
  check(got_kw && got_comment && got_str, "DiffView 支持按文件语言进行语法高亮着色");
}

void test_editor_precise_fractional_scroll() {
  std::string text;
  for (int i = 0; i < 200; ++i) text += "line " + std::to_string(i) + "\n";
  core::Document doc;
  doc.insert(0, text);
  ui::EditorView view(doc, ui::Theme{});
  view.set_metrics(9.0, 18.0, 20.0, 15.0);
  view.resize(800, 400);
  view.set_smooth_scroll(true);

  view.scroll_precise(0.25);
  view.scroll_precise(0.25);
  view.scroll_precise(0.25);
  check(!view.animating() && std::abs(view.visual_scroll_pos() - 0.75) < 1e-6 &&
            view.scroll_row() == 0,
        "EditorView::scroll_precise 推进亚行位置而不触发缓动顿挫");

  view.scroll_precise(0.35);
  check(!view.animating() && std::abs(view.visual_scroll_pos() - 1.1) < 1e-6 &&
            view.scroll_row() == 1,
        "EditorView::scroll_precise 跨过整行边界连续更新 scroll_row");

  view.scroll_precise(-5.0);
  check(std::abs(view.visual_scroll_pos()) < 1e-6 && view.scroll_row() == 0,
        "EditorView::scroll_precise 向上边界收敛至 0");
}

void test_editor_minimap_long_file_scroll() {
  // 1) 短文件：缩略图无需自身滚动，滑块在缩略图实际总高内移动
  {
    std::string text;
    for (int i = 0; i < 100; ++i) text += "short line " + std::to_string(i) + "\n";
    core::Document doc;
    doc.insert(0, text);
    ui::EditorView view(doc, ui::Theme{});
    view.set_metrics(9.0, 18.0, 20.0, 15.0);
    view.set_status_visible(false);
    view.set_smooth_scroll(false);
    view.resize(900, 600);

    view.scroll_to_frac(1.0);
    double vy = 0, vh = 0, mm_scroll = 0;
    view.minimap_geometry(vy, vh, mm_scroll);
    check(mm_scroll == 0.0 && vy >= 0.0 &&
              std::abs(vy + vh - 101 * ui::EditorView::kMinimapLineH) < 1e-6,
          "短文件缩略图静止不滚动且视口框贴齐文件末尾高度");
  }

  // 2) 万行超长文件：滑到底部时缩略图同步滚到末尾，视口框不滑出屏幕
  {
    std::string text;
    text.reserve(10000 * 24);
    for (int i = 0; i < 10000; ++i) {
      text += "int line_item_" + std::to_string(i) + " = " + std::to_string(i) + ";\n";
    }
    core::Document doc;
    doc.insert(0, text);
    ui::EditorView view(doc, ui::Theme{});
    view.set_metrics(9.0, 18.0, 20.0, 15.0);
    view.set_status_visible(false);
    view.set_smooth_scroll(false);
    view.resize(900, 600);

    RecordingPainter probe;
    view.to_file_end(false);
    double vy = 0, vh = 0, mm_scroll = 0;
    view.minimap_geometry(vy, vh, mm_scroll);
    const double expected_mm_total = doc.line_count() * ui::EditorView::kMinimapLineH;
    check(mm_scroll > 0.0 && std::abs(mm_scroll - (expected_mm_total - 600.0)) < 1.0,
          "万行超长文件滑到底部时缩略图同步滚到末段");
    check(vy >= 0.0 && vh >= 10.0 && std::abs((vy + vh) - 600.0) < 1e-6,
          "万行超长文件滑到底部时缩略图视口框停留在可见底部而不滑出屏幕");

    view.draw(probe);
    const double mm_x = 900.0 - 92.0;
    std::vector<ui::Rect> mm_frames;
    std::vector<ui::Rect> mm_bars;
    for (const auto& r : probe.frames) {
      if (r.x >= mm_x) mm_frames.push_back(r);
    }
    for (const auto& r : probe.fills) {
      if (r.x >= mm_x + 4 && r.w > 0 && r.h <= 2.0) mm_bars.push_back(r);
    }
    check(!mm_frames.empty() && mm_frames.back().y >= 0.0 &&
              mm_frames.back().bottom() <= 600.1 && mm_frames.back().bottom() >= 599.0,
          "绘制出的缩略图视口框严格留在编辑器可视高度内");
    check(!mm_bars.empty() && mm_bars.front().y >= -2.0 && mm_bars.back().bottom() <= 602.0,
          "超长文件滚动后缩略图代码条在可视区重新映射并渲染");

    double grab = 0;
    check(view.minimap_grab(vy + 10.0, grab) && std::abs(grab - 10.0) < 1e-6,
          "在万行缩略图视口框内部按下可精确抓取滑块位置");
    view.minimap_drag_to(10.0, grab);
    check(view.scroll_row() == 0, "将缩略图滑块拖回顶部可回到文件首行");
  }
}

void test_scroll_model_and_panel_smooth_scroll() {
  ui::ScrollModel m;
  m.scroll_by(0.25, 20, 5.0);
  check(std::abs(m.pos - 0.25) < 1e-6 && m.first_row(20) == 0 &&
            std::abs(m.frac_y(20.0) - 5.0) < 1e-6 &&
            m.hit_row(14.0, 20.0, 20) == 0 && m.hit_row(16.0, 20.0, 20) == 1,
        "ScrollModel 亚行偏移精确计算行内像素偏移与鼠标命中");
  m.ensure_visible(19, 20, 5.4);
  check(std::abs(m.pos - 15.0) < 1e-6, "ScrollModel::ensure_visible 按整行对齐底边");

  ui::Outline outline;
  outline.set_metrics(8, 16, 20, 14);
  outline.set_visible(true);
  outline.resize({0, 0, 240, 200});
  std::vector<ui::Outline::Entry> entries;
  for (int i = 0; i < 30; ++i) entries.push_back({"sym_" + std::to_string(i), i * 2, 0});
  outline.set_entries(std::move(entries));

  ui::Theme theme;
  struct OutlinePainter : public ui::Painter {
    struct T {
      double baseline = 0;
      std::string text;
    };
    int width() const override { return 240; }
    int height() const override { return 200; }
    void save() override {}
    void restore() override {}
    void clip(ui::Rect) override {}
    void fill(ui::Rect, ui::Color) override {}
    void frame(ui::Rect, ui::Color, double) override {}
    void image(ui::Rect, const unsigned char*, int, int) override {}
    void text(double, double baseline, std::string_view t, ui::Color) override {
      items.push_back({baseline, std::string(t)});
    }
    double text_width(std::string_view t) const override {
      return static_cast<double>(t.size()) * 8.0;
    }
    void icon(double, double, std::string_view, double, ui::Color) override {}
    double icon_width(std::string_view, double s) const override { return s; }
    double advance() const override { return 8; }
    double line_height() const override { return 20; }
    double ascent() const override { return 14; }
    std::vector<T> items;
  };
  OutlinePainter p0;
  outline.draw(p0, theme);
  double y0 = -1;
  for (const auto& t : p0.items) {
    if (t.text == "sym_0") y0 = t.baseline;
  }
  outline.scroll(0.25);
  OutlinePainter p1;
  outline.draw(p1, theme);
  double y1 = -1;
  for (const auto& t : p1.items) {
    if (t.text == "sym_0") y1 = t.baseline;
  }
  check(y0 > 0 && std::abs((y0 - y1) - 5.0) < 1e-6,
        "侧栏大纲支持 0.25 行亚行连续滚动");

  // 向下滚 0.25 行（5px）后，首行占满剩余 15px；点击首行下沿 14px 内仍命中 sym_0，16px 命中 sym_1。
  check(outline.mouse_down(40, 34 + 14) == 0 && outline.mouse_down(40, 34 + 16) == 2,
        "侧栏亚行滚动后点击坐标与视觉位置保持一致");
}

void test_output_panel_selection() {
  ui::OutputPanel panel;
  panel.set_visible(true);
  panel.set_show_header(false);
  panel.set_metrics(8, 16, 20, 15);
  panel.resize(ui::Rect{0, 0, 400, 200});
  panel.append("alpha beta\ngamma delta\n");
  const ui::Theme& theme = ui::resolve_theme("Spyder");
  RecordingPainter p;
  panel.draw(p, theme, -1);
  // 第一行从 x=14 起，测试 Painter 每字节 8px；拖选 alpha bet（前 9 字节）。
  panel.mouse_down(14, 10, false);
  panel.mouse_move(14 + 9 * 8, 10);
  check(panel.has_selection() && panel.selected_text() == "alpha bet",
        "输出面板支持鼠标拖选部分文本");
  // 反向跨行拖选：从第二行末尾拖回第一行开头。
  panel.mouse_down(14 + 11 * 8, 30, false);
  panel.mouse_move(14, 10);
  panel.mouse_up();
  check(!panel.selecting() && panel.selected_text() == "alpha beta\ngamma delta",
        "输出面板支持反向跨行拖选");
  panel.mouse_down(14, 10, false);
  panel.mouse_move(14, 10);
  panel.mouse_up();
  check(!panel.has_selection() && panel.selected_text().empty(),
        "输出面板单击不产生选区");
  panel.clear();
  check(!panel.has_selection(), "清空输出会清理选区");
}

void test_spyder_default_theme() {
  const auto& list = ui::all_themes();
  check(!list.empty() && std::string(list.front().name) == "Spyder",
        "内置主题列表首位是 Spyder");
  check(std::string(ui::default_theme_name()) == "Spyder",
        "默认主题为 Spyder");
  const ui::Theme& t = ui::resolve_theme("Spyder");
  check(t.name == std::string("Spyder") && ui::is_light_theme(t) &&
            std::abs(t.window.r - 0xFD / 255.0) < 1e-6 &&
            t.syntax_keyword.b == 1.0f && t.syntax_keyword.r == 0.0f &&
            t.syntax_string.g > 0.6f,
        "Spyder 主题颜色（奶油底、蓝关键字、绿字符串）生效且为亮色");
  check(ui::find_theme("Quanta Light") != nullptr && ui::find_theme("Monokai") != nullptr &&
            ui::find_theme("Solarized Dark") != nullptr,
        "Spyder 之后仍保留 Quanta Light / Monokai / Solarized 等主题");
}

void test_terminal_powerline_and_shade_colors() {
  ui::Terminal term;
  term.set_visible(true);
  term.resize({0, 0, 640, 200});
  term.set_metrics(9, 18, 20, 16);
  const ui::Theme light = ui::resolve_theme("Quanta Light");
  // Starship 典型提示符片段：░▒▓ + 󰣇(U+F08C7) + (U+E0B4) + ❯(U+276F)
  term.feed(
      "\x1b[38;2;203;166;247m\xe2\x96\x91\xe2\x96\x92\xe2\x96\x93"
      "\x1b[48;2;203;166;247;38;2;17;17;27m \xf3\xb0\xa3\x87 "
      "\x1b[48;2;137;180;250;38;2;203;166;247m\xee\x82\xb4"
      "\x1b[48;2;49;50;68;38;2;69;71;90m\xee\x82\xb4\x1b[0m\r\n"
      "\x1b[1;32m\xe2\x9d\xaf\x1b[0m ");
  RecordingPainter p;
  term.draw(p, light);

  auto near_rgb = [](ui::Color c, int r, int g, int b) {
    return std::abs(c.r * 255.0 - r) < 2.0 && std::abs(c.g * 255.0 - g) < 2.0 &&
           std::abs(c.b * 255.0 - b) < 2.0;
  };
  bool saw_shade_25 = false;
  bool saw_shade_75 = false;
  for (const ui::Color& c : p.fill_colors) {
    if (near_rgb(c, 203, 166, 247)) {
      if (std::abs(c.a - 0.25) < 0.02) saw_shade_25 = true;
      if (std::abs(c.a - 0.75) < 0.02) saw_shade_75 = true;
    }
  }
  check(saw_shade_25 && saw_shade_75,
        "浅色主题下 ░▒▓ 保留原始 RGB 过渡色与 0.25/0.75 透明度");
  check(p.powerlines.size() == 2 && p.powerlines[0].cp == 0xE0B4 &&
            near_rgb(p.powerlines[0].c, 203, 166, 247) &&
            near_rgb(p.powerlines[1].c, 69, 71, 90),
        "Powerline 胶囊头走满格矢量绘制且保持相邻背景原色不被 contrast 篡改");

  bool saw_arch = false;
  bool saw_prompt_arrow = false;
  for (const std::string& t : p.texts) {
    if (t.find("\xf3\xb0\xa3\x87") != std::string::npos) saw_arch = true;
    if (t.find("\xe2\x9d\xaf") != std::string::npos) saw_prompt_arrow = true;
  }
  check(saw_arch && saw_prompt_arrow, "终端文本批处理保留 U+F08C7 与 U+276F");
}

void test_picker_and_find_high_dpi() {
  struct PosPainter : RecordingPainter {
    double lh = 31.0;
    double asc = 25.0;
    double adv = 14.0;
    struct DrawText {
      double x;
      double baseline;
      std::string text;
    };
    std::vector<DrawText> entries;
    double line_height() const override { return lh; }
    double ascent() const override { return asc; }
    double advance() const override { return adv; }
    double text_width(std::string_view s) const override {
      return static_cast<double>(s.size()) * 14.0;
    }
    void text(double x, double baseline, std::string_view s, ui::Color) override {
      entries.push_back({x, baseline, std::string(s)});
    }
  } p;

  ui::Picker picker;
  picker.set_metrics(p.adv, 28.0, p.lh, p.asc);
  picker.place({0, 0, 1400, 900});
  std::vector<ui::Picker::Item> items;
  for (int i = 0; i < 20; ++i)
    items.push_back({"命令项 " + std::to_string(i), "Ctrl+" + std::to_string(i), [] {}});
  picker.open("命令", std::move(items));
  picker.draw(p, ui::resolve_theme("Solarized Light"));

  double row0_base = -1.0;
  double row1_base = -1.0;
  double input_base = -1.0;
  for (const auto& t : p.entries) {
    if (t.text == "命令") input_base = t.baseline;
    if (t.text == "命令项 0") row0_base = t.baseline;
    if (t.text == "命令项 1") row1_base = t.baseline;
  }
  check(input_base > 0 && row0_base > input_base + p.lh * 0.8 &&
            (row1_base - row0_base) >= p.lh + 6.0,
        "大字号下命令面板行距按 line_height 自适应放宽且输入栏与首行不重叠");

  ui::FindBar find;
  find.set_metrics(p.adv, 28.0, p.lh, p.asc);
  find.open(true, "alpha");
  find.set_status(1, 5, false);
  find.place({0, 0, 1400, 900});
  p.entries.clear();
  find.draw(p, ui::resolve_theme("Solarized Light"));
  double r1_y = -1.0;
  double r2_y = -1.0;
  for (const auto& t : p.entries) {
    if (t.text == "alpha") r1_y = t.baseline;
    if (t.text == "全部替换") r2_y = t.baseline;
  }
  check(r1_y > 0 && (r2_y - r1_y) >= p.lh + 6.0,
        "大字号下查找替换框两行按 line_height 自适应放宽不拥挤");
}

void test_picker_scroll_not_hijacked_by_mouse_move() {
  ui::Picker picker;
  std::vector<int> calls(40, 0);
  std::vector<ui::Picker::Item> items;
  for (int i = 0; i < 40; ++i)
    items.push_back({"Cmd " + std::to_string(i), "", [&, i] { ++calls[static_cast<size_t>(i)]; }});
  picker.place({0, 0, 1000, 700});
  picker.open("命令", std::move(items));
  for (int i = 0; i < 3; ++i) picker.key(key(ui::Key::Down));
  for (int i = 0; i < 6; ++i) picker.scroll(1.0);
  // 滚轮平滑滚动后，即使鼠标落在面板内其它行或抖动，也不能抢回键盘/滚轮焦点 selected_。
  picker.mouse_move(300, 95);
  picker.mouse_move(320, 115);
  picker.key(key(ui::Key::Enter));
  check(calls[3] == 1 && calls[0] == 0 && calls[1] == 0,
        "命令面板滚轮滚动后 mouse_move 悬停不会把焦点拉回鼠标所在行");
}

void test_git_log_and_scm_views() {
  // 1) GitLogView：DAG 泳道、ref 胶囊、过滤输入、键盘上下选中、点击改动文件打开对比
  ui::GitLogView log;
  log.set_metrics(8, 16, 20, 15);
  log.place({0, 0, 1100, 640});
  std::string selected_sha;
  std::string diff_file;
  std::string cmp_base;
  std::string cmp_target;
  std::string cmp_file;
  std::string compared_commit;
  ui::GitLogView::Actions log_act;
  log_act.on_select_commit = [&](const core::GitCommit& c) { selected_sha = c.hash; };
  log_act.on_open_file_diff = [&](const core::GitCommit&, const core::GitCommitFile& f) {
    diff_file = f.path;
  };
  log_act.on_open_compare_file = [&](const std::string& base, const std::string& target,
                                     const core::GitCommitFile& f) {
    cmp_base = base;
    cmp_target = target;
    cmp_file = f.path;
  };
  log_act.on_compare_commit = [&](const core::GitCommit& c) { compared_commit = c.hash; };
  log.set_actions(std::move(log_act));
  auto commits = core::parse_git_log(
      "h2\x1f" "h2\x1f" "h1\x1f" "HEAD -> main, origin/main\x1f" "Alice\x1f" "a@b\x1f"
      "2026-12-14\x1f" "1h\x1f" "feat: add git log\x1f\x1e"
      "h1\x1f" "h1\x1f\x1f" "tag: v0.1\x1f" "Bob\x1f" "b@b\x1f"
      "2026-12-13\x1f" "1d\x1f" "init repo\x1f\x1e");
  core::compute_git_graph(commits);
  log.set_commits(std::move(commits), true, "main");
  check(selected_sha == "h2", "GitLogView 初始选中最新提交");
  log.set_selected_files("h2", {core::GitCommitFile{'M', "", "src/main.cpp", 10, 2}});

  RecordingPainter cp;
  const ui::Theme light = ui::resolve_theme("Quanta Light");
  log.draw(cp, light);
  ui::KeyEvent down;
  down.key = ui::Key::Down;
  log.key(down);
  check(selected_sha == "h1", "GitLogView 方向键切换选中提交");
  ui::KeyEvent up;
  up.key = ui::Key::Up;
  log.key(up);
  log.set_selected_files("h2", {core::GitCommitFile{'M', "", "src/main.cpp", 10, 2}});
  ui::KeyEvent enter;
  enter.key = ui::Key::Enter;
  log.key(enter);
  check(diff_file == "src/main.cpp", "GitLogView 回车直接打开当前提交改动文件的 Diff");

  // 验证长 commit message 在右侧详情区自动折行完整显示而非单行截断成 ...
  auto long_commits = core::parse_git_log(
      "h9\x1f" "h9\x1f\x1f" "HEAD -> main\x1f" "Alice\x1f" "a@b\x1f"
      "2026-12-14\x1f" "1m\x1f"
      "修复 GitLogView 与 DiffView 点击/按键触发 add_tab 重分配 tabs_ 后解引用悬垂 Tab* 导致闪退的缺陷\x1f"
      "补充长正文自动折行检查\x1e");
  core::compute_git_graph(long_commits);
  log.set_commits(std::move(long_commits), false, "main");
  log.place({0, 0, 820, 640});
  RecordingPainter cp_wrap;
  log.draw(cp_wrap, light);
  std::string joined_detail;
  int subj_rows = 0;
  for (size_t i = 0; i < cp_wrap.texts.size(); ++i) {
    if (cp_wrap.text_ys[i] > 380.0 && cp_wrap.text_xs[i] < 450.0) {
      joined_detail += cp_wrap.texts[i];
      if (cp_wrap.texts[i].find("修复") != std::string::npos ||
          cp_wrap.texts[i].find("导致闪退") != std::string::npos ||
          cp_wrap.texts[i].find("add_tab") != std::string::npos) {
        ++subj_rows;
      }
    }
  }
  check(subj_rows >= 2 && joined_detail.find("导致闪退的缺陷") != std::string::npos &&
            joined_detail.find("补充长正文自动折行检查") != std::string::npos,
        "GitLogView 详情区长 commit message 自动折行完整显示不截断");
  log.place({0, 0, 1100, 640});

  log.set_selected_files("h9", {core::GitCommitFile{'A', "", "factors/factors/PassiveWaveSizeCohesion.h", 378, 0}});
  RecordingPainter cp_tree;
  log.draw(cp_tree, light);
  bool has_dir_hdr = false, has_leaf_name = false;
  for (const std::string& txt : cp_tree.texts) {
    if (txt == "factors / factors") has_dir_hdr = true;
    if (txt == "PassiveWaveSizeCohesion.h") has_leaf_name = true;
  }
  check(has_dir_hdr && has_leaf_name,
        "GitLogView 详情区按目录聚合展示完整文件名而非截断长路径");

  const auto find_btn = [](const RecordingPainter& p, const std::string& label,
                           double& x, double& y) {
    for (size_t i = 0; i < p.texts.size(); ++i) {
      if (p.texts[i] == label) {
        x = p.text_xs[i] + 3.0;
        y = p.text_ys[i] - 4.0;
        return true;
      }
    }
    return false;
  };
  const auto has_text = [](const RecordingPainter& p, const std::string& needle) {
    return std::any_of(p.texts.begin(), p.texts.end(), [&](const std::string& t) {
      return t == needle;
    });
  };
  // 提交详情文件列表：全部折叠 / 全部展开
  std::vector<core::GitCommitFile> many_detail = {
      {'M', "", "src/a.cpp", 1, 0},   {'M', "", "src/b.cpp", 1, 0},
      {'M', "", "other/c.cpp", 1, 0}, {'M', "", "root.txt", 1, 0}};
  for (int i = 0; i < 30; ++i)
    many_detail.push_back({'M', "", "dir" + std::to_string(i) + "/f.txt", 1, 0});
  log.set_selected_files("h9", many_detail);
  RecordingPainter detail_p;
  log.draw(detail_p, light);
  double dbx = 0, dby = 0;
  check(has_text(detail_p, "a.cpp") && find_btn(detail_p, "全部折叠", dbx, dby),
        "提交详情文件树支持全部折叠按钮");
  log.mouse_down(dbx, dby);
  RecordingPainter detail_folded;
  log.draw(detail_folded, light);
  check(!has_text(detail_folded, "a.cpp") && !has_text(detail_folded, "c.cpp") &&
            has_text(detail_folded, "root.txt") && has_text(detail_folded, "src"),
        "提交详情全部折叠后只保留目录与根文件，展开按钮出现");
  ui::Rect detail_scroll_track{};
  for (const auto& f : detail_folded.fills)
    if (std::abs(f.w - 6.0) < 0.2 && f.h > detail_scroll_track.h) detail_scroll_track = f;
  check(detail_scroll_track.h > 20.0, "提交详情折叠后目录仍可滚动并显示 6px 滚动条");
  if (detail_scroll_track.h > 20.0) {
    log.mouse_down(detail_scroll_track.x + 3.0, detail_scroll_track.y + 8.0);
    log.mouse_move(detail_scroll_track.x + 3.0,
                   detail_scroll_track.y + detail_scroll_track.h - 8.0);
    log.mouse_up();
    RecordingPainter detail_scrolled;
    log.draw(detail_scrolled, light);
    check(!has_text(detail_scrolled, "src") && has_text(detail_scrolled, "dir29"),
          "拖动提交详情滚动条可滚动折叠后的目录列表");
  }
  double dex = 0, dey = 0;
  RecordingPainter detail_for_expand;
  log.draw(detail_for_expand, light);
  check(find_btn(detail_for_expand, "全部展开", dex, dey),
        "提交详情全部折叠后显示全部展开按钮");
  log.mouse_down(dex, dey);
  RecordingPainter detail_expanded;
  log.draw(detail_expanded, light);
  check(has_text(detail_expanded, "a.cpp") && has_text(detail_expanded, "c.cpp"),
        "提交详情全部展开恢复所有文件");

  // 双击提交行不再只打开第一个文件，而是触发提交版本对比
  compared_commit.clear();
  diff_file.clear();
  log.mouse_down(400, 52, true);
  check(compared_commit == "h9", "GitLogView 双击提交行触发提交版本对比而非打开首个文件");
  check(diff_file.empty(), "GitLogView 双击提交行不再自动打开第一个改动文件");

  // 版本对比模式：列出两个版本间所有改动文件，支持全部折叠/展开，点击文件回调打开并排 Diff
  std::vector<core::GitCommitFile> many_cmp = {
      {'M', "", "src/main.cpp", 10, 2},
      {'A', "", "src/new.cpp", 5, 0},
      {'M', "", "other/x.cpp", 1, 1}};
  for (int i = 0; i < 30; ++i)
    many_cmp.push_back({'M', "", "dir" + std::to_string(i) + "/f.txt", 1, 0});
  log.set_compare("h2", "h2 · feat", "h1", "h1 · init", many_cmp);
  RecordingPainter cmp_painter;
  log.draw(cmp_painter, light);
  std::string cmp_title;
  double cmp_file_x = -1, cmp_file_y = -1;
  for (size_t i = 0; i < cmp_painter.texts.size(); ++i) {
    if (cmp_painter.texts[i].find("h2 · feat") != std::string::npos &&
        cmp_painter.texts[i].find("h1 · init") != std::string::npos)
      cmp_title = cmp_painter.texts[i];
    if (cmp_painter.texts[i] == "main.cpp") {
      cmp_file_x = cmp_painter.text_xs[i] + 2;
      cmp_file_y = cmp_painter.text_ys[i] - 5;
    }
  }
  bool saw_compare_count = false;
  for (const std::string& txt : cmp_painter.texts)
    if (txt.find("3 个改动文件") != std::string::npos) saw_compare_count = true;
  check(log.compare_mode() && !cmp_title.empty() && saw_compare_count,
        "GitLogView 版本对比展示基准/目标标题与改动文件数量");
  double cbx = 0, cby = 0;
  check(find_btn(cmp_painter, "全部折叠", cbx, cby), "版本对比文件列表支持全部折叠按钮");
  log.mouse_down(cbx, cby);
  RecordingPainter cmp_folded;
  log.draw(cmp_folded, light);
  check(!has_text(cmp_folded, "main.cpp") && !has_text(cmp_folded, "new.cpp") &&
            has_text(cmp_folded, "src") && has_text(cmp_folded, "other"),
        "版本对比全部折叠后只保留目录行");
  ui::Rect cmp_scroll_track{};
  for (const auto& f : cmp_folded.fills)
    if (std::abs(f.w - 6.0) < 0.2 && f.h > cmp_scroll_track.h) cmp_scroll_track = f;
  check(cmp_scroll_track.h > 20.0, "版本对比折叠后目录列表右侧仍显示滚动条");
  if (cmp_scroll_track.h > 20.0) {
    log.mouse_down(cmp_scroll_track.x + 3.0,
                   cmp_scroll_track.y + cmp_scroll_track.h - 4.0);
    log.mouse_up();
    RecordingPainter cmp_scrolled;
    log.draw(cmp_scrolled, light);
    check(!has_text(cmp_scrolled, "src") && has_text(cmp_scrolled, "dir29"),
          "点击版本对比滚动条可滚动折叠后的目录列表");
  }
  double cex = 0, cey = 0;
  check(find_btn(cmp_folded, "全部展开", cex, cey), "版本对比折叠后显示全部展开按钮");
  log.mouse_down(cex, cey);
  RecordingPainter cmp_expanded;
  log.draw(cmp_expanded, light);
  check(has_text(cmp_expanded, "main.cpp") && has_text(cmp_expanded, "new.cpp"),
        "版本对比全部展开恢复所有文件");
  log.mouse_down(cmp_file_x, cmp_file_y);
  check(cmp_base == "h2" && cmp_target == "h1" && cmp_file == "src/main.cpp",
        "版本对比展开后点击文件仍回调基准/目标版本与文件路径");
  ui::KeyEvent cmp_esc;
  cmp_esc.key = ui::Key::Escape;
  log.key(cmp_esc);
  check(!log.compare_mode(), "GitLogView 对比模式按 Esc 返回提交列表");

  // 2) Scm：冲突/暂存/更改分组 + 内联提交框输入与 Ctrl+Enter 提交
  ui::Scm scm;
  scm.set_metrics(8, 16, 20, 15);
  scm.resize({0, 0, 260, 500});
  scm.set_visible(true);
  scm.set_status("## main...origin/main [ahead 1]\nM  staged.cpp\n M work.cpp\n?? new.txt\n");
  std::string committed;
  bool committed_amend = false;
  ui::Scm::Actions scm_act;
  scm_act.on_commit = [&](const std::string& msg, bool amend, bool) {
    committed = msg;
    committed_amend = amend;
  };
  scm.set_actions(std::move(scm_act));
  scm.draw(cp, light);
  scm.mouse_down(40, 60);  // 聚焦提交输入框
  double cx = 0, cy = 0, ch = 0;
  check(scm.commit_focused() && scm.caret_view_rect(cx, cy, ch),
        "Scm 内联提交框支持点击聚焦与 IME 坐标");
  scm.text("line1");
  ui::KeyEvent enter_nl;
  enter_nl.key = ui::Key::Enter;
  scm.key(enter_nl);
  scm.text("line2");
  scm.select_all_commit();
  scm.text("feat: test");
  ui::KeyEvent c_enter;
  c_enter.ctrl = true;
  c_enter.key = ui::Key::Enter;
  scm.key(c_enter);
  check(committed == "feat: test" && !committed_amend, "Scm Ctrl+Enter 触发内联提交");
  scm.clear_focus();
  check(!scm.commit_focused(), "Scm clear_focus 正确释放输入框焦点");
}

void test_editor_sticky_scroll_and_gutter() {
  core::Document doc;
  std::string src =
      "void test_fn() {\n"            // 1
      "  int a = 1;\n"                // 2
      "  bool ready = false;\n"       // 3
      "  for (int i = 0; i < 9; ++i) {\n"  // 4
      "    ready = poll();\n"         // 5
      "    if (!ready) wait();\n"     // 6
      "  }\n"                         // 7
      "  done();\n";                  // 8
  for (int i = 9; i <= 40; ++i) src += "  int k" + std::to_string(i) + " = 0;\n";
  src += "}\n";
  doc.insert(0, src);

  ui::EditorView view(doc, ui::Theme{});
  view.set_metrics(8.0, 16.0, 20.0, 14.0);
  view.resize(800, 400);
  view.set_smooth_scroll(false);

  auto find_text_at_row_slot = [](const RecordingPainter& rp, int slot,
                                  std::string_view needle) -> bool {
    const double target_y = static_cast<double>(slot) * 20.0 + 14.0;
    for (size_t i = 0; i < rp.texts.size(); ++i) {
      if (std::abs(rp.text_ys[i] - target_y) < 0.5 &&
          rp.texts[i].find(needle) != std::string::npos) {
        return true;
      }
    }
    return false;
  };
  auto count_sticky_gutter_at_slot = [&](const RecordingPainter& rp, int slot,
                                         std::string_view line_num) -> bool {
    const double target_y = static_cast<double>(slot) * 20.0 + 14.0;
    for (size_t i = 0; i < rp.texts.size(); ++i) {
      if (std::abs(rp.text_ys[i] - target_y) < 0.5 && rp.text_xs[i] < 60.0 &&
          rp.texts[i] == line_num) {
        return true;
      }
    }
    return false;
  };

  // 1) scroll = 2.0 (第 3 行 bool ready 在顶部, 第 4 行 for 在槽位 1 下方):
  //    槽位 0 冻结第 1 行 void test_fn() 且左侧行号也冻结为 "1"，for 不提前重复冻结
  {
    RecordingPainter rp;
    view.scroll_precise(2.0);
    view.draw(rp, false);
    check(find_text_at_row_slot(rp, 0, "void") && count_sticky_gutter_at_slot(rp, 0, "1"),
          "Sticky Scroll 槽位 0 连同左侧行号 1 一起冻结");
    check(!find_text_at_row_slot(rp, 1, "for"),
          "for 尚未滑入槽位 0 时不提前重复冻结在槽位 1");
    // 正文坐标保持连续，不因 sticky 头出现而整体下跳产生双倍行或空白断层。
    double body_for_y = -1;
    for (size_t i = 0; i < rp.texts.size(); ++i)
      if (rp.texts[i].find("for") != std::string::npos && rp.text_xs[i] >= 60.0) {
        body_for_y = rp.text_ys[i];
        break;
      }
    check(std::abs(body_for_y - (8.0 + 20.0 + 14.0)) < 1.0,
          "Sticky 头下方正文坐标保持连续，不因冻结层数跳动");
  }

  // 2) scroll = 3.0 (第 4 行 for 刚滑入槽位 0 覆盖区):
  //    for 必须立刻接管槽位 1 并把行号冻结为 "4"，且冻结头下方不再重复露出第二个 for
  {
    RecordingPainter rp;
    view.scroll_precise(1.0);
    view.draw(rp, false);
    check(find_text_at_row_slot(rp, 0, "void") && count_sticky_gutter_at_slot(rp, 0, "1"),
          "scroll=3 时槽位 0 保持 void test_fn() 及其行号 1");
    check(find_text_at_row_slot(rp, 1, "for") && count_sticky_gutter_at_slot(rp, 1, "4"),
          "scroll=3 for 滑入顶部覆盖区时立即在槽位 1 冻结并显示行号 4");
    bool dup_below_sticky = false;
    for (size_t i = 0; i < rp.texts.size(); ++i)
      if (rp.texts[i].find("for") != std::string::npos && rp.text_xs[i] >= 60.0 &&
          rp.text_ys[i] >= 40.0)
        dup_below_sticky = true;
    check(!dup_below_sticky, "冻结头下方不重复绘制已冻结的 for 行");
  }

  // 3) scroll = 4.0 (第 5 行 ready=poll() 在顶部, 第 7 行 } 在槽位 2 下面):
  //    for 保持冻结在槽位 1
  {
    RecordingPainter rp;
    view.scroll_precise(1.0);
    view.draw(rp, false);
    check(find_text_at_row_slot(rp, 1, "for") && count_sticky_gutter_at_slot(rp, 1, "4"),
          "scroll=4 循环体内继续保持 for 冻结在槽位 1");
  }

  // 4) scroll = 5.0 (第 7 行 } 到达槽位 1): for 干净解除冻结，不遮挡 }
  {
    RecordingPainter rp;
    view.scroll_precise(1.0);
    view.draw(rp, false);
    check(find_text_at_row_slot(rp, 0, "void") && !find_text_at_row_slot(rp, 1, "for"),
          "scroll=5 右花括号到达槽位 1 时 for 干净解除冻结");
  }
}

void test_prompt_auth_mode() {
  ui::Prompt prompt;
  prompt.place({0, 0, 800, 600});
  std::string submitted;
  bool cancelled = false;
  prompt.open_auth("Enter passphrase for key '/home/alice/.ssh/id_ed25519':", true,
                   [&](const std::string& sec) { submitted = sec; },
                   [&]() { cancelled = true; });
  check(prompt.active(), "open_auth 后 Prompt 处于激活态");
  prompt.text("my-secret");
  RecordingPainter p;
  ui::Theme theme;
  prompt.draw(p, theme);
  bool saw_masked = false;
  bool saw_plain = false;
  for (const std::string& txt : p.texts) {
    if (txt.find("my-secret") != std::string::npos) saw_plain = true;
    if (txt.find("•••••••••") != std::string::npos) saw_masked = true;
  }
  check(saw_masked && !saw_plain, "open_auth 掩码模式绘制圆点且不回显明文口令");
  prompt.key(key(ui::Key::Enter));
  check(!prompt.active() && submitted == "my-secret" && !cancelled,
        "open_auth 回车提交口令并关闭弹窗");

  prompt.open_auth("Host key verification (yes/no)?", false,
                   [&](const std::string&) {}, [&]() { cancelled = true; });
  prompt.key(key(ui::Key::Escape));
  check(!prompt.active() && cancelled, "open_auth Esc 取消触发取消回调");
}

class MockRemoteVfs final : public core::Vfs {
 public:
  bool is_remote() const override { return true; }
  std::string target_label() const override { return "ssh://mock-linux"; }
  core::FileStat stat(const std::string& path) override {
    core::FileStat st;
    const std::string p = core::posix_normalize(path);
    if (p == "/" || p == "/remote" || p == "/remote/proj" || p == "/remote/proj/src") {
      st.exists = st.is_dir = true;
    } else if (p == "/remote/proj/README.md") {
      st.exists = st.is_regular = true;
      st.size = 12;
    }
    return st;
  }
  bool read_file(const std::string&, std::string&, std::string*) override { return false; }
  bool write_file_atomic(const std::string&, std::string_view, std::string*) override {
    return false;
  }
  std::vector<core::DirEntry> list_dir(const std::string& path) override {
    const std::string p = core::posix_normalize(path);
    if (p == "/remote/proj") {
      return {{"src", true}, {"README.md", false}};
    }
    if (p == "/remote/proj/src") return {{"main.cpp", false}};
    return {};
  }
  bool mkdir_p(const std::string&) override { return true; }
  bool remove_file(const std::string&) override { return true; }
  bool remove_tree(const std::string&) override { return true; }
  bool copy_tree(const std::string&, const std::string&) override { return true; }
  bool rename_path(const std::string&, const std::string&) override { return true; }
  std::string normalize_path(const std::string& path, const std::string& base) override {
    return core::posix_normalize(path, base.empty() ? "/remote/proj" : base);
  }
  std::string parent_path(const std::string& path) override { return core::posix_parent(path); }
  std::string filename(const std::string& path) override { return core::posix_filename(path); }
  std::string join_path(const std::string& a, const std::string& b) override {
    return core::posix_join(a, b);
  }
  std::string relative_path(const std::string& full, const std::string& root) override {
    return core::posix_relative(full, root);
  }
  bool same_path(const std::string& a, const std::string& b) override {
    return core::posix_normalize(a) == core::posix_normalize(b);
  }
  bool path_inside(const std::string& child, const std::string& root) override {
    return core::posix_path_inside(child, root);
  }
  std::string path_to_uri(const std::string& path) override {
    return core::posix_path_to_uri(path);
  }
  std::string uri_to_path(const std::string& uri) override {
    return core::posix_uri_to_path(uri);
  }
  std::string home_dir() override { return "/remote/proj"; }
};

void test_file_dialog_mock_vfs() {
  MockRemoteVfs rvfs;
  ui::FileDialog dlg;
  dlg.set_vfs(&rvfs);
  dlg.open_utf8(ui::FileMode::Open, "/remote/proj", "README.md");
  check(dlg.active(), "FileDialog 使用 MockRemoteVfs 打开远端目录");
  dlg.key(key(ui::Key::Enter));
  check(!dlg.active() && dlg.take_result_utf8() == "/remote/proj/README.md",
        "FileDialog 通过 MockRemoteVfs 返回远端 POSIX 路径");

  dlg.open_utf8(ui::FileMode::Folder, "/remote/proj", "");
  dlg.key(key(ui::Key::Enter));
  check(!dlg.active() && dlg.take_result_utf8() == "/remote/proj",
        "FileDialog 文件夹模式通过 MockRemoteVfs 选择远端目录");
}

void test_remote_panel_interactions() {
  ui::RemotePanel rp;
  rp.set_metrics(9, 18, 20, 15);
  rp.set_visible(true);
  rp.resize({0, 30, 260, 600});

  bool added = false;
  bool refreshed = false;
  bool disconnected = false;
  std::string got_host;
  std::string got_folder;
  std::string browsed_host;
  std::string removed_folder;
  int connect_count = 0;
  ui::RemotePanel::Actions act;
  act.on_add_host = [&] { added = true; };
  act.on_refresh = [&] { refreshed = true; };
  act.on_disconnect = [&] { disconnected = true; };
  act.on_connect_host = [&](const std::string& h, const std::string& f) {
    ++connect_count;
    got_host = h;
    got_folder = f;
  };
  act.on_browse_folder = [&](const std::string& h) { browsed_host = h; };
  act.on_remove_folder = [&](const std::string&, const std::string& f) { removed_folder = f; };
  rp.set_actions(std::move(act));

  rp.set_connection("gpu-node", "/home/alice/envs/Quanta", true, false);
  rp.set_hosts({{"gpu-node", "alice@10.0.0.5", {"/home/alice/envs/Quanta", "/home/alice/proj"},
                 true},
                {"cpu-node", "bob@10.0.0.6", {}, false}});
  rp.set_forwards({{8888, 51234}});

  RecordingPainter p;
  ui::Theme theme;
  rp.draw(p, theme);

  auto find_text_pos = [&](std::string_view needle, double& ox, double& oy) {
    for (size_t i = 0; i < p.texts.size(); ++i) {
      if (p.texts[i].find(needle) != std::string::npos) {
        ox = p.text_xs[i] + 4;
        oy = p.text_ys[i] - 6;
        return true;
      }
    }
    return false;
  };

  double cx = 0, cy = 0;
  check(std::none_of(p.texts.begin(), p.texts.end(),
                     [](const std::string& t) {
                       return t.find("alice@10.0.0.5") != std::string::npos ||
                              t.find("已连接") != std::string::npos ||
                              t.find("浏览远端目录") != std::string::npos;
                     }),
        "RemotePanel 不展示冗余状态卡片、user@ip 与“浏览远端目录”行");
  check(find_text_pos("proj", cx, cy) && rp.mouse_down(cx, cy) && got_host == "gpu-node" &&
            got_folder == "/home/alice/proj",
        "RemotePanel 点击主机下历史仓库直接带路径连接");
  rp.mouse_move(cx, cy);
  ui::Rect tip_r;
  check(rp.hover_tip(tip_r).empty(), "RemotePanel 悬停仓库行不显示冗余 tooltip");
  const int count_after_single = connect_count;
  check(rp.mouse_down(cx, cy, true) && connect_count == count_after_single,
        "RemotePanel 双击仓库行不再重复触发第二次连接");
  browsed_host.clear();
  bool clicked_active_plus = false;
  for (size_t i = 0; i < p.texts.size(); ++i) {
    if (p.texts[i] == "+" && p.text_ys[i] > 80) {
      clicked_active_plus = rp.mouse_down(p.text_xs[i] + 2, p.text_ys[i] - 6);
      break;
    }
  }
  check(clicked_active_plus && browsed_host == "gpu-node",
        "RemotePanel 已连接主机行点击 + 按钮打开远端目录选择");
  // 验证主机行高亮规则：展开且激活目录可见时仅高亮目录行(>120)且不包住左侧竖线；折叠隐藏后高亮主机行(<120)
  double expanded_active_y = -1;
  double expanded_active_x = -1;
  double guide_x_seen = -1;
  int expanded_row_fills = 0;
  for (const ui::Rect& f : p.fills) {
    if (f.w <= 2.0 && f.h >= 24 && f.h <= 30 && f.y > 70) guide_x_seen = f.x;
    if (f.w > 200 && f.h >= 24 && f.h <= 30 && f.y > 70) {
      ++expanded_row_fills;
      expanded_active_y = f.y;
      expanded_active_x = f.x;
    }
  }
  check(guide_x_seen > 0 && expanded_active_x > guide_x_seen + 2.0,
        "RemotePanel 文件夹高亮左边界避开树状引导竖线");
  // 收起 gpu-node 并刷新：此时激活目录被折叠隐藏，应高亮 gpu-node 主机行
  check(find_text_pos("gpu-node", cx, cy) && rp.mouse_down(cx, cy),
        "RemotePanel 点击展开主机行可收起目录列表");
  p.fills.clear();
  p.texts.clear();
  p.text_xs.clear();
  p.text_ys.clear();
  rp.draw(p, theme);
  double collapsed_active_y = -1;
  int collapsed_row_fills = 0;
  for (const ui::Rect& f : p.fills) {
    if (f.w > 200 && f.h >= 24 && f.h <= 30 && f.y > 70) {
      ++collapsed_row_fills;
      collapsed_active_y = f.y;
    }
  }
  check(expanded_row_fills == 1 && collapsed_row_fills == 1 &&
            expanded_active_y > collapsed_active_y + 20.0,
        "RemotePanel 展开时仅高亮激活目录行，折叠隐藏后改为高亮主机行");
  // 悬停未连接主机 cpu-node 时应显示 hover 特效与连接 + 按钮，点击 + 触发连接
  check(find_text_pos("cpu-node", cx, cy), "RemotePanel 渲染未连接主机 cpu-node");
  rp.mouse_move(cx, cy);
  p.fills.clear();
  p.texts.clear();
  p.text_xs.clear();
  p.text_ys.clear();
  rp.draw(p, theme);
  bool hover_plus_clicked = false;
  for (size_t i = 0; i < p.texts.size(); ++i) {
    if (p.texts[i] == "+" && p.text_xs[i] > 200 &&
        std::abs((p.text_ys[i] - 6) - cy) < 14.0) {
      hover_plus_clicked = rp.mouse_down(p.text_xs[i] + 2, p.text_ys[i] - 6);
      break;
    }
  }
  check(hover_plus_clicked && got_host == "cpu-node",
        "RemotePanel 悬停未连接主机显示 + 按钮，点击触发 SSH 连接");
  check(find_text_pos("+", cx, cy) && rp.mouse_down(cx, cy) && added,
        "RemotePanel 点击标题栏 + 触发新建主机");
  check(find_text_pos("\uf116", cx, cy) && rp.mouse_down(cx, cy) && refreshed,
        "RemotePanel 点击刷新触发重新加载主机列表");
  (void)disconnected;
  (void)removed_folder;
}

void test_ref_popup_diff_peek_and_gutter() {
  // 1) RefPopup：列表、单击切换预览不跳转、双击直接跳转并关闭
  ui::RefPopup ref;
  ref.set_metrics(8, 16, 20, 14);
  ref.place({0, 30, 1100, 720});
  std::vector<ui::RefPopup::Item> refs;
  for (int i = 0; i < 3; ++i) {
    ui::RefPopup::Item it;
    it.path = "/tmp/a.cpp";
    it.rel_path = "src/a.cpp";
    it.line = 10 + i * 5;
    it.col = 4;
    it.preview_line = "  release_unused_memory();";
    it.context_start_line = it.line - 1;
    it.context_lines = {"void f() {", "  release_unused_memory();", "}"};
    it.lang = core::Lang::Cpp;
    refs.push_back(std::move(it));
  }
  int jumped_line = -1;
  ref.open("release_unused_memory", std::move(refs),
           [&](const ui::RefPopup::Item& chosen) { jumped_line = chosen.line; });
  RecordingPainter p;
  ui::Theme theme = ui::resolve_theme("Quanta Light");
  ref.draw(p, theme);
  double rx = 0, ry = 0;
  for (size_t i = 0; i < p.texts.size(); ++i) {
    if (p.texts[i] == ":16") {
      rx = p.text_xs[i] - 10.0;
      ry = p.text_ys[i] - 6.0;
      break;
    }
  }
  check(rx > 0 && ref.mouse_down(rx, ry, false) && ref.active() && jumped_line == -1,
        "RefPopup 单击第 2 条仅切换预览而不直接关闭跳转");
  check(ref.mouse_down(rx, ry, true) && !ref.active() && jumped_line == 15,
        "RefPopup 双击调用条目直接跳转并关闭");

  // 2) DiffPeek：Hunk 展示、还原此块与完整对比回调
  ui::DiffPeek peek;
  peek.set_metrics(8, 16, 20, 14);
  peek.place({60, 80, 960, 620});
  core::GitDiffHunk hk;
  hk.old_start = 10;
  hk.old_count = 1;
  hk.new_start = 10;
  hk.new_count = 2;
  hk.lines = {"-int x = 1;", "+int x = 2;", "+int y = 3;"};
  bool reverted = false;
  bool opened_full = false;
  ui::DiffPeek::Actions pact;
  pact.on_revert_hunk = [&](const core::GitDiffHunk&) { reverted = true; };
  pact.on_open_full_diff = [&] { opened_full = true; };
  peek.open("a.cpp", core::Lang::Cpp, {hk}, 0, 160.0, pact);
  p.texts.clear();
  p.text_xs.clear();
  p.text_ys.clear();
  peek.draw(p, theme);
  double rev_x = 0, rev_y = 0, full_x = 0, full_y = 0;
  for (size_t i = 0; i < p.texts.size(); ++i) {
    if (p.texts[i] == "还原此块") {
      rev_x = p.text_xs[i] + 4.0;
      rev_y = p.text_ys[i] - 6.0;
    } else if (p.texts[i] == "完整对比") {
      full_x = p.text_xs[i] + 4.0;
      full_y = p.text_ys[i] - 6.0;
    }
  }
  check(rev_x > 0 && peek.mouse_down(rev_x, rev_y) && reverted && !peek.active(),
        "DiffPeek 点击“还原此块”触发局部还原并关闭");
  peek.open("a.cpp", core::Lang::Cpp, {hk}, 0, 160.0, pact);
  check(full_x > 0 && peek.mouse_down(full_x, full_y) && opened_full && !peek.active(),
        "DiffPeek 点击“完整对比”触发打开完整 DiffView");

  // 3) EditorView Git diff 提示条位置与 Cmd/Ctrl 悬停下划线
  core::Document doc;
  doc.insert(0, "void release_unused_memory() {\n  release_unused_memory();\n}\n");
  ui::EditorView view(doc, theme);
  view.set_metrics(9, 18, 20, 15);
  view.resize(800, 300);
  view.set_git_marks({{1, '+'}});
  const double bx = view.git_bar_x();
  check(bx >= 6.0 && bx + 6.0 < view.gutter_width(),
        "EditorView Git diff 提示条离开最左边缘并紧贴行号左侧");
  int hit_row = -1;
  check(view.git_mark_at(bx + 1.0, 20.0 + 10.0, hit_row) && hit_row == 1,
        "EditorView git_mark_at 准确命中 Git diff 提示条");
  view.set_hot_git_row(1);
  view.set_nav_link(5, 26);
  p.fills.clear();
  p.texts.clear();
  p.text_xs.clear();
  p.text_ys.clear();
  view.draw(p, false);
  const bool has_underline = std::any_of(p.fills.begin(), p.fills.end(), [](const ui::Rect& r) {
    return r.h > 0.8 && r.h < 2.0 && r.w > 100.0;
  });
  check(has_underline, "EditorView Cmd/Ctrl 悬停时在目标标识符下方画出下划线");

  // 4) 行尾 '{' 到第 0 列 '}' 的函数块不能从行尾 '{' 处垂直拉一条竖线穿插代码正文
  core::Document guide_doc;
  guide_doc.insert(0,
                   "void lock_root(const fs::path& root) {\n"
                   "  throw std::runtime_error(std::format(\"cannot open\"));\n"
                   "}\n");
  ui::EditorView guide_view(guide_doc, theme);
  guide_view.set_metrics(9, 18, 20, 15);
  guide_view.resize(800, 300);
  guide_view.goto_position(0, 37);  // 光标落在行尾 '{' 上
  p.fills.clear();
  guide_view.draw(p, false);
  const bool sliced_middle = std::any_of(p.fills.begin(), p.fills.end(), [&](const ui::Rect& r) {
    return r.w == 1.0 && r.h > 18.0 && r.h < 200.0 &&
           r.x > guide_view.gutter_width() + 20.0 && r.x < 600.0;
  });
  check(!sliced_middle, "EditorView 括号配对竖线不再从行尾 { 垂直贯穿代码块正文");
}

void test_empty_sidebar_retina_image_and_dropdown() {
  const ui::Theme light = ui::resolve_theme("Quanta Light");
  // 1) 空工作区侧边栏展示“打开文件夹 / 连接远端 SSH…”引导按钮而非整片空白
  ui::Sidebar sb;
  sb.set_metrics(8, 16, 20, 14);
  sb.resize({0, 30, 240, 600});
  sb.set_root("");
  bool opened_folder = false;
  bool opened_remote = false;
  sb.set_empty_actions([&] { opened_folder = true; }, [&] { opened_remote = true; });
  RecordingPainter rp;
  sb.draw(rp, light, "", "");
  double btn_x = -1, btn_y = -1;
  bool has_empty_prompt = false;
  for (size_t i = 0; i < rp.texts.size(); ++i) {
    if (rp.texts[i].find("尚未打开") != std::string::npos) has_empty_prompt = true;
    if (rp.texts[i] == "打开文件夹") {
      btn_x = rp.text_xs[i] + 4;
      btn_y = rp.text_ys[i] - 4;
    }
  }
  std::string out_path;
  check(has_empty_prompt && btn_x > 0 && sb.mouse_down(btn_x, btn_y, out_path, false, false, false) &&
            opened_folder && !opened_remote,
        "空文件夹侧边栏展示引导文案与打开文件夹主按钮");

  // 2) ContextMenu 支持分组分隔线与右对齐快捷键提示，并带多层底部投影
  ui::ContextMenu cm;
  cm.place({0, 0, 800, 600});
  cm.open(40, 40, {
                      {"新建文件", [] {}},
                      {"", nullptr, true},
                      {"重命名", [] {}, false, "F2"},
                  });
  RecordingPainter mp;
  cm.draw(mp, light);
  const bool has_shortcut =
      std::find(mp.texts.begin(), mp.texts.end(), "F2") != mp.texts.end();
  const bool has_multi_shadow = mp.fills.size() >= 6;
  check(has_shortcut && has_multi_shadow && has_empty_prompt && opened_folder && !opened_remote,
        "空侧边栏与 ContextMenu 基础回归");
}

}  // namespace

void test_md_preview_rich_render() {
  struct StyledRec : public RecordingPainter {
    struct StyledText {
      std::string text;
      bool bold = false;
      bool italic = false;
    };
    std::vector<StyledText> styled;
    void text_styled(double x, double y, std::string_view value, ui::Color c, bool bold,
                     bool italic) override {
      styled.push_back({std::string(value), bold, italic});
      text(x, y, value, c);
    }
  };
  ui::MdPreview md;
  md.set_metrics(8, 16, 20, 15);
  md.resize({0, 0, 800, 600});
  md.set_title("README.md");
  md.set_text("# Heading One\n\n"
              "Normal **bold** *italic* ~~gone~~ `code` [link](https://example.com) ![diagram](img.png)\n\n"
              "- item one\n"
              "- [x] done task\n"
              "- [ ] todo task\n\n"
              "1. first\n"
              "2. second\n\n"
              "> quoted text\n\n"
              "```cpp\n"
              "int x = 1;\n"
              "```\n\n"
              "| Name | Value |\n"
              "| :--- | ---: |\n"
              "| alpha | 1 |\n"
              "| beta | 2 |\n\n"
              "\n"
              "row 1\n\nrow 2\n\nrow 3\n\nrow 4\n\nrow 5\n\n"
              "row 6\n\nrow 7\n\nrow 8\n\nrow 9\n\nrow 10\n\n"
              "row 11\n\nrow 12\n\nrow 13\n\nrow 14\n\nrow 15\n\n"
              "row 16\n\nrow 17\n\nrow 18\n\nrow 19\n\nrow 20\n\n"
              "END_MARKER\n");
  md.show();
  const ui::Theme light = ui::resolve_theme("Quanta Light");
  StyledRec painter;
  md.draw(painter, light);
  const auto has = [&](const std::string& needle) {
    return std::any_of(painter.texts.begin(), painter.texts.end(), [&](const std::string& t) {
      return t.find(needle) != std::string::npos;
    });
  };
  check(has("Heading One") && has("Normal ") && has("bold") && has("italic") && has("gone") &&
            has("code") && has("link") && has("diagram"),
        "Markdown 预览渲染标题与粗体/斜体/删除线/行内代码/链接/图片 alt");
  check(has("item one") && has("done task") && has("todo task") && has("first") && has("second"),
        "Markdown 预览渲染有序/无序/任务列表文本");
  check(has("quoted text") && has("int x = 1;") && has("Name") && has("Value") &&
            has("alpha") && has("beta"),
        "Markdown 预览渲染引用、代码块与表格");
  bool thick_scrollbar = false;
  for (size_t i = 0; i < painter.fills.size(); ++i) {
    const auto& f = painter.fills[i];
    if (std::abs(f.w - 6.0) < 0.2 && f.h >= 10.0) thick_scrollbar = true;
  }
  check(thick_scrollbar, "Markdown 预览滚动条使用与编辑器一致的 6px 宽度");
  bool bold_heading = false, bold_inline = false, italic_inline = false;
  for (const auto& st : painter.styled) {
    if (st.text == "Heading One" && st.bold) bold_heading = true;
    if (st.text == "bold" && st.bold) bold_inline = true;
    if (st.text == "italic" && st.italic) italic_inline = true;
  }
  check(bold_heading && bold_inline && italic_inline,
        "Markdown 预览标题/粗体/斜体使用对应文本样式");
  int task_boxes = 0;
  for (const auto& f : painter.frames)
    if (std::abs(f.w - 12.0) < 0.5 && std::abs(f.h - 12.0) < 0.5) ++task_boxes;
  check(task_boxes >= 2, "Markdown 预览绘制任务列表复选框");
  double quote_bar = 0;
  for (const auto& f : painter.fills)
    if (std::abs(f.w - 3.0) < 0.2 && f.h > 10.0) quote_bar = f.h;
  check(quote_bar > 10.0, "Markdown 预览绘制引用左侧竖线");
  const double quoted_y_before = [&] {
    for (size_t i = 0; i < painter.texts.size(); ++i)
      if (painter.texts[i] == "quoted text") return painter.text_ys[i];
    return -1.0;
  }();
  md.scroll(40);
  StyledRec painter2;
  md.draw(painter2, light);
  double quoted_y_after = -1.0;
  for (size_t i = 0; i < painter2.texts.size(); ++i)
    if (painter2.texts[i] == "quoted text") quoted_y_after = painter2.text_ys[i];
  check(quoted_y_before > 0 && quoted_y_after > 0 && quoted_y_after < quoted_y_before,
        "Markdown 预览支持滚动后重绘");
}

int main() {
  test_initial_selection_skips_separator();
  test_keyboard_navigation_wraps_and_skips();
  test_separator_mouse_click_is_inert();
  test_hover_separator_cannot_submit();
  test_small_menu_scroll_and_selection();
  test_menu_bar_navigation_and_scrolling();
  test_menu_bar_headers_and_palette_only();
  test_prompt_utf8_backspace();
  test_prompt_cursor_and_delete();
  test_prompt_selection_and_hit_testing();
  test_prompt_draw_keeps_caret_visible();
  test_prompt_mouse_position_and_drag();
  test_prompt_clipboard_shortcuts();
  test_file_dialog_navigation_and_cancel();
  test_file_dialog_utf8_editing();
  test_file_dialog_caret_visible();
  test_file_dialog_mouse_selection();
  test_file_dialog_clipboard();
  test_picker_wheel_selection();
  test_picker_utf8_editing();
  test_picker_clipboard_shortcuts();
  test_find_bar_utf8_editing();
  test_find_bar_clipboard_shortcuts();
  test_picker_find_caret_draw();
  test_find_bar_preserve_case_toggle();
  test_picker_find_long_query();
  test_picker_find_mouse_selection();
  test_problems_filter_and_scroll_stability();
  test_problems_selection_and_list_key();
  test_search_view_editing();
  test_editor_unicode_word_selection();
  test_editor_word_delete_cjk();
  test_block_selection_cjk_visual_columns();
  test_settings_editor_display_toggles();
  test_image_browser_gallery();
  test_lsp_folding_ranges_override_indent();
  test_incremental_highlight_matches_full();
  test_zero_length_first_match_still_highlights();
  test_editor_bom_status();
  test_editor_emoji_cursor_graphemes();
  test_editor_vertical_utf8_boundary();
  test_editor_tab_width();
  test_editor_newline_indent_width();
  test_editor_line_end_cursors();
  test_editor_overlapping_selections();
  test_editor_single_selection_undo();
  test_editor_unicode_next_occurrence();
  test_editor_external_history_isolation();
  test_editor_view_history_scroll_and_limit();
  test_editor_horizontal_scroll();
  test_editor_inline_values_on_long_lines();
  test_editor_long_line_draw_limit();
  test_match_result_limit();
  test_editor_highlight_version_cache();
  test_terminal_trim_preserves_view_state();
  test_terminal_inline_image_adaptive();
  test_terminal_utf8_selection();
  test_terminal_wide_cursor_controls();
  test_terminal_search_cache_updates();
  test_terminal_total_buffer_limit();
  test_terminal_long_line_limit();
  test_terminal_split_ansi_sequences();
  test_terminal_search_utf8_and_empty_query();
  test_terminal_search_reverse();
  test_terminal_search_editing();
  test_terminal_search_mouse_and_scroll();
  test_sidebar_reload_selection();
  test_sidebar_filter_selection();
  test_sidebar_collapse_and_root_selection();
  test_sidebar_keyboard_paging();
  test_sidebar_hierarchy_keys();
  test_sidebar_unicode_typeahead();
  test_editor_ime_preedit();
  test_diff_view_clip_and_scroll();
  test_editor_precise_fractional_scroll();
  test_editor_minimap_long_file_scroll();
  test_scroll_model_and_panel_smooth_scroll();
  test_spyder_default_theme();
  test_output_panel_selection();
  test_terminal_powerline_and_shade_colors();
  test_picker_and_find_high_dpi();
  test_picker_scroll_not_hijacked_by_mouse_move();
  test_git_log_and_scm_views();
  test_md_preview_rich_render();
  test_editor_sticky_scroll_and_gutter();
  test_prompt_auth_mode();
  test_file_dialog_mock_vfs();
  test_remote_panel_interactions();
  test_ref_popup_diff_peek_and_gutter();
  test_empty_sidebar_retina_image_and_dropdown();
  {
    ui::Settings py_set;
    py_set.set_python_lsp("ty");
    py_set.set_python_lsp_command("my-py-lsp --stdio");
    py_set.set_python_jedi_assist(false);
    const core::Json saved = py_set.save();
    ui::Settings loaded;
    loaded.load(saved);
    check(loaded.python_lsp() == "ty" && loaded.python_lsp_command() == "my-py-lsp --stdio" &&
              !loaded.python_jedi_assist(),
          "Settings 持久化 Python LSP 后端 / 自定义命令 / Jedi 辅助开关");
    loaded.open();
    RecordingPainter sp;
    ui::Theme st;
    loaded.draw(sp, st, 900, 2400);
    auto has_text = [&](std::string_view needle) {
      return std::any_of(sp.texts.begin(), sp.texts.end(),
                         [&](const std::string& tx) {
                           return tx.find(needle) != std::string::npos;
                         });
    };
    check(has_text("Python 语言服务") && has_text("ty (Rust)") && has_text("ruff (Rust)") &&
              has_text("basedpyright") && has_text("重启 LSP"),
          "Settings 渲染专属 Python 语言服务配置面板与重启按钮");
  }
  std::printf("\n%s (%d failed)\n", g_failed == 0 ? "ALL PASS" : "FAILURES", g_failed);
  return g_failed == 0 ? 0 : 1;
}
