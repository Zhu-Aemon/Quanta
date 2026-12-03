# AGENTS.md — Quanta 工程约定

> 给接手这个仓库的贡献者和 AI 助手。读完这一页就能开工，不需要先读 2 万行代码。
> 用户级通用准则（回答格式、语言、提交习惯）在 `~/.agents/AGENTS.md`，这里只写 **Quanta 特有**的东西。

---

## 1. 项目定位（决定取舍）

- **是什么**：C++20 写的原生代码编辑器。界面全部自绘（Cairo + X11），不引 Qt / GTK / wxWidgets / Electron。
- **给谁用**：写 C++ 和 Python 的人，尤其是量化研究：改代码 → 编译 → 下断点 → 跑一遍 → 进 IPython 试因子。
- **做多深**：C++ / Python 要做到「完整闭环」（LSP + DAP + 终端 + REPL）；JSON / Markdown / HTML / CSS 只要
  能看清、有高亮、有基本提示，**不需要**运行能力、不需要智能补全。
- **不做什么**：插件系统、扩展市场、远程开发。先把内置体验做扎实。

**性能基线**：冷启动 < 150 ms，空闲内存 < 40 MB，10 万行文件滚动不掉帧。任何改动破坏这三条都要重新考虑。

## 2. 目录与分层铁律

```
src/core/       纯逻辑（文档模型、高亮、LSP/DAP 客户端协议、JSON、文件树）
src/ui/         自绘控件（只依赖 ui::Painter 抽象）
src/platform/   唯一碰 OS API 的地方：x11/ 窗口与事件、posix/ 进程与管道
```

- `core` **不许** include `ui` 或 `platform`。
- `ui` **不许** include `platform`，也不许直接调 X11 / POSIX（需要就抽象进 `Painter` / 平台回调）。
- 新增平台 = 新写一个 `platform/<os>/`，实现与 `platform/x11/main_x11.cpp` 相同的入口约定。

违反分层的代码一律不合并，哪怕能跑。

## 3. 构建与运行

```bash
cmake -B build -S .              # 首次或改了 CMakeLists.txt
cmake --build build -j"$(nproc)" # 增量 2–4 秒；CMakeLists.txt 是**显式源文件列表**，新增文件必须登记
./build/quanta                   # 打开上次的工作区
./build/quanta 文件路径           # 直接打开
./build/quanta --theme Monokai   # 指定主题
```

依赖：`libcairo2-dev libx11-dev libjpeg-dev libwebp-dev cmake g++`（g++ ≥ 13）。
可选运行时：`clangd`、`pylsp`、`debugpy`、`ipython3`、`gdb ≥ 10`、`git`。

## 4. 怎么验证界面（没有显示器也能验）

**没有肉眼可看图时，用数值比对，不要凭感觉说「应该没问题」。**

```bash
# 1) 无头渲染一帧
Xvfb :3 -screen 0 1400x900x24 &
DISPLAY=:3 ./build/quanta --png /tmp/frame.png path/to/file

# 2) 交互态截图（真跑起来点一下）
export DISPLAY=:3
setsid ./build/quanta build/t/case/w.cpp >/tmp/q.log 2>&1 &
sleep 12
wid=$(xdotool search --name quanta | tail -1)
xdotool windowfocus $wid; xdotool mousemove --window $wid 600 300 click 1
xwd -id $wid -out /tmp/x.xwd && ffmpeg -y -i /tmp/x.xwd /tmp/x.png
```

```python
# 3) 像素级断言（PIL + numpy）
from PIL import Image; import numpy as np
a = np.array(Image.open('/tmp/x.png').convert('RGB')).astype(int)
print('背景色', a[600, 900].tolist())                      # 主题是否生效
print('文字像素', int((a.sum(axis=2) > 330).sum()))         # 只对深色主题有意义
def cnt(rgb, tol=26):
    return int(((abs(a[:,:,0]-rgb[0])<tol) & (abs(a[:,:,1]-rgb[1])<tol) & (abs(a[:,:,2]-rgb[2])<tol)).sum())
print('关键字色', cnt((249,38,114)))                        # Monokai 关键字
```

- 菜单栏点击中心 y=18：文件 ≈(35,18)、编辑 ≈(95,18)、视图 ≈(275,18)、运行 ≈(335,18)。
- 渲染崩溃先看 `build/*.log` 和 `~/.config/quanta/`；`XDG_CONFIG_HOME` 可指向临时目录避免污染真实配置。

## 5. 扩展点（都设计成「加文件 + 登记一行」）

### 5.1 加一门语言

1. `src/core/languages/builtin.h` 声明 `const LanguageDef& xxx_language();`
2. 新建 `src/core/languages/xxx.cpp`：填 `id / name / extensions / filenames / keywords / types`；
3. `src/core/languages/languages.cpp` 的 `all_languages()` 加一行；
4. `CMakeLists.txt` 源文件列表加一行。

同族（代码型：字符串/注释/关键字）语言**不用碰** `highlight.cpp`。只有全新语法族（像 HTML 那种标记语言）
才需要在 `highlight.cpp` 的 `Scanner::run()` 加分支。

### 5.2 加一套主题

1. `src/ui/themes/builtin.h` 声明工厂；
2. 新建 `src/ui/themes/xxx.cpp`，照着 `monokai.cpp` 填 20 来个颜色；
3. `src/ui/themes/themes.cpp` 的表里加一行；
4. `CMakeLists.txt` 加一行。

主题通过 `ui::resolve_theme(name)` 取；`settings.json` 里存的就是名字，改名会让老配置回落到默认。

### 5.3 加可绑定的命令 / 快捷键

1. `Workspace::init_commands()` 里注册 `{"命名空间.动作", [this]{ ... }}`（命名空间用 `file./edit./view./help.`）；
2. 用户即可在 `~/.config/quanta/keybindings.json` 里绑 `"命名空间.动作": "ctrl+alt+x"`。

**不要**在 `key()` 的巨长 if 链里加新的硬编码快捷键去抢用户的键位：内置快捷键先匹配，
`dispatch_keymap()` 在 `key()` 最前面拦截用户配置。新增内置快捷键照旧写 if 分支即可。

### 5.4 加文件图标

`src/ui/file_icons.h` 的 `kByName` / `kByExt` 表加一行：`{"扩展名", {"\uf750", 0xDEA584}}`。
字形来自 `assets/fonts/QuantaIcons.ttf`（Bootstrap Icons 1.13.1 子集，MIT，许可在 `assets/fonts/LICENSE`），
码点查 <https://icons.getbootstrap.com>。要加新图标先改字体再改表，不引入位图资源。
`Painter::text()` 遇到私有区码点（U+E000–U+F8FF）自动切图标字体；需要比正文更大的尺寸时用 `Painter::icon()`。

## 6. 代码风格

- **注释写「为什么」，不写「是什么」**；中文注释，术语保留英文（`// gdb 的 DAP 在 configurationDone 之后才 exec`）。
- 命名：类型 `UpperCamelCase`，函数/变量 `snake_case`，成员变量尾随 `_`，常量 `kFoo`。
- 行宽 ≤ 100；`include` 顺序：自身头文件 → 本项目 → 第三方 → 标准库。
- 不做「顺手美化」：只改与任务相关的行，不重排 include、不改相邻函数格式。
- 失败要响：读不到配置 / 解析失败用 `fprintf(stderr, ...)` 说清楚，**不要**静默吞掉（LSP 协议层容错除外）。
- 绘制代码里不要每帧分配大对象；`Painter` 的 `text()` 每帧可能调用上千次。

## 7. 界面布局要点（踩过的坑）

- 窗口默认 1280×860；`kMenuH=30`、`kTabH=34`、`editor_top_=86`、`kActivityW=48`、`kBottomTabH=34`、状态栏 26。
- `MenuBar::draw` 的弹层当前**不做垂直钳制**：860 px 高下菜单最多约 32 项，再加会画出屏幕。加菜单项前先数。
- 命令面板 / Picker / 右键菜单是三套不同控件，别混用：`Picker` 带过滤输入，`ContextMenu` 只有条目。
- 快捷键分发顺序：用户 keymap → 输入焦点控件（查找框/终端/编辑器）→ 全局 if 链。改这里容易导致输入法吞字。

## 8. 提交规范

- 提交信息用中文，一句话说清「改了什么 + 为什么 + 怎么验证」。
- 一个提交一个逻辑变更；格式化、重排、重命名分开提交。
- 提交前 `git status` / `git diff --stat` 逐个看，`build/`、`*.log`、临时截图不进仓库。
- 改完跑一次 `cmake --build build -j"$(nproc)"`，确认 `[100%] Built target quanta`。

## 9. 当前已知限制

- 只有 X11 平台层；Windows 未实现。
- 编辑器分组不支持拖拽重排，没有并排比较视图。
- IPython 输出里的 `In [n]:` 提示符未着色。
- 没有「转到声明 / 类型定义 / 实现」。
- 菜单弹层无垂直钳制（见 §7）。
- 插件机制刻意未做。

## 10. 汇报格式

完成一轮改动后按三行汇报：`改动：` / `验证：` / `待确认：`。没验证过的不要写「应该没问题」，
直接写「未验证 + 原因」。
