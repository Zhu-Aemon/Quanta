<div align="center">

<img src="assets/logo-256.png" width="112" alt="Quanta logo">

# Quanta

**极简、原生、高性能的跨平台代码编辑器**<br>
为 C++ / Python / 量化研究打造 · Linux / Windows / macOS · 界面全自绘（Cairo）· 不依赖任何 UI 框架

[![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus)](https://en.cppreference.com/w/cpp/20)
[![CMake](https://img.shields.io/badge/build-CMake-064F8C?logo=cmake)](https://cmake.org)
[![License: MITNC-1.1](https://img.shields.io/badge/License-MITNC--1.1-red.svg)](LICENSE)
[![build](https://github.com/kangseung/Quanta/actions/workflows/build.yml/badge.svg)](https://github.com/kangseung/Quanta/actions/workflows/build.yml)
[![Lines](https://img.shields.io/badge/source-80k%20lines%20C%2B%2B-informational)](#架构)
[![Platform](https://img.shields.io/badge/platform-Linux%20%7C%20Windows%20%7C%20macOS-4B5563)](#快速开始)

</div>

---

## 为什么是 Quanta

- **VS Code 太重**：Electron 启动和常驻内存都偏高，写一个 `.cpp` 用不上整套 Web 技术栈。
- **Notepad++ 太弱**：没有语言服务器、调试器、终端，做不了 C++ / Python 的完整闭环。
- **Quanta 的选择**：C++20 + Cairo 自绘全部界面，单进程、主界面单线程渲染；实测 30 ms 内出窗口、常驻内存约 17 MB，
  同时把编辑、补全、跳转、调试、终端、Git、IPython 这些每天要用的能力做全。

面向的场景很具体：**看代码、改代码、编译、下断点、跑一遍、进 IPython 试因子**。JSON / Markdown / HTML
这类文件只要求看得清、有高亮、有基本语法提示，不需要运行能力。

## 名字怎么来的

**Quanta = quant + nota**：`nota` 是拉丁语「记录、标记、记事本」，也是项目最早的代号；`quant` 对应量化研究工作流。
物理学里 `quantum` 的复数也是 Quanta——不堆功能，只把每天要用的那几件事做成最小、最利落的一份。

## 特性

### 编辑

- 多标签页、上下 / 左右分屏、标签拖拽、会话恢复（重开回到上次光标位置）
- 语法高亮：C / C++ / Python / JavaScript / TypeScript / JSON / CSV / TSV / HTML / XML / CSS / Markdown / Shell / CMake
- 括号匹配与彩虹括号、代码折叠（默认关闭，视图菜单开启）、缩进参考线、空白字符显示、自动换行
- 多光标（`Ctrl+D` 选择所有出现、上下加光标）、列选区、矩形粘贴
- 查找替换（正则 / 全词 / 大小写 / 保留大小写）、项目内搜索替换（包含 / 排除过滤，叠加 `search.exclude`）、快速打开（`Ctrl+P`）
- 行操作：删除 / 上下移动 / 复制、排序、大小写转换、注释切换（行 / 块）、修剪尾随空白
- 撤销重做、光标历史前进后退、自动保存、文件历史、与磁盘比较（内置 diff 视图）
- 内置 JSON 格式化（`Ctrl+Shift+I`，解析后 2 空格输出）；仅 `.quanta/launch.json` 会自动格式化，
  其它 JSON 只手动格式化，含注释 JSONC 不会被改写
- **CSV / TSV 彩虹列与对齐**：按首行识别 `,` / Tab / `;` / `|`，各列轮换语法色，支持双引号转义与跨行引号字段；
  底栏单个「对齐/缩回 CSV」按钮：未对齐时按列宽补空格、数字列按整数/小数部分对齐并关闭自动换行横向展开
  （超宽时显示底部横向滚动条），已对齐时再点缩回；也可在「编辑」菜单或命令面板执行
- Emmet 展开、代码片段、Markdown 预览

### 语言智能（LSP）

- `clangd`（C/C++）与 `pylsp`（Python）：补全、悬停文档、定义 / 声明 / 类型定义 / 实现跳转、重命名、代码操作、诊断
- Python 补全优先使用项目解释器内嵌的 **Jedi 辅助进程**（与 IPython 补全同源，支持局部变量、`value.` 属性及
  `import pandas as pd; pd.` 等项目依赖；缺 Jedi 或启动失败时回退 pylsp）；输入标识符和 `.` 触发，`Ctrl+Space` 也可手动触发
- 调用层级（`Shift+Alt+H`）与类型层级（`Shift+Alt+T`），选中符号后直接跳转到调用点 / 类型定义
- 诊断汇总进「问题」面板，`F8` / `Shift+F8` 跳转；大纲视图（`Ctrl+Shift+O`）按符号导航
- 面包屑、实时诊断波浪线与内联标记；缺 `clangd` / `pylsp` 时给出安装或解释器配置提示并退避重试，不影响本地编辑

### 调试与运行（DAP）

- Python 用 `debugpy`，C/C++ 用 `gdb --interpreter=dap`；启动前预检解释器 / `debugpy` / `gdb` / `clangd` / `pylsp`，
  缺失时给出安装或配置提示，不启动注定失败的进程
- 断点（`F9`）、条件断点 / 日志点、单步跳过 / 进入 / 跳出（`F10` / `F11` / `Shift+F11`）、继续（`F5`）、重启 / 停止、
  监视表达式、调用栈与切帧、异常断点（按适配器声明的过滤器映射：`debugpy` `uncaught` / `raised`，`gdb` `throw` / `catch` 近似）
- 断点 / 条件断点 / 日志点随工作区会话自动保存，重启或重新打开同一文件夹时自动恢复；不同文件夹互不串用
- 调试暂停时悬停变量 / 表达式显示 `name = value (type)`，复杂类型只显示最外层摘要；简单类型在源码各出现行的行末
  实时显示 `变量 = 值`（长行 / 自动换行时改在右侧叠加显示），单步后同步刷新；C++ 同名遮蔽变量按作用域分别绑定内外层值
- 左侧「运行和调试」变量树支持点击复杂变量逐级展开子成员（DAP `variablesReference`）；断点列表支持右键删除单个 / 全部断点；
  `setBreakpoints` 返回 `verified: false` 时把适配器给出的原因写入「调试」页
- 底部面板分为 **终端 / 输出 / 调试 / 问题 / 端口**：输出只收程序 stdout/stderr，调试页收停住原因、栈顶、变量 / 求值、
  异常断点和 `[dap]` 日志，并提供命令输入行（表达式或 `info locals` / `bt` 等 gdb 指令，`↑/↓` 历史、`Esc` 回编辑器；
  `Ctrl+Shift+Y` 或调试菜单「打开调试控制台」聚焦输入行）
- 调试暂停时若正在看「输出」页不会被强制切回「调试」；有程序输出的调试结束后保留输出页。POSIX 下给调试程序注入
  `stdbuf` 无缓冲输出；Windows 管道仍受 CRT 块缓冲影响
- 顶部菜单分为「生成」（C++ / Python 配置、构建项目 / 清理重建、IPython 面板）与「运行」（调试控制、非调试运行、
  IPython 操作、选择运行项目、调试工具）；`Alt+R` / `Alt+D` 打开运行菜单；调试中编辑器右上角有浮动调试工具栏
- **生成 / 选择运行项目**：`新增 C++ / Python 配置…` 向 `.quanta/launch.json` 追加配置；旧 `.vscode/launch.json`
  仍可读取，首次更新会迁移到 `.quanta/launch.json` 且不改旧文件；重复添加按 CMakeLists / buildDirectory / target 或
  Python program 去重并保留自定义字段；`选择运行项目…` 可切换已有配置或修改当前 C++ 的 CMake 目标 / Python 文件并写回 JSON
- **项目构建**：`F7` 构建、`Ctrl+F7` 清理重建；多 CMake 工程按状态栏、`launch.json` 的 `cmakeLists` / `buildDirectory`
  或文件树右键指定的 `CMakeLists.txt` 构建，没有配置时回退工作区根的 `CMakeLists.txt` / `Makefile`；已配置的
  `build/CMakeCache.txt` 沿用原构建类型；编译错误进问题面板；`Alt+O` 在头文件 / 源文件间切换
- **底部 CMake 状态栏**：显示 `CMake: <工程>`、`构建: <ALL|target>`、`调试: <target>`、`类型: <buildType>` 及「生成」/「▶」按钮；
  点击写回 `.quanta/launch.json` 并刷新，手工保存 JSON 后同步；`F7` / `Ctrl+F7` 按所选工程、target、buildType 构建
  （与 CMakeCache 不一致时自动重配，target 非 ALL 时加 `--target`），`F5` 按所选调试 target 启动
- `launch.json` 支持 `program`、`envFile`、`env`、`environment` 数组、`cwd`、`preLaunchTask`、`stopOnEntry`（兼容
  `stopAtEntry`）、`justMyCode`、`buildTarget`、`buildType`；相对路径按 `cwd`（否则工作区根）解析；
  `${command:cmake.launchTargetPath}` 由 `buildDirectory` + `target` 推导，`${command:cmake.getLaunchTargetDirectory}`
  解析为工作区根；Python attach 支持 `debugpy.listen` host:port 或 `request: attach`；显式 `program` 由项目构建 /
  preLaunchTask 产出，头文件在显式 `program` 下也可 `F5`
- 非调试运行 C++（选中 C++ 配置的已构建产物，缺失时提示先构建）、非调试运行 Python（`Ctrl+F5`）、运行任务（`Ctrl+Shift+B`）、
  端口面板；`-fdiagnostics-color=always` 的 ANSI 诊断也能进入问题面板；输出支持鼠标拖选、`Ctrl+C` / 右键复制
- **状态栏 Git 与 Python 解释器**：左侧显示当前分支、同步 / 改动计数与 `Git Graph`（点击打开提交图谱），点分支名打开
  分支管理（切换 / 新建 / 合并 / 变基 / 重命名 / 删除 / 标签）；右下角显示当前 Python 默认解释器，点击可选择候选
  （`.venv` / 设置 / PATH / `pythonInterpreter`）、输入路径或恢复自动发现，选择会写回 `.quanta/launch.json` 顶层
  `pythonInterpreter`（优先级：launch 顶层 > `.vscode/settings.json` 的 `python.defaultInterpreterPath` > `.venv` > PATH），
  之后新启动的 Python 运行 / 调试 / LSP / IPython 使用该解释器（已运行的 IPython 需重启）

### IPython 与数据分析

- **项目解释器**：优先使用 `pythonInterpreter` / `python.defaultInterpreterPath` / `.venv` / PATH 中的解释器运行
  `-m IPython --no-banner`；项目解释器没有 IPython 时提示并回退系统 `ipython` / `ipython3`，都没有则回退 `-i`
- **Spyder 式右侧面板**：活动栏第 5 个图标、**视图 → IPython 面板**、`Ctrl+Shift+X` 或运行菜单打开。上半部是变量 / 图面板
  （变量名 / 类型 / 形状 / 摘要，点击变量打开最多前 30 行的只读表格预览，点击图打开 PNG 预览），下半部是专用 IPython 控制台
  （重启 / 清空 / 关闭按钮、右键菜单、滚轮、焦点隔离、`F6` 切换）；上半部可关闭，控制台标题栏「数据」按钮可恢复；
  左侧分隔线可拖拽宽度（最小 280、最大给编辑器留至少 200px、上限 1100）；与底部面板 / 侧栏右侧停靠互斥
- **后台与会话**：关闭 / 隐藏只隐藏视图，不杀 IPython 进程，后台继续运行并接收输出，直到 Quanta 退出才回收；再次打开复用同一会话；
  控制台退出后再次发送 / 运行会自动在同一控制台重启并丢弃旧输入；「重启」清屏并清空变量 / 图与重装桥接，「清空」只清屏不清变量
- **发送与运行**：Python 编辑器默认 `Shift+Enter` 发送当前行 / 选区到右侧 IPython（`Ctrl+Alt+Enter` 兼容）；右键无选区时
  「在 IPython 中运行当前文件」（`%run -i`），圈选时「在 IPython 中运行选中代码」；控制台里 `Shift+Enter` 执行当前输入；
  运行菜单「在 IPython 中运行当前文件」先保存脏文档再用 `%run -i`，不抢编辑器焦点
- **控制台补全**：输入停顿约 180ms 自动弹出当前命名空间的变量 / 属性 / 内置名候选；`Tab` 请求或接受、`↑/↓` 选择、`Esc` 关闭、
  鼠标可点选，接受时用退格替换当前前缀
- **数据桥接**：IPython 以显式 `--ipython-dir` + `--InteractiveShellApp.exec_files` 加载桥接脚本（不依赖 Windows / IPython
  对启动目录的自动发现）；每次 cell 结束（`post_run_cell`）写变量与图快照。matplotlib 通过 `MPLBACKEND`、私有
  `matplotlibrc` 和桥接脚本三层锁死 `Agg`，屏蔽 `plt.show()` / `plt.pause()` / `Figure.show()` / 后端切换并关闭交互模式，
  `df.plot()` 等绘图保存 PNG 后立即返回提示符，不弹 GUI 窗口阻塞输入；`MPLCONFIGDIR` 指向 Quanta 缓存目录，最多保留最近
  10 张图、每次 cell 结束保存后关闭 figure
- **图的显示**：Linux / macOS / 远端在控制台内嵌显示 PNG（等 UI 插图确认后再让 IPython 打印下一提示符）；Windows 因 ConPTY
  会改写 OSC 标记，改由右侧「图」列表展示，不向 stdout 发标记。桥接变量是 cell 级只读快照，不是 Jupyter kernel：
  不支持变量改值、执行中实时刷新或多会话内核；多窗口共用同一工作区桥目录，后写者覆盖；跨 cell 复用同一 figure
  （如 `plt.gcf()`）会受关闭 figure 影响

### 工作区与外观

- 文件树：新建 / 重命名 / 删除 / 复制粘贴 / 在文件树中定位；90+ 扩展名与 26 个特殊文件名都有图标
- 内置终端（[libghostty-vt](https://ghostty.org/) 内核）：多标签、拆分、终止、备用屏（`vim` / `btop` 等）、24-bit TrueColor、
  `OSC 0/2` 标题、`OSC 7` 目录继承、`OSC 52` 剪贴板、括号粘贴、终端内搜索、`Ctrl+Click` 跳 `file:line:col`、DEC 2026 同步锁帧
- Git：状态、暂存、提交、分支切换、拉取 / 推送 / 同步、逐行 blame；全局记忆上次工作区、最近工作区（≤10）与最近文件（≤20）
- 6 套主题：**Spyder**（默认）/ Quanta Light / Quanta Dark / Monokai / Solarized Light / Solarized Dark；禅模式、
  可隐藏活动栏 / 状态栏 / 侧边栏 / 面板，面板可停靠右侧；亚行平滑滚动与保留帧脏区重绘
- 设置页与差异视图是顶栏一等标签页（可分屏、`Esc` / `×` 关闭，`Alt+Z` 统一 Word Wrap）；代码区 / 终端 / 差异视图用
  JetBrainsMono Nerd Font Mono 并自动切换 CJK 字体，界面文字用带仓库的 Allo 比例字体，图标用 Bootstrap Icons 子集

<div align="center">
  <img src="assets/screenshot-monokai.png" width="880" alt="Quanta Monokai 主题">
  <br>
  <sub>Monokai（备选主题）</sub>
  <br><br>
  <img src="assets/screenshot-spyder.png" width="880" alt="Spyder 主题">
  <br>
  <sub>Spyder（默认主题）</sub>
</div>

## 快速开始

### 依赖

| 类型 | 需要 |
| --- | --- |
| 编译 | `g++` 13+ / MSVC 或 MSYS2 ucrt64 / Apple clang（C++20）、`cmake` 3.20+、`pkg-config` |
| 前端 | **`libghostty-vt` 1.0+**（终端内核，必需）、`libcairo`、`libjpeg`、`libwebp` |
| Linux | `libX11`、`libXext`、`libglib2.0`（文件选择器 portal） |
| Windows | MSYS2 `ucrt64` 工具链 + Win32 / ConPTY（系统自带） |
| macOS | Cocoa / QuartzCore / IOSurface / Carbon（系统自带），`.app` 由 `tools/package_macos_app.sh` 打包 |
| 可选 | `clangd`、`pylsp`、`debugpy`、`ipython3`、`gdb` 10+、`git`、`xdg-desktop-portal`（或 `zenity` / `kdialog`） |

### 安装 libghostty-vt（三端都要）

终端内核来自 [libghostty-vt](https://ghostty.org/)，Zig 库，官方发布预编译源码包，编一次装到
`~/.local` 或 `/usr/local` 即可（CI 走同一套脚本）：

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

Windows 无需手动安装：CMake 首次配置会自动下载官方 `ghostty-vt-1.0.2-x86_64-windows-gnu.zip` 到
`build/_deps/ghostty-vt`（SHA-256 校验），也可把 zip 解到 MSYS2 的 `ucrt64` 前缀；macOS 用
`...-aarch64-macos.tar.gz`（或 Intel 包）。CMake 会自动在 `$HOME/.local`、`/usr/local` 查找，也可用
`-DCMAKE_PREFIX_PATH=<含 lib/cmake/ghostty-vt 的目录>` 指定。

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
# 首次配置会自动下载 libghostty-vt；离线环境可提前解压并用 CMAKE_PREFIX_PATH 指定
cmake -B build -S . -G Ninja && cmake --build build
./build/quanta.exe path\\to\\file.cpp
```

发布包是 zip：`quanta.exe` + `assets/` + 运行库 DLL + `quanta-agent-linux-x86_64`，解压双击即可。
其中 Linux agent 用于 SSH 远程开发，连接时自动上传到远端 `~/.cache/quanta-agent/<版本>-<架构>/`；源码构建默认不带，
可将 Linux 构建出的 `quanta-agent` 复制为 `build/quanta-agent-linux-x86_64`，或用 `QUANTA_AGENT_PATH` 指定。

### macOS（Cocoa + IOSurface）

```bash
brew install cmake cairo libwebp jpeg-turbo
cmake -B build -S . && cmake --build build
cmake --build build --target quanta_app   # 生成 Quanta.app 并签名
open build/Quanta.app
```

常用参数：`./build/quanta --theme Monokai file.cpp`（指定主题）；`./build/quanta --png out.png file.cpp`
（无头渲染一帧到 PNG，用于截图 / 回归对比）。

## 快捷键

> 完整列表见「帮助 → 快捷键表」（`Ctrl+K Ctrl+S`）。下面是每天用得最多的。

| 操作 | 快捷键 | 操作 | 快捷键 |
| --- | --- | --- | --- |
| 快速打开文件 | `Ctrl+P` | 命令面板 | `Ctrl+Shift+P` |
| 打开文件夹 | `Ctrl+K Ctrl+O` | 转到行 | `Ctrl+G` |
| 保存 / 全部保存 | `Ctrl+S` / `Ctrl+K S` | 关闭标签 | `Ctrl+W` |
| 查找 / 替换 | `Ctrl+F` / `Ctrl+H` | 项目内搜索 | `Ctrl+Shift+F` |
| 转到定义 / 实现 | `F12` / `Ctrl+F12` | 重命名符号 | `F2` |
| 切换行注释 | `Ctrl+/` | 格式化 | `Ctrl+Shift+I` |
| 选择所有出现 | `Ctrl+D` | 添加下 / 上光标 | `Ctrl+Alt+↓` / `Ctrl+Alt+↑` |
| 开始调试 / 继续 | `F5` | 切换断点 | `F9` |
| 单步跳过 / 进入 | `F10` / `F11` | 下一个问题 | `F8` |
| 放大 / 缩小字号 | `Ctrl+=` / `Ctrl+-` | 禅模式 | `Ctrl+K Z` |
| IPython 面板（变量 / 控制台） | `Ctrl+Shift+X` | 发送到 IPython | `Shift+Enter`（兼容 `Ctrl+Alt+Enter`） |
| 在 IPython 中运行当前文件 | 运行菜单 | 选择运行项目 | 运行菜单 |
| 构建项目 / 清理并重新构建 | `F7` / `Ctrl+F7` | 新增配置 | 生成菜单 |
| 打开运行菜单 | `Alt+R` / `Alt+D` | 非调试运行 Python 文件 | `Ctrl+F5` |

## 配置

配置主要放在用户配置目录和项目目录：

| 位置 | 作用 |
| --- | --- |
| `<工作区>/.quanta/launch.json` | C++ / Python 运行与调试配置（可由菜单自动生成 / 更新；兼容读取旧 `.vscode/launch.json`） |
| `<工作区>/.vscode/settings.json` | 与 VS Code 共用：`search.exclude` / `files.exclude` / `python.defaultInterpreterPath` |
| `~/.config/quanta/workspaces/<hash>/state.json` | 当前工作区的编辑器设置、会话、光标、最近文件、断点 / 条件断点 / 日志点（自动保存；兼容迁移旧 `.quanta/settings.json`） |
| `~/.config/quanta/state.json` | 跨工作区记忆：上次工作区、最近工作区、最近文件 |
| `~/.config/quanta/keybindings.json` | 自定义快捷键（全局） |

> Windows 上用户配置目录为 `%APPDATA%/quanta`，缓存目录为 `%LOCALAPPDATA%/quanta`。

`settings.json` 的常用键：

```json
{
  "theme": "Spyder",
  "line_numbers": true,
  "indent": 4,
  "font_size": 15,
  "word_wrap": false,
  "auto_save": false,
  "sidebar_width": 240
}
```

**搜索过滤与保留大小写**：项目搜索读取 `.vscode/settings.json` 的 `search.exclude` / `files.exclude`
（`**` 跨目录、`*` 段内任意字符、`?` 段内单字符、不含 `/` 按文件名匹配、末尾 `/` 只排除目录、`!` 可重新包含）。
搜索侧栏固定提供 **包含 / 排除** 两个过滤框（逗号或空格分隔多条 glob，排除叠加在 `search.exclude` 之上）；
`Aa / ab / .* / AB` 是大小写 / 全词 / 正则 / 保留大小写开关，默认不区分大小写，快捷键 `Alt+C / Alt+W / Alt+R / Alt+P`。
替换保留大小写：查找栏 **AB** 或 `Alt+P`（全大写命中替换成全大写，首字母大写命中把替换串首字母大写）；
文件内全局替换用 **编辑 → 全局替换保留大小写（开关）** 或命令面板同名命令。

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

键位写法：修饰键顺序 `ctrl+alt+shift+主键`，主键小写（`a`…`z`、`0`…`9`、`f1`…`f12`、`escape`、`enter`、`tab`、
`backspace`、`delete`、`left`…`down`、`home`、`end`、`pageup`、`pagedown`）。**只覆盖你写了的键位**，写错或删掉即恢复默认。
常用命令 id：`file.new` / `file.save` / `file.saveAll` / `file.close` / `edit.find` / `edit.replace` / `edit.format` /
`edit.toggleComment` / `view.commandPalette` / `view.theme` / `view.sidebar` / `view.panel` / `view.zoomIn` /
`view.zoomOut` / `view.zoomReset` / `help.shortcuts`；完整列表可在「键盘快捷方式」面板查看，自定义项排在内置项前面。

## 主题

内置：`Spyder`（默认，迁移自 VS Code spyder-theme-light 配色）、`Quanta Light`、`Quanta Dark`、`Monokai`、
`Solarized Light`、`Solarized Dark`。切换：命令面板搜「主题」，或状态栏 / 视图菜单里的主题选择器。

加一套主题：

1. 在 `src/ui/themes/builtin.h` 声明工厂 `const Theme& my_theme();`；
2. 新建 `src/ui/themes/my_theme.cpp`，照现有主题填色；
3. 在 `src/ui/themes/themes.cpp` 的表里加一行 `{"My Theme", &my_theme}`；
4. 把源文件加入 `CMakeLists.txt`。不需要改 UI 代码。

## 语言支持

内置：C / C++、Python、JavaScript / TypeScript、JSON、CSV / TSV、HTML / XML / SVG、CSS / SCSS / LESS、Markdown、
Shell、CMake（`CMakeLists.txt` / `*.cmake`，命令与常用变量有内置补全，不需要语言服务器）。状态栏点语言名可临时切换
高亮（不改文件），保存前不影响磁盘内容。

加一门语言：

1. 在 `src/core/languages/builtin.h` 声明工厂；
2. 新建 `src/core/languages/my_lang.cpp`，填扩展名、关键字、类型词表；
3. 在 `src/core/languages/languages.cpp` 的 `all_languages()` 里登记一行；
4. 把源文件加入 `CMakeLists.txt`。同族（代码型）语言不用动扫描器，只有全新语法族才需在 `highlight.cpp` 加分支。

## 架构

```
src/
├── core/               纯逻辑，不碰系统 API（可单测）
│   ├── document.*        文档模型、编辑操作、撤销栈
│   ├── highlight.*       语法高亮扫描器（按语言族分支）
│   ├── languages/        每门语言一个文件 + 注册表  ← 扩展点
│   ├── lsp_client.*      LSP 客户端（JSON-RPC over stdio）
│   ├── dap_client.*      DAP 调试客户端
│   ├── ipython_bridge.*  IPython 数据 / 图桥接脚本
│   └── launch_config.*   launch.json / CMake 构建配置
├── ui/                 自绘控件，只依赖 Painter 抽象
│   ├── painter.h         最小绘图接口（save/clip/fill/frame/text/image）
│   ├── editor_view.*     编辑器视图：绘制、光标、选区、折叠、多光标
│   ├── workspace.*       窗口骨架：菜单、标签、分屏、侧栏、面板、命令与快捷键
│   ├── terminal.*        libghostty-vt 终端视图
│   ├── themes/           每套主题一个文件 + 注册表  ← 扩展点
│   ├── keymap.*          自定义快捷键（keybindings.json）  ← 扩展点
│   └── file_icons.h      Bootstrap Icons 文件图标表  ← 扩展点
└── platform/           唯一碰系统 API 的层
    ├── app_host.*       三端共享的宿主（进程 / LSP / DAP / PTY / 目录监听 / 命令行）
    ├── x11/             X11 窗口、事件循环、剪贴板、无头 PNG 渲染
    ├── win32/           Win32 窗口、ConPTY、原生对话框、Job Object
    ├── macos/           Cocoa 窗口、IOSurface 呈现、原生菜单与选择器
    └── posix/           进程、管道、信号、inotify、POSIX PTY
```

分层规则只有一条：**`core` 不 include `ui`，`ui` 不 include `platform`，只有 `platform` 碰系统 API。**
换窗口系统只要新写一份 `platform/<os>/` 并注入回调，`core` / `ui` 一行不用改。扩展细节见 [AGENTS.md](AGENTS.md)。

## 开发

```bash
cmake -B build -S .
cmake --build build -j"$(nproc)"        # 增量编译 2–4 秒
```

无头验证（没有显示器也能跑，用数值比对代替肉眼看图）：

```bash
Xvfb :3 -screen 0 1400x900x24 &
DISPLAY=:3 ./build/quanta --png /tmp/frame.png path/to/file
```

回归测试（可选目标，不打包进发布件）：

```bash
cmake -B build -S . -DQUANTA_BUILD_TESTS=ON
cmake --build build -j"$(nproc)"
./build/quanta_core_test        # 文档模型、JSON、LSP/DAP 协议、桥接脚本
./build/quanta_ui_test          # 控件、菜单、主题
./build/quanta_workspace_test   # 窗口骨架回归：替换、撤销、保存失败、终端、调试、IPython
```

`quanta_workspace_test` 会按本机工具自动跑真实回归；可用环境变量指定工具 / 解释器（未设置或工具缺失时对应用例 SKIP）：

```bash
QUANTA_TEST_PYTHON="$(command -v python3)" \
QUANTA_TEST_CXX_DAP=1 \
QUANTA_TEST_PYLSP=pylsp \
QUANTA_TEST_DATA_PYTHON="/opt/anaconda3/bin/python" \
./build/quanta_workspace_test
```

- `QUANTA_TEST_PYTHON`：带 `debugpy` 的 Python 解释器（Python 调试 / attach）
- `QUANTA_TEST_CXX_DAP=1`：允许 C++ DAP 实机回归（macOS 非交互会话需要；Linux 仍要求 PATH 有 `gdb`）
- `QUANTA_TEST_PYLSP`：真实 Python LSP 回归使用的 `pylsp` 命令（未设置时默认尝试 PATH 上的 `pylsp`）
- `QUANTA_TEST_DATA_PYTHON`：带 IPython（可选 pandas / matplotlib）的解释器，用于真实 IPython 数据桥接回归；
  未设置时回退 `QUANTA_TEST_PYTHON` / 系统 Python / `ipython3`

`quanta_workspace_test` 走各平台自己的 `platform/` 实现（Linux 用 posix/x11，Windows 用 win32，macOS 复用 posix + cocoa），
三个平台各跑一遍。Linux 另有 `quanta_posix_test`（目录监听），Windows 另有 `quanta_platform_test.exe`
（进程、端口、编码、原生对话框）。Linux CI 在 `xvfb-run -a` 下构建并运行 `quanta_workspace_test`，可选工具缺包时
warning、对应集成用例 SKIP。版本变更记录见 [CHANGELOG.md](CHANGELOG.md)。

## 当前范围与已知限制

- 三端（Linux / Windows / macOS）已跑通；不做插件系统、扩展市场，先把内置体验做扎实。
- 编辑器分组不支持拖拽重排，也没有并排比较视图。
- 调试暂不支持 `compound` 配置；C/C++ attach 未做（gdb 的 DAP 没有 attach 请求，且 `gdb -p` 在普通权限下受限）；
  Python attach 已支持。
- IPython 启动输出里的 `In [n]:` 提示符尚未着色；数据桥接是 cell 级只读快照，不是完整 Jupyter kernel（见上节限制）。
- Windows IME 组字窗 / 候选窗已跟随光标定位，仍建议用真实微软拼音 / 搜狗做一次端到端确认；
  非调试子进程输出在 Windows 管道上仍可能受 CRT 块缓冲影响。
- 插件机制刻意未做；其它设计取舍与平台细节见 [AGENTS.md](AGENTS.md)。

## 贡献

欢迎 issue 和 PR。提交前请保证 `cmake --build build` 通过且无新增警告，跑一遍相关界面（或 `--png` 渲染）确认没有视觉回归；
提交信息用中文写清改动内容与验证方式（一个提交一个逻辑变更）。详见 [AGENTS.md](AGENTS.md)。

## 作者

Quanta 由两个人共同维护，issue / PR 找谁都行：

- [@kangseung](https://github.com/kangseung) — 项目发起者：编辑器内核、UI 自绘、X11 / Win32 平台层、LSP / DAP 接入
- [@Zhu-Aemon](https://github.com/Zhu-Aemon) — 联合开发者：`libghostty-vt` 终端内核接入、macOS 原生端（Cocoa / IOSurface）、
  呈现帧调度与构建体系重构、亚行滚动与多处界面交互打磨

## 致谢

- **界面与图形**：[cairo](https://www.cairographics.org/)（2D 自绘，LGPL/MPL）、
  [fontconfig](https://www.freedesktop.org/wiki/Software/fontconfig/) + [FreeType](https://freetype.org/)（字体查找与栅格化）、
  [GLib / GIO](https://gitlab.gnome.org/GNOME/glib)（Linux D-Bus / 文件选择器 portal）、
  [md4c](https://github.com/mity/md4c)（Markdown 解析，MIT，许可见 [third_party/md4c/LICENSE.md](third_party/md4c/LICENSE.md)）
- **终端**：[Ghostty libghostty-vt](https://github.com/ghostty-org/ghostty)（VT 解析、备用屏、24-bit 色彩、`OSC 52` 剪贴板、
  DEC 2026 同步锁帧，MIT）；PTY 使用系统能力（Linux `openpty`/`fork`、Windows ConPTY、macOS `posix_openpt`）；
  [Nerd Fonts](https://www.nerdfonts.com/) Symbols（终端 / 状态栏图标，OFL）
- **字体与图标**：[Bootstrap Icons](https://github.com/twbs/icons)（`assets/fonts/QuantaIcons.ttf` 1.13.1 子集，MIT，许可见
  [assets/fonts/LICENSE](assets/fonts/LICENSE)）、[JetBrains Mono](https://github.com/JetBrains/JetBrainsMono)（编辑器等宽字体，OFL）、
  Allo（界面比例字体，© Josh Puckett，基于 [Inter](https://github.com/rsms/inter)，OFL，许可见
  [assets/fonts/Allo-OFL.txt](assets/fonts/Allo-OFL.txt)）、[Adwaita Mono](https://gitlab.gnome.org/GNOME/adwaita-fonts)（备用等宽，OFL）
- **图像编解码**：[libjpeg-turbo](https://github.com/libjpeg-turbo/libjpeg-turbo)、
  [libwebp](https://chromium.googlesource.com/webm/libwebp)
- **外部工具**：[clangd](https://clangd.llvm.org/) / [pylsp](https://github.com/python-lsp/python-lsp-server)、
  [gdb](https://www.sourceware.org/gdb/)（DAP 模式）/ [lldb-dap](https://lldb.llvm.org/) / [debugpy](https://github.com/microsoft/debugpy)、
  [IPython](https://ipython.org/)、[CMake](https://cmake.org/)、[Ninja](https://ninja-build.org/)

## 许可证

[MIT + No Capture License (MITNC-1.1)](LICENSE) © Quanta contributors（[@kangseung](https://github.com/kangseung) & [@Zhu-Aemon](https://github.com/Zhu-Aemon)）
