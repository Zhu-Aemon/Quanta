# QUANTA 后续任务

> 更新时间：2026-12-05。
>
> 当前版本是一个可继续迭代的阶段节点，不代表已经完整复刻 VS Code。目标仍是：原生 C++20、界面流畅、默认功能可靠，并把 C++ / Python 开发闭环做扎实。插件系统和扩展市场仍不在近期范围内。

## 当前阶段基线

已实际完成或通过回归的主要内容：

- Windows 原生打开文件、选择文件夹、另存为；覆盖中文、空格、取消和初始目录。
- 编辑器 Unicode 光标与选择、Emoji 字素簇、多光标、撤销/重做、保存点脏标记和视图恢复。
- 文件树新增、删除、重命名、复制移动、多选、筛选、键盘导航及外部变化同步。
- 终端中文、宽字符、ANSI 控制序列、搜索、分屏标签和缓冲上限。
- 工作区搜索替换、设置持久化、会话恢复、LSP 请求隔离、C++ / Python 调试与任务链。
- Windows CI 跑完整的 core / ui / platform / workspace 四套回归（安装 gdb 与 debugpy）；
  对话框用例在无桌面 runner 上跳过，真机按窗口类（而不是标题）驱动，20 秒兜底不会拖死 job。
- 数据安全：脏文档切换编码不再重读磁盘覆盖编辑；GB18030 自动检测必须能逐字节还原；
  Windows 编码器转换失败会真正返回失败而不是静默写 '?'；JSON 有嵌套深度/数字/代理项限制。
- 编辑器：中文按码点算词（Ctrl+Backspace 不再吞整行）、嵌套折叠逐层展开、查找命中在文档
  版本变化后失效并重新定位（替换不再按旧偏移改错位置）、REPL 只在显式聚焦时接管键盘、
  分屏点标签同步焦点侧、Ctrl+K 组合前缀不会残留、侧栏搜索 Esc 回到编辑器。
- 新功能：F7 按工作区 CMakeLists.txt / Makefile 构建整个项目（Ctrl+F7 清理重建），
  Alt+O 在同名头文件/源文件之间切换，命令面板与菜单同步入口。
- DiffView 改为行级 LCS 对齐（先剪头尾、中间段 LCS、连续删/增配成 Change），
  中间插一行不再把后半段全部标成改动；超大差异退化为按位置配对并限制内存。
- 调用层级（Shift+Alt+H）：prepareCallHierarchy → 选调用者/被调用 → 列出符号与调用点，
  选中直接跳转；符号项按服务器原始 JSON 回传，兼容 clangd 的私有字段。
- 类型层级（Shift+Alt+T）：prepareTypeHierarchy → 选父类型/子类型 → 列出类型定义并跳转。
- 大文件查找防抖：>256KB 的文档输入后 90ms 再扫描，避免每个按键都全量扫；小文件保持即时。
- 查找高亮：首个命中为零长度的正则（`^`/`\b`）不再关掉整层高亮，零长度命中画成小色块；
  「返回上一位置」按字节列恢复，中文行不再错位到行中。
- 数据卫生：「不保存退出」「不保存打开文件夹」「关闭脏标签」都会立即重写恢复快照，
  下次启动不会复活被明确丢弃的编辑；端口面板快捷键改为 Ctrl+Alt+O，
  Ctrl+Alt+P 留给「面板停靠右侧」（原来两个动作抢同一个键）。
- 保存事务：临时文件写完后核对实际长度、fsync/FlushFileBuffers 刷盘，再做原子替换；
  目标是符号链接时写链接指向的真实文件，不再把链接本身替换成普通文件。
- 保存前可选删除行尾空白/补最终换行/调用格式化器（设置面板「文件与缩进」与
  .quanta/settings.json）；纯文本规整有单测，未开启时保存不改动空白。
- 列选择按视觉列对齐（CJK 两格、Tab 展开），多行剪贴板在多光标下按行分发；
  列选跨越中文行不再错位，矩形粘贴不会把整块内容塞进每一行。
- 真实 clangd 集成回归：定义跳转、悬停签名、引用、补全、签名帮助、重命名、调用层级
  （prepare + incoming）都对真实 clangd 23 验证；CI 的 Windows job 安装 clang-tools-extra，
  缺 clangd 时测试打印 SKIP。补全解析同时修正：clangd 的 label 前导空格不能带进插入文本，
  并支持只给 textEdit.newText 的服务器。
- 折叠区间优先用 LSP textDocument/foldingRange（编辑停手 300ms 请求，版本匹配才替换；
  版本变化后退回缩进启发式），真实 clangd 多行函数折叠回归通过。
- 文件符号（Ctrl+Shift+O）优先使用 LSP documentSymbol，超时/无结果回退本地解析。
- 大纲优先使用 LSP textDocument/documentSymbol（层级结构、选中行），在视图打开且 LSP 运行 250ms
  后请求；服务器没结果/超时/未运行则保留本地解析器大纲。
- 真实 pylsp（Python LSP）回归：定义/悬停/引用/补全全过。顺带修了组帧兼容性：
  服务器在 Content-Length 后带 Content-Type 等额外头（pylsp 就是）时不再被判非法长度。
- 代码操作请求现在带 CodeActionContext.diagnostics（只取与本行相交的诊断），initialize
  声明 CodeAction literal 与 workspace.applyEdit；真实 clangd 的 insert ';' quickfix 已端到端验证
  （Ctrl+. → 应用 → 保存）。
- 恢复快照改为独立文件 `.quanta/recovery/<hash>.txt`：settings.json 不再内嵌脏文档全文；
  旧格式（内嵌 text）仍可读取，保存/丢弃后自动清理过期快照。
- 真实 clang-format 回归：Ctrl+Shift+I 走完整「临时文件 → clang-format -i → 读回 → 写回文档 →
  保存」链路；缺工具时 SKIP。
- Document::apply_edits：一次应用多个非重叠编辑（单次重建行索引、单步撤销）；
  「全部替换」和多光标批量输入/删除都走批量路径。
- 语法高亮增量重扫：编辑后从脏行开始，按行首状态扫到稳定点再拼接旧片段；行状态和
  括号深度都增量更新，批量编辑/版本跳变/找不到稳定点才回退全量。随机 300 次编辑
  与全量结果逐片段一致，Markdown 代码块/HTML 注释/C++ 块注释/Python 三引号都有覆盖。
- 撤销栈按步数（200）+ 总字节（32MB）裁剪；本地历史目录/快照写失败会打印原因，
  不再静默重试上万次，也不会拖住保存。
- LSP 组帧能跳过协议流里的垃圾并拒绝非法/超大 Content-Length；DAP 继续/单步后清空失效帧、
  exited+terminated 只结束一次；Windows 适配器放进 Job Object，停止时整棵进程树一起退出。
- Windows 非 ASCII 路径：单文件编译/运行/F5 调试会在 %TEMP% 下建 ASCII junction 影子目录，
  用相对路径编译并让 gdb 在影子目录里跑；栈帧/诊断路径映射回真实文件。GitHub runner 与
  中文目录都验证过（GDB DAP 断点、继续、正常退出）。中文/超长路径的真实 gdb 用例还会检查
  局部变量 `value` 与求值 `value + 1 == 43`；真实 debugpy 用例检查局部变量与 `value + 10 == 11`。
- 运行菜单「选择调试配置…」列出 launch.json 全部配置，选中后 F5 使用该配置。
- Python attach：platform::TcpTransport 直连 `debugpy.listen` 的 DAP 端口，真实目标断点/
  求值回归通过；运行菜单提供「附加到 Python 调试端口…」；launch.json 的
  `request: attach` + `connect.port` 也会走 attach。
- 全局搜索支持 `.vscode/settings.json` 的 `search.exclude` / `files.exclude`（VS Code 风格 glob，
  含 `**`、`!` 重新包含和目录专属规则）；替换支持保留大小写（侧栏 AB 开关、命令、查找栏 Alt+P）。
- 调试适配器异常退出（崩溃、被外部杀掉）会被检测：栈/变量/断点高亮复位，提示可重新 F5，
  正常 `terminated` 结束不会被误报；适配器退出后可以立即重启新会话。
- Python 运行、`py_compile` 与 REPL 显式要求解释器输出 UTF-8，中文 Windows 上不再出现 GBK 乱码。
- 100 万字节长行、10 万行滚动/编辑及终端持续输出的性能回归。

验证入口：

```bash
cmake --build build/agent -j"$(nproc)"
./build/agent/quanta_core_test.exe
./build/agent/quanta_ui_test.exe
./build/agent/quanta_platform_test.exe
QUANTA_TEST_PYTHON="build/agent/dap-venv/bin/python.exe" ./build/agent/quanta_workspace_test.exe
```

Windows / MSYS2 运行时需把 `C:\msys64\ucrt64\bin` 加入 PATH。`quanta_platform_test` 会实际弹出并关闭系统路径窗口。
Windows 上跑工作区/平台测试时把 `TEMP`、`TMP` 指向纯 ASCII 目录（本机验证用 `C:\qtest-tmp` 之类的 `mklink /J`
映射到仓库内临时目录）；gdb 18.1 的 DAP 只认系统代码页路径，中文临时目录会让 F5 调试测试误报失败。
`QUANTA_TEST_PYTHON` 也写成相对路径（`getenv` 按系统代码页返回，中文绝对路径会读出乱码），
相对路径会基于当前工作目录绝对化，debugpy 调试用到的中文路径仍正常。

## P0：可靠性与真实环境

### 1. 中文 IME 端到端验收

- 使用微软拼音和至少一种第三方输入法，验证组字、候选窗、提交、取消和移动光标。
- 覆盖中文与 Emoji 混排、长文本、水平滚动、自动换行、查找框、命令面板、文件对话框。
- 验证输入后撤销、保存、会话恢复，不得出现截断 UTF-8 或候选窗错位。
- 当前 Computer Use 不支持直接发送中文物理键，不能代替这项人工输入法验收。

### 2. Linux / X11 实际构建与回归

- 在干净 Linux 环境编译并运行核心、界面、工作区测试。
- 验证 POSIX 进程、终端、拖放、会话路径和 X11 输入法。
- Windows 上通过的共享逻辑不能代替 X11 窗口行为验证；优先纳入 CI。

### 3. 性能基线形成可持续记录

- 分别记录冷启动、空闲内存、打开大文件、连续输入、滚动和搜索的耗时/内存。
- 保留当前长行、10 万行和终端回归；新增改动不得只凭主观流畅度判断。
- 在真实低端机器上补一轮验证，区分 debug 与 release 构建。

### 4. 文件与进程失败路径补强

已覆盖（本轮）：调试适配器异常退出（平台层真实 `cmd` 进程 + 工作区假适配器），
文档/调试状态复位且可重启；保存失败与只读已有回归。仍待处理：

- Windows 长路径：打开/保存（core::io_path 给超长绝对路径加 `\\?\`）、文件树枚举
  （平台 FindFirstFileW，libstdc++ 的 directory_iterator 对 `\\?\` 会返回错误内容）、
  项目搜索、快速打开、文件树删除/复制/重命名都已支持；平台层另有 remove_tree/copy_tree。
  超长路径的编译/调试也走已有的 ASCII junction 影子目录（F5 真机回归命中断点/继续/退出）；
  LSP 同样用影子目录当进程 cwd、真实路径当 rootUri/文件 URI（clangd 长路径用例全过）。
  可执行文件嵌入 longPathAware=true 清单，shell/文件对话框配合系统长路径设置。
  未验证：原生文件对话框在超长路径下的行为。
- 中文目录下的 gdb 调试已修：通过 %TEMP% 下的 ASCII junction 影子目录编译与运行 gdb，
  栈帧/诊断路径映射回真实文件；真机回归覆盖断点命中/继续/退出，详见基线。
- 继续覆盖文件被独占占用、磁盘不足、网络路径/符号链接，以及外部并发修改下保存冲突的交互。
- 为关键崩溃路径增加最小复现，避免只修表面提示。
- 本轮对抗审查确认、尚未修复：compound 调试、长路径原生对话框、C++ attach（gdb -p 需要
  SeDebugPrivilege，普通权限 Access denied；gdb DAP 无 attach 请求）。
- 已修并有测试：本地历史快照失败会打印原因且只尝试 64 次（不再静默重试上万次）；
  撤销栈按步数 + 32MB 字节双上限裁剪；Windows 中文路径经 ASCII 影子目录编译/调试。
- 已修但 Linux 未实测：POSIX 子进程 stderr 分流、SIGPIPE、stop 超时升级 SIGKILL；
  Windows 子进程句柄白名单（只继承管道两端）与 Job Object（已用孙进程用例验证）。

## P1：对齐常用编辑与开发功能

### 1. 高级启动配置与任务兼容性

- `dependsOrder: parallel`、task `inputs`（promptString/pickString）、tasks/launch 的 `envFile`
  已支持（parallel 只限顶层且依赖图不共享；没有并行宿主时顺序执行并提示）。
  剩余：compound 调试。
- 每项都要有真实进程或适配器测试；不支持的字段必须明确提示，不能静默忽略。
- 增加更多 C++ 调试器配置和 Python 远程/附加场景的实际验收。

### 2. 编辑器与文件操作补全

- 编辑器分组拖拽重排、任意文件并排比较。
- 查找高亮按命中表二分定位到当前可见行，不再每行从第一个命中线性扫；
  批量替换/多光标批量输入改为单次 apply_edits，一次重建行索引。
- 查找仍在 UI 线程扫描（>256KB 有 90ms 防抖），后续做后台增量扫描。
- 全局搜索替换的路径变量（如 `${workspaceFolder}`、`${fileDirname}` 进入 exclude 与替换串）。
- 文件树/文档外部修改：Windows 用 ReadDirectoryChangesW、POSIX 用 inotify 递归监听，变化后立即刷新；
  2s 轮询保留为兜底（监听失败、网络盘、POSIX 仍轮询）。
- 审查符号链接、junction、网络路径和不同盘符的复制、移动、删除行为。

### 3. 终端与 REPL 体验

- **终端底层替换为 `libghostty`**：当前自研 VT/终端解析与每帧绘制在大数据输出下偏慢，后续将终端仿真器内核切换为 `libghostty`（保留 PTY/ConPTY 平台抽象与分层约定）。
- IPython 的 `In [n]:` / `Out[n]:` 提示符着色。
- 继续核对 ConPTY 的 IME、选择、搜索和程序异常退出。
- 补齐常见 shell 的标题、清屏、光标与超宽字符组合测试。

### 4. LSP 与代码导航

- 对照 clangd / pylsp 常用能力检查调用层级、类型层级、文档符号和代码操作体验。
- 加强慢响应、断连、重启、多工作区和过期响应的端到端验证。
- 不为了功能数量牺牲请求隔离、UTF-16 位置换算和界面响应速度。

## P2：界面质量与可维护性

- **构建速度优化**：`CMakeLists.txt` 抽取公共 `OBJECT` 库供 `quanta` 与测试共享、将 `QUANTA_VERSION` 隔离到独立小文件避免重配全量重编、拆分 `src/ui/workspace.cpp` 与 `tools/workspace_test.cpp` 单文件大 TU。
- 为自绘编辑器、菜单、文件树、面板补可访问性语义；目前 UIA 主要能读到窗口框架，不能据此宣称辅助功能可用。
- 对窄窗口、高 DPI、最小化恢复、多显示器和字体缺失做真实截图回归。
- 在不改变行为的前提下拆分过大的 Workspace 编辑/调试/任务逻辑，优先降低重复和状态遗漏。
- 检查所有菜单、按钮、快捷键都有执行结果、禁用状态或明确错误提示，不允许静默无效。

## 每轮完成标准

1. 只选一个边界清楚的问题，先复现，再修复。
2. 添加能证明行为的测试；界面问题尽量补真实窗口操作，不只打印文字。
3. 运行相关测试；共享文档、编辑器或 Workspace 改动至少跑完整四套回归。
4. `git diff --check` 通过，不提交构建目录、日志、截图、临时工作区或用户个人配置。
5. 更新本文件的状态与验证证据；未实测的项目明确写“未验证”。
