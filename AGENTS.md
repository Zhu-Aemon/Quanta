# AGENTS.md — Quanta 工程约定

> 给接手这个仓库的贡献者和 AI 助手。读完这一页就能开工，不需要先读 2 万行代码。
> 用户级通用准则（回答格式、语言、提交习惯）在 `~/.agents/AGENTS.md`，这里只写 **Quanta 特有**的东西。

---

## 1. 项目定位（决定取舍）

- **是什么**：C++20 写的原生代码编辑器。界面全部自绘（Cairo；窗口层 Linux 走 X11、Windows 走 Win32），
  不引 Qt / GTK / wxWidgets / Electron。
- **给谁用**：写 C++ 和 Python 的人，尤其是量化研究：改代码 → 编译 → 下断点 → 跑一遍 → 进 IPython 试因子。
- **做多深**：C++ / Python 要做到「完整闭环」（LSP + DAP + 终端 + REPL）；JSON / Markdown / HTML / CSS 只要
  能看清、有高亮、有基本提示，**不需要**运行能力、不需要智能补全。
- **不做什么**：插件系统、扩展市场、远程开发。先把内置体验做扎实。

**性能基线**：冷启动 < 150 ms，空闲内存 < 40 MB，10 万行文件滚动不掉帧。任何改动破坏这三条都要重新考虑。

## 2. 目录与分层铁律

```
src/core/       纯逻辑（文档模型、高亮、LSP/DAP 客户端协议、JSON、文件树）
src/ui/         自绘控件（只依赖 ui::Painter 抽象）
src/platform/   唯一碰 OS API 的地方；公共头（process/shell/subprocess/exec/ports/encoding）是平台抽象，
                实现分 posix/、x11/（Linux）与 win32/（Windows）
```

- `core` **不许** include `ui` 或 `platform`。
- `ui` **不许** include `platform`，也不许直接调 X11 / POSIX / Win32（需要就抽象成回调，由入口注入）。
- 新增平台 = 新写一个 `platform/<os>/`，实现 `platform/*.h` 那套接口，并提供自己的 `main_<os>.cpp`。

违反分层的代码一律不合并，哪怕能跑。

## 3. 构建与运行

```bash
cmake -B build -S .              # 首次或改了 CMakeLists.txt
cmake --build build -j"$(nproc)" # 增量 2–4 秒；CMakeLists.txt 是**显式源文件列表**，新增文件必须登记
./build/quanta                   # 打开上次的工作区
./build/quanta 文件路径           # 直接打开
./build/quanta --theme Monokai   # 指定主题
```

Windows（MSYS2 `ucrt64` 环境，`-G Ninja` 更好用；`quanta.exe` 是 GUI 子系统程序）：

```bash
cmake -B build -S . -G Ninja
cmake --build build
./build/quanta.exe --png frame.png samples/demo.cpp    # 无头出图，和 Linux 行为一致
cmake -B build -S . -DQUANTA_BUILD_TESTS=ON            # 可选：平台层自测
./build/quanta_platform_test.exe
```

Windows 上跑自测时把 `TEMP`/`TMP` 指向纯 ASCII 目录（例如 `mklink /J C:\qtest-tmp <仓库>\build\tmp`
后用 `C:\qtest-tmp`）。测试的临时目录建在 `TEMP` 下；中文路径的编译/调试回归靠 ASCII 影子目录
覆盖（见第 9 节），不再依赖 ASCII 临时目录。`QUANTA_TEST_PYTHON` 用相对路径（如
`build/agent/dap-venv/bin/python.exe`）：`getenv` 按系统代码页返回，中文绝对路径会变成乱码。

版本号不手写、不提交：CMake 默认从 `git describe` 推导；CI 在 tag 构建时直接用
tag（去掉 `v`），main 构建显示 `0.2.0-N-g<hash>` 这类描述。发布就是把 `vX.Y.Z`
tag 推上去，About 面板和二进制里会自动带同一版本。

依赖（Linux）：`libcairo2-dev libx11-dev libjpeg-dev libwebp-dev cmake g++`（g++ ≥ 13）。
依赖（Windows）：MSYS2 的 `ucrt64` 环境 —— `mingw-w64-ucrt-x86_64-gcc`（≥ 13）、`cmake`、`ninja`、
`mingw-w64-ucrt-x86_64-cairo`、`-fontconfig`、`-libwebp`、`-libjpeg-turbo`。
终端用 ConPTY（Win10 1809+），编码转换用 UCRT 的 `MultiByteToWideChar`，不需要 iconv。
可选运行时：`clangd`、`pylsp`、`debugpy`、`ipython3`/`ipython`、`gdb ≥ 10`、`git`。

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
- `MenuBar::draw` 会把弹层收在窗口内；超高条目逐条滚动，超宽菜单限宽并向左收。
- 命令面板 / Picker / 右键菜单是三套不同控件，别混用：`Picker` 带过滤输入，`ContextMenu` 只有条目。
- 快捷键分发顺序：用户 keymap → 输入焦点控件（查找框/终端/编辑器）→ 全局 if 链。改这里容易导致输入法吞字。

## 8. 提交规范

- 提交信息用中文，一句话说清「改了什么 + 为什么 + 怎么验证」。
- 一个提交一个逻辑变更；格式化、重排、重命名分开提交。
- 提交前 `git status` / `git diff --stat` 逐个看，`build/`、`*.log`、临时截图不进仓库。
- 改完跑一次 `cmake --build build -j"$(nproc)"`，确认 `[100%] Built target quanta`。
- **每次发版（打 `vX.Y.Z` tag）前必须在 `CHANGELOG.md` 顶部新增同名小节，写清本次版本更名的简要说明**；
  `.github/workflows/build.yml` 的 `release` job 必须从 `CHANGELOG.md` 提取该小节并用 `gh release create --notes-file`
  发布到 GitHub Release 页面，不得只用 `--generate-notes` 或空说明；缺少当前 tag 的说明时发布步骤必须失败。

## 9. 当前已知限制

- Windows 平台层已可用（Win32 窗口 + ConPTY 终端 + 剪贴板 + 端口扫描）；IME 组字窗/候选窗已跟随
  光标定位，仍建议用真实微软拼音/搜狗做一次端到端确认。
- Windows 非 ASCII 路径（中文/Emoji）已用 %TEMP% 下的 ASCII junction 影子目录绕过：
  单文件编译用相对名，gdb 在影子目录里跑 DAP，栈帧/诊断路径映射回真实文件。
  影子目录建不了时会退回旧行为并明确提示。
- Windows 长路径已支持：`core::io_path` 给超长绝对路径加 `\\?\` 前缀，平台层用
  FindFirstFileW 实现目录枚举、remove_tree/copy_tree 做递归删除/复制；文件树、搜索、
  快速打开、打开/保存、树内删除/复制/重命名都走这套。编译/调试对非 ASCII 或超长工程
  自动建 ASCII junction 影子目录（mklink 目标可带 `\\?\`），gdb 在短路径里跑；LSP 的
  进程 cwd 用影子目录，initialize rootUri/文件 URI 仍用真实路径（LspClient::start 第三个参数）。
  不要对 `\\?\` 路径用 std::filesystem::directory_iterator/remove_all（libstdc++ 会返回
  错误内容或死循环）。可执行文件通过 quanta.rc 嵌入 longPathAware=true 清单，shell/文件对话框
  在系统开启长路径设置后也能处理超长路径。未验证：原生文件对话框在超长工程路径下的行为。
- LSP 组帧支持 Content-Length 后带 Content-Type 等额外头（pylsp 会带）；真实 clangd /
  pylsp 回归覆盖定义、悬停、引用、补全（缺工具自动 SKIP）。代码操作请求会带
  CodeActionContext.diagnostics（与本行相交的诊断），initialize 声明 CodeAction literal 与
  workspace.applyEdit；真实 clangd 的 insert ';' quickfix 已端到端验证（Ctrl+. → 应用 → 保存）。
  大纲与文件符号（Ctrl+Shift+O）优先用 LSP documentSymbol，服务器无结果/超时回退本地解析；
  折叠区间优先用 LSP foldingRange，版本失效后退回缩进启发式。
- 真实调试回归：gdb（中文/超长路径）与 debugpy 覆盖断点、局部变量、求值、继续退出；
  Python attach 已支持：运行 > 附加到 Python 调试端口…（host:port），连 debugpy.listen 暴露的
  DAP 端口，断点/变量/求值可用；launch.json 的 `request: attach` + `connect.port` 同样走 attach。
  「选择调试配置…」可从 launch.json 多个配置里挑一个，后续 F5 优先用它。
  gdb 的 DAP 没有 attach 请求；gdb -p 需要 SeDebugPrivilege，普通权限实测 Access denied，
  因此 C++ attach 暂不可用；compound 调试未做。
- 外部文件变化：Windows 用 ReadDirectoryChangesW（platform/watch.h）监听工作区根，
  变化后立即触发 disk_tick；POSIX 用 inotify 递归监听（新目录自动挂载），CI 的
  quanta_posix_test 覆盖监听回调。监听线程回调只置
  atomic 标志，不能在里面碰 UI。
- tasks.json：支持 `dependsOn` 顺序、顶层 `dependsOrder: parallel`（依赖图互不共享；
  共享子任务/嵌套 parallel 明确报错；没有并行宿主时顺序执行并提示）、`inputs`
  （promptString/pickString）和 `options.envFile`；launch.json 也支持 `envFile`。
  `compound` 调试还没做。并行任务使用 Workspace::process_host_factory 注入的宿主。
- 编辑器分组不支持拖拽重排，没有并排比较视图。
- 批量编辑（全部替换/多光标）已走 Document::apply_edits，一次重建行索引、一步撤销；
  查找高亮按命中表二分到可见行。语法高亮按行首状态增量重扫（编辑后从脏行扫到状态
  稳定点，括号深度也增量更新）；只有版本跳变/批量编辑/找不到稳定点才全量回退，大文件
  全量回退仍有 300ms 防抖。大文件（>256KB）查找有 90ms 防抖，扫描仍在 UI 线程。
- POSIX 子进程已把 stderr 分流到 /dev/null、忽略 SIGPIPE、写管道有 250ms 上限、停止时先 SIGTERM
  再 SIGKILL（不再无限 waitpid）；Windows 子进程用句柄白名单 + Job Object。Linux CI 增加
  Xvfb 窗口冒烟（真实 X11 窗口创建 + 事件循环），子进程细节仍未全部自动化测试。
- 撤销栈是整文本快照，按 200 步 + 32MB 裁剪；本地历史写失败会打印 stderr，但不影响保存。
- 热退出恢复快照在 `.quanta/recovery/<hash>.txt`（settings.json 只存索引）；旧版内嵌格式仍能读。
- 保存是「写临时文件 → 核对长度 → fsync → 原子替换」；目标是符号链接时写真实目标，
  保留链接本身。没有实现目录 fsync（Windows 无对应语义）。保存前可选删除行尾空白/
  补最终换行/调用格式化器（设置面板「文件与缩进」与 .quanta/settings.json）。
- IPython 输出里的 `In [n]:` 提示符未着色。
- 插件机制刻意未做。

## 10. 汇报格式

完成一轮改动后按三行汇报：`改动：` / `验证：` / `待确认：`。没验证过的不要写「应该没问题」，
直接写「未验证 + 原因」。
