<div align="center">

<img src="assets/logo-256.png" width="112" alt="Quanta logo">

# Quanta

**极简、原生、高性能的跨平台代码编辑器**<br>
为 C++ / Python / 量化研究打造 · Linux / Windows / macOS · 界面全自绘（Cairo）· 不依赖任何 UI 框架

[![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus)](https://en.cppreference.com/w/cpp/20)
[![CMake](https://img.shields.io/badge/build-CMake-064F8C?logo=cmake)](https://cmake.org)
[![License: MITNC-1.1](https://img.shields.io/badge/License-MITNC--1.1-red.svg)](LICENSE)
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
- 这个编辑器服务的场景是**量化（quant）研究工作流**：看代码、改代码、编译、下断点、跑一遍、试因子；
- 两个词拼起来就是 **Quanta**。它在物理学里又是 `quantum` 的复数——「一份一份的最小单位」，
  也正好对应这个项目的取舍：不堆功能，只把每天要用的那几件事做成最小、最利落的一份。

## 特性

### 编辑

- 多标签页、上下 / 左右分屏、标签拖拽、会话恢复（重开即回到上次的光标位置）
- 语法高亮：C / C++ / Python / JavaScript / TypeScript / JSON / CSV / TSV / HTML / XML / CSS / Markdown / Shell / CMake
- 括号匹配与彩虹括号、代码折叠（默认关闭，避免默认显示折叠箭头误触；可在视图菜单开启）、缩进参考线、空白字符显示、自动换行
- 多光标（`Ctrl+D` 选择所有出现、上下加光标）、列选区、矩形粘贴
- 查找替换（正则 / 全词 / 大小写 / 保留大小写）、项目内搜索替换（侧栏带包含 / 排除文件过滤，叠加 `search.exclude` 规则）、快速打开（`Ctrl+P`）
- 行操作：删除 / 上下移动 / 复制、排序、大小写转换、注释切换（行 / 块）、修剪尾随空白
- 撤销重做、光标历史前进后退、自动保存、文件历史、与磁盘比较（内置 diff 视图）
- 内置 JSON 格式化（`Ctrl+Shift+I`；解析后 2 空格缩进输出，不依赖外部工具）；只有
  `.quanta/launch.json` 会在打开 / 保存 / 生成时自动格式化，其它 JSON 文件只手动格式化、不会自动改写
- **CSV / TSV 彩虹列与对齐**（参考 Rainbow CSV）：按首行自动识别 `,` / Tab / `;` / `|` 分隔符，各列轮换主题语法色，
  支持双引号转义与跨行引号字段；打开 CSV/TSV 时底栏自动出现单个「对齐/缩回 CSV」按钮（非 CSV 文件不显示）：
  未对齐时点击按列宽补空格、数字列按整数/小数部分对齐并自动关闭换行横向展开，长行超出视口时底部出现横向滚动条；
  已对齐时再点缩回去掉字段两端空格；也可在「编辑」菜单或命令面板执行
- Emmet 展开、代码片段、Markdown 预览

### 语言智能（LSP）

- 接入 `clangd`（C/C++）与 `pylsp`（Python）：补全、悬停文档、定义 / 声明 / 类型定义 / 实现跳转、重命名符号、代码操作、诊断；
  Python 编辑器自动补全优先使用项目解释器内嵌的 **Jedi 辅助进程**（与 IPython 补全同源，即使项目解释器的 pylsp 插件坏了/没装也能补全，
  支持局部变量、`value.` 属性以及 `import pandas as pd; pd.` 等项目依赖；辅助进程缺 Jedi 或启动失败时回退 pylsp；
  输入标识符和 `.` 时触发，手动 `Ctrl+Space` 同样生效）
- 调用层级（`Shift+Alt+H`）：查一个函数被谁调用、又调用了谁，选中直接跳到调用点
- 类型层级（`Shift+Alt+T`）：查一个类型继承了谁、又被谁继承，选中跳到类型定义
- 诊断汇总进「问题」面板，`F8` / `Shift+F8` 在问题间跳转；大纲视图（`Ctrl+Shift+O`）按符号导航
- 面包屑、语法高亮 + LSP 实时诊断波浪线（错误 / 警告内联标记）
- 缺 `clangd` / `pylsp` 时给出安装或解释器配置提示并退避重试，不静默失败也不影响本地编辑

### 调试与运行（DAP）

- Python：`debugpy`；C/C++：`gdb --interpreter=dap`。启动前预检项目解释器是否装有 `debugpy`、
  默认 `gdb` 是否可用，语言服务侧同样预检 `clangd` / `pylsp`；缺失时在面板 / 通知里给出安装命令、
  安装方式或解释器配置提示并退避，不静默失败也不启动注定失败的进程
- 断点（`F9`）、条件断点 / 日志点、单步跳过 / 进入 / 跳出（`F10` / `F11` / `Shift+F11`）、继续（`F5`）、监视表达式、调用栈、
  变量树（左侧运行和调试栏）、调试控制台；`setBreakpoints` 返回 `verified: false` 时把适配器给出的原因写进底部「调试」页；
  断点 / 条件断点 / 日志点随当前工作区会话自动保存，重新打开同一文件夹（或重启 Quanta）时自动恢复
- 底部面板分为 **终端 / 输出 / 调试 / 问题 / 端口**：**输出**只显示程序屏幕输出（stdout/stderr，运行当前文件 / 运行 C++ 程序 /
  调试程序的输出）；**调试**页专门接收停住原因、栈顶、变量/求值、异常断点与 `[dap]` 日志，并提供命令输入行：
  输入表达式或 gdb 指令回车（如 `info locals`、`bt`）通过 DAP `evaluate(context=repl)` 求值并显示结果，支持历史 `↑/↓`、
  `Esc` 回编辑器；`Ctrl+Shift+Y` 或调试菜单 **打开调试控制台** 可聚焦输入行；
  左侧「运行和调试」的断点列表支持右键「删除断点」/「删除所有断点」
- 默认 gdb DAP 在 POSIX 下通过 launch env 注入 `LD_PRELOAD=libstdbuf.so` 与 `_STDBUF_O=0/_STDBUF_E=0`，
  调试时被调程序的无缓冲输出也实时进入「输出」；单步/暂停时如果正在看「输出」页会保持当前页不跳回「调试」
- 调试暂停时支持鼠标悬停在变量/表达式上显示当前值（`name = value (type)`，复杂结构只显示最外层摘要）；
  简单类型（整数/浮点/布尔/字符/字符串等）在源码中各出现行的行末实时显示 `变量 = 值`，单步改变量后同步刷新；
  左侧变量面板支持点击复杂变量逐级展开子成员（DAP `variablesReference`）；
  C++ 同名遮蔽变量按词法作用域（`{}`、`for` 初始化）分别绑定内外层值，外层行不会跟着内层同名变量误变
- 异常断点：调试菜单可切换未捕获 / 已捕获异常断点，按适配器 `initialize` 声明的过滤器能力映射
  （`debugpy` 用 `uncaught` / `raised`，`gdb` 用 `throw` / `catch` 近似）；适配器未声明过滤器时明确提示，不发送非法 filter
- 调用栈支持切换帧：切帧后清空上一帧的变量 / 监视 / 求值上下文并重新请求，编辑器跳到对应源码行
- 顶部菜单分为「生成」（C++ / Python 两组）与「运行」：生成菜单放新增配置、构建项目/清理重建与 IPython 面板开关；
  运行菜单集中调试控制（继续 / 暂停 / 下一步 / 进入 / 跳出 / 选择运行项目 / 重启 / 停止）、C++/Python 非调试运行、IPython 操作与调试工具；
  `Alt+R` / `Alt+D` 打开运行菜单。
  调试中编辑器右上角显示浮动调试工具栏（继续 / 下一步 / 进入函数 / 跳出函数 / 重启 / 停止）。
  运行任务（`Ctrl+Shift+B`）等仍保留在命令面板与快捷键中；C++ 项目统一走 CMake 配置/构建，不再提供单文件 `g++` 直编入口
- 生成菜单提供 **新增 C++ 配置…**、**新增 Python 配置…**，只向 `.quanta/launch.json` 追加配置：
  自动生成 / 更新 `.quanta/launch.json`（Quanta 自己的配置，不写 VS Code 的 `.vscode/launch.json`），
  同一个文件里同时包含 C++（`cppdbg`）与 Python（`debugpy`）配置；旧工程若只有 `.vscode/launch.json`
  仍可兼容读取，首次生成/更新时会把内容迁移到 `.quanta/launch.json` 且不改动旧文件；
  重复添加按 CMakeLists / buildDirectory / target 或 Python program 去重并保留已有配置与自定义字段。
  生成的 C++ 配置含 `program: "${command:cmake.launchTargetPath}"`、`cwd: "${workspaceFolder}"`、
  `cmakeLists`、`buildDirectory`、`target`、`buildTarget`、`buildType`、`MIMode: "gdb"`、`setupCommands`；Python 配置含 `program`、`cwd`、`args`、`env`、`stopOnEntry`、`justMyCode`
  运行菜单提供 **选择运行项目…**（C++/Python 统一入口：切换已有配置，或修改当前 C++ 配置的 CMake 目标 / 当前 Python 配置的 `.py` 文件，并写回已有 JSON 配置）、
  **非调试运行 C++ 程序**（运行选中 C++ 配置的已构建产物，缺失时提示先 F7 构建，不再回退单文件 `g++`）、
  **非调试运行 Python 文件**、**在 IPython 中运行当前文件**、**发送到 IPython**、**重启 IPython（清空变量）**、
  **清空 IPython 控制台** 与 **附加到 Python 调试端口…**
- `launch.json`：`program` / `envFile` / `env` / `environment` 数组 / `cwd` / `preLaunchTask` / `stopOnEntry`（兼容 `stopAtEntry`）/
  `justMyCode`（配置项优先于顶层）均可配置；相对 `program` 按 `cwd`（否则工作区根）解析为绝对路径，
  `cwd` 缺省为打开的工作区根。`${command:cmake.launchTargetPath}` 由 `buildDirectory` + `target` 推导目标可执行文件；
  `${command:cmake.getLaunchTargetDirectory}` 在 Quanta 中按打开的工作区目录解析（主运行目录）。
  `buildTarget` 为 `"ALL"` 或某个 CMake target（`F7` 构建整个工程或指定子目标）；`buildType` 为 `"Debug"` /
  `"Release"` / `"RelWithDebInfo"` / `"MinSizeRel"`：与已有 `CMakeCache.txt` 类型一致时只增量构建，不一致时自动重配为该类型。
  调试引擎由配置的 `type` 决定（`cppdbg` / `debugpy`），因此活动文件是 `.cpp` 时也可调试选中的 Python 配置，反之亦然；
  显式 `program` 由项目构建 / preLaunchTask 产出，不再被单文件 `g++` 覆盖，头文件在显式 `program` 下也可 `F5`；
  支持「选择调试配置…」与 Python attach（`debugpy.listen` host:port / `request: attach`）
- 内置 JSON 格式化只自动作用于 `.quanta/launch.json`，打开与保存时都会整理为可读格式；含注释的 JSONC
  不会自动改写（避免丢注释），其它 `.json` 文件即使开启 `format_on_save` 也不会自动格式化
- 非调试运行 Python 文件（`Ctrl+F5`）、端口面板；
  `-fdiagnostics-color=always` 的 ANSI 彩色诊断在解析时剥离转义后也能进入问题面板（输出面板保留原始文本）；
  程序输出实时流式显示（POSIX 下用 `stdbuf -o0 -e0` 把子进程及后代 stdout/stderr 改为无缓冲，`printf`/`std::cout`
  不用等进程退出就能在「输出」看到；Windows 管道仍可能受 CRT 块缓冲影响）；「输出」文字支持鼠标拖选，
  `Ctrl+C` 或右键「复制」复制选区；调试运行的 C++/Python 程序有 stdout/stderr 时结束后保留「输出」页展示结果
- 项目构建：`F7` 构建 / `Ctrl+F7` 清理重建；多 CMake 工程时按「选择 C++ 构建目标…」、`launch.json` 中 cpp 配置的
  `cmakeLists` / `buildDirectory` 或文件树右键指定的 CMakeLists 构建（“指哪构建哪”），没有配置时回退工作区根
  `CMakeLists.txt` / `Makefile`；文件树右键 `CMakeLists.txt` 提供「构建该项目」「清理并重新构建」「设为当前 C++ 构建目标」
  「新增 C++ 配置…」；
  已配置的 `build/CMakeCache.txt` 沿用原配置（保留用户选定的 Release 等 `CMAKE_BUILD_TYPE`），只在首次配置时写 `Debug`。
  编译错误进问题面板；`Alt+O` 在同名头文件 / 源文件之间切换
- **底部 CMake 状态栏（类似 VS Code CMake Tools）**：打开带 CMake 工程或 cpp 配置的工作区时，最底部状态栏在
  git 段之后显示可点击项：`CMake: <工程>`（选择 CMakeLists/配置）、`构建: <ALL|target>`（构建目标）、
  `调试: <target>`（调试可执行目标）、`类型: <Debug|Release|...>`（构建类型），以及 `生成` 和 `▶` 动作按钮
  （分别执行构建、启动调试）；当前/默认构建工程的 `CMakeLists.txt` 在文件树中加粗黑体，多工程切换后加粗跟随所选工程。
  点击选择后立即写回
  `.quanta/launch.json` 对应字段并刷新状态栏；`F7`/`Ctrl+F7` 按所选工程、target、buildType 构建（`buildType`
  与 cache 不一致时自动重新配置，`target` 非 ALL 时加 `--target`），`F5` 按所选调试 target 的 program 启动。
  直接编辑/保存 `.quanta/launch.json` 里的 `cmakeLists` / `target` / `buildTarget` / `buildType` 后，状态栏同步反映；
  Python-only 或没有 CMake 工程时不显示这些段。
- **状态栏 Git 分支与 Git Graph / 右下角 Python 解释器**：左侧显示当前分支、同步/改动计数与 `Git Graph`（点击打开提交图谱），
  点击分支名打开分支管理（切换、新建、合并、变基、重命名、删除、标签等）。右下角显示当前生效的 Python 默认解释器路径，
  点击可选择候选（`.venv` / 设置 / PATH / `pythonInterpreter`）或输入路径、恢复自动发现；选择会写回
  `.quanta/launch.json` 顶层 `pythonInterpreter`（优先级高于 `.vscode/settings.json` 的 `python.defaultInterpreterPath`、
  `.venv` 与 PATH 的 `python3`），之后的新 Python 运行/调试/LSP/IPython 均使用该解释器（已在运行的 IPython 需重启生效）；
  手工编辑保存 `pythonInterpreter` 后状态栏同步刷新。
- **发送到 IPython** 与右侧 IPython 控制台：选中代码直接进 IPython，适合边看行情边试因子；详见下一节

### IPython 与数据分析

- **项目解释器与启动**：IPython 优先使用项目解释器（`.quanta/launch.json` 顶层 `pythonInterpreter`，
  否则 `.vscode/settings.json` 的 `python.defaultInterpreterPath`，再否则自动发现 `.venv` / PATH `python3`）运行 `-m IPython`，并带 `--no-banner` 启动；
  项目解释器没有 IPython 时提示并回退系统 `ipython` / `ipython3`，都没有则退回项目解释器 `-i`
- **Spyder 式右侧 IPython 面板**：默认隐藏；活动栏第 5 个图标、**视图 → IPython 面板**、`Ctrl+Shift+X` 或运行菜单
  **IPython 面板** 打开。右侧 dock 上半部是变量 / 图面板（列出变量名 / 类型 / 形状 / 摘要与 matplotlib 图），
  下半部是专用 IPython 控制台（独立于底部终端，标签栏有重启 / 清空 / 关闭按钮，支持右键菜单、滚轮、焦点隔离与 `F6` 切换）。
  点击变量打开只读预览标签（DataFrame 等带 `head` / `to_string` 的对象显示最多前 30 行只读表格），点击图打开 PNG 预览。
  上半部变量/图面板右上角 `×` 可关闭隐藏，隐藏后控制台占满整个 dock；控制台标题栏的「数据」按钮可重新显示变量面板；
  宽度可用左侧分隔线拖拽（最小 280，最大给编辑器留至少 200px、上限 1100px，可远超旧 600 限制）；与底部面板 / 侧栏的右侧停靠互斥
- **显隐与后台运行**：关闭 / 隐藏右侧 IPython 面板只隐藏视图，**不杀 IPython 进程**，后台继续运行并接收输出，直到整个 Quanta 退出才回收；
  再次打开复用同一会话（变量保留）；控制台退出后再次发送 / 运行会自动在同一控制台重启并丢弃旧输入；
  面板标题栏「重启」会清屏、清空变量/图并重装数据桥接，「清空」只清屏不清变量
- **发送与运行**：Python 编辑器里默认 `Shift+Enter` 把当前行 / 选区发送到右侧 IPython 控制台（`Ctrl+Alt+Enter` 仍保留）；
  Python 编辑器右键菜单：无选区时「在 IPython 中运行当前文件」（`%run -i`），圈选代码时「在 IPython 中运行选中代码」
  （`exec(选区)`，并保留选区）；
  右侧控制台里 `Shift+Enter` 执行当前输入；运行菜单 **在 IPython 中运行当前文件**
  先保存脏文档，再用 `%run -i` 在控制台里运行并留在同一会话继续查变量（不抢编辑器焦点）
- **右侧 IPython 面板布局**：面板从菜单栏下方一直顶到底，关闭顶部「IPython 数据」变量区后控制台标题立即贴顶；
  状态栏右下角的 `Python: <解释器路径>` 始终贴窗口最右，`UTF-8 / LF / Python` 等编辑器状态也右对齐到它左侧，
  不被右侧面板挤到中间；活动栏使用蓝黄双色 Python 标志。
- **IPython 控制台补全**：在右侧 IPython 控制台输入时停顿约 180ms 自动弹出候选列表（查询运行中的 IPython 命名空间，
  变量/属性/内置名可用；`Tab` 请求或接受当前候选、`↑/↓` 选择、`Esc` 关闭候选、鼠标可点选），接受时用退格替换当前前缀；
  桥接启动脚本通过工作区缓存目录的请求/响应文件提供后台补全（不影响普通 IPython 会话）。
- **数据桥接**：启动 IPython 时显式用 `--InteractiveShellApp.exec_files` 加载桥接脚本（不依赖 Windows/IPython
  对 `IPYTHONDIR/profile_default/startup` 的自动发现）；每次 cell 结束时（`post_run_cell`）写一次变量与图快照；
  matplotlib 通过环境变量 + `matplotlibrc` + 启动脚本三层锁死 `Agg` 后端，屏蔽 `plt.show()` / `plt.pause()` /
  `Figure.show()` / 后端切换并关闭交互模式，`df.plot()` 等绘图在内嵌保存 PNG 后立即返回 IPython 提示符，
  Windows 上不会弹出 GUI 窗口阻塞输入（`MPLCONFIGDIR` 指向 Quanta 缓存目录，最多保留最近 10 张，每次 cell
  结束保存后关闭 figure）。桥接变量是 cell 级只读快照，不是 Jupyter kernel：不支持变量改值、执行中实时刷新或多会话内核；
  多窗口共用同一工作区桥目录，后写者覆盖；跨 cell 复用同一 figure（如 `plt.gcf()`）会受关闭 figure 影响

### 工作区

- 文件树：新建 / 重命名 / 删除 / 复制粘贴 / 在文件树中定位，90+ 扩展名与 26 个特殊文件名都有图标
- 内置终端（[libghostty-vt](https://ghostty.org/) 内核）：多标签、拆分、终止；备用屏（`vim` / `btop` / `htop` / `ipython` 正常）、
  24-bit TrueColor、`OSC 0/2` 标题、`OSC 7` 目录继承、`OSC 52` 剪贴板、括号粘贴、终端内搜索、
  `Ctrl+Click` 跳 `file:line:col`、DEC 2026 同步锁帧 + 脏行增量重绘；输出面板分类（编译 / 调试 / 任务 / Git）
- Git：状态、暂存、提交、分支切换、拉取 / 推送 / 同步、逐行 blame
- 全局记忆：记住上次打开的工作区、最近工作区（≤10）、最近文件（≤20）

### 外观

- 6 套内置主题：**Spyder**（默认，迁移自 VS Code 的 spyder-theme-light 配色）/ Quanta Light / Quanta Dark / Monokai / Solarized Light / Solarized Dark
- 主题、语言、快捷键全部是可扩展的独立模块（见下文）
- 禅模式、可隐藏活动栏 / 状态栏 / 侧边栏 / 面板，面板可停靠右侧
- 亚行平滑滚动与保留帧脏区重绘（X11 走客户端光栅缓冲 + `XPutImage`，macOS 走 4 槽 IOSurface 零拷贝）
- 设置页与差异视图都是顶栏一等标签页（可分屏、`Esc` / `×` 关闭，`Alt+Z` 统一 Word Wrap）
- 代码区、终端、差异视图用 JetBrainsMono Nerd Font Mono（中英文混排自动切换 CJK 字体），菜单/侧栏/设置页等界面文字用随仓库带的 Allo 比例字体（© Josh Puckett，基于 Inter），
  界面图标用自带的 Bootstrap Icons 子集字体

<div align="center">
  <img src="assets/screenshot-monokai.png" width="880" alt="Quanta Monokai 主题">
  <br>
  <sub>Monokai（默认主题截图）</sub>
  <br><br>
  <img src="assets/screenshot-spyder.png" width="880" alt="Spyder 主题">
  <br>
  <sub>Spyder（应用默认主题）</sub>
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

Windows 无需手动安装：CMake 首次配置会自动下载官方
`ghostty-vt-1.0.2-x86_64-windows-gnu.zip` 到 `build/_deps/ghostty-vt`（SHA-256 校验）。
也可以把 zip 解到 MSYS2 的 `ucrt64` 前缀；macOS 用 `...-aarch64-macos.tar.gz`（或 Intel 包）。
CMake 会自动在 `$HOME/.local`、`/usr/local` 里找，也可以用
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

发布包是一个 zip：`quanta.exe` + `assets/` + 需要的运行库 DLL + `quanta-agent-linux-x86_64`，解压双击即可。
其中 Linux agent 用于 SSH 远程开发，连接时自动上传到远端 `~/.cache/quanta-agent/<版本>-<架构>/`。
从源码构建的 Windows 版本默认不带 agent，可把 Linux 构建出的 `quanta-agent` 复制为
`build/quanta-agent-linux-x86_64`，或用环境变量 `QUANTA_AGENT_PATH` 指定其路径。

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
| 选择所有出现 | `Ctrl+D` | 添加下/上光标 | `Ctrl+Alt+↓` / `Ctrl+Alt+↑` |
| 开始调试 / 继续 | `F5` | 切换断点 | `F9` |
| 单步跳过 / 进入 | `F10` / `F11` | 下一个问题 | `F8` |
| 放大 / 缩小字号 | `Ctrl+=` / `Ctrl+-` | 禅模式 | `Ctrl+K Z` |
| IPython 面板（变量 / 控制台） | `Ctrl+Shift+X` | 发送到 IPython | `Shift+Enter`（兼容 `Ctrl+Alt+Enter`） |
| 在 IPython 中运行当前文件 | 运行菜单 | 选择运行项目 | 运行菜单 |
| 构建项目 / 清理并重新构建 | `F7` / `Ctrl+F7` | 新增配置 | 生成菜单 |
| 打开运行菜单 | `Alt+R` / `Alt+D` | 非调试运行 Python 文件 | `Ctrl+F5` |

## 配置

所有配置都在工作区内的 `.quanta/` 目录，随项目走、可进版本库：

| 文件 | 作用 |
| --- | --- |
| `<工作区>/.quanta/settings.json` | 当前工作区的编辑器设置（保存时自动写回） |
| `<工作区>/.quanta/` | 会话、搜索历史等运行期状态 |
| `<工作区>/.quanta/launch.json` | C++ / Python 运行与调试配置（可由运行菜单自动生成/更新；兼容读取旧 `.vscode/launch.json`） |
| `~/.config/quanta/state.json` | 跨工作区记忆：上次工作区、最近工作区、最近文件 |
| `~/.config/quanta/keybindings.json` | 自定义快捷键（全局，不在项目里） |

`settings.json` 的键：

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

内置：`Spyder`（默认，VS Code spyder-theme-light 配色迁移）、`Quanta Light`、`Quanta Dark`、`Monokai`、`Solarized Light`、`Solarized Dark`。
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

`quanta_workspace_test` 会按本机工具自动跑真实回归；可用环境变量指定工具 / 解释器（未设置或工具缺失时对应用例 SKIP）：

```bash
# 真实工具 / 数据环境示例（按本机路径调整）
QUANTA_TEST_PYTHON="$(command -v python3)" \
QUANTA_TEST_CXX_DAP=1 \
QUANTA_TEST_PYLSP=pylsp \
QUANTA_TEST_DATA_PYTHON="/opt/anaconda3/bin/python" \
./build/quanta_workspace_test
```

- `QUANTA_TEST_PYTHON`：带 `debugpy` 的 Python 解释器（Python 调试 / attach）
- `QUANTA_TEST_CXX_DAP=1`：允许 C++ DAP 实机回归（macOS 非交互会话需要；Linux 仍要求 PATH 有 `gdb`）
- `QUANTA_TEST_PYLSP`：真实 Python LSP 回归使用的 `pylsp` 命令（未设置时默认尝试 PATH 上的 `pylsp`）
- `QUANTA_TEST_DATA_PYTHON`：带 IPython（可选 pandas / matplotlib）的解释器，用于真实 IPython 数据桥接回归；未设置时回退 `QUANTA_TEST_PYTHON` / 系统 Python / `ipython3`

`quanta_workspace_test` 走各平台自己的 `platform/` 实现（Linux 用 posix/x11，Windows 用 win32，macOS 复用 posix + cocoa），
所以三个平台都要各跑一遍。Linux 另有 `quanta_posix_test`（目录监听）、Windows 另有
`quanta_platform_test.exe`（进程、端口、编码、原生对话框）。Linux CI 现在会在 `xvfb-run -a` 下构建并运行
`quanta_workspace_test`（日志写入 `workspace-test.log`；gdb / clangd / clang-format / python3-pylsp /
python3-ipython / python3-debugpy / python3-venv 等可选包逐个安装，缺包时 warning，对应集成用例 SKIP）。

详见 [AGENTS.md](AGENTS.md)（给后续贡献者 / AI 的工程约定与扩展指南）。当前阶段的后续任务与验收标准见 [NEXT_STEPS.md](NEXT_STEPS.md)。

## 维护计划

三端（Linux / Windows / macOS）已经跑通，不追大而全、不做插件生态；按「修 bug、磨流畅度、顺手」慢慢推：

- [x] IPython 数据面板：变量摘要 / DataFrame 只读表格预览 / matplotlib 图列表与 PNG 预览
- [x] Spyder 式右侧 IPython 面板：变量/图上 + 控制台，关闭后台继续运行、可重启/清空
- [x] 运行/调试菜单分类、`.quanta/launch.json` 一键生成 C+++Python 配置、多 CMakeLists 指定构建与按配置调试、CMakeLists 文件树右键
- [x] 内置 JSON 格式化（仅 `.quanta/launch.json` 自动格式化，其它 JSON 手动）
- [x] `launch.json` 显式 `program`（含相对路径、头文件 F5）/ 异常断点映射 / 调用栈切帧上下文
- [x] `WorkspaceEdit` 未打开文件落盘与已打开标签路径等价匹配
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
- [md4c](https://github.com/mity/md4c) — Markdown 解析（CommonMark 0.31.2 + GFM 扩展，v0.6.0；MIT，许可见 [third_party/md4c/LICENSE.md](third_party/md4c/LICENSE.md)）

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

[MIT + No Capture License (MITNC-1.1)](LICENSE) © Quanta contributors（[@kangseung](https://github.com/kangseung) & [@Zhu-Aemon](https://github.com/Zhu-Aemon)）
