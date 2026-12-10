<div align="center">

<img src="assets/logo-256.png" width="112" alt="Quanta logo">

# Quanta

**极简、原生、高性能的跨平台代码编辑器**<br>
为 C++ / Python / 量化研究打造 · Linux / Windows / macOS · 界面全自绘（Cairo）· 不依赖任何 UI 框架

[![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus)](https://en.cppreference.com/w/cpp/20)
[![CMake](https://img.shields.io/badge/build-CMake-064F8C?logo=cmake)](https://cmake.org)
[![License: MIT](https://img.shields.io/badge/license-MIT-yellow.svg)](LICENSE)
[![build](https://github.com/kangseung/Quanta/actions/workflows/build.yml/badge.svg)](https://github.com/kangseung/Quanta/actions/workflows/build.yml)
[![Lines](https://img.shields.io/badge/source-30k%20lines%20C%2B%2B-informational)](#架构)
[![Platform](https://img.shields.io/badge/platform-Linux%20%7C%20Windows%20%7C%20macOS-4B5563)](#快速开始)

</div>

---

## 为什么是 Quanta

- **VS Code 太重**：Electron 启动几百毫秒起步，常驻几百 MB；写一个 `.cpp` 用不上整套 Web 技术栈。
- **Notepad++ 太弱**：没有语言服务器、没有调试器、没有终端，做不了 C++ / Python 的完整闭环。
- **Quanta 的选择**：C++20 + Cairo 自绘全部界面，进程即窗口 —— 实测 30 ms 内出窗口、常驻内存约 17 MB、单线程；
  但把编辑、补全、跳转、调试、终端、Git、IPython 这些真正每天要用的东西做全。

面向的场景很具体：**看代码、改代码、编译、下断点、跑一遍**。JSON / Markdown / HTML 这类文件只要求
看得清、有高亮、有基本语法提示，不需要运行能力。

## 名字怎么来的

**Quanta = quant + nota。**

- `nota` 是拉丁语「记录、标记、记事本」，最早的项目代号就是 **Nota**；
- 这个编辑器服务的场景是**量化（quant）**研究工作流：看代码、改代码、编译、下断点、跑一遍、试因子；
- 两个词拼起来就是 **Quanta**。它在物理学里又是 `quantum` 的复数——「一份一份的最小单位」，
  也正好对应这个项目的取舍：不堆功能，只把每天要用的那几件事做成最小、最利落的一份。

## 特性

### 编辑

- 多标签页、上下 / 左右分屏、标签拖拽、会话恢复（重开即回到上次的光标位置）
- 语法高亮：C / C++ / Python / JavaScript / TypeScript / JSON / HTML / XML / CSS / Markdown / Shell / CMake
- 括号匹配与彩虹括号、代码折叠、缩进参考线、空白字符显示、自动换行
- 多光标（`Ctrl+D` 选择所有出现、上下加光标）、列选区、矩形粘贴
- 查找替换（正则 / 全词 / 大小写 / 保留大小写）、项目内搜索替换（侧栏带包含 / 排除文件过滤，叠加 `search.exclude` 规则）、快速打开（`Ctrl+P`）
- 行操作：删除 / 上下移动 / 复制、排序、大小写转换、注释切换（行 / 块）、修剪尾随空白
- 撤销重做、光标历史前进后退、自动保存、文件历史、与磁盘比较（内置 diff 视图）
- Emmet 展开、代码片段、Markdown 预览

### 语言智能（LSP）

- 接入 `clangd`（C/C++）与 `pylsp`（Python）：补全、悬停文档、定义 / 声明 / 类型定义 / 实现跳转、重命名符号、代码操作、诊断
- 调用层级（`Shift+Alt+H`）：查一个函数被谁调用、又调用了谁，选中直接跳到调用点
- 类型层级（`Shift+Alt+T`）：查一个类型继承了谁、又被谁继承，选中跳到类型定义
- 诊断汇总进「问题」面板，`F8` / `Shift+F8` 在问题间跳转；大纲视图（`Ctrl+Shift+O`）按符号导航
- 面包屑、语义高亮、内联错误波浪线

### 调试与运行（DAP）

- Python：`debugpy`；C/C++：`gdb --interpreter=dap`
- 断点（`F9`）、单步（`F10` / `F11`）、继续（`F5`）、监视表达式、调用栈、变量树、调试控制台
- 编译当前文件（一键调 `g++`）、运行当前文件、运行任务、端口面板
- 项目构建：`F7` 按工作区的 `CMakeLists.txt` / `Makefile` 构建整个工程（`Ctrl+F7` 清理重建），
  编译错误直接进问题面板；`Alt+O` 在同名头文件/源文件之间切换
- **Python 交互（REPL）** 与 **发送到 IPython**：选中代码直接进 IPython，适合边看行情边试因子

### 工作区

- 文件树：新建 / 重命名 / 删除 / 复制粘贴 / 在文件树中定位，90+ 扩展名与 26 个特殊文件名都有图标
- 内置终端（[libghostty-vt](https://ghostty.org/) 内核）：多标签、拆分、终止；备用屏（`vim` / `btop` / `htop` / `ipython` 正常）、
  24-bit TrueColor、`OSC 0/2` 标题、`OSC 7` 目录继承、`OSC 52` 剪贴板、括号粘贴、终端内搜索、
  `Ctrl+Click` 跳 `file:line:col`、DEC 2026 同步锁帧 + 脏行增量重绘；输出面板分类（编译 / 调试 / 任务 / Git）
- Git：状态、暂存、提交、分支切换、拉取 / 推送 / 同步、逐行 blame
- 全局记忆：记住上次打开的工作区、最近工作区（≤10）、最近文件（≤20）

### 外观

- 5 套内置主题：**Quanta Light**（默认）/ Quanta Dark / Monokai / Solarized Light / Solarized Dark
- 主题、语言、快捷键全部是可扩展的独立模块（见下文）
- 禅模式、可隐藏活动栏 / 状态栏 / 侧边栏 / 面板，面板可停靠右侧
- 亚行平滑滚动与保留帧脏区重绘（X11 走客户端光栅缓冲 + `XPutImage`，macOS 走 4 槽 IOSurface 零拷贝）
- 设置页与差异视图都是顶栏一等标签页（可分屏、`Esc` / `×` 关闭，`Alt+Z` 统一 Word Wrap）
- 代码区、终端、差异视图用 JetBrainsMono Nerd Font Mono（中英文混排自动切换 CJK 字体），菜单/侧栏/设置页等界面文字用随仓库带的 Allo 比例字体（© Josh Puckett，基于 Inter），
  界面图标用自带的 Bootstrap Icons 子集字体

<div align="center">
  <img src="assets/screenshot-light.png" width="880" alt="Quanta 亮色主题">
  <br>
  <sub>Quanta Light（默认）</sub>
  <br><br>
  <img src="assets/screenshot-dark.png" width="880" alt="Quanta Monokai 主题">
  <br>
  <sub>Monokai</sub>
</div>

## 快速开始

### 依赖

| 类型 | 需要 |
| --- | --- |
| 编译 | `g++` 13+ / MSVC 或 MSYS2 ucrt64 / Apple clang（C++20）、`cmake` 3.20+、`pkg-config` |
| 前端 | **`libghostty-vt` 1.0+**（终端内核，必需）、`libcairo`、`libjpeg`、`libwebp` |
| Linux | `libX11`、`libXext`（窗口缩放的同步协议）、`libglib2.0`（文件选择器的 portal） |
| Windows | MSYS2 `ucrt64` 工具链 + Win32 / ConPTY（系统自带） |
| macOS | Cocoa / QuartzCore / IOSurface / Carbon（系统自带），`.app` 由 `tools/package_macos_app.sh` 打包 |
| 可选 | `clangd`、`pylsp`、`debugpy`、`ipython3`、`gdb` 10+、`git`、`xdg-desktop-portal`（或 `zenity` / `kdialog`）——打开文件、保存、选文件夹用系统选择器 |

### 安装 libghostty-vt（三端都要）

终端内核来自 [libghostty-vt](https://ghostty.org/)，是个 Zig 库；官方发布预编译源码包，编一次装到
`~/.local` 或 `/usr/local` 即可（CI 也走同一套脚本）：

```bash
# 需要 Zig 0.17.x
curl -sSL -o /tmp/zig.tar.xz https://ziglang.org/download/0.17.1/zig-x86_64-linux-0.17.1.tar.xz
tar -xf /tmp/zig.tar.xz -C /tmp && export PATH="/tmp/zig-x86_64-linux-0.17.1:$PATH"

curl -sSL -o /tmp/vt.tar.gz      https://release.files.ghostty.org/libghostty-vt/1.0.2/libghostty-vt-1.0.2.tar.gz
curl -sSL -o /tmp/vt-deps.tar.gz https://release.files.ghostty.org/libghostty-vt/1.0.2/libghostty-vt-1.0.2-deps.tar.gz
mkdir -p /tmp/vt-build && tar -xf /tmp/vt.tar.gz -C /tmp/vt-build
tar -xf /tmp/vt-deps.tar.gz -C /tmp/vt-build/libghostty-vt-1.0.2
cd /tmp/vt-build/libghostty-vt-1.0.2
zig build --prefix "$HOME/.local" \
  --system /tmp/vt-build/libghostty-vt-1.0.2/libghostty-vt-1.0.2-deps \
  -Doptimize=ReleaseFast -Dcpu=baseline
```

Windows 用官方 `libghostty-vt-1.0.2-x86_64-windows-gnu.zip` 解到 MSYS2 的 `ucrt64` 前缀；
macOS 用 `...-aarch64-macos.tar.gz`（或 Intel 包）。CMake 会自动在 `$HOME/.local`、`/usr/local` 里找，
也可以用 `-DCMAKE_PREFIX_PATH=<含 lib/cmake/ghostty-vt 的目录>` 指定。

### Linux（X11 + Cairo）

```bash
sudo apt install build-essential cmake pkg-config libcairo2-dev libx11-dev libxext-dev \
                 libglib2.0-dev libjpeg-dev libwebp-dev
# 可选：语言服务器与调试适配器
sudo apt install clangd python3-pylsp gdb && pip install debugpy ipython

cmake -B build -S . && cmake --build build -j"$(nproc)"
./build/quanta                # 打开上次的工作区
./build/quanta path/to/file   # 直接打开文件
```

### Windows（Win32 + ConPTY）

在 MSYS2 `ucrt64` 环境里（推荐 `-G Ninja`）：

```bash
pacman -S --needed mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,cairo,libwebp,libjpeg-turbo}
cmake -B build -S . -G Ninja && cmake --build build
./build/quanta.exe path\\to\\file.cpp
```

发布包是一个 zip：`quanta.exe` + `assets/` + 需要的运行库 DLL，解压双击即可。

### macOS（Cocoa + IOSurface）

```bash
brew install cmake cairo libwebp jpeg-turbo
cmake -B build -S . && cmake --build build
cmake --build build --target quanta_app   # 生成 Quanta.app 并签名
open build/Quanta.app
```

常用参数：

```bash
./build/quanta --theme Monokai file.cpp   # 指定主题启动
./build/quanta --png out.png file.cpp     # 无头渲染一帧到 PNG（截图 / 回归对比用）
```

## 快捷键

> 完整列表见「帮助 → 快捷键表」（`Ctrl+K Ctrl+S`）。下列是每天用得最多的。

| 操作 | 快捷键 | 操作 | 快捷键 |
| --- | --- | --- | --- |
| 快速打开文件 | `Ctrl+P` | 命令面板 | `Ctrl+Shift+P` |
| 打开文件夹 | `Ctrl+K Ctrl+O` | 转到行 | `Ctrl+G` |
| 保存 / 全部保存 | `Ctrl+S` / `Ctrl+K S` | 关闭标签 | `Ctrl+W` |
| 查找 / 替换 | `Ctrl+F` / `Ctrl+H` | 项目内搜索 | `Ctrl+Shift+F` |
| 转到定义 / 实现 | `F12` / `Ctrl+F12` | 重命名符号 | `F2` |
| 切换行注释 | `Ctrl+/` | 格式化 | `Ctrl+Shift+I` |
| 选择所有出现 | `Ctrl+D` | 添加下/上光标 | `Ctrl+Shift+↓` / `Ctrl+Shift+↑` |
| 开始调试 / 继续 | `F5` | 切换断点 | `F9` |
| 单步跳过 / 进入 | `F10` / `F11` | 下一个问题 | `F8` |
| 放大 / 缩小字号 | `Ctrl+=` / `Ctrl+-` | 禅模式 | `Ctrl+K Z` |

## 配置

所有配置都在工作区内的 `.quanta/` 目录，随项目走、可进版本库：

| 文件 | 作用 |
| --- | --- |
| `<工作区>/.quanta/settings.json` | 当前工作区的编辑器设置（保存时自动写回） |
| `<工作区>/.quanta/` | 会话、搜索历史等运行期状态 |
| `~/.config/quanta/state.json` | 跨工作区记忆：上次工作区、最近工作区、最近文件 |
| `~/.config/quanta/keybindings.json` | 自定义快捷键（全局，不在项目里） |

`settings.json` 的键：

```json
{
  "theme": "Quanta Light",
  "line_numbers": true,
  "indent": 4,
  "font_size": 15,
  "word_wrap": false,
  "auto_save": false,
  "sidebar_width": 240
}
```

### 搜索过滤与保留大小写

项目搜索会读工作区里的 `.vscode/settings.json`（和 VS Code 共用同一份规则）：

```json
{
  "search.exclude": { "**/build": true, "**/dist": true, "*.log": true },
  "files.exclude": { ".quanta": true }
}
```

`**` 跨目录、`*` 段内任意字符、`?` 段内单字符；不含 `/` 的模式按文件名匹配（`build` 会命中
任意层的 build）；末尾 `/` 只排除目录；`!` 前缀可以把更窄的路径重新包含。

搜索侧栏固定显示 **包含 / 排除** 两个过滤框（VS Code 的 files to include / exclude），逗号或空格
分隔多条 glob，例如包含 `*.cpp, src/`、排除 `build, *.min.js`；排除框会叠加在上面的
`search.exclude` 之上而不是替换它。四个选项按钮 `Aa / ab / .* / AB` 鼠标悬停有文字说明：
默认不区分大小写（和 VS Code、和查找栏一致），点亮 `Aa` 才区分；快捷键 `Alt+C / Alt+W / Alt+R / Alt+P`。

替换保留大小写：查找栏第二行的 **AB** 按钮或 `Alt+P`（全大写命中替换成全大写，首字母大写的
命中把替换串首字母大写）；「在文件中替换」用菜单 **编辑 → 全局替换保留大小写（开关）** 或
命令面板同名命令，状态会通过状态提示确认。

## 主题

内置：`Quanta Light`（默认）、`Quanta Dark`、`Monokai`、`Solarized Light`、`Solarized Dark`。
切换方式：命令面板搜 `主题`，或状态栏 / 视图菜单里的主题选择器。

### 加一套主题

1. 在 `src/ui/themes/builtin.h` 声明工厂：`const Theme& my_theme();`
2. 新建 `src/ui/themes/my_theme.cpp`，照抄一个现有主题改颜色；
3. 在 `src/ui/themes/themes.cpp` 的表里加一行 `{"My Theme", &my_theme}`；
4. 把源文件加进 `CMakeLists.txt`。

不需要改任何 UI 代码。

## 语言支持

内置：C / C++、Python、JavaScript / TypeScript、JSON、HTML / XML / SVG、CSS / SCSS / LESS、Markdown、Shell、CMake（`CMakeLists.txt` / `*.cmake`，命令与常用变量有内置补全，不需要语言服务器）。
状态栏点语言名可临时切换高亮（不改文件），保存前不影响磁盘内容。

### 加一门语言

1. `src/core/languages/builtin.h` 声明工厂；
2. 新建 `src/core/languages/my_lang.cpp`，填扩展名、关键字、类型词表；
3. 在 `src/core/languages/languages.cpp` 的 `all_languages()` 里登记一行；
4. 源文件加进 `CMakeLists.txt`。

同族（代码型）语言不用动扫描器；只有全新的语法族才需要在 `highlight.cpp` 加扫描分支。

## 自定义快捷键

`~/.config/quanta/keybindings.json`：

```json
{
  "bindings": {
    "file.save": "ctrl+s",
    "view.theme": "ctrl+alt+m",
    "help.shortcuts": "ctrl+alt+k"
  }
}
```

键位写法：修饰键顺序 `ctrl+alt+shift+主键`，主键小写（`a`…`z`、`0`…`9`、`f1`…`f12`、
`escape`、`enter`、`tab`、`backspace`、`delete`、`left`…`down`、`home`、`end`、`pageup`、`pagedown`）。
**只有你写了的键位才覆盖内置快捷键**，写错了或删掉即恢复默认，不会把自己锁死在外面。

可绑定的命令：

| 命令 id | 动作 | 命令 id | 动作 |
| --- | --- | --- | --- |
| `file.new` | 新建文件 | `edit.find` | 查找 |
| `file.save` | 保存 | `edit.replace` | 替换 |
| `file.saveAll` | 全部保存 | `edit.format` | 格式化 |
| `file.close` | 关闭标签 | `edit.toggleComment` | 切换行注释 |
| `view.commandPalette` | 命令面板 | `view.theme` | 主题选择器 |
| `view.sidebar` | 侧边栏开关 | `view.panel` | 面板开关 |
| `view.zoomIn` / `view.zoomOut` / `view.zoomReset` | 字号 | `help.shortcuts` | 快捷键表 |

「键盘快捷方式」面板（`Ctrl+K Ctrl+S`）会把自定义项排在菜单快捷键前面。

## 架构

```
src/
├── core/               纯逻辑，不碰系统 API（可单测）
│   ├── document.*        文档模型、编辑操作、撤销栈
│   ├── highlight.*       语法高亮扫描器（按语言族分支）
│   ├── languages/        每门语言一个文件 + 注册表  ← 扩展点
│   ├── lsp_client.*      LSP 客户端（JSON-RPC over stdio）
│   └── dap_client.*      DAP 调试客户端
├── ui/                 自绘控件，只依赖 Painter 抽象
│   ├── painter.h         最小绘图接口（save/clip/fill/frame/text/image）
│   ├── editor_view.*     编辑器视图：绘制、光标、选区、折叠、多光标
│   ├── workspace.*       窗口骨架：菜单、标签、分屏、侧栏、面板、命令与快捷键
│   ├── themes/           每套主题一个文件 + 注册表  ← 扩展点
│   ├── keymap.*          自定义快捷键（keybindings.json）  ← 扩展点
│   └── file_icons.h      Bootstrap Icons 文件图标表  ← 扩展点
└── platform/           唯一碰系统 API 的层
    ├── app_host.*       三端共享的宿主（进程 / LSP / DAP / PTY / 目录监听 / 命令行）
    ├── x11/              X11 窗口、事件循环、剪贴板、无头 PNG 渲染
    ├── win32/           Win32 窗口、ConPTY、原生对话框、job object
    ├── macos/           Cocoa 窗口、IOSurface 呈现、原生菜单与选择器
    └── posix/           进程、管道、信号、inotify、POSIX PTY
```

分层规则只有一条：**`core` 不 include `ui`，`ui` 不 include `platform`，只有 `platform` 碰系统 API。**
换一个窗口系统只要新写一份 `platform/<os>/` 并注入回调，`core` / `ui` 一行不用改。

## 开发

```bash
cmake -B build -S .
cmake --build build -j"$(nproc)"        # 增量编译 2–4 秒
```

无头验证（没有显示器时也能跑，用数值比对代替肉眼看图）：

```bash
Xvfb :3 -screen 0 1400x900x24 &
DISPLAY=:3 ./build/quanta --png /tmp/frame.png path/to/file
```

回归测试（可选目标，不打包进发布件）：

```bash
cmake -B build -S . -DQUANTA_BUILD_TESTS=ON
cmake --build build -j"$(nproc)"
./build/quanta_core_test        # 文档模型、JSON、LSP/DAP 协议
./build/quanta_ui_test          # 控件、菜单、主题
./build/quanta_workspace_test   # 窗口骨架回归：替换、撤销、保存失败、终端、调试
```

`quanta_workspace_test` 走各平台自己的 `platform/` 实现（Linux 用 posix/x11，Windows 用 win32，macOS 复用 posix + cocoa），
所以三个平台都要各跑一遍。Linux 另有 `quanta_posix_test`（目录监听）、Windows 另有
`quanta_platform_test.exe`（进程、端口、编码、原生对话框）。

详见 [AGENTS.md](AGENTS.md)（给后续贡献者 / AI 的工程约定与扩展指南）。当前阶段的后续任务与验收标准见 [NEXT_STEPS.md](NEXT_STEPS.md)。

## 维护计划

三端（Linux / Windows / macOS）已经跑通，不追大而全、不做插件生态；按「修 bug、磨流畅度、顺手」慢慢推：

- [ ] 编辑器分组的拖拽重排、并排比较
- [ ] IPython 输出里的 `In [n]:` 着色
- [ ] compound 调试配置、C/C++ attach
- [ ] 插件机制（暂时刻意不做，先把内置体验做扎实）

## 贡献

欢迎 issue 和 PR。提交前请：

1. 保证 `cmake --build build` 通过、无新增警告；
2. 跑一次相关界面（或 `--png` 渲染）确认没有视觉回归；
3. 提交信息用中文写清改动内容与验证方式（一个提交一个逻辑变更）。

## 作者

Quanta 是两个人一起做的，不是单人项目：

- [@kangseung](https://github.com/kangseung) — 项目发起者：编辑器内核、UI 自绘、X11 / Win32 平台层、LSP / DAP 接入
- [@Zhu-Aemon](https://github.com/Zhu-Aemon) — 联合开发者：`libghostty-vt` 终端内核接入、macOS 原生端（Cocoa / IOSurface）、
  呈现帧调度与构建体系重构、亚行滚动与多处界面交互打磨

两位作者共同维护这个仓库；issue / PR 找谁都行。

## 致谢

界面、终端和字体都不是项目自己从零画的，站在这帮开源项目肩上：

**界面与图形**

- [cairo](https://www.cairographics.org/) — 整个自绘界面的 2D 绘图引擎（LGPL/MPL）
- [fontconfig](https://www.freedesktop.org/wiki/Software/fontconfig/) + [FreeType](https://freetype.org/) — 字体查找与栅格化
- [GLib / GIO](https://gitlab.gnome.org/GNOME/glib) — Linux 上的 D-Bus / 事件循环（文件选择器 portal）

**终端**

- [Ghostty](https://ghostty.org/) 的 [libghostty-vt](https://github.com/ghostty-org/ghostty) — 终端仿真内核（VT 解析、备用屏、24-bit 色彩、
  `OSC 52` 剪贴板、DEC 2026 同步锁帧），MIT
- 终端 PTY：「Linux 用 `openpty`/`fork`，Windows 用 ConPTY，macOS 用 `posix_openpt`」——系统能力，不多说
- [Nerd Fonts](https://www.nerdfonts.com/) 的 Symbols Nerd Font — 终端 / 状态栏里的图标字形（OFL）

**字体与图标**

- [Bootstrap Icons](https://github.com/twbs/icons) — `assets/fonts/QuantaIcons.ttf` 取自 1.13.1 版并做了子集化（MIT，许可见 [assets/fonts/LICENSE](assets/fonts/LICENSE)）
- [JetBrains Mono](https://github.com/JetBrains/JetBrainsMono) — 编辑器等宽字体（OFL）
- Allo — 界面比例字体（© Josh Puckett，基于 [Inter](https://github.com/rsms/inter)；OFL，许可见 [assets/fonts/Allo-OFL.txt](assets/fonts/Allo-OFL.txt)）
- [Adwaita Mono](https://gitlab.gnome.org/GNOME/adwaita-fonts) — 备用等宽字体（OFL）

**图像编解码**

- [libjpeg-turbo](https://github.com/libjpeg-turbo/libjpeg-turbo)、[libwebp](https://chromium.googlesource.com/webm/libwebp) — 截图 / 粘贴图片的编解码

**集成的外部工具**

- [clangd](https://clangd.llvm.org/) / [pylsp](https://github.com/python-lsp/python-lsp-server) — 语言服务器
- [gdb](https://www.sourceware.org/gdb/)（DAP 模式）/ [lldb-dap](https://lldb.llvm.org/) / [debugpy](https://github.com/microsoft/debugpy) — 调试适配器
- [IPython](https://ipython.org/) — 交互式 REPL
- [CMake](https://cmake.org/)、[Ninja](https://ninja-build.org/) — 项目构建

## 许可证

[MIT](LICENSE) © Quanta contributors（[@kangseung](https://github.com/kangseung) & [@Zhu-Aemon](https://github.com/Zhu-Aemon)）
