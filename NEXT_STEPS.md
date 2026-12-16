# QUANTA 后续任务

> 更新时间：2026-12-16。
>
> 当前版本是一个可继续迭代的阶段节点，不代表已经完整复刻 VS Code。目标仍是：原生 C++20、界面流畅、默认功能可靠，并把 C++ / Python 开发闭环做扎实。插件系统和扩展市场仍不在近期范围内。

## 当前阶段基线

已实际完成或通过回归的主要内容：

- **运行/调试菜单、配置生成与右侧 IPython（本轮，Linux 本地回归通过；Windows/macOS 新 UI 未实机验证）：**
  - 顶部菜单拆成「运行」（C++ / Python 两个分组）与独立「调试」菜单；「运行」最上方是「添加构建/运行配置…」，
    C++ 分组只保留新增 C++ 配置 / 选择 C++ 构建目标 / 构建项目 F7 / 清理并重新构建 Ctrl+F7，
    Python 分组放新增 Python 配置 / 运行当前文件 Ctrl+F5 / 在 IPython 中运行当前文件 / 发送到 IPython /
    重启 IPython / IPython 面板；编译当前文件、运行任务等只保留在命令面板与快捷键（MenuEntry 新增
    `header` / `palette_only`）。新增 Alt+D 打开调试菜单，输出面板 / 清空输出 / 重启语言服务器迁入视图菜单。
  - `src/core/launch_config.*`：解析 JSONC；默认使用 Quanta 自己的 `.quanta/launch.json`（与 VS Code 配置隔离，
    不再写 `.vscode/launch.json`；旧工程仅有 `.vscode/launch.json` 时兼容读取，首次 upsert 迁移到 `.quanta`
    且不改动旧文件）；一键生成/增量更新同时含 C++（cppdbg）与
    Python（debugpy）配置的模板（`program: "${command:cmake.launchTargetPath}"`、`cwd: "${workspaceFolder}"`、
    `cmakeLists`、`buildDirectory`、`target`、`MIMode: "gdb"`、`setupCommands`、`environment` 数组）；
    按身份去重并保留其它配置/未知字段/顶层键；畸形文件拒绝写入；`${command:cmake.getLaunchTargetDirectory}`
    按 Quanta 语义解析为打开的工作区根；相对 `program` 按 `cwd`（缺省工作区根）解析；Python 配置可自动补齐
    配套 C++ 配置，C++ 配置可自动补齐默认 Python 配置；`find_cmake_projects` 与 CMake `add_executable` /
    `add_subdirectory` 启发式目标探测。
  - `src/core/build.*`：`resolve_cmake_context` / `plan_cmake_build` / `plan_project_build_at` 支持任意
    CMakeLists.txt + 指定 buildDirectory；F7/Ctrl+F7 按活动/配置/右键选中的 CMakeLists 构建并清理，
    未指定时回退根工程；文件树右键 `CMakeLists.txt` 提供构建该项目、清理并重新构建、设为当前 C++ 构建目标、
    新增 C++ 配置…。
  - 调试引擎改由配置 `type` 决定（不再看活动文件后缀），按配置解析出的 `program` / `cwd` / `args` /
    `environment`+`env`+`envFile` / `stopOnEntry` / `justMyCode` 启动；跨语言选择配置也可调对应目标；
    未配置或配置不匹配时保留单文件调试回退。`samples/CMakeLists.txt` 示例工程可直接被 F7 构建。
  - 右侧 Spyder 式 IPython dock（`src/ui/data_panel.*` 复用 + 专用 `Terminal` + 独立 shell id）：
    默认隐藏；Ctrl+Shift+X / 活动栏第 5 图标 / 视图菜单「IPython 面板」/ 运行菜单入口打开；上半部变量/图列表
    （点击变量只读表格预览、点击图 PNG 预览），下半部 IPython 控制台（标题栏重启/清空/关闭、右键菜单、
    拖拽宽度最小 280、最大动态给编辑器留 200px（上限 1100）、F6 焦点、与底部终端和右侧停靠互斥）；**关闭只隐藏不杀进程，后台继续运行并缓冲输出，
    直到整个 Quanta 退出才回收；再次打开复用同一会话**；重启杀 shell 并清变量/图快照；退出后再次发送/运行
    在同一 shell id 自动重启。移除旧左侧 Data 侧栏入口与旧底部终端 IPython 标签路径（保留 set_repl_host 测试注入分支）。
  - 内置 JSON 格式化：`core::format_json_text` 解析后按 2 空格缩进输出（不依赖外部工具）；`Ctrl+Shift+I`
    可手动格式化任意 `.json` / 无注释 `.jsonc`；只有 `.quanta/launch.json` 在打开/保存/生成时自动格式化并回写，
    其它 JSON 即使打开 `format_on_save` 也不会自动格式化；含注释 JSONC 拒绝格式化以免丢注释。
  - 底部状态栏 CMake 选择器（仿 VS Code CMake Tools）：工作区有 CMake 工程/cpp 配置时显示
    `CMake: <工程>`、`构建: <ALL|target>`、`调试: <target>`、`类型: <Debug|Release|...>` 四段；点击选择工程/构建目标/
    调试目标/构建类型，通过 `core::update_launch_config` 写回 `.quanta/launch.json`（保留用户字段；target 变化时
    program 指回 `${command:cmake.launchTargetPath}`，自动配置名跟随 target）；编辑/保存 JSON 后状态栏缓存按文件 stamp 刷新。
    `launch_config` 新增 `buildTarget`/`buildType` 字段与 `LaunchConfigPatch`/`update_launch_config`；
    `CmakeContext` 新增 `build_type`/`build_target`，`plan_cmake_build` 按需重配类型、加 `--config` 与 `--target`，
    类型与已有 cache 一致时只增量构建；`F5` 在活动 C++ 文件下优先使用状态栏选中的 active cpp 配置。
  - 状态栏仿 VS Code 底栏补充：Git 分支旁 `Git Graph` 快捷入口；CMake 段后 `生成` 与 `▶` 调试图标按钮；
    右下角 `Python` 默认解释器路径（点击菜单/输入/恢复自动发现），通过 `core::set_python_interpreter` 写回
    `.quanta/launch.json` 顶层 `pythonInterpreter`，`python_launcher` 优先级变为 launch 顶层 > settings > `.venv` > PATH；
    文件树里当前构建工程的 `CMakeLists.txt` 用 `text_styled(..., bold=true, text_primary)` 加粗，多工程切换跟随状态栏选中项。
  - 右侧 IPython dock 拖拽最大宽度改为动态（给编辑器留 200px、上限 1100），不再卡在 600。
  - 运行菜单 C++ 分组新增「运行 C++ 程序」：优先按 launch.json C++ 配置的 program/args/env/cwd 启动（缺失提示先构建），
    无 C++ 配置时回退编译运行当前源文件；调试菜单补齐「单步跳过 / 下一步」「单步进入 / 进入函数」「单步跳出 / 跳出函数」，
    调试中编辑器右上角绘制浮动调试工具栏（继续/下一步/进入函数/跳出函数/重启/停止），点击走原 DAP 命令；
    IPython 默认执行快捷键改为 `Shift+Enter`（Python 编辑器发送当前行/选区、控制台提交输入；兼容 Ctrl+Alt+Enter）；
    右侧 IPython 变量/图面板可点 `×` 关闭隐藏、控制台占满 dock，标题栏「数据」按钮恢复；
    活动栏 IPython 图标由 SQL 字形改为 Python 字形 `\uf75c`；代码折叠默认关闭（`folds_on_ = false`，不显示折叠箭头），视图菜单可手动开启。
  - 底部面板新增第五个固定标签「调试」并把「输出」还原为程序屏幕输出（stdout/stderr）：调试会话的停住/栈顶/变量/求值/
    异常断点/`[dap]` 日志全部改写到「调试」页；`DapClient::on_output_category` 按 category 分流（stdout/stderr/空 -> 输出，
    console/important -> 调试），`DapClient::evaluate(expr, context)` 支持 `repl`。调试控制台输入行回车发送
    `evaluate(context=repl)`，gdb 可直接输入 `info locals`/`bt` 等 CLI 命令，结果与失败响应显示在「调试」页，支持 ↑/↓ 历史和
    Esc 回编辑器；`Ctrl+Shift+Y` 或调试菜单「打开调试控制台」聚焦输入行（`FocusArea::DebugConsole`）。
  - Python/IPython 补全加固：编辑器 `request_completion` 先在必要时补发 didOpen/didChange 再请求，避免首次输入或手动
    Ctrl+Space 命中旧/未打开文档；`ipython_bridge_startup_script` 增加 `complete_request.json`/`complete_response.json`
    后台守护线程，用 IPython `Completer.global_matches`/`attr_matches` 生成完整替换候选（过滤 `%` 魔法）；右侧 IPython
    控制台从终端屏幕提示符提取当前输入行，180ms 防抖后请求候选，绘制自绘补全弹窗，支持 Tab 接受、↑/↓、Esc、鼠标点选；
    新增自绘弹窗交互回归与真实 IPython 桥接补全回归。
  - 界面细节：右侧 IPython dock 改为从菜单栏下方顶到底（关闭顶部变量区后控制台标题立即贴顶）；状态栏 Python 解释器段
    始终贴窗口右下角不再被 dock 挤到中间；活动栏 Python/IPython 图标改为自绘蓝黄双色 Python 标志；「输出」面板支持
    鼠标拖选、Shift 扩选、`Ctrl+C`/右键复制；调试运行结束后若程序有 stdout/stderr 保留「输出」页不再跳回「调试」；
    运行和调试侧栏断点列表新增右键「删除断点 / 删除所有断点」。
  - 继续打磨：CMake 底栏各段改为约半个字符间距；UI 比例字体 Allo 无粗体，`CairoPainter` 对 UI 粗体做 0.75px 二次绘制模拟，
    文件树当前构建目标 `CMakeLists.txt` 明显加粗加黑；调试停住/单步时若用户正停留在「输出」页则不再强制跳回「调试」。
  - 新增内置主题 `Spyder`（迁移自 VS Code 扩展 hilsiancapital.spyder-theme 的 spyder-theme-light：奶油底 + 蓝关键字/绿字符串/
    暗红数字/灰注释/紫类型，Gruvbox 系 UI），排在主题列表首位并作为默认主题；`Quanta Light` / `Quanta Dark` / `Monokai` /
    `Solarized Light` / `Solarized Dark` 保留为备选，README 默认主题截图同步更新为 Spyder。
  - 编辑器 Python 补全与程序输出：新增 `core::PythonCompleter`（项目解释器内嵌 Jedi 常驻辅助进程，JSON 行协议），
    `Workspace::set_python_completer` 在 Python 编辑器补全时优先走 Jedi（失败回退 pylsp），修正 LSP reset 误清 Python
    补全/弹窗；`platform::ProcessHost`（POSIX）用 `stdbuf -o0 -e0` 让子进程 stdout/stderr 无缓冲，输出面板实时刷新。
- **上一轮收尾加固（Linux 本地回归通过；Windows 新功能未实机验证）：**
  - C++ 编译诊断：`-fdiagnostics-color=always` 产生的 ANSI / OSC 转义在按行解析前剥离，
    彩色诊断、OSC 超链接和 Windows 盘符路径都能进入问题面板；真实 g++ 彩色诊断有回归覆盖。
  - F5 / `launch.json`：显式 `program` 不再被单文件 g++ 覆盖，头文件在显式 `program` 下可 F5；
    相对 `program` 按配置的 `cwd`（否则工作区根）解析为绝对路径（C++ 与非 attach Python 一致），
    缺失时面板列出解析后的绝对路径；绝对路径与 `${workspaceFolder}` 行为不变。
  - CMake 项目构建：已有 `build/CMakeCache.txt` 时沿用原配置（保留用户选定的 Release 等
    `CMAKE_BUILD_TYPE`，由 `cmake --build` 触发必要的 reconfigure），仅在首次配置时写 Debug。
  - DAP：异常断点按 `initialize` 声明的过滤器 id 映射（debugpy `uncaught`/`raised`，
    gdb `throw`/`catch` 近似）；切换调用栈帧会清空旧帧变量/监视/求值上下文并重新请求；
    `launch.json` 顶层与配置级 `justMyCode` 可覆盖默认值（配置优先）；`setBreakpoints`
    返回 `verified: false` 时把适配器的 message 写进调试输出。
  - IPython：优先用项目解释器（`.quanta/launch.json` 顶层 `pythonInterpreter` >
    `.vscode/settings.json` 的 `python.defaultInterpreterPath` > `.venv` > PATH `python3`）运行 `-m IPython` 并带 `--no-banner`；运行菜单新增「在 IPython 中运行当前文件」
    （保存脏文档后 `%run -i`）；退出后再次发送/运行/打开会自动重启并丢弃旧输入
    （现已迁入右侧专用 IPython 控制台，见本轮基线）。
  - LSP / DAP 启动预检：缺 clangd / pylsp / gdb / debugpy 时给出安装命令或解释器配置提示并退避，
    不启动注定失败的进程；项目解释器缺 pylsp 时回退系统 pylsp 并提示一次；启动后立即退出也有提示。
  - WorkspaceEdit：未打开文件先读盘、校验文本与编码后原子落盘；已打开标签按 `same_path` 匹配
    （跳过虚拟标签与空路径），符号链接 / 大小写 / `..` 等价路径不再误走磁盘分支；覆盖 changes 与
    documentChanges，保存前不写盘、保存时只写一次。
  - IPython 数据桥接与面板：启动脚本在 `post_run_cell` 写变量/图快照；右侧 IPython 面板上半部显示
    变量类型/形状/摘要与图列表，点击变量打开只读表格预览（DataFrame 等前 30 行），点击图打开 PNG；
    matplotlib 强制 Agg、每次 cell 后保存并关闭 figure、最多保留最近 10 张，`MPLCONFIGDIR` 指向 Quanta 缓存目录。
  - 测试与真实 E2E：补齐/修复上述脚本化用例与真实 debugpy / gdb / clangd / pylsp / clang-format /
    IPython 数据桥接（含 pandas / matplotlib）回归；Linux CI 接入 `xvfb-run -a` 真实运行
    `quanta_workspace_test`，可选工具逐个安装、缺包只 warning 并让对应用例 SKIP。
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

Linux（`build` 已开启 `QUANTA_BUILD_TESTS=ON`；工具/数据解释器缺失时打印 SKIP）：

```bash
cmake --build build -j"$(nproc)"
./build/quanta_core_test
./build/quanta_ui_test
QUANTA_TEST_PYTHON=/usr/bin/python3 \
QUANTA_TEST_CXX_DAP=1 \
QUANTA_TEST_PYLSP=pylsp \
QUANTA_TEST_DATA_PYTHON=/opt/anaconda3/bin/python \
./build/quanta_workspace_test
# 模拟 Linux CI 的显示环境（X11 窗口相关回归）
xvfb-run -a ./build/quanta_workspace_test
```

`QUANTA_TEST_PYTHON` 指向带 debugpy 的解释器；`QUANTA_TEST_DATA_PYTHON` 指向带 IPython
（可选 pandas / matplotlib）的解释器，未设置时回退 `QUANTA_TEST_PYTHON` / 系统 Python / `ipython3`；
`QUANTA_TEST_PYLSP` 可指定 pylsp 命令，`QUANTA_TEST_CXX_DAP=1` 允许 macOS 上的 C++ DAP 实机回归。
Linux CI 现在在 Xvfb 下构建并运行 `quanta_workspace_test`（日志 `workspace-test.log`）。

Windows（MSYS2）：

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

- 已完成（本轮）：Linux CI 已接入核心、界面、POSIX 与工作区测试；`quanta_workspace_test`
  在 `xvfb-run -a` 下运行，日志 tee 到 `workspace-test.log`（本地已用 `xvfb-run` 验证通过；
  远端 Actions 尚未实际运行）。可选安装 gdb / clangd /
  clang-format / python3-pylsp / python3-ipython / python3-debugpy / python3-venv，逐个装、缺包 warning，
  对应真实集成用例 SKIP；`QUANTA_TEST_PYTHON` 仅在 `python3 -c "import debugpy"` 成功时导出。
- 仍待处理：在干净 Linux 环境人工验证 POSIX 终端、拖放、会话路径和真实 X11 输入法；
  Windows 上通过的共享逻辑不能代替 X11 窗口行为验证。本轮远端 GitHub Actions 尚未实际运行
  （本地完成 YAML 检查与 `xvfb-run` 模拟）。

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
- 本轮已修：LSP/DAP 启动预检（缺 clangd / pylsp / gdb / debugpy 明确提示并退避）；
  `setBreakpoints` 返回 `verified: false` 时把适配器原因写进调试输出；WorkspaceEdit 已打开标签按
  `same_path` 匹配，未打开文件原子落盘，避免路径变体误写磁盘覆盖 LSP 编辑。
- 已修并有测试：本地历史快照失败会打印原因且只尝试 64 次（不再静默重试上万次）；
  撤销栈按步数 + 32MB 字节双上限裁剪；Windows 中文路径经 ASCII 影子目录编译/调试。
- 已修但 Linux 未实测：POSIX 子进程 stderr 分流、SIGPIPE、stop 超时升级 SIGKILL；
  Windows 子进程句柄白名单（只继承管道两端）与 Job Object（已用孙进程用例验证）。

## P1：对齐常用编辑与开发功能

### 1. 高级启动配置与任务兼容性

- `dependsOrder: parallel`、task `inputs`（promptString/pickString）、tasks/launch 的 `envFile`
  已支持（parallel 只限顶层且依赖图不共享；没有并行宿主时顺序执行并提示）。
  剩余：compound 调试。
- 已完成（本轮）：launch.json 显式 `program` 不再被单文件编译覆盖；头文件在有显式 `program` 时
  可 F5；相对 `program` 按 `cwd`（否则工作区根）解析为绝对路径（C++ 与非 attach Python 一致），
  缺失提示解析后的路径；`justMyCode` 支持顶层/配置级覆盖；异常断点按适配器声明的过滤器映射
  （未捕获/已捕获）；调用栈切帧刷新变量、监视与求值；`setBreakpoints` 未验证原因写入调试输出。
- 每项都要有真实进程或适配器测试；不支持的字段必须明确提示，不能静默忽略。
- 增加更多 C++ 调试器配置和 Python 远程/附加场景的实际验收。

### 2. 编辑器与文件操作补全

- 编辑器分组拖拽重排、任意文件并排比较。
- 已完成（本轮）：WorkspaceEdit 对未打开文件先读盘、校验文本/编码后原子落盘；已打开标签改用
  `same_path` 匹配（跳过虚拟标签与空路径），符号链接 / 大小写 / `..` 变体也落到内存文档，
  保存前不写盘、保存只写一次；changes / documentChanges 都有跨平台路径等价回归（POSIX 含符号链接）。
- 查找高亮按命中表二分定位到当前可见行，不再每行从第一个命中线性扫；
  批量替换/多光标批量输入改为单次 apply_edits，一次重建行索引。
- 查找仍在 UI 线程扫描（>256KB 有 90ms 防抖），后续做后台增量扫描。
- 全局搜索替换的路径变量（如 `${workspaceFolder}`、`${fileDirname}` 进入 exclude 与替换串）。
- 文件树/文档外部修改：Windows 用 ReadDirectoryChangesW、POSIX 用 inotify 递归监听，变化后立即刷新；
  2s 轮询保留为兜底（监听失败、网络盘、POSIX 仍轮询）。
- 审查符号链接、junction、网络路径和不同盘符的复制、移动、删除行为。

### 3. 终端与 REPL 体验

- **终端内核已接入 `libghostty-vt`**：`core::VtTerminal` 驱动终端状态机，保留 PTY/ConPTY 平台抽象与分层约定；继续补大数据输出、超宽字符和异常退出的真实回归。
- 已完成（本轮）：IPython 优先项目解释器（`python.defaultInterpreterPath` / `.venv`）与 `--no-banner`；
  退出后自动重启（丢弃旧输入、不新建标签）；运行菜单「在 IPython 中运行当前文件」先保存
  再用 `%run -i`；IPython 数据桥接（cell 级快照）迁入右侧 Spyder 式 IPython 面板（`Ctrl+Shift+X`）：
  上半部变量/图列表与只读预览（DataFrame 等前 30 行）、matplotlib 图列表与 PNG 预览（强制 Agg、最近 10 张、
  每 cell 保存后关闭 figure），下半部专用 IPython 控制台；关闭只隐藏，后台继续运行到 Quanta 退出，再次打开复用同会话。
- IPython 的 `In [n]:` / `Out[n]:` 提示符着色。
- 继续核对 ConPTY 的 IME、选择、搜索和程序异常退出。
- 补齐常见 shell 的标题、清屏、光标与超宽字符组合测试。

### 4. LSP 与代码导航

- 已完成（本轮）：clangd / pylsp 启动预检与缺工具可操作提示（安装命令、`python.defaultInterpreterPath`、
  回退系统 pylsp 提示一次、30s 退避）；LSP 启动后立即退出的命令与排查提示；编辑功能不受影响说明。
- 对照 clangd / pylsp 常用能力检查调用层级、类型层级、文档符号和代码操作体验。
- 加强慢响应、断连、重启、多工作区和过期响应的端到端验证。
- 不为了功能数量牺牲请求隔离、UTF-16 位置换算和界面响应速度。

## P2：界面质量与可维护性

- **构建速度优化**：`CMakeLists.txt` 抽取公共 `OBJECT` 库供 `quanta` 与测试共享、将 `QUANTA_VERSION` 隔离到独立小文件避免重配全量重编、拆分 `src/ui/workspace.cpp` 与 `tools/workspace_test.cpp` 单文件大 TU。
- 为自绘编辑器、菜单、文件树、面板补可访问性语义；目前 UIA 主要能读到窗口框架，不能据此宣称辅助功能可用。
- 对窄窗口、高 DPI、最小化恢复、多显示器和字体缺失做真实截图回归。
- 在不改变行为的前提下拆分过大的 Workspace 编辑/调试/任务逻辑，优先降低重复和状态遗漏。
- 检查所有菜单、按钮、快捷键都有执行结果、禁用状态或明确错误提示，不允许静默无效
  （本轮已补 LSP/DAP 缺工具预检、断点未验证原因、启动后立即退出提示；其余菜单仍需逐项核对）。

## 已知限制

- 运行/调试配置：
  - `MIMode` 仅支持 `gdb`（`lldb` 等其它值明确报错）；`setupCommands` 仅提示不执行（不向 gdb DAP 透传）。
  - `${command:cmake.launchTargetPath}` 按 `<buildDirectory>/<target>(.exe)` 推断，不读取 CMake 真实目标输出路径；
    自定义 `RUNTIME_OUTPUT_DIRECTORY` 或多配置生成器（如 `build/Debug/`）可能需显式 `program`。
    原生 VS Code CMake Tools 写入的 `"${command:cmake.launchTargetPath}"` 若缺少 Quanta 的 `cmakeLists`/`target`/
    `buildDirectory` 字段会报错，需用 Quanta「添加构建/运行配置…」生成或补齐字段。
  - CMake 目标探测是文本启发式（不执行条件/函数/`foreach`，忽略含 `${}` 的 add_executable 名，`add_subdirectory`
    限深 6 层、最多 100 目标）；生成 C++ 配置遇到多目标会弹 Picker 或要求显式 `target`，不自动猜。
  - `${command:cmake.getLaunchTargetDirectory}` 在 Quanta 中固定解析为打开的工作区根（与 CMake Tools 语义不同）。
  - `upsert_launch_config` 重写为纯 JSON（会丢失原 JSONC 注释与排版，不保留注释），写入不是临时文件+原子替换；
    纯 C++ 工程自动补齐配套 Python 配置时若无 `.py` 会生成指向不存在的 `<工作区>/main.py`。
  - 选中的 `active_cmake_lists_` 只在内存中，切工作区清空；不会在切换活动文件时自动跟随另一个 CMake 工程，
    需通过「选择 C++ 构建目标…」或右键 CMakeLists 重新选择。
- 右侧 IPython 面板：
  - 关闭面板只隐藏不杀进程，后台继续运行和缓冲输出，直到应用退出才回收；`clear` 只清屏不清变量，
    「重启」才清变量/图与桥接快照；宽度最小 280，最大动态给编辑器保留 200px（上限 1100，旧限制 600 已放宽）。
  - 多窗口共享同一工作区桥目录 / 快照（last-writer-wins）；Windows/macOS 的右侧 dock 生命周期与 ConPTY 退出清理未实机验证。
- 配置与内置 JSON 格式化：
  - `.quanta/launch.json` 为默认配置；旧 `.vscode/launch.json` 仅作只读兼容回退（两者同时存在时 `.quanta` 优先），
    首次在仅含 `.vscode/launch.json` 的工程生成/更新配置会复制基础内容到 `.quanta/launch.json`，不改旧文件。
  - 内置 JSON 格式化解析后重新输出，含 `//` 或 `/* */` 注释的 JSONC 会明确报错并跳过自动格式化（避免丢注释）；
    其它 JSON 文件只支持手动 `Ctrl+Shift+I`，不会自动格式化（包括 `format_on_save` 开启时）。
  - `.quanta/launch.json` 打开时自动格式化会直接回写磁盘；保存时自动格式化失败只在输出面板提示、仍保存原文。
- 底部 CMake 状态栏：
  - 仅在存在 CMake 工程或带 `cmakeLists` 的 cpp 配置时显示；窄窗口下靠后的 CMake 段会隐藏且不可点击，
    Python-only 工作区不显示；手工切换编辑器语言模式时右侧预留宽度按扩展名估算，可能与实际状态栏语言名略有偏差。
  - 选择构建类型/目标只修改当前 cpp 配置并同步状态栏；`buildType` 与 `buildDirectory` 已有 cache 不一致时下次 F7 会重新配置；
    未写 `buildType` 的旧配置仍沿用已有 cache（不强制重配）；`buildTarget` 非 ALL 只构建指定 target，不构建整个工程。
  - 状态栏的 project/调试目标选择与 CMake target 探测同样受文本启发式限制（不执行 CMake 条件/函数/`foreach`）；
    尚无 cpp 配置时需要先通过状态栏/菜单创建配置，多目标工程会弹出目标 Picker。
  - 状态栏 Python 解释器修改只写 `.quanta/launch.json` 顶层 `pythonInterpreter`；已经在运行的 IPython 会话不会自动重启，
    需要重启面板/会话后新解释器生效；LSP 若已在旧解释器下运行也需重启语言服务器。
  - 文件树加粗只根据当前 CMake 工程路径匹配 `CMakeLists.txt`，不改文件内容/权限；`pythonInterpreter` 为空/不存在的路径
    仍按配置写入，实际运行/调试时由平台进程启动报错提示。
- IPython 数据桥接是 cell 级快照：只在每次 `post_run_cell` 后写一次，变量和 matplotlib 图都是只读展示，
  不是 Jupyter kernel；不支持变量改值、执行中实时刷新、持久内核或变量回写。变量列表只收集非下划线、
  非函数/类/模块的用户变量对象（最多 200 个）；UI 忽略超过 512KB 的 snapshot。
- matplotlib 在 IPython 会话里强制 `Agg` 后端，每个 cell 结束后把当时仍打开的 figure 保存为 PNG
  并调用 `plt.close` 关闭；跨 cell 复用同一个 figure（例如依赖 `plt.gcf()` 继续画）会受影响。
  图只保留最近 10 张，更早的 PNG 会从桥目录删除；`MPLCONFIGDIR` 指向 Quanta 缓存目录。
- 多窗口共享同一工作区的桥目录（`~/.cache/quanta/ipython-bridge/<hash>`），snapshot 和图都是
  last-writer-wins，不隔离多个 IPython 会话。
- Windows 新功能未实机验证：本轮在 Linux 本地验证；launch.json 相对 `program`、WorkspaceEdit 路径等价、
  IPython 数据桥接/数据面板、DAP 异常断点/切帧提示、Linux CI 改动等未在 Windows 实机回归。
- 远端 GitHub Actions 本轮未实际运行；本地只做 YAML 语法检查与 `xvfb-run -a` 模拟验证。
- C++ 未捕获异常在 gdb 上映射为 `throw`（已捕获映射为 `catch` 近似）；`throw` 会包含被捕获的抛出点，
  没有完全等价的“仅未捕获”gdb 过滤器。
- IPython 输出里的 `In [n]:` / `Out[n]:` 提示符仍未着色。
- 底部「输出」与「调试」分栏：gdb DAP 会把部分适配器自身消息（如 breakpoint pending）标成 stdout，无法与程序 stdout 完全区分，
  这类消息仍可能落到「输出」；调试控制台输入行仅支持单行历史，不支持多行编辑/补全；debugpy 控制台只接受表达式，gdb 指令依赖
  适配器对 `evaluate(context=repl)` 的支持。运行 C++ 程序不自动先构建（缺失可执行文件会提示先 F7）。
- Python/IPython 补全：
  - IPython 控制台补全是基于「屏幕提示符行 + 当前输入行末尾」的近似提取，超长换行输入/光标停在行中时只对最后一行有效；
    补全源优先 `Completer.global_matches`/`attr_matches`，不提供文件路径、魔法命令和完整 Jedi 签名补全。
  - 编辑器 Python 补全优先使用项目解释器内嵌的 Jedi 辅助进程（`core/python_complete.*`），缺 Jedi/启动失败才回退
    `pylsp`；`pylsp` 插件坏了（如 Anaconda 里旧版 python-lsp-server 与 Jedi 冲突返回空候选）时不影响 Jedi 补全。
  - gdb 15 兼容：DapClient 新增 `defer_launch_`，默认 gdb 在 `initialized` 事件时先发 setBreakpoints，等响应回来再发
    launch + configurationDone（gdb 15 收到 launch 会立即运行，避免短程序错过断点）；gdb 15/16 本地均全量通过。
  - 程序输出实时性依赖 POSIX 的 `stdbuf`（GNU coreutils）：Ctrl+F5/运行 C++ 程序通过 `stdbuf` 包装子进程；F5 调试默认 gdb
    DAP 在 launch env 注入 `LD_PRELOAD=libstdbuf.so` + `_STDBUF_O/_STDBUF_E=0`（不改变 gdb 命令行，避免旧版 gdb 兼容问题）；
    没有 `stdbuf`/`libstdbuf.so`（部分 macOS/精简容器）或 Windows 下调试仍沿用 CRT 默认块缓冲，短时间运行的 C/C++ 程序
    stdio 输出可能仍会在退出时一次性出现。
- compound 调试配置、C++ attach 仍未做（gdb 的 DAP 没有 attach 请求；`gdb -p` 需要
  SeDebugPrivilege，普通权限实测 Access denied）。

## 每轮完成标准

1. 只选一个边界清楚的问题，先复现，再修复。
2. 添加能证明行为的测试；界面问题尽量补真实窗口操作，不只打印文字。
3. 运行相关测试；共享文档、编辑器或 Workspace 改动至少跑完整四套回归。
4. `git diff --check` 通过，不提交构建目录、日志、截图、临时工作区或用户个人配置。
5. 更新本文件的状态与验证证据；未实测的项目明确写“未验证”。
