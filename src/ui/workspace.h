#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <string_view>
#include <vector>

#include "core/document.h"
#include "core/git_model.h"
#include "core/lsp_client.h"
#include "core/pdf.h"
#include "core/python_complete.h"
#include "core/python_env.h"
#include "core/search.h"
#include "core/launch_config.h"
#include "core/vfs.h"
#include "ui/clipboard.h"
#include "ui/diff_peek.h"
#include "ui/editor_view.h"
#include "ui/file_dialog.h"
#include "ui/find_bar.h"
#include "ui/focus_target.h"
#include "ui/ref_popup.h"
#include "ui/git_log_view.h"
#include "ui/image_tab_content.h"
#include "ui/keymap.h"
#include "ui/search_view.h"
#include "ui/tab_content.h"
#include "ui/keys.h"
#include "ui/md_preview.h"
#include "ui/menu_bar.h"
#include "ui/rebase_view.h"
#include "ui/picker.h"
#include "ui/popup.h"
#include "core/dap_client.h"
#include "ui/output_panel.h"
#include "ui/debug_panel.h"
#include "ui/data_panel.h"
#include "ui/diff_view.h"
#include "ui/scm.h"
#include "ui/outline.h"
#include "ui/problems.h"
#include "ui/ports.h"
#include "ui/remote_panel.h"
#include "ui/settings.h"
#include "ui/terminal.h"
#include "ui/painter.h"
#include "ui/process_host.h"
#include "ui/sidebar.h"
#include "ui/theme.h"

namespace ui {

/// 一个窗口的完整界面：菜单栏 + 标签栏 + 编辑区 + 模态文件对话框。
/// 平台层只负责把事件翻译成这里的调用，UI 逻辑全在这层，方便加 win32/cocoa 后端。
class Workspace {
 public:
  explicit Workspace(const Theme& theme);
  ~Workspace();

  Workspace(const Workspace&) = delete;
  Workspace& operator=(const Workspace&) = delete;

  void set_metrics(double advance, double advance_wide, double line_height, double ascent);
  void resize(int width, int height);
  void draw(Painter& p);
  /// 保留绘制：返回本帧结构化局部刷新（平移区 + 增量脏矩形）；返回 false 表示无画面变化。
  bool draw_retained(Painter& p, FrameUpdate& update_out);
  bool draw_retained(Painter& p, Rect& damage_out);
  void invalidate_all() {
    full_repaint_ = true;
    dirty_regions_ = kRegAll;
  }
  void invalidate_editors() { mark_region(kRegEditor | kRegSplit); }
  bool needs_full_repaint() const { return full_repaint_; }
  bool has_render_hold() const;

  void key(const KeyEvent& ev);
  /// 组合键第二个键（比如 Ctrl+K S）被吃掉后，别再当成字符插入文档。
  bool take_key_eaten() {
    const bool v = key_eaten_;
    key_eaten_ = false;
    return v;
  }
  void text(std::string_view s);
  void mouse_down(double x, double y, bool shift, bool alt = false, bool ctrl = false,
                  bool double_click = false);
  /// 右键：资源管理器的文件/目录菜单（新建、重命名、删除）。
  void right_click(double x, double y);
  void mouse_move(double x, double y);
  /// 上一次 mouse_move / 状态变更后是否有可见界面变化（以 DrawnState 为唯一真相源）。
  bool has_visual_change() const;
  bool take_move_redraw();
  void mouse_up(double x, double y);
  /// 丢掉所有「正在拖」的状态。窗口外松手时平台层收不到 ButtonRelease，
  /// 这些状态会一直挂着，把之后的点击全当成继续拖。
  void cancel_drags();
  /// 拖动选区到编辑区上下边缘时自动滚屏；返回是否滚了。
  bool auto_scroll(double x, double y);
  /// 当前插入光标在窗口客户区里的 caret 位置（IME 候选框定位用）。
  bool ime_caret_rect(int& x, int& y, int& h) const;
  /// 更新行内 IME 组字串（由平台层输入法事件驱动）。
  void set_ime_preedit(const std::string& text, int cursor_bytes);
  /// 中键：点标签关掉它（VS Code 的习惯），别处忽略。
  void middle_click(double x, double y);
  void scroll(double rows, bool horizontal = false, bool shift = false, bool precise = false);
  /// 滚轮事件带屏幕坐标：先更新滚动位置再分发，避免用过期的鼠标位置滚错面板。
  void scroll_at(double x, double y, double rows, bool horizontal = false, bool shift = false,
                 bool precise = false);
  /// 新触控板手势开始时清空尚未跨行的亚行余量，防止旧手势残留影响本次滚动方向。
  void reset_scroll_accum() { discrete_scroll_accum_ = 0.0; }

  void open_path(const std::string& path, bool preview = false);
  void open_or_focus(const std::string& path, bool preview = false);
  /// 交互式打开文件：远端 SSH 模式下在后台线程拉取 stat/内容，零主线程阻塞。
  void open_or_focus_ui(const std::string& path, bool preview = false);
  void compare_files(const std::string& left, const std::string& right);
  /// 递归扫描文件夹中的图片并在新标签页显示缩略图网格（后台线程扫描/解码）。
  void open_image_browser(const std::string& folder);
  /// 图片浏览后台任务完成后把结果填进对应标签；返回界面是否需要重绘。
  bool image_browser_tick();
  void new_blank();
  /// 把目录设为工作区根：扫描文件树、加载该目录的 .quanta/settings.json
  void open_folder(const std::string& path);
  /// 交互式切工作区目录：远端 SSH 模式下后台预取目录树与会话文件后挂载，零主线程阻塞。
  void open_folder_ui(const std::string& path);
  void set_async_remote_ui(bool on);
  bool async_remote_ui() const { return async_remote_ui_; }

  struct RemoteFilePrefetch {
    std::string path;
    core::FileStat stat;
    std::string bytes;
    bool has_bytes = false;
    bool deferred = false;
    std::unique_ptr<core::PdfDocument> pdf;
  };
  struct RemoteFolderPrefetch {
    std::string folder;
    core::FileStat folder_stat;
    std::string proj_cfg_text;
    bool has_proj_cfg = false;
    std::map<std::string, std::vector<core::DirEntry>> dirs;
    std::vector<RemoteFilePrefetch> files;
  };
  /// 仅读本地状态文件解析上次展开目录与会话标签列表（零远端 RPC）。
  void peek_local_remote_state(const std::string& target_label, const std::string& folder,
                               std::vector<std::string>& expanded_out,
                               std::vector<std::string>& session_files_out) const;
  /// 供后台线程预取远端工作区所需目录、项目配置与会话文件（仅调用 vfs）。
  static RemoteFolderPrefetch prefetch_remote_folder(
      core::Vfs& vfs, const std::string& folder, const std::vector<std::string>& expanded_dirs,
      const std::vector<std::string>& session_files);
  /// 将后台预取完成的远端目录与会话一次性挂载到工作区（零主线程 RPC）。
  void apply_preloaded_remote_folder(RemoteFolderPrefetch data);
  /// 派发侧栏展开与 FileDialog 产生的待加载远端目录请求。
  void pump_remote_ui_requests();
  /// 异步刷新远端侧栏已加载目录（替代同步 sidebar_.reload()）。
  void refresh_remote_sidebar_async();
  /// 消费后台远端 UI 请求结果（侧栏展开、文件打开、目录切换、FileDialog）。
  bool poll_remote_async();
  /// 供打开远端目录浏览框时同步派发异步列目录请求。
  void open_remote_file_dialog(FileMode mode, const std::string& start, const std::string& name);
  /// 用后台已预取的目录内容直接打开远端文件/目录选择框（零主线程 RPC）。
  void open_remote_file_dialog_preloaded(FileMode mode, const std::string& start,
                                         const core::FileStat& st,
                                         std::vector<core::DirEntry> entries);
  /// 命令行可一次指定多个目录；后续目录追加为根，不清掉之前的标签。
  void add_workspace_folder(const std::string& path);
  /// 命令行参数共用入口：先打开全部目录，再恢复会话并打开文件。
  void open_arguments(const std::vector<std::string>& files);
  /// 单独拖目录才切工作区；混合拖放保留文件标签，并提示目录单独拖入。
  void open_dropped_path(const std::string& path, bool allow_folder);
  /// 启动时把上次留下的标签页重新打开（项目内的会话记忆）
  void restore_session(const std::vector<RemoteFilePrefetch>* prefetched_files = nullptr);
  /// 当前工作区私有状态文件与恢复快照目录（位于用户配置目录下，不污染项目目录）。
  std::string state_file_path() const { return workspace_state_file(); }
  std::string recovery_dir_path() const { return workspace_recovery_dir(); }
  std::string run_bin_dir_for(const std::string& dir) const { return single_file_bin_dir(dir); }
  /// 上次打开的工作区目录（全局记忆，存在 ~/.config/quanta/state.json）
  const std::string& last_workspace() const { return last_workspace_; }
  const std::vector<std::string>& recent_workspaces() const { return recent_workspaces_; }
  void set_persist_enabled(bool on) { persist_enabled_ = on; }
  /// 关闭当前工作区文件夹并清掉自动重开记忆，回到干净欢迎屏。
  void close_folder(bool force = false);

  /// 注入平台层轻量 PDF 加载器（Linux dlopen poppler-glib / macOS CoreGraphics / Win32 WinRT）；
  /// 未注入时 PDF 标签页显示友好提示。
  void set_pdf_loader(core::PdfLoader loader) { pdf_loader_ = std::move(loader); }
  const core::PdfLoader& pdf_loader() const { return pdf_loader_; }
  /// 控制 PDF 页面是否走后台异步光栅化（默认开启；无头 --png 出图时设为 false 保证首帧同步出图）。
  void set_pdf_async_render(bool on) { pdf_async_render_ = on; }

  void set_theme(const Theme& theme);
  void set_clipboard(Clipboard* clipboard) {
    clipboard_ = clipboard;
    prompt_.set_clipboard(clipboard);
    dialog_.set_clipboard(clipboard);
    find_.set_clipboard(clipboard);
    picker_.set_clipboard(clipboard);
    problems_view_.set_clipboard(clipboard);
    search_view_.set_clipboard(clipboard);
    for (auto& terminal : terms_) terminal->set_clipboard(clipboard);
    if (ipython_term_) ipython_term_->set_clipboard(clipboard);
  }
  void set_process_host(ProcessHost* host) { proc_ = host; }
  /// 注入文件系统抽象（本地默认 LocalVfs，远端 SSH 模式为 RemoteVfs）。
  void set_vfs(core::Vfs* vfs);
  core::Vfs& vfs_ref() const { return vfs_ ? *vfs_ : core::local_vfs(); }
  bool is_remote() const { return vfs_ref().is_remote(); }
  const std::string& root_dir() const { return root_dir_; }
  void show_open_folder();
  /// 远端开发状态条与认证/连接回调（UI 层不直接碰 OpenSSH 进程）。
  void set_remote_status(std::string label, bool connected, bool reconnecting = false);
  /// 实时显示 SSH 连接阶段（连接/上传 agent/握手），同时刷新状态栏与远程侧边栏。
  void set_remote_progress(std::string progress);
  /// 向底部输出面板追加一行远程连接日志，并自动展开面板（若尚未展开）。
  void remote_log(const std::string& text);
  void show_remote_log();
  std::function<void()> on_remote_action;
  std::function<void()> on_remote_panel_open;
  std::function<void()> on_async_wake;
  std::function<void(const std::string&)> on_connect_ssh;
  std::function<void()> on_disconnect_ssh;
  std::function<void(int)> on_forward_port;
  RemotePanel& remote_panel() { return remote_panel_; }
  void open_remote_sidebar();
  /// 远端全局搜索：在远端 agent 进程就地 grep 后返回命中结果。
  std::function<core::SearchResult(
      const std::vector<std::string>& roots, const std::string& query,
      const core::SearchOptions& options, size_t max_results,
      const std::vector<std::string>& excludes, const std::vector<std::string>& includes)>
      remote_search;
  /// 远端批量磁盘探测：一次 RPC 并发拉回已展开目录项与已打开文件的 stat（后台线程调用，不卡主线程）。
  std::function<bool(const std::vector<std::string>& dirs, const std::vector<std::string>& files,
                     std::map<std::string, std::vector<core::DirEntry>>& dirs_out,
                     std::map<std::string, core::FileStat>& files_out)>
      remote_disk_probe;
  /// OpenSSH SSH_ASKPASS 弹窗：在 UI 事件循环内异步弹出密码/口令/主机确认框。
  void open_auth_prompt(std::string title, bool masked,
                        std::function<void(const std::string&)> submit,
                        std::function<void()> cancel);
  void open_picker(std::string title, std::vector<Picker::Item> items);
  void open_prompt(std::string title, std::string initial,
                   std::function<void(const std::string&)> submit);
  /// 原地切换本地/远端工作区前重置打开的标签、LSP/DAP、终端与后台检索。
  void reset_for_remote_switch(const std::string& new_root = "");
  /// dependsOrder: parallel 需要额外的进程宿主；未注入时并行依赖退化为顺序执行并提示。
  std::function<std::unique_ptr<ProcessHost>()> process_host_factory;
  /// 交互式解释器（REPL）宿主，可空。
  void set_repl_host(ProcessHost* host) { repl_ = host; }
  void toggle_repl();
  /// 右侧 IPython 面板（Spyder 式 dock：上半变量/图，下半专用 IPython 控制台）。
  void toggle_ipython_panel();
  void restart_ipython();
  void clear_ipython();
  void close_ipython_panel();
  bool ipython_panel_visible() const { return ipython_panel_open_; }
  bool ipython_completion_active() const { return ipy_comp_active_; }
  /// 右侧 IPython 多控制台：每个控制台有独立 shell/桥接目录/变量/图。
  int ipython_console_count() const { return static_cast<int>(ipython_consoles_.size()); }
  int active_ipython_index() const { return active_ipython_; }
  void new_ipython_console();
  void switch_ipython_console(int index);
  void close_ipython_console(int index);
  void rename_ipython_console(int index, const std::string& title);
  const std::string& ipython_console_title(int index) const;
  /// 平台泵接口（按控制台下标；不带下标的旧接口作用于当前活动控制台）：
  int ipython_shell_id() const { return ipython_shell_id_at(active_ipython_); }
  int ipython_shell_id_at(int index) const;
  bool ipython_wants_start(std::string& dir, std::string& command) {
    return ipython_wants_start_at(active_ipython_, dir, command);
  }
  bool ipython_wants_start(std::string& dir) {
    std::string cmd;
    return ipython_wants_start(dir, cmd);
  }
  bool ipython_wants_start_at(int index, std::string& dir, std::string& command);
  void ipython_feed(std::string_view bytes) { ipython_feed_at(active_ipython_, bytes); }
  void ipython_feed_at(int index, std::string_view bytes);
  bool ipython_take_input(std::string& out) {
    return ipython_take_input_at(active_ipython_, out);
  }
  bool ipython_take_input_at(int index, std::string& out);
  bool ipython_take_resize(int& cols, int& rows) {
    return ipython_take_resize_at(active_ipython_, cols, rows);
  }
  bool ipython_take_resize_at(int index, int& cols, int& rows);
  int ipython_cols() const { return ipython_cols_at(active_ipython_); }
  int ipython_cols_at(int index) const;
  int ipython_rows() const { return ipython_rows_at(active_ipython_); }
  int ipython_rows_at(int index) const;
  void ipython_set_running(bool v) { ipython_set_running_at(active_ipython_, v); }
  void ipython_set_running_at(int index, bool v);
  bool ipython_running() const { return ipython_running_at(active_ipython_); }
  bool ipython_running_at(int index) const;
  bool ipython_wants_kill() { return ipython_wants_kill_at(active_ipython_); }
  bool ipython_wants_kill_at(int index);
  Rect ipython_dock_rect() const { return ipython_dock_rect_; }
  Rect ipython_data_rect() const { return data_dock_rect_; }
  Rect ipython_console_rect() const { return ipython_console_body_rect_; }
  bool panel_docked_right() const { return panel_right_; }
  bool sidebar_docked_right() const { return sidebar_right_; }
  /// 当前 IPython 会话的桥接缓存目录（供数据面板轮询 snapshot.json）；安装失败时为空。
  const std::string& ipython_bridge_dir() const { return ipython_bridge_dir_; }
  bool ipython_bridge_active() const { return !ipython_bridge_dir_.empty(); }
  /// 读取桥接快照（仅文件 mtime/size 变化时解析）；返回界面是否需要重绘。
  bool data_tick();
  bool data_tick_impl();
  void sync_plot_image();
  void handle_data_plot_action(int action);
  const core::IpythonDataSnapshot& ipython_data_snapshot() const {
    return data_panel_.snapshot();
  }
  /// 供测试/统计观察当前数据面板页签（变量/图）。
  int ipython_data_page() const { return static_cast<int>(data_panel_.page()); }
  int ipython_plot_index() const { return data_panel_.plot_index(); }
  /// 打开变量只读预览标签（同名复用）或 matplotlib 图预览标签。
  void open_data_variable(int index);
  void open_data_figure(int index);
  /// Ctrl+Alt+Enter：把当前行/选区发送到 IPython 控制台。
  void send_to_repl();
  /// 在 IPython 中运行当前文件（%run -i），运行后留在控制台继续查变量。
  void run_file_in_ipython();
  void set_dap_client(core::DapClient* dap) { dap_ = dap; }
  /// 由入口注入 TCP 传输（UI 层不能直接 include platform）。
  void set_dap_attach(
      std::function<bool(core::DapClient&, const std::string&, int)> attach,
      std::function<void(core::DapClient&)> reset_transport) {
    dap_attach_ = std::move(attach);
    dap_reset_transport_ = std::move(reset_transport);
  }
  void toggle_breakpoint();
  /// 指定行（1 起）切换断点，行号列点击和 F9 共用。
  void toggle_breakpoint_at(int line);
  void delete_breakpoint(const std::string& path, int line);
  void delete_all_breakpoints();
  /// Shift+F9：给当前行设置条件断点。
  void set_condition_breakpoint();
  void set_logpoint();
  void toggle_exception_breakpoints(int which);
  std::vector<core::DapBreakpoint> dap_points(const std::string& path) const;
  void refresh_breakpoints();
  /// 把设置里的值应用到所有标签页。
  void apply_settings();
  void apply_settings_now();
  void load_settings(const std::string* prefetched_proj_cfg = nullptr,
                     bool skip_sidebar_sync = false);
  void save_settings();
  void debug_start_or_continue();
  void debug_pause();
  void debug_step_over();
  void debug_step_in();
  void debug_step_out();
  void debug_stop();
  bool debug_active() const { return debug_active_; }
  bool code_folds_enabled() const { return folds_on_; }
  void debug_restart();
  /// 附加到已经运行 debugpy.listen 的 Python 进程（host:port）。
  void debug_attach_python(const std::string& endpoint);
  /// 从 launch.json 选择配置，下一次 F5 使用它。
  void choose_debug_configuration();
  /// 运行菜单「选择运行项目…」：切换已有 C++/Python 配置，或修改当前配置的目标/脚本。
  void choose_run_project();
  void debug_on_ready();
  void debug_on_stopped(const std::string& reason);
  void debug_on_stack(const std::vector<core::DapFrame>& frames);
  /// 非 ASCII 路径的 ASCII 影子：gdb 的 DAP 与 MinGW 的 ld 只认系统代码页路径。
  void setup_ascii_alias(const std::string& real_root);
  std::string to_shadow_path(const std::string& path) const;
  std::string from_shadow_path(const std::string& path) const;
  void debug_on_variables(const std::vector<core::DapVar>& vars);
  void rebuild_variable_rows();
  void toggle_debug_variable(const std::string& key);
  void rebuild_debug_scope_bindings(const std::string& source);
  int debug_binding_index_for(const std::string& base, size_t offset) const;
  void refresh_debug_inline_values();
  void debug_hover_tick(bool& repaint);
  void clear_debug_hover();
  void debug_show_value(const std::string& value);
  /// 当前帧的变量与监视结果（与调试面板同源）；回归测试直接断言。
  const std::vector<core::DapVar>& debug_variables() const { return vars_; }
  std::string debug_watch_value(const std::string& expr) const {
    const auto it = watch_vals_.find(expr);
    return it == watch_vals_.end() ? std::string() : it->second;
  }
  int debug_row() const { return debug_row_; }
  /// 添加一条监视表达式（调试中立即求值），并清空/刷新监视区。
  void add_watch();
  void clear_watches();
  void refresh_watches();
  /// 跳到调用栈第 index 帧对应的源码行。
  void debug_goto_frame(int index);
  void debug_on_continued();
  void debug_on_terminated();
  /// 适配器进程异常退出（崩溃或被杀）：复位调试界面并提示可以重启，不假装还在调试。
  void debug_on_adapter_exit();
  void debug_output(const std::string& text, const std::string& category = {});
  void debug_log(const std::string& text);
  bool debugging() const { return debug_active_; }
  /// 当前标签的光标字节偏移；没有标签返回 0。状态栏/回归测试用。
  size_t caret_offset();
  /// 跳到别处之前记下当前位置，Ctrl+Alt+- 回退；导航命令与回归测试共用。
  void remember_cursor();
  void cursor_undo();
  void cursor_redo();
  void repl_tick();
  bool repl_active() const { return repl_on_; }
  int repl_fd() const { return repl_ ? repl_->fd() : -1; }
  /// 语言服务器由平台层创建并注入（UI 层不碰进程）。可为空。
  void set_lsp_servers(core::LspClient* cpp, core::LspClient* python);
  /// 当前生效 Python 解释器所属虚拟环境根目录（系统解释器时返回空），供新建终端自动激活。
  std::string active_python_venv_dir() const;
  /// 按当前 settings_.python_lsp() 重启 Python 语言服务器并刷新状态提示。
  void restart_python_lsp();
  void pick_python_lsp();
  void pick_python_interpreter();
  void edit_python_lsp_command();
  /// 统一同步 Python LSP 状态到单一事实源与设置面板。
  void sync_python_lsp_status(std::string active_label, std::string active_command,
                              std::string status_text);
  /// 声明式状态栏命中表（统一 hover/cursor/click，彻底消除状态栏误穿透与漏同步）。
  void add_status_bar_hit(const Rect& rect, double pad_x, int cursor,
                          std::function<void()> on_click);
  void rebuild_status_bar_hits();
  bool handle_status_bar_click(double x, double y);
  /// 注入项目解释器的 Jedi 补全辅助进程（Python 编辑器补全优先走它，失败回退 LSP）。
  void set_python_completer(core::PythonCompleter* completer);
  /// 平台层提供的一次性命令执行器（用于 git）。
  void set_git_runner(std::function<std::string(const std::string&)> runner);
  /// 端口扫描器：平台层查本机监听端口，UI 只画。没有注入时面板显示为空。
  void set_port_lister(std::function<std::vector<core::PortInfo>()> lister) { port_lister_ = std::move(lister); }
  /// 格式化器：传入路径、全文、行范围（1 基，0/0 表示整文件），返回格式化后的全文。
  void set_formatter(std::function<std::string(const std::string&, const std::string&, int, int)> fmt) {
    formatter_ = std::move(fmt);
  }
  /// Ctrl+Shift+I：格式化当前文件。
  void format_document();
  /// Ctrl+K Ctrl+F：只格式化选区所在的行。
  void format_selection();
  /// 编辑器字号（Ctrl+= / Ctrl+- / Ctrl+0 / Ctrl+滚轮），平台层据此重建画笔。
  int font_px() const { return font_px_; }
  double ui_scale_setting() const { return settings_.ui_scale(); }
  std::string_view theme_name() const { return owned_theme_.name; }
  const Theme& theme() const { return owned_theme_; }
  /// 主题被切换（菜单、命令面板、恢复设置）时回调，平台层据此同步原生窗口边框/标题栏。
  std::function<void(const Theme&)> on_theme_changed;
  const Settings& settings() const { return settings_; }
  void zoom(int delta);
  void set_ui_scale(double scale);
  void step_ui_scale(int delta);
  void pick_ui_scale();
  std::function<void()> on_zoom;
  std::function<void()> on_ui_scale;
  std::function<void()> on_fullscreen;
  /// 光标悬停到可拖动的分界线/链接/差异块时通知平台层换指针：0=箭头 1=左右 2=上下 3=文本 4=手型。
  std::function<void(int)> on_cursor;
  /// 平台层按下/松开 Cmd(macOS) 或 Ctrl(Linux/Win) 时同步，让悬停中的符号立即出现/消去链接下划线。
  void set_nav_mod(bool down);
  /// 用系统文件夹选择器；参数是建议起点，返回空串表示用户取消。没有注入时退回自绘 FileDialog。
  std::function<std::string(const std::string&)> pick_folder;
  /// 系统打开/另存文件选择器；参数是建议起点，返回空串表示取消。
  std::function<std::string(const std::string&)> pick_file;
  std::function<std::string(const std::string&)> pick_save_file;
  /// 用系统文件管理器打开某个目录（explorer 右键用）。
  std::function<void(const std::string&)> open_externally;
  /// 工具探测：显式携带探测模式（PATH 存在性 vs `--version`），替代旧的字符串启发式。
  std::function<bool(const std::string&, core::ToolProbeMode)> tool_probe;
  /// 探测外部工具是否可用（「工具 --version」）；由平台入口注入，ui 层不直接跑进程。
  std::function<bool(const std::string&)> tool_checker;
  /// 为非 ASCII 目录创建纯 ASCII 影子路径（Windows junction）；由平台入口注入。
  std::function<std::string(const std::string&)> ascii_alias_factory;
  /// 递归删除文件/目录（长路径安全）；未注入时退回 std::filesystem。
  std::function<bool(const std::string&)> remove_tree;
  /// 移入系统回收站（优先于硬删 remove_tree，避免误删不可恢复）。
  std::function<bool(const std::string&)> trash_path;
  /// 递归复制文件/目录（长路径安全）；未注入时退回 std::filesystem。
  std::function<bool(const std::string&, const std::string&)> copy_tree;
  /// Ctrl+Shift+G：源代码管理视图。
  void toggle_scm();
  void toggle_outline();
  void toggle_problems();
  /// 端口面板：列出本机监听端口。
  void toggle_ports();
  void refresh_problems();
  void open_problem(int index);
  /// 当前所有编译/LSP 诊断（按路径、行、列排序）；回归测试也直接断言。
  std::vector<Problems::Row> problem_rows();
  /// 重扫本机监听端口（/proc/net/tcp）。
  void refresh_ports();
  /// 侧栏“时间线”：当前文件的本地快照 + git 提交。
  void refresh_timeline();
  /// 端口面板可见时每 1.5 秒重扫一次；返回 true 表示需要重画。
  bool ports_tick();
  /// 活动栏图标停留够久就弹出名称提示。
  bool hover_tick();
  /// 右下角通知气泡：一次性提示（保存、格式化完成之类）。
  void notify(std::string text);
  bool toast_tick();
  /// 每两秒看一眼磁盘：重载外部修改的文档，并同步可见文件树。
  bool disk_tick();
  /// 目录监听报告有变化：下一次 disk_tick 立即检查，不再等 2s 节流。
  void force_disk_refresh();
  /// 工作区所有根（第一个根 + 追加的文件夹）；目录监听需要。
  std::vector<std::string> workspace_roots() const;
  /// Ctrl+Shift+D：运行和调试视图。
  void toggle_debug_panel();
  /// 打开/收起 IPython 数据视图（活动栏图标、菜单、命令与快捷键共用）。
  void toggle_data_panel();
  /// 编辑区正文实际可用宽度（右侧 dock/侧栏会让出宽度）；回归测试断言用。
  double editor_content_width() const { return content_w(); }
  /// 当前标签栏总高度（含多行换行）；回归测试断言用。
  double tab_bar_height() const { return tab_h(); }
  void scm_refresh();
  size_t scm_change_count() const { return scm_.change_count(); }
  /// 把后台读到的 git 状态搬进面板（UI 线程）；有更新时返回 true 触发重绘。
  bool poll_scm();
  /// 接收当前文件的后台 git diff；结果只应用到仍打开该文件的标签。
  bool poll_git_marks();
  bool poll_git_log();
  bool poll_git_commit();
  bool poll_timeline();
  bool poll_remote_disk();
  /// 接收当前查询的后台结果；过期或已关闭的目标直接丢弃。
  bool poll_search();
  void refresh_git_marks();
  void scm_act(const std::string& path, bool unstage);
  void scm_commit(const std::string& message);

  /// 编译当前文件；run=true 时编译成功接着跑。
  void run_current(bool compile_only);
  /// 非调试运行选中的 launch.json C++ 配置（不再回退单文件 g++ 直编）。
  void run_cpp_program();
  /// 非调试运行 Python 程序（优先 launch.json 中活动 Python 配置，其次当前 .py）。
  void run_python_program();
  /// F7：按工作区的 CMakeLists.txt / Makefile 构建整个项目。
  void build_project();
  /// Ctrl+Shift+F7：清理后重新构建项目。
  void rebuild_project();
  /// 当前活动标签是否为 CSV/TSV（底栏据此显示对齐/缩回按钮）。
  bool csv_active() const;
  /// CSV 列对齐 / 缩回（Rainbow CSV 语义），写入当前编辑缓冲，可撤销。
  void csv_align_active();
  void csv_shrink_active();
  /// 底栏单按钮：未对齐时对齐（并关闭换行横向展开），已对齐时缩回。
  void csv_toggle_active();
  /// 生成/更新 .quanta/launch.json（一次补齐 C++ 与 Python 配置）。
  void add_build_launch_config();
  /// 明确新增/更新 C++ 配置；cmake_lists 为空时按活动文件/工作区自动选择。
  void add_cpp_launch_config(const std::string& cmake_lists = {});
  /// 新增/更新 Python 配置（活动 .py 优先，其次工作区扫描，最后输入路径）。
  void add_python_launch_config();
  /// 选择当前 C++ 构建目标（launch.json 配置 + 工作区里的 CMake 工程）。
  void select_cpp_build_target();
  /// 立即以指定 CMakeLists 构建/清理重建，并把它设为活动构建目标。
  void build_cmake_project(const std::string& cmake_lists, bool clean);
  /// 设为当前构建目标；launch.json 有匹配 cpp 配置时同步 active_cpp_config_/buildDirectory。
  void select_cmake_target(const std::string& cmake_lists, const std::string& build_dir = {});
  const std::string& active_cmake_lists() const { return active_cmake_lists_; }
  const std::string& active_build_dir() const { return active_build_dir_; }
  const std::string& active_cpp_config() const { return active_cpp_config_; }
  void stop_process();
  bool process_running() const;
  int process_fd() const;
  bool poll_process();  // 有新输出或进程结束返回 true（需要重绘）
  /// 节流后的文档同步 / 语言服务轮询；返回 true 表示界面需要重绘。
  /// 要一次参数提示（敲 ( / , 自动，Ctrl+Shift+Space 手动）。
  void request_signature();
  bool lsp_tick();
  void toggle_panel();
  /// Ctrl+`：开关底部终端。
  void toggle_terminal();
  /// 平台层驱动 shell：每个终端标签一个 shell，按索引驱动。
  int tab_count() const { return static_cast<int>(tabs_.size()); }
  int active_tab_index() const { return active_; }
  /// 当前活动文档的 UTF-8 文本（虚拟标签或空工作区返回空串）；回归测试用。
  std::string active_document_text() const;
  int term_tab_count() const { return static_cast<int>(terms_.size()); }
  bool term_wants_start(int idx, std::string& dir);
  void term_feed(int idx, std::string_view bytes);
  bool term_take_input(int idx, std::string& out) {
    return idx >= 0 && idx < static_cast<int>(terms_.size()) &&
           terms_[static_cast<size_t>(idx)]->take_input(out);
  }
  bool term_take_resize(int idx, int& cols, int& rows) {
    return idx >= 0 && idx < static_cast<int>(terms_.size()) &&
           terms_[static_cast<size_t>(idx)]->take_resize(cols, rows);
  }
  int term_cols(int idx) const {
    return idx >= 0 && idx < static_cast<int>(terms_.size()) ? terms_[static_cast<size_t>(idx)]->cols()
                                                             : 100;
  }
  bool term_running(int idx) const {
    return idx >= 0 && idx < static_cast<int>(terms_.size()) &&
           terms_[static_cast<size_t>(idx)]->running();
  }
  int term_rows(int idx) const {
    return idx >= 0 && idx < static_cast<int>(terms_.size()) ? terms_[static_cast<size_t>(idx)]->rows()
                                                             : 30;
  }
  enum class FocusArea {
    Editor,
    Sidebar,
    SearchView,
    ScmCommit,
    Terminal,
    Repl,
    Ipython,
    ProblemsFilter,
    ProblemsList,
    GitLogFilter,
    DebugConsole,
    DataSearch,
  };
  enum class UiLayer {
    MenuBar,
    ContextMenu,
    Prompt,
    FileDialog,
    RefPopup,
    Picker,
    Completion,
    FindBar,
    DiffPeek,
    DebugToolbar,
    Splitter,
    ActivityBar,
    Sidebar,
    IpythonDock,
    BottomPanel,
    StatusBar,
    TabBar,
    Breadcrumbs,
    MarkdownPreview,
    Welcome,
    EditorPane,
  };
  UiLayer hit_layer_at(double x, double y) const;
  int resolve_cursor(double x, double y) const;
  void sync_cursor();
  void set_focus(FocusArea target);
  FocusArea focus_area() const { return focus_area_; }
  bool term_focused() const { return focus_area_ == FocusArea::Terminal; }
  bool sidebar_focused() const { return focus_area_ == FocusArea::Sidebar; }
  bool repl_focused() const { return focus_area_ == FocusArea::Repl; }
  bool ipython_focused() const { return focus_area_ == FocusArea::Ipython; }
  bool debug_console_focused() const { return focus_area_ == FocusArea::DebugConsole; }
  /// 启用系统原生菜单栏（macOS）：隐藏自绘菜单条、保留命令清单，界面区域向上贴紧标题栏。
  void set_native_menu(bool on);
  bool native_menu() const { return native_menu_; }
  const std::vector<Menu>& menus() const { return menu_.menus(); }
  void show_settings() { open_settings_tab(); }
  void show_about();
  void set_renderer_name(std::string name) { renderer_name_ = std::move(name); }
  /// 显式 CLI 主题：初始化工作区加载配置后仍以该主题为准（不影响未显式指定的启动）。
  void set_theme_override(std::string name) { theme_override_ = std::move(name); }
  void set_cpp_debugger(std::string cmd, bool warn_non_ascii) {
    cpp_dap_command_ = std::move(cmd);
    cpp_dap_warn_non_ascii_ = warn_non_ascii;
  }
  /// 平台默认平滑滚动（VNC / 远程 X11 默认关闭，避免动画多帧往返撕裂；若用户配置过则尊重用户配置）。
  void set_smooth_scroll_default(bool on) {
    settings_.set_smooth_scroll_default(on);
    apply_settings_now();
  }
  /// 平台默认字形光栅化模式（远程/低带宽显示由平台探测注入，settings.json 可覆盖）。
  void set_glyph_mode_default(GlyphRasterMode mode) {
    settings_.set_glyph_mode_default(mode);
    apply_settings_now();
  }
  GlyphRasterMode glyph_mode() const { return settings_.resolved_glyph_mode(); }
  double active_scroll_pos() const;
  int active_scroll_row() const;
  void term_set_running(int idx, bool v) {
    if (idx >= 0 && idx < static_cast<int>(terms_.size()))
      terms_[static_cast<size_t>(idx)]->set_running(v);
  }
  /// 菜单里点了「终止终端」：平台层看到就杀掉对应的 shell。
  bool term_wants_kill(int idx);
  /// Ctrl+Shift+`：新开一个终端标签。
  void term_new_tab();
  void sync_term_views();
  void toggle_term_split();
  void hide_bottom();
  /// 关闭第 idx 个终端标签；shell 由平台层按 id 回收。
  void term_close_tab(int idx);
  /// 标签的稳定 id：关掉中间的标签后，平台层的 shell 不会串到别的标签上。
  int term_tab_id(int idx) const {
    return idx >= 0 && idx < static_cast<int>(term_ids_.size()) ? term_ids_[static_cast<size_t>(idx)] : -1;
  }
  std::string title() const;
  bool dirty() const;
  /// 大文件编辑后高亮还在防抖等待中：平台层靠它补最后一帧。
  bool needs_highlight() const;
  /// 编辑器滚动动画是否还在跑。
  bool animating() const;
  /// 注入合成器 VSync 帧间隔（ms）供滚动阻尼插值使用。
  void set_anim_dt_ms(double dt_ms);
  bool quit() const { return quit_; }
  /// 请求退出：无论是否有未保存改动都先弹确认菜单，确认后才置 quit_。
  void request_quit();

 private:
  struct Tab {
    std::unique_ptr<core::Document> doc;
    std::unique_ptr<EditorView> view;
    /// 统一多态标签页后端（Editor / Image / Settings / Diff / GitLog / Rebase）。
    std::unique_ptr<TabContent> content;
    Rect box;
    double cached_tab_w = 0;
    /// 固定标签：Ctrl+W 和批量关闭都跳过它，始终排在标签栏左侧。
    bool pinned = false;
    /// 预览标签：从文件树单击打开的临时标签，再单击别的文件时被顶掉。
    bool preview = false;
    /// 远端会话恢复时的按需占位标签：首次切到可见区域时再异步下载内容。
    bool deferred_remote = false;
    bool deferred_loading = false;

    bool is_virtual() const { return content && content->is_virtual(); }
    bool is_settings() const { return content && content->kind() == TabKind::Settings; }
    bool is_diff() const { return content && content->kind() == TabKind::Diff; }
    bool is_git_log() const { return content && content->kind() == TabKind::GitLog; }
    bool is_rebase() const { return content && content->kind() == TabKind::Rebase; }
    bool is_image() const { return content && content->kind() == TabKind::Image; }
    bool is_pdf() const { return content && content->kind() == TabKind::Pdf; }
    DiffView* diff() { return content ? content->as_diff() : nullptr; }
    const DiffView* diff() const { return content ? content->as_diff() : nullptr; }
    GitLogView* git_log() { return content ? content->as_git_log() : nullptr; }
    const GitLogView* git_log() const { return content ? content->as_git_log() : nullptr; }
    RebaseView* rebase() { return content ? content->as_rebase() : nullptr; }
    const RebaseView* rebase() const { return content ? content->as_rebase() : nullptr; }
    ImageTabContent* image() { return content ? content->as_image() : nullptr; }
    const ImageTabContent* image() const { return content ? content->as_image() : nullptr; }
    PdfTabContent* pdf() { return content ? content->as_pdf() : nullptr; }
    const PdfTabContent* pdf() const { return content ? content->as_pdf() : nullptr; }
  };

  Tab* active();
  /// 拖动标签重排：把 from 位置的标签挪到 to 位置。
  void move_tab(int from, int to);
  /// 分屏：右侧组显示 split_tab_，键盘与多数命令作用于焦点侧（active() 已按侧返回）。
  bool split_on() const {
    return !zen_ && split_tab_ >= 0 && split_tab_ < static_cast<int>(tabs_.size());
  }
  void toggle_split();
  /// 面板（终端/输出/问题/端口）在底部与右侧之间切换。
  void toggle_panel_right();
  /// 侧边栏（资源管理器/源代码管理/调试/大纲）在左与右之间切换。
  void toggle_sidebar_right();
  /// 面板整体区域（含自己的标签条）。
  Rect panel_box() const;
  /// 面板内容区（去掉顶部标签条）。
  Rect panel_body() const;
  /// 鼠标落在哪条可拖动分界线上：1=侧栏竖边 2=面板横边 0=都不是。
  int drag_edge_at(double x, double y) const;
  /// 编辑区宽度（侧边栏/面板停靠右侧时会变窄）。
  double content_w() const { return content_right_ - editor_x_; }
  /// 活动栏左边界：侧边栏停靠右侧时活动栏贴窗口右边。
  double activity_left() const;
  /// 把关着的两个编辑器组里的标签互换（VS Code 的「把编辑器移到另一组」）。
  void swap_groups();
  /// 上下分屏（下半区显示另一个标签）。
  void toggle_split_down();
  double local_y(double y) const {
    return y - (split_on() && focus_right_ && split_h_ ? split_y_ + 1 : editor_top_);
  }
  double local_x(double x) const {
    return x - (split_on() && focus_right_ && !split_h_ ? split_x_ + 1 : editor_x_);
  }
  struct BreadcrumbItem {
    std::string label;
    std::string path;
    int row = -1;
    bool is_file = false;
    bool is_symbol = false;
  };
  struct BreadcrumbHit {
    Rect box;
    std::string path;
    int row = -1;
    bool is_file = false;
  };
  /// 面包屑每段（仓库相对目录层级 + 文件名 + 符号路径）。
  std::vector<BreadcrumbItem> breadcrumb_items(Tab* t) const;
  void draw_breadcrumbs(Painter& p, Tab* t);
  void open_breadcrumb_dir(const std::string& dir);
  std::vector<BreadcrumbHit> breadcrumb_hits_;
  const Tab* active() const;
  int find_settings_tab() const;
  bool settings_tab_active() const;
  bool any_settings_visible() const;
  void open_settings_tab();
  void close_settings_tab();
  int find_diff_tab(const std::string& key) const;
  void open_diff_tab(std::string key, std::string title, const std::string& old_text,
                     const std::string& new_text, core::Lang lang_a, core::Lang lang_b,
                     std::string old_path = {}, std::string new_path = {},
                     bool reuse_key = true);
  Tab* pane_tab_at(double x, double y, int* index_out = nullptr);
  Rect tab_pane_rect(const Tab& t) const;
  bool try_open_link_at_cursor();
  void draw_tab_pane(Painter& p, Tab& t, const Rect& pane, bool allow_scroll_blit = false);
  /// preview=true 表示可被下一个预览文件顶掉的临时标签。
  void add_tab(core::Document doc, bool preview = false);
  /// PNG 走位图预览，不把二进制当文本塞进编辑器。
  void load_image_preview(Tab& t, const std::string& path);
  void load_image_preview_bytes(Tab& t, const std::string& path, const std::string& bytes);
  /// PDF 走轻量只读分页预览。
  void load_pdf_preview(Tab& t, const std::string& path);
  void load_pdf_preview_bytes(Tab& t, const std::string& path, const std::string& bytes,
                              std::unique_ptr<core::PdfDocument> parsed_pdf = nullptr);
  void close_active();
  /// 点击标签时同步「键盘焦点在哪一侧」：分屏下否则会出现选中 A 却改 B。
  void focus_tab(int index);
  /// 关一组标签：其中有未保存的就先弹确认，不让内容默默丢掉。
  void close_tabs(std::vector<int> idxs);
  /// 真的删标签（不确认）：从后往前删，下标不会错位。
  void do_close_tabs(std::vector<int> idxs);
  /// 先存再关；碰到未命名的标签就只打开保存对话框，标签留着。
  void save_then_close(std::vector<int> idxs);
  void next_tab();
  void prev_tab();
  /// Ctrl+Shift+T：重新打开最近关掉的标签。
  void reopen_closed_tab();
  void save_active();
  /// 保存失败时保留标签与脏标记，并把原因反馈到通知和输出面板。
  bool save_document(Tab& t, const std::string& path = {});
  /// 全部保存：把每个有路径的脏标签都写盘（Ctrl+K S）。
  void save_all();
  void show_open_dialog();
  void show_save_dialog(std::function<void(bool)> done = {});
  void consume_dialog_result();
  void build_menus();
  void copy_selection(bool cut);
  void paste_clipboard();
  void show_find(bool replace);
  /// Ctrl+P：按文件名/路径模糊查找并打开；首字符 > @ # : 切换到命令/符号/工作区符号/行号
  void quick_open();
  void quick_open_mode(const std::string& query);
  std::vector<Picker::Item> file_items();
  std::vector<Picker::Item> command_items();
  void remember_cmd(const std::string& title);
  std::vector<std::string> recent_cmds_;  // 命令面板的最近使用（MRU）
  std::vector<Picker::Item> symbol_items();
  std::vector<Picker::Item> workspace_symbol_items();
  /// Ctrl+Shift+P：把所有菜单命令摊成一份清单
  void toggle_comment();
  void toggle_block_comment();
  void show_goto_line();
  void goto_line_text(const std::string& text);
  /// 没有任何标签页时占满编辑区的欢迎屏（开始 / 最近 / 快捷键提示）
  void draw_welcome(Painter& p);
  void welcome_activate(int id);
  void open_to_side(int idx);
  void show_commands();
  /// Ctrl+R：最近打开过的文件（跨会话记住前 15 个）。
  void show_recent();
  /// 全局状态（跨工作区）：上次的目录、最近工作区、最近文件，存 ~/.config/quanta/state.json
  void load_global_state();
  void save_global_state();
  void touch_workspace(const std::string& dir);
  void touch_recent_file(const std::string& path);
  /// 最近文件列表：全局记录在前，再补本项目自己的，欢迎屏和 Ctrl+R 共用
  std::vector<std::string> recent_file_list() const;
  /// 文件菜单：切换到最近打开过的工作区
  void show_recent_workspaces();
  /// Ctrl+Shift+V：当前文件的 Markdown 预览，再按一次关掉。
  void toggle_markdown_preview();
  /// Ctrl+Shift+O：当前文件的符号列表，回车跳过去。
  void show_symbols();
  void workspace_symbols();
  void show_shortcuts();
  /// 可被 keybindings.json 覆盖的命令表（命令 id → 动作）。
  void init_commands();
  /// 按用户配置的键位分派；命中返回 true。
  bool dispatch_keymap(const KeyEvent& ev);
  std::vector<std::pair<std::string, std::function<void()>>> commands_;
  Keymap keymap_;
  void compare_with_saved();
  /// 文件树里「选择以比较」选中的那一侧，和另一个文件做差异。
  std::string compare_path_;
  /// 无脏文件时真正切工作区：清掉旧标签、旧覆盖层，再装新根。
  void apply_open_folder(const std::string& path);
  void apply_open_folder_prefetched(RemoteFolderPrefetch* prefetched);
  void apply_open_folder_prefetched_impl(const std::string& path,
                                         RemoteFolderPrefetch* prefetched);
  void open_preloaded_file(RemoteFilePrefetch file, bool preview);
  void init_tab_from_document(Tab& t, core::Document doc);
  void ensure_visible_deferred_tabs_loaded();
  void hydrate_deferred_remote_tab(int idx);
  void apply_hydrated_tab(RemoteFilePrefetch file);
  void start_remote_io_worker();
  void queue_remote_io_task(std::function<void()> fn);
  std::string normalized_root_key(const std::string& dir) const;
  std::string workspace_state_file() const;
  std::string workspace_recovery_dir() const;
  std::string file_history_dir(const std::string& file_path) const;
  std::string single_file_bin_dir(const std::string& file_dir) const;
  /// 把当前所有根（第一个 + 追加的）推给侧边栏，并写回本地工作区状态。
  void sync_sidebar_roots();
  void show_file_history();
  void show_commit_diff(const std::string& sha, const std::string& full, const std::string& root);
  void run_task();
  void run_project_build(bool clean);
  void choose_cmake_lists_then(const std::string& action,
                               std::function<void(const std::string&)> on_chosen);
  core::LaunchLoadResult load_launch_config_ws(const std::string& root);
  bool upsert_remote_launch_config(const core::LaunchAddRequest& req, std::string* written_path,
                                   std::vector<std::string>* added_names, std::string* error,
                                   std::string* warning);
  bool update_remote_launch_config(const std::string& name, const core::LaunchConfigPatch& patch,
                                   std::string* error, std::string* resulting_name);
  std::vector<std::string> discover_cmake_targets_ws(const std::string& cmake_lists,
                                                     const std::string& build_dir = {});
  void write_cpp_launch_config(const std::string& root, const std::string& cmake_lists,
                               const std::string& target, const std::string& active_file,
                               bool ensure_other = false);
  void write_python_launch_config(const std::string& root, const std::string& python_program,
                                  const std::string& active_file,
                                  const std::string& cmake_lists,
                                  bool ensure_other = false);
  void report_launch_write(bool ok, const std::string& written_path,
                           const std::vector<std::string>& names, const std::string& error,
                           const std::string& warning);
  void sync_active_after_launch_write(const std::string& root,
                                      const std::vector<std::string>& added_names);
  std::string canonical_cmake_lists(const std::string& path) const;
  void apply_cmake_target_context(const std::string& cmake_lists, const std::string& build_dir);
  std::string workspace_launch_root() const;
  /// 状态栏 CMake 段落的状态缓存（launch.json stamp 未变时不重新解析）。
  struct CmakeBarState {
    bool visible = false;
    std::string root;
    std::string cmake_lists;
    std::string build_dir;
    std::string config_name;
    std::string target;
    std::string build_target;
    std::string build_type;
    std::string project_label;
  };
  void refresh_cmake_bar(bool force = false);
  void invalidate_cmake_bar() { cmake_bar_dirty_ = true; }
  bool ensure_cmake_bar_config();
  double draw_cmake_status_bar(Painter& p, double ed_left, double status_y, double st_h,
                               double extra_right_reserve = 0.0);
  void open_cmake_menu_above(const Rect& anchor, std::vector<ContextMenu::Item> items);
  void open_cmake_project_menu(const Rect& anchor);
  void open_cmake_build_menu(const Rect& anchor);
  void open_cmake_debug_menu(const Rect& anchor);
  void open_cmake_type_menu(const Rect& anchor);
  void apply_cmake_build_target(const std::string& build_target);
  void apply_cmake_debug_target(const std::string& target);
  void apply_cmake_build_type(const std::string& build_type);
  void refresh_python_bar();
  void invalidate_python_bar() { python_bar_dirty_ = true; }
  void open_python_interpreter_menu(const Rect& anchor);
  void apply_python_interpreter(const std::string& value);
  double ipython_dock_max_width() const;
  std::string active_file_for_tools() const;
  bool start_prelaunch_task(const std::string& name);
  bool start_task_chain(const std::string& name);
  /// 带已解析 inputs 的入口：缺值时会弹 prompt/picker 后再次进入。
  bool start_task_chain_impl(const std::string& name,
                                std::map<std::string, std::string> inputs);
  bool start_next_task();
  /// Ctrl+Shift+F：先收查询串，再在整个项目里找
  void project_search();
  /// 点源代码管理标题栏的分支名：列出本地分支并切换。
  void show_branch_picker();
  void git_pull();
  void git_push();
  void git_sync();
  void git_fetch();
  void start_git_remote_op(int busy_id, const std::string& label, const std::string& cmd,
                           bool refresh_log);
  void git_commit_ext(const std::string& msg, bool amend, bool push);
  void open_git_log();
  void refresh_git_log();
  void open_working_diff(const std::string& path, bool staged, bool untracked, bool conflicted);
  void apply_git_hunk(const std::string& rel_path, bool staged, int hunk_idx, bool discard);
  void close_working_diffs_for(const std::string& rel_path);
  bool working_diff_has_changes(const std::string& rel_path, bool staged);
  void scm_stage_all(bool stage_all);
  void scm_discard(const std::string& path, bool untracked);
  void scm_discard_all();
  void scm_conflict_resolve(const std::string& path, int mode);
  void scm_conflict_op(bool cont);
  void git_branch_menu(const core::GitBranch& b);
  void git_commit_menu(double x, double y, const core::GitCommit& c);
  void show_git_compare_picker(int slot);
  void run_git_compare();
  void open_commit_compare(const core::GitCommit& c);
  void open_git_compare_file(const std::string& base_ref, const std::string& target_ref,
                             const core::GitCommitFile& file);
  void show_stash_manager();
  void open_interactive_rebase(const std::string& onto_ref);
  void toggle_git_blame();
  void refresh_active_blame();
  void checkout_branch(const std::string& name);
  /// Ctrl+Shift+H：在文件中替换（两段式输入：先搜索串，再替换串）
  void show_replace_in_files();
  void run_replace_in_files(const std::string& repl);
  /// 侧栏搜索结果里的「全部替换」：复用当前筛选结果立即确认；未就绪时等本次搜索完成再确认。
  void replace_in_sidebar();
  /// 侧栏搜索结果里的「替换」：替换当前选中的命中（无选中则第一条），随后选中下一条。
  void replace_one_in_sidebar();
  void apply_global_replace(const std::vector<core::SearchHit>& hits, const std::string& repl,
                            bool preserve_case, bool refresh_search = true,
                            bool keep_backups = false);
  void open_global_replace_confirm(const std::vector<core::SearchHit>& hits,
                                   const std::string& repl, bool preserve_case, bool truncated);
  /// 全局替换的大小写模式：侧栏搜索选项和「在文件中替换」共用。
  void toggle_preserve_case();
  void undo_global_replace();
  /// Ctrl+T：跨文件找符号（workspace/symbol）
  void show_workspace_symbols();
  void run_workspace_symbols(const std::string& query);
  void on_lsp_symbols(int id, std::vector<core::LspSymbol> syms);
  void prompt_new(const std::string& dir, bool folder);
  /// 文件或目录已在磁盘上改名后，同步编辑器内的路径引用。
  /// 经由 Vfs 的工作区路径/文件操作（本地与远端 SSH 共用）。
  std::string ws_abs(const std::string& path) const;
  bool ws_same(const std::string& a, const std::string& b) const;
  std::string absolute_path(const std::string& path) const { return ws_abs(path); }
  bool same_path(const std::string& a, const std::string& b) const { return ws_same(a, b); }
  void erase_same_path(std::vector<std::string>& paths, const std::string& path) const;
  bool ws_inside(const std::string& child, const std::string& root) const;
  std::string ws_rel(const std::string& full, const std::string& root) const;
  std::string ws_join(const std::string& a, const std::string& b) const;
  std::string ws_parent(const std::string& path) const;
  std::string ws_filename(const std::string& path) const;
  std::string ws_stem(const std::string& path) const;
  std::string ws_ext(const std::string& path) const;
  core::FileStat ws_stat(const std::string& path) const;
  bool ws_read_file(const std::string& path, std::string& out) const;
  bool ws_write_file(const std::string& path, std::string_view data) const;
  void path_renamed(const std::string& old_path, const std::string& new_path);
  void prompt_rename(const std::string& path);
  void confirm_delete(const std::string& path, double x, double y);
  void confirm_delete_many(const std::vector<std::string>& paths, double x, double y);
  /// 树内复制/剪切/粘贴：粘贴到焦点目录（或焦点文件的父目录）。
  void tree_copy(bool cut);
  void tree_paste();
  enum class SearchTarget { Sidebar, Picker, Replace };
  void start_search(SearchTarget target, const std::string& query);
  void search_worker();
  void run_project_search(const std::string& query);
  void run_sidebar_search();
  void open_search_hit(int index);
  std::vector<std::string> list_project_files() const;
  /// 指定工作区根下 .vscode/settings.json 里启用的 search.exclude / files.exclude 规则。
  /// 在搜索后台线程调用，避免远端工作区在 UI 线程做同步读文件 RPC。
  std::vector<std::string> search_excludes_for(const std::vector<std::string>& roots) const;
  /// 某文件属于哪个根（多根时取最长的匹配前缀）。
  std::string root_for(const std::string& path) const;
  void find_action(FindAction a);
  void refresh_find(bool move_caret);
  void find_step(int direction);
  void find_repeat(int direction);
  void replace_current();
  void replace_all_find();
  void draw_tabs(Painter& p);
  /// 最左侧的竖条：资源管理器 / 搜索 / 源代码管理 / 运行 / 设置。
  void draw_activity(Painter& p);
  void draw_activity_tip(Painter& p);
  void draw_toasts(Painter& p);
  int activity_hit(double x, double y) const;
  void ensure_root(const std::string& hint);
  void toggle_sidebar();
  /// 禅模式：隐藏菜单栏、标签栏、面包屑、侧边栏和底部面板，只留正文。
  void toggle_zen();
  /// 视图菜单里的「缩略图」：对所有标签一起开关。
  void toggle_minimap();
  void toggle_folds();
  /// 统一开关自动换行：同步设置项、所有编辑器标签与差异视图。
  void toggle_word_wrap();
  void pick_theme();
  void tab_mouse_down(double x, double y);
  void editor_key(const KeyEvent& ev);
  void repl_key(const KeyEvent& ev);
  void repl_submit();
  struct ReplLaunch {
    std::string command;
    bool ipython = false;
    std::string bridge_dir;
  };
  /// 项目解释器 -m IPython → PATH ipython/ipython3 → 项目解释器 -i，两套 REPL 共用。
  ReplLaunch repl_launch_command(bool simple_prompt, const std::string& bridge_override = {});
  /// 普通终端标签已退出时标记为下次打开重启（IPython 走右侧专用控制台）。
  void restart_terminal_if_dead(int idx);
  void draw_repl_input(Painter& p);
  void ensure_ipython_terminal();
  void open_ipython_panel(bool focus_console);
  void start_ipython_console(bool clear_terminal);
  bool read_png_argb(const std::string& full_path, std::vector<unsigned char>& pixels, int& width,
                     int& height);
  struct IpythonConsole {
    std::string title;
    int shell_id = 0;
    std::unique_ptr<Terminal> term;
    std::string bridge_override;
    std::string bridge_dir;
    std::string launch_command;
    bool pending_start = false;
    bool kill_requested = false;
    bool ipython_mode = false;
    std::string marker_buf;
    std::set<std::string> inline_files;
  };
  IpythonConsole* ipy_at(int index);
  const IpythonConsole* ipy_at(int index) const;
  IpythonConsole* ipy_active() { return ipy_at(active_ipython_); }
  const IpythonConsole* ipy_active() const { return ipy_at(active_ipython_); }
  void ensure_ipy_console_terminal(IpythonConsole& console);
  void sync_active_ipython();
  void queue_ipython_payload(const std::string& payload);
  void draw_ipython_dock(Painter& p);
  void schedule_ipython_completion(bool force = false);
  void close_ipython_completion();
  bool ipython_completion_key(const KeyEvent& ev);
  void ipython_completion_tick();
  bool handle_terminal_key(Terminal& tm, const KeyEvent& ev, bool is_ipython);
  void accept_ipython_completion();
  void draw_ipython_completion(Painter& p);
  bool ipython_prompt_input(std::string& code) const;
  void toggle_ipython_data_panel();
  void draw_debug_toolbar(Painter& p);
  void on_debug_toolbar_click(int id);
  void sync_side_visibility();
  void layout_views();
  /// 底部区顶部的 终端 / 输出 / 问题 标签栏，占住三个面板各自的标题条。
  static constexpr double kBottomTabH = 30;
  static constexpr double kTermListW = 148;
  double menu_h() const {
    if (native_menu_) return 0.0;
    return lh_ <= 21 ? MenuBar::kHeight : std::round(lh_ + 14.0);
  }
  double tab_row_h() const { return lh_ <= 21 ? 34.0 : std::round(lh_ + 16.0); }
  double tab_h() const { return tab_row_h() * (tab_wrap_ ? std::max(1, tab_rows_) : 1); }
  void update_tab_rows();
  double breadcrumb_h() const {
    if (!split_on() && settings_tab_active()) return 0.0;
    return lh_ <= 21 ? 24.0 : std::round(lh_ + 10.0);
  }
  double bottom_tab_h() const { return lh_ <= 21 ? kBottomTabH : std::round(lh_ + 14.0); }
  struct BottomTabHit {
    double x;
    double w;
    int which;  // 0..N-1 终端，1000 输出，1001 问题，1002 端口，1003..1007 按钮
  };
  std::vector<BottomTabHit> bottom_hits_;
  bool term_list_open_ = false;  // 窄面板下终端下拉列表是否展开
  std::vector<std::pair<Rect, int>> term_list_hits_;
  int hot_bottom_hit_ = -1;
  int hot_term_row_ = -1;
  double bottom_h_ = 0;
  void draw_term_sidebar(Painter& p, const Theme& t);
  void draw_bottom_tabs(Painter& p, const Theme& t);
  /// 切到某个底部面板；点到已经激活的标签就整个收起。
  void activate_bottom(int which);
  core::LspClient* lsp_for(const std::string& path) const;
  void lsp_on_diagnostics(const std::string& path, std::vector<core::LspDiagnostic> diags);
  void draw_lsp_status(Painter& p);

  // 编译输出里的诊断：gcc/g++ 的 path:line:col: error，py_compile 的 File "x", line N
  struct Problem {
    std::string path;
    int row = 0;  // 0 基
    int col = 0;
    int severity = 1;  // 1 错误，2 警告
    std::string message;
  };
  void collect_problems(const std::string& output);
  void apply_problem_marks();
  void open_problem_row(const Problems::Row& row);
  void goto_problem(int dir);

  // 补全弹窗与转到定义
  void request_completion(bool manual, char trigger = 0);
  bool completion_prefix_ok(char ch) const;
  void close_lsp_document();
  void restart_language_server();
  void reset_lsp_pending();
  void expire_lsp_pending();
  void lsp_sync_now();
  void on_lsp_completion(int id, std::vector<core::LspCompletion> items);
  void on_python_completion(int id, std::vector<core::PythonCompletion> items);
  void on_lsp_definition(int id, std::vector<core::LspLocation> locations);
  void on_lsp_references(int id, std::vector<core::LspLocation> locations);
  /// 调用层级：prepare 光标符号 → 选方向 → 列出调用者/被调用者。
  void show_call_hierarchy();
  void request_calls(bool incoming);
  void on_lsp_call_hierarchy(int id, std::vector<core::LspCallItem> items);
  void on_lsp_calls(int id, std::vector<core::LspCall> calls);
  /// 类型层级：prepare 光标符号 → 选父类型/子类型 → 列出结果。
  void show_type_hierarchy();
  void request_types(bool super);
  void on_lsp_type_hierarchy(int id, std::vector<core::LspCallItem> items);
  void on_lsp_types(int id, std::vector<core::LspCallItem> items);
  bool completion_key(const KeyEvent& ev);
  void accept_completion();
  void close_completion();
  void draw_completion(Painter& p);
  void goto_definition();
  void goto_diff_definition(const std::string& diff_key, const DiffView::NavTarget& target);
  void goto_declaration();
  void goto_type_definition();
  void goto_implementation();
  /// kind：0 定义、1 声明、2 类型定义、3 实现；peek 只预览不跳转。
  void request_navigation(int kind, bool peek);
  void goto_location(const core::LspLocation& loc);
  void show_locations(const std::string& title, const std::vector<core::LspLocation>& locations);
  /// Alt+F12：浮窗预览定义，不跳走。
  void peek_definition();
  /// Ctrl+K Ctrl+I：在光标处主动要一次悬停提示。
  void show_hover_at_cursor();
  /// 暂停时输入表达式，在当前选中帧求值。
  void evaluate_expression();
  /// Ctrl+Shift+Y：调试控制台（在调试面板里反复求值表达式）。
  void open_debug_console();
  void submit_debug_command();
  void draw_debug_console_input(Painter& p);
  void show_debug_output();
  /// 结束调试会话并清空栈/变量/内联值；note 非空时写进调试输出。
  void end_debug_session(const std::string& note);
  /// 按适配器声明的异常断点过滤器发送当前勾选状态；三个入口共用。
  void dispatch_exception_breakpoints();
  /// F6 / Shift+F6：在编辑器、侧栏、终端之间循环焦点。
  void focus_cycle(int dir);
  void find_references();
  /// Alt+O：在 .cpp/.h 之间切换；同名候选多个时用 Picker 选择。
  void switch_header_source();
  void rename_symbol();
  /// 代码操作：Ctrl+. 向语言服务器要 Quick Fix / 重构，选一条应用。
  void show_code_actions();
  void on_lsp_code_actions(int id, core::Json actions);
  int on_lsp_command_done(int id, core::Json edit, std::string* failure = nullptr);
  /// 执行选中的代码操作：自带 edit 就直接应用，只有命令就交给服务器。
  void run_code_action(const core::Json& action);
  /// 把一份 WorkspaceEdit 应用到已打开的标签和未打开的文件，返回真正改了几个文件。
  /// 未打开文件先按磁盘内容打开为 Document 再原子保存；任何失败都写进 failure（路径+原因）。
  int apply_workspace_edit(const core::Json& edit, std::string* failure = nullptr);
  bool code_action_pending_ = false;
  int code_action_request_ = -1;
  double code_action_sent_ms_ = 0;
  void on_lsp_rename(int id, core::Json edit);
  core::LspPosition document_position() const;

  Theme owned_theme_;
  const Theme* theme_;
  std::string theme_override_;
  Clipboard* clipboard_ = nullptr;
  core::PdfLoader pdf_loader_;
  bool pdf_async_render_ = true;
  MenuBar menu_;
  FileDialog dialog_;
  FindBar find_;
  Sidebar sidebar_;
  OutputPanel panel_;
  OutputPanel debug_out_;
  std::string debug_input_;
  std::vector<std::string> debug_input_history_;
  int debug_input_hist_ = -1;
  Rect debug_input_rect_{};
  Rect debug_input_caret_{};
  Terminal& term() { return *terms_[static_cast<size_t>(term_active_)]; }
  const Terminal& term() const { return *terms_[static_cast<size_t>(term_active_)]; }
  /// 终端左右分屏：right 那一半是 terms_[term_split_]。
  bool term_split_on() const {
    return term_split_ >= 0 && term_split_ < static_cast<int>(terms_.size()) &&
           term_split_ != term_active_;
  }
  int term_focus_index() const {
    return term_split_on() && term_focus_right_ ? term_split_ : term_active_;
  }
  /// 键盘实际打进去的那个终端。
  Terminal& input_term() { return *terms_[static_cast<size_t>(term_focus_index())]; }
  const Terminal& input_term() const { return *terms_[static_cast<size_t>(term_focus_index())]; }
  std::vector<std::unique_ptr<Terminal>> terms_;  // 每个终端标签一个实例
  int term_active_ = 0;
  int term_split_ = -1;
  bool panel_max_ = false;
  bool status_hidden_ = false;
  bool minimap_on_ = true;  // 右键那列缩略图，全局一个开关
  // 默认开启折叠；超大文件例外，见 add_tab/apply_settings_now 的行数阈值。
  bool folds_on_ = false;  // 代码折叠默认关闭，避免默认显示折叠箭头误触；可在视图菜单开启
  bool activity_hidden_ = false;
  double status_h() const {
    return status_hidden_ ? 0.0
                          : (lh_ <= 21 ? EditorView::kStatusHeight : std::round(lh_ + 10.0));
  }
  double win_status_h() const { return (status_hidden_ || zen_) ? 0.0 : status_h(); }
  double work_bottom() const { return static_cast<double>(h_) - win_status_h(); }
  void draw_status_bar(Painter& p);
  bool term_focus_right_ = false;
  Scm scm_;
  SearchView search_view_;
  DebugPanel debug_panel_;
  DataPanel data_panel_;
  // 右侧 IPython dock：上半 DataPanel，下半多控制台；关闭只隐藏不杀进程。
  // ipython_term_ 指向当前活动控制台的 Terminal，不持有所有权。
  Terminal* ipython_term_ = nullptr;
  std::vector<std::unique_ptr<IpythonConsole>> ipython_consoles_;
  int active_ipython_ = -1;
  int ipython_title_seq_ = 0;
  bool ipython_panel_open_ = false;
  double ipython_panel_w_ = 380;
  bool ipython_drag_ = false;
  bool ipython_selecting_ = false;
  bool ipython_data_visible_ = true;
  int hot_ipython_btn_ = 0;
  std::vector<Rect> ipy_tab_rects_;
  std::vector<Rect> ipy_tab_close_rects_;
  Rect ipy_new_btn_{};
  int hot_ipy_tab_ = -1;
  bool hot_ipy_new_ = false;
  bool ipy_comp_active_ = false;
  bool ipy_comp_pending_ = false;
  bool ipy_comp_waiting_ = false;
  bool ipy_comp_force_ = false;
  uint64_t ipy_comp_seq_ = 0;
  double ipy_comp_deadline_ = 0;
  double ipy_comp_timeout_ = 0;
  std::string ipy_comp_query_;
  int ipy_comp_start_ = 0;
  int ipy_comp_end_ = 0;
  std::vector<std::string> ipy_comp_items_;
  int ipy_comp_selected_ = 0;
  Rect ipy_comp_rect_{};
  std::thread ipy_comp_thread_;
  std::mutex ipy_comp_mu_;
  std::atomic<bool> ipy_comp_async_running_{false};
  std::atomic<bool> ipy_comp_async_ready_{false};
  uint64_t ipy_comp_async_seq_ = 0;
  std::string ipy_comp_async_body_;
  std::vector<std::pair<Rect, int>> ipy_comp_hits_;
  Rect ipython_dock_rect_{};
  Rect data_dock_rect_{};
  Rect ipython_console_rect_{};
  Rect ipython_console_header_rect_{};
  Rect ipython_console_body_rect_{};
  Rect ipython_data_toggle_btn_{};
  Rect ipython_data_close_btn_{};
  Rect ipython_plot_mode_btn_{};
  Rect ipython_restart_btn_{};
  Rect ipython_clear_btn_{};
  Rect ipython_close_btn_{};
  Rect debug_toolbar_rect_{};
  Rect debug_toolbar_grip_rect_{};
  std::vector<std::pair<Rect, int>> debug_toolbar_hits_;
  int hot_debug_toolbar_ = -1;
  bool debug_toolbar_drag_ = false;
  double debug_toolbar_off_x_ = 0.0;
  double debug_toolbar_off_y_ = 0.0;
  double debug_toolbar_drag_x0_ = 0.0;
  double debug_toolbar_drag_y0_ = 0.0;
  double debug_toolbar_drag_off_x0_ = 0.0;
  double debug_toolbar_drag_off_y0_ = 0.0;
  void draw_tooltip(Painter& p, const Rect& anchor, const std::string& text);
  struct CursorSpot {
    std::string path;
    int row = 0;
    size_t col = 0;
  };
  std::vector<CursorSpot> cursor_stack_;
  std::vector<CursorSpot> cursor_fwd_;
  int split_tab_ = -1;  // 右侧组的标签；-1 表示未分屏
  bool focus_right_ = false;
  bool split_h_ = false;  // true 时改为上下分屏（下半区放 split_tab_）
  double split_ratio_ = 0.5;  // 分屏比例：左侧/上半占的比例，可拖分割线调
  bool split_drag_ = false;   // 正在拖分屏分割线
  double split_x_ = 0;
  double split_y_ = 0;
  std::vector<core::DapFrame> frames_;
  std::vector<core::DapVar> vars_;
  std::vector<BreakpointRow> bp_rows_;
  Settings settings_;
  GlyphRasterMode applied_glyph_mode_ = GlyphRasterMode::Default;
  double applied_ui_scale_ = 0.0;
  std::function<std::string(const std::string&, const std::string&, int, int)> formatter_;
  Outline outline_;
  RemotePanel remote_panel_;
  Problems problems_view_;
  Ports ports_view_;
  std::chrono::steady_clock::time_point ports_stamp_{};
  std::thread ports_thread_;
  std::atomic<bool> ports_running_{false};
  std::atomic<bool> ports_ready_{false};
  std::mutex ports_mu_;
  std::vector<core::PortInfo> ports_pending_rows_;
  std::string timeline_path_;
  unsigned outline_version_ = 0;
  int outline_tab_ = -1;
  bool outline_lsp_pending_ = false;
  int outline_lsp_request_ = -1;
  unsigned outline_lsp_version_ = ~0u;  // 哨兵：这个版本还没请求过 documentSymbol
  int outline_lsp_tab_ = -1;
  double outline_local_ms_ = 0;
  double outline_lsp_ms_ = 0;
  void on_lsp_document_symbols(int id, std::vector<core::LspDocumentSymbol> syms);
  bool folds_lsp_pending_ = false;
  int folds_lsp_request_ = -1;
  unsigned folds_lsp_version_ = ~0u;
  double folds_lsp_ms_ = 0;
  double folds_change_ms_ = 0;
  void on_lsp_folding_ranges(int id, std::vector<core::LspFoldingRange> ranges);
  std::function<std::string(const std::string&)> git_run_;
  std::function<std::vector<core::PortInfo>()> port_lister_;
  FocusArea focus_area_ = FocusArea::Editor;
  FocusTarget* active_focus_ = nullptr;
  std::array<std::unique_ptr<FocusTarget>, 12> focus_targets_;
  FocusTarget* focus_target_for(FocusArea target);
  void clear_panel_hover();
  bool dispatch_panel_scroll(bool in_side, double rows, bool horizontal, bool shift);
  std::vector<char> term_pending_;  // 每个标签各自的待启动标记
  std::vector<char> term_kill_;     // 每个标签各自的终止请求
  std::vector<int> term_ids_;       // 标签 id，与 terms_ 一一对应
  std::vector<std::string> term_start_dirs_;
  int term_next_id_ = 1;
  void sync_term_focus();
  char quick_mode_ = 0;  // 快速打开当前的前缀模式（0 表示文件模式）
  std::vector<std::string> watch_exprs_;              // 监视表达式
  std::map<std::string, std::string> watch_vals_;     // 表达式 → 最近一次结果
  std::deque<std::string> eval_queue_;                // 已发出、等结果的监视求值
  int manual_evals_ = 0;                              // 手动求值的待回结果数
  ProcessHost* proc_ = nullptr;

  // 旧 ProcessHost REPL（仅测试注入 set_repl_host 时使用）与调试状态
  core::DapClient* dap_ = nullptr;
  std::function<bool(core::DapClient&, const std::string&, int)> dap_attach_;
  std::function<void(core::DapClient&)> dap_reset_transport_;
  std::map<std::string, std::set<int>> breakpoints_;
  std::map<std::string, std::map<int, std::string>> bp_conditions_;
  std::map<std::string, std::map<int, std::string>> bp_logs_;
  bool debug_active_ = false;
  bool debug_program_output_ = false;
  bool debug_paused_ = false;
  bool exc_uncaught_ = false;  // 未捕获异常处停下
  bool exc_caught_ = false;    // 已捕获异常处停下
  int debug_row_ = -1;
  std::string debug_path_;         // 当前堆栈帧路径，仅用于停住位置与内联值
  std::map<std::string, std::vector<core::DapVar>> var_children_;
  std::map<std::string, core::DapVar> var_nodes_;
  std::set<std::string> expanded_vars_;
  std::set<std::string> pending_vars_;
  uint64_t var_tree_gen_ = 0;
  struct DebugScopeDecl {
    std::string name;
    size_t start_off = 0;
    size_t scope_start = 0;
    size_t scope_end = 0;
    int line = 0;
  };
  struct DebugVarBinding {
    std::string base;
    std::string display;
    core::DapVar var;
    int decl_id = -1;
  };
  std::vector<DebugScopeDecl> debug_decls_;
  std::vector<DebugVarBinding> debug_bindings_;
  uint64_t debug_hover_gen_ = 0;
  std::string debug_hover_expr_;
  bool debug_hover_shown_ = false;
  std::string alias_real_root_;    // 启用非 ASCII 影子时的真实根
  std::string alias_shadow_root_;  // 影子根；空表示没启用
  /// 最近一次编译的真实目录：影子目录里编译出的相对诊断路径要按它还原。
  std::string last_compile_real_dir_;
  std::string debug_source_path_;  // 本次启动的源文件，重启始终回到这里
  std::string debug_adapter_command_;  // 本次启动的调试适配器命令，异常退出提示里带上
  std::string debug_config_name_;  // 用户显式选择的 launch.json 配置名
  std::string debug_build_dir_;
  // 当前 C++ 构建目标（UI 侧内存态；切换工作区清空，与 debug_config_name_ 相互独立）。
  std::string active_cmake_lists_;
  std::string active_build_dir_;
  std::string active_cpp_config_;
  CmakeBarState cmake_bar_;
  std::string cmake_bar_stamp_;
  std::string cmake_bar_root_;
  bool cmake_bar_dirty_ = true;
  int hot_status_cmake_ = 0;
  std::string python_bar_text_;
  std::string cached_python_interpreter_;
  std::string python_bar_stamp_;
  std::string python_bar_root_;
  bool python_bar_dirty_ = true;
  std::string cached_python_launcher(const std::string& pyroot) const;

  ProcessHost* repl_ = nullptr;
  bool repl_ipython_ = false;  // 当前 REPL 是否跑在真实 IPython 上（决定 --simple-prompt / %run）
  // 当前活动控制台的桥接目录镜像（供数据面板轮询/补全/图打开使用）。
  std::string ipython_bridge_dir_;
  std::string plot_image_key_;
  std::string data_tick_dir_;  // 上次轮询的桥接目录，目录变化时丢弃旧快照
  std::string data_tick_content_;  // 上次读到的 snapshot 原文，用于内容级比对
  bool data_tick_content_valid_ = false;
  bool data_tick_oversize_ = false;
  struct ImageBrowserJob;
  std::vector<std::shared_ptr<ImageBrowserJob>> image_browser_jobs_;
  void start_image_browser_job(const std::string& scope, const std::string& label);
  void cancel_image_browser_jobs();
  std::thread data_poll_thread_;
  std::mutex data_poll_mu_;
  std::atomic<bool> data_poll_running_{false};
  std::atomic<bool> data_poll_ready_{false};
  bool data_poll_needed_ = true;
  double data_poll_next_ms_ = 0.0;
  uint64_t data_poll_gen_ = 0;
  uint64_t data_poll_res_gen_ = 0;
  std::string data_poll_res_dir_;
  std::string data_poll_res_content_;
  bool data_poll_res_ok_ = false;
  bool data_poll_res_oversize_ = false;
  bool repl_on_ = false;
  std::string repl_input_;
  std::vector<std::string> repl_history_;
  int repl_hist_ = -1;
  int last_exit_ = -2;
  /// 项目构建结束后给一次成功/失败提示（区别于普通运行输出）。
  bool build_after_exit_ = false;
  /// F5 的前置任务或编译成功后，再继续启动调试会话。
  bool debug_after_build_ = false;
  /// 续跑调试时跳过已经完成的 preLaunchTask，后续自动编译也不能把它重新触发。
  bool debug_skip_prelaunch_ = false;
  /// 单进程宿主按顺序推进任务依赖；队列非空表示正在执行一条任务链。
  std::vector<std::pair<std::string, std::string>> task_chain_;
  size_t task_chain_index_ = 0;
  /// dependsOrder: parallel 的并行组；每个单元有自己的进程宿主和子链。
  struct ParallelUnit {
    std::string name;
    std::vector<std::pair<std::string, std::string>> chain;
    size_t next = 0;
    std::unique_ptr<ProcessHost> host;
    bool done = false;
  };
  struct ParallelGroup {
    std::vector<ParallelUnit> units;
    std::string followup_name;
    std::string followup_cmd;
    bool failed = false;
  };
  std::unique_ptr<ParallelGroup> parallel_;
  bool start_parallel_unit(ParallelUnit& unit);
  void cancel_parallel();
  std::vector<Problem> problems_;
  std::string problem_carry_;
  // 原始诊断独立于标签生命周期；关闭文件后问题面板仍能展示并在重开时换算列号。
  std::map<std::string, std::vector<core::LspDiagnostic>> lsp_diagnostics_;
  core::LspClient* lsp_cpp_ = nullptr;
  core::LspClient* lsp_py_ = nullptr;
  core::PythonCompleter* python_completer_ = nullptr;
  int py_comp_request_ = -1;
  std::string py_comp_path_;
  std::string lsp_synced_path_;      // 已同步到服务器的文档
  unsigned lsp_synced_version_ = 0;
  double lsp_change_ms_ = 0;         // 最近一次编辑时刻，用于防抖
  unsigned lsp_observed_version_ = 0;  // 上次 tick 看到的版本，用来判定"停止输入"
  struct LspStartState {
    double retry_ms = 0;
    bool notified = false;
    bool started = false;             // 已成功启动，等待确认进程没有立即退出
    bool fallback_notified = false;   // PATH pylsp 回退提示只报一次
    std::string command;              // 本次启动命令，快速退出提示里带上
  };
  std::map<core::LspClient*, LspStartState> lsp_start_state_;
  bool lsp_dirty_ = false;

  // 悬停提示（LSP hover）：鼠标在正文里静置一小会儿再问服务器
  std::string hover_text_;
  Rect hover_box_;
  /// 欢迎屏可点行的命中矩形（first = 屏幕坐标，second = 动作 id）
  /// 上次会话打开的文件（存在 .quanta/settings.json 里）
  std::vector<std::string> session_files_;
  struct RecoveryEntry {
    std::string path;
    std::string text;
  };
  std::vector<RecoveryEntry> session_recovery_;
  struct SessionCursor {
    std::string path;
    int row = 0;
    size_t col = 0;
    size_t anchor = 0;
    bool selected = false;
    int scroll = 0;
  };
  std::vector<SessionCursor> session_cursors_;
  int session_active_ = -1;
  int session_split_ = -1;
  bool session_split_h_ = false;
  bool session_focus_right_ = false;
  size_t recovery_sig_ = static_cast<size_t>(-1);
  double recovery_ms_ = 0;
  /// 用户明确丢弃未保存内容时，写设置要跳过 recovery，避免下次启动复活。
  bool suppress_recovery_ = false;
  /// 全局记忆（跨工作区，存在 ~/.config/quanta/state.json）
  std::string last_workspace_;
  std::vector<std::string> recent_workspaces_;  // 最近工作区，最多 10 个
  std::vector<std::string> recent_files_;       // 最近文件，最多 20 个
  bool persist_enabled_ = true;
  std::vector<std::pair<Rect, int>> welcome_hits_;
  int welcome_hover_ = -1;
  int hover_pending_ = -1;  // 正在等待的 hover 请求 id
  bool sig_box_ = false;     // 当前浮窗显示的是参数提示（跟着光标走）
  int sig_pending_ = -1;     // 正在等待的参数提示请求 id
  double sig_request_ms_ = 0;  // >0 表示到点就发一次参数提示请求
  double comp_request_ms_ = 0;  // >0 表示到点触发防抖后的自动补全请求
  char comp_request_trigger_ = 0;
  double sig_sent_ms_ = 0;
  double last_click_ms_ = 0;   // 双击判定
  int last_click_count_ = 0;   // 连击次数（3 次选整行）
  double last_click_x_ = 0;
  double last_click_y_ = 0;
  double hover_move_ms_ = 0;   // 鼠标最后一次移动的时刻
  double hover_sent_ms_ = 0;   // 上次发 hover 请求的时刻
  void clear_hover();

  struct CompletionPopup {
    bool active = false;
    bool pending = false;  // 已发请求，等结果
    int request = -1;      // 旧请求不得覆盖下一次补全。
    int selected = 0;
    double x = 0;
    double y = 0;
    std::vector<core::LspCompletion> items;
  } comp_;
  double comp_sent_ms_ = 0;
  bool def_pending_ = false;
  int def_request_ = -1;
  int def_kind_ = 0;
  double def_sent_ms_ = 0;
  bool def_from_click_ = false;
  std::string def_click_path_;
  int def_click_row_ = -1;
  int def_click_col_ = 0;
  std::string def_click_symbol_;
  bool peek_pending_ = false;
  bool peek_show_ = false;
  bool refs_pending_ = false;
  int refs_request_ = -1;
  double refs_sent_ms_ = 0;
  bool refs_popup_mode_ = false;
  std::string refs_symbol_;
  bool nav_mod_ = false;
  void update_nav_hover(double x, double y);
  void show_references_popup(const std::string& symbol,
                             const std::vector<core::LspLocation>& locations);
  void open_gutter_diff_peek(int row, double anchor_y);
  void revert_diff_hunk(const core::GitDiffHunk& hunk);
  bool call_pending_ = false;
  int call_request_ = -1;
  double call_sent_ms_ = 0;
  bool call_incoming_ = true;
  core::LspCallItem call_item_;
  bool type_pending_ = false;
  int type_request_ = -1;
  double type_sent_ms_ = 0;
  bool type_super_ = true;
  core::LspCallItem type_item_;
  bool syms_pending_ = false;
  int syms_request_ = -1;
  double syms_sent_ms_ = 0;
  bool doc_syms_pending_ = false;
  int doc_syms_request_ = -1;
  double doc_syms_sent_ms_ = 0;
  std::vector<core::LspDocumentSymbol> doc_syms_cache_;
  std::string doc_syms_path_;
  unsigned doc_syms_version_ = ~0u;
  void open_symbol_picker(const std::vector<core::LspDocumentSymbol>& symbols);
  int term_select_ = -1;  // 正在终端里拖选的终端下标
  std::string replace_query_;
  std::string replace_text_;
  std::string sidebar_replace_text_;
  bool pending_sidebar_replace_confirm_ = false;
  uint64_t pending_sidebar_replace_gen_ = 0;
  int pending_sidebar_select_ = -1;
  uint64_t pending_sidebar_select_gen_ = 0;
  struct ReplaceBackup {
    std::string path;
    std::string before;
    std::string after;
    bool was_open = false;
    bool was_dirty = false;
  };
  std::vector<ReplaceBackup> replace_backups_;
  bool rename_pending_ = false;
  int rename_request_ = -1;
  double rename_sent_ms_ = 0;
  enum Region : unsigned {
    kRegNone = 0,
    kRegActivity = 1u << 0,
    kRegSidebar = 1u << 1,
    kRegTabs = 1u << 2,
    kRegBreadcrumbs = 1u << 3,
    kRegEditor = 1u << 4,
    kRegSplit = 1u << 5,
    kRegBottom = 1u << 6,
    kRegIpython = 1u << 7,
    kRegStatus = 1u << 8,
    kRegMenu = 1u << 9,
    kRegAll = 0x3FFu,
  };
  void mark_region(unsigned reg) { dirty_regions_ |= reg; }
  std::string sync_draw_pre_state(bool check_layout);
  void draw_sidebar_region(Painter& p, const std::string& active_path);
  void draw_editor_area_region(Painter& p, bool allow_scroll_blit);
  void draw_bottom_region(Painter& p);
  int font_px_ = 15;
  bool full_repaint_ = true;
  bool overlay_move_dirty_ = false;
  unsigned dirty_regions_ = kRegAll;
  uint64_t layout_gen_ = 0;
  struct DrawnState {
    uint64_t layout_gen = ~0ull;
    int w = -1;
    int h = -1;
    int active = -2;
    int split_tab = -2;
    int term_active = -2;
    int term_split = -2;
    bool sidebar_open = false;
    int side_tab = -1;
    bool panel_visible = false;
    int bottom_tab = -1;
    bool term_visible = false;
    bool ipython_open = false;
    bool overlays_open = false;

    uint64_t menu_rev = 0;
    uint64_t activity_rev = 0;
    uint64_t sidebar_rev = 0;
    uint64_t tabs_rev = 0;
    uint64_t breadcrumbs_rev = 0;
    uint64_t active_content_rev = 0;
    uint64_t active_scroll_rev = 0;
    bool active_animating = false;
    bool sidebar_animating = false;
    bool bottom_animating = false;
    bool split_animating = false;
    uint64_t split_rev = 0;
    uint64_t bottom_rev = 0;
    uint64_t ipython_rev = 0;
    uint64_t status_rev = 0;
    uint64_t debug_toolbar_rev = 0;
    uint64_t overlay_rev = 0;
    bool operator==(const DrawnState&) const = default;
  } drawn_state_;
  DrawnState move_ack_state_;
  bool move_ack_valid_ = false;
  bool move_ack_full_ = false;
  bool move_ack_lsp_ = false;
  unsigned move_ack_regs_ = kRegNone;
  DrawnState current_drawn_state() const;
  bool metrics_ready_ = false;
  bool root_set_ = false;
  bool auto_single_file_root_ = false;
  Picker picker_;
  RefPopup ref_popup_;
  DiffPeek diff_peek_;
  ContextMenu ctx_;
  Prompt prompt_;
  /// 自绘保存窗口异步完成，原生窗口同步完成；两边都必须通知等待中的“保存并关闭”。
  std::function<void(bool)> save_dialog_done_;
  std::string root_dir_;
  std::string pending_open_folder_;  // 等用户在“保存/不保存”菜单里做决定
  std::vector<std::string> extra_roots_;  // 多根工作区里追加的文件夹
  bool add_root_dialog_ = false;          // 文件对话框这次是"添加文件夹到工作区"
  std::string clip_path_;
  std::vector<std::string> clip_paths_;
  struct SearchRequest {
    uint64_t generation = 0;
    SearchTarget target = SearchTarget::Sidebar;
    std::string query;
    std::vector<std::string> roots;
    std::vector<std::string> excludes;  // .vscode/settings.json 的 search.exclude / files.exclude
    std::vector<std::string> includes;  // 搜索侧栏「包含的文件」过滤框
    std::vector<core::SearchDocument> documents;
    core::SearchOptions options;
    size_t preview_bytes = 120;
  };
  struct SearchCompletion {
    uint64_t generation = 0;
    SearchTarget target = SearchTarget::Sidebar;
    std::string query;
    core::SearchResult result;
  };
  // 新查询先递增序号取消旧任务；后台线程只写 completion，不接触任何控件。
  std::thread search_thread_;
  std::atomic<uint64_t> search_generation_{0};
  std::atomic<bool> search_ready_{false};
  std::mutex search_mu_;
  std::condition_variable search_cv_;
  std::optional<SearchRequest> search_request_;
  SearchCompletion search_completion_;
  bool search_stop_ = false;
  // git status 在慢目录上能跑好几秒，放后台线程里跑，别把界面锁住
  std::thread scm_thread_;
  std::atomic<bool> scm_running_{false};
  std::atomic<bool> scm_ready_{false};
  std::mutex scm_mu_;
  std::string scm_out_;
  std::string scm_mutate_msg_;
  bool scm_did_mutate_ = false;
  std::vector<std::string> scm_mutate_cmds_;
  uint64_t scm_generation_ = 0;
  uint64_t scm_result_generation_ = 0;
  bool scm_pending_ = false;  // 忙碌期间发生的工作区切换不能丢掉最后一次刷新。
  /// 当前工作区的 git 元数据目录（.git，worktree 时是它指向的 worktree gitdir）。
  std::string git_meta_dir() const;
  ScmOp scm_op_ = ScmOp::Idle;

  std::thread git_op_thread_;
  std::atomic<bool> git_op_running_{false};
  std::atomic<bool> git_op_ready_{false};
  std::mutex git_op_mu_;
  std::string git_op_label_;
  std::string git_op_out_;
  bool git_op_refresh_log_ = false;

  std::mutex git_log_mu_;
  uint64_t git_log_generation_ = 0;
  uint64_t git_log_result_gen_ = 0;
  std::vector<core::GitCommit> git_log_commits_;
  std::string git_log_branch_;
  bool git_log_all_branches_ = true;
  bool git_log_result_all_ = true;
  std::atomic<bool> git_log_ready_{false};
  bool git_log_running_ = false;
  bool git_log_pending_ = false;
  std::thread git_log_thread_;
  std::string git_compare_base_ref_;
  std::string git_compare_base_label_;
  std::string git_compare_target_ref_;
  std::string git_compare_target_label_;
  std::mutex git_commit_mu_;
  uint64_t git_commit_generation_ = 0;
  uint64_t git_commit_result_gen_ = 0;
  std::string git_commit_hash_;
  std::string git_commit_pending_hash_;
  std::vector<core::GitCommitFile> git_commit_files_;
  std::atomic<bool> git_commit_running_{false};
  std::atomic<bool> git_commit_ready_{false};
  std::thread git_commit_thread_;
  std::mutex timeline_mu_;
  uint64_t timeline_generation_ = 0;
  uint64_t timeline_result_gen_ = 0;
  std::string timeline_result_path_;
  std::vector<Sidebar::TimelineItem> timeline_result_items_;
  bool timeline_pending_ = false;
  std::atomic<bool> timeline_running_{false};
  std::atomic<bool> timeline_ready_{false};
  std::thread timeline_thread_;
  std::mutex remote_disk_mu_;
  uint64_t remote_disk_generation_ = 0;
  uint64_t remote_disk_result_gen_ = 0;
  bool remote_disk_dirty_ = false;
  double remote_disk_last_ms_ = 0;
  std::map<std::string, std::vector<core::DirEntry>> remote_disk_dirs_;
  std::map<std::string, core::FileStat> remote_disk_files_;
  std::atomic<bool> remote_disk_running_{false};
  std::atomic<bool> remote_disk_ready_{false};
  std::thread remote_disk_thread_;
  Rect status_git_rect_;
  Rect status_git_graph_rect_;
  Rect status_cmake_project_rect_;
  Rect status_cmake_build_rect_;
  Rect status_cmake_debug_rect_;
  Rect status_cmake_type_rect_;
  Rect status_cmake_action_build_rect_;
  Rect status_cmake_action_debug_rect_;
  Rect status_csv_toggle_rect_;
  Rect status_python_rect_;
  Rect status_lsp_rect_;
  Rect status_lsp_down_rect_;
  struct StatusBarHit {
    Rect rect;
    double pad_x = 0.0;
    int cursor = 4;
    std::function<void()> on_click;
  };
  std::vector<StatusBarHit> status_bar_hits_;
  core::PythonLspStatus py_lsp_status_;
  // 行级 diff 也不能卡住打开文件；pending 只由 UI 线程写，结果由互斥锁交接。
  std::thread git_diff_thread_;
  std::atomic<bool> git_diff_running_{false};
  std::atomic<bool> git_diff_ready_{false};
  std::mutex git_diff_mu_;
  std::string git_diff_pending_path_;
  std::string git_diff_pending_root_;
  uint64_t git_diff_generation_ = 0;
  uint64_t git_diff_pending_generation_ = 0;
  std::string git_diff_result_path_;
  uint64_t git_diff_result_generation_ = 0;
  std::map<int, char> git_diff_result_marks_;
  std::string tree_drag_path_;
  bool tree_drag_ = false;
  double tree_drag_x0_ = 0;
  double tree_drag_y0_ = 0;
  bool clip_cut_ = false;
  double editor_x_ = 0;
  double editor_top_ = 0;
  double last_x_ = -1;
  double last_y_ = -1;
  std::vector<size_t> find_hits_;
  std::vector<size_t> find_lens_;
  std::vector<std::string> find_texts_;  // 每个命中当时的文本，用于编辑后校验偏移是否还有效
  std::vector<std::vector<std::string>> find_groups_;
  bool find_truncated_ = false;
  size_t find_cur_ = static_cast<size_t>(-1);
  /// 命中表对应的文档版本；文档被编辑/撤销后必须重算，否则「替换」会按旧偏移改错位置。
  unsigned find_version_ = 0;
  /// 大文件查找防抖到期时间；0 表示没有待处理的重算。
  double find_refresh_due_ = 0;
  // “查找选区内”的范围：打开查找时抓一次，避免搜索跳到命中后选区被改掉。
  size_t find_scope_begin_ = 0;
  size_t find_scope_end_ = 0;
  bool find_scope_valid_ = false;
  FileMode dialog_mode_ = FileMode::Open;

  std::vector<Tab> tabs_;
  int active_ = -1;
  int hot_tab_ = -1;
  int hot_breadcrumb_ = -1;
  bool tab_wrap_ = false;
  int tab_rows_ = 1;
  double tab_scroll_ = 0;
  double tab_max_scroll_ = 0;
  Rect tab_viewport_;
  const TabContent* tab_active_content_ = nullptr;
  size_t tab_layout_count_ = 0;
  double tab_layout_avail_ = -1;
  Rect plus_;
  Rect split_btn_;        // 标签栏右侧：拆分编辑器
  Rect close_split_btn_;  // 分屏时出现：关闭分屏
  Rect md_toggle_btn_;    // Markdown 文件：右上角编辑/预览切换
  bool dragging_ = false;
  bool output_focused_ = false;
  bool ports_focused_ = false;
  bool block_drag_ = false;  // 这次拖动是 Alt+竖列选择
  bool key_eaten_ = false;  // 这个键已经被组合键用掉了
  bool chord_k_ = false;  // 刚按下 Ctrl+K，等第二个键组成组合键
  std::string keymap_chord_;  // 用户自定义两键绑定的第一键规范串
  double sb_click_ms_ = 0;  // 侧栏双击判定：单击只选中，400ms 内同位置再点才打开
  double sb_click_x_ = 0;
  double sb_click_y_ = 0;
  bool zen_ = false;
  bool zen_sidebar_ = true;
  bool zen_panel_ = false;  // 键盘焦点在文件树上（Ctrl+Shift+E 进入，Esc/点编辑区退出）
  std::vector<std::string> closed_paths_;  // 最近关掉的标签，Ctrl+Shift+T 用
  std::vector<std::string> recent_paths_;  // 最近打开过的文件，Ctrl+R 用
  MdPreview md_;                          // Markdown 预览覆盖层
  bool quit_ = false;
  int tab_drag_ = -1;          // 正在拖动的标签下标，-1 表示没在拖
  std::set<std::string> disk_warned_;  // 已经提醒过「磁盘上改了」的文件
  double disk_check_ms_ = 0;
  bool side_drag_ = false;     // 正在拖侧栏边界
  bool panel_right_ = false;   // 面板停靠右侧（默认底部）
  double panel_w_ = 380;       // 右侧停靠时的面板宽度
  bool panel_visible_ = false;  // 面板当前是否露出（终端/输出/问题/端口任一可见）
  bool sidebar_right_ = false;  // 侧边栏停靠右侧（默认左侧）
  double content_right_ = 0;    // 编辑区右边界（侧边栏在右时要让出宽度）
  int last_cursor_ = -1;       // 上一次报给平台层的指针形状，用来避免重复调用
  bool panel_drag_ = false;    // 正在拖底部面板的上边界
  bool ed_scroll_drag_ = false;  // 正在拖编辑区的纵向滚动条或缩略图
  bool ed_hscroll_drag_ = false;  // 正在拖编辑区底部横向滚动条
  bool md_scroll_drag_ = false;  // 正在拖 Markdown 预览滚动条
  double md_scroll_grab_ = 0.0;
  bool ed_scroll_minimap_ = false;  // 拖动目标是缩略图（否则是滚动条）
  double ed_scroll_grab_ = 0;       // 按下滑块时的相对偏移，拖动时保持不跳
  double ed_hscroll_grab_ = -1.0;   // 横向滑块抓取偏移；-1 表示点击轨道跳转居中
  double panel_h_want_ = -1;   // 拖出来的面板高度，-1 用默认
  double side_w_ = Sidebar::kWidth;
  enum class SideTab { Explorer, Search, Scm, Debug, Outline, Remote };
  SideTab side_tab_ = SideTab::Explorer;
  bool sidebar_open_ = true;
  std::chrono::steady_clock::time_point last_edit_{};

  int w_ = 0;
  int h_ = 0;
  double adv_ = 8;
  double adv_wide_ = 16;
  double lh_ = 20;
  double asc_ = 14;
  double discrete_scroll_accum_ = 0;
  Rect activity_boxes_[8];
  size_t open_ed_sig_ = 0;  // “打开的编辑器”列表的指纹
  struct Toast {
    std::string text;
    std::chrono::steady_clock::time_point at;
  };
  std::vector<Toast> toasts_;
  int hot_activity_ = -1;
  int tip_activity_ = -1;  // 正在显示名称提示的图标
  std::string ime_preedit_;
  int ime_preedit_cursor_ = 0;
  std::chrono::steady_clock::time_point activity_hover_at_{};
  bool native_menu_ = false;
  std::string renderer_name_ = "Cairo 矢量绘制";
  std::string cpp_dap_command_;
  bool cpp_dap_warn_non_ascii_ = true;
  core::Vfs* vfs_ = nullptr;
  bool async_remote_ui_ = false;
  std::string remote_label_;
  std::string remote_progress_;
  bool remote_connected_ = false;
  bool remote_reconnecting_ = false;
  std::string remote_busy_msg_;
  Rect status_remote_rect_;
  bool hot_status_remote_ = false;

  // 远端 SSH 异步 UI 工作线程（侧栏展开/刷新、文件打开、目录切换、FileDialog）。
  struct RemoteUiResults {
    struct SidebarDirRes {
      uint64_t gen = 0;
      std::string dir;
      std::vector<core::DirEntry> entries;
    };
    struct SidebarReloadRes {
      uint64_t gen = 0;
      std::map<std::string, std::vector<core::DirEntry>> dirs;
      std::map<std::string, core::FileStat> stats;
    };
    struct DialogDirRes {
      uint64_t gen = 0;
      std::string dir;
      core::FileStat st;
      std::vector<core::DirEntry> entries;
    };
    struct DialogConfirmRes {
      uint64_t gen = 0;
      std::string target;
      core::FileStat st;
    };
    struct OpenFileRes {
      uint64_t gen = 0;
      bool preview = false;
      RemoteFilePrefetch file;
    };
    struct OpenFolderRes {
      uint64_t gen = 0;
      RemoteFolderPrefetch folder;
    };
    struct HydrateTabRes {
      uint64_t gen = 0;
      RemoteFilePrefetch file;
    };
    struct PythonBarRes {
      uint64_t gen = 0;
      std::string root;
      std::string text;
      std::string interpreter;
    };
    struct CmakeBarRes {
      uint64_t gen = 0;
      std::string root;
      CmakeBarState state;
    };
    std::vector<SidebarDirRes> sidebar_dirs;
    std::vector<SidebarReloadRes> sidebar_reloads;
    std::vector<DialogDirRes> dialog_dirs;
    std::vector<DialogConfirmRes> dialog_confirms;
    std::vector<OpenFileRes> open_files;
    std::vector<OpenFolderRes> open_folders;
    std::vector<HydrateTabRes> hydrate_tabs;
    std::vector<PythonBarRes> python_bars;
    std::vector<CmakeBarRes> cmake_bars;
  };
  std::mutex remote_io_mu_;
  std::condition_variable remote_io_cv_;
  std::thread remote_io_thread_;
  bool remote_io_started_ = false;
  bool remote_io_stop_ = false;
  std::deque<std::function<void()>> remote_io_queue_;
  RemoteUiResults remote_io_results_;
  uint64_t remote_ui_gen_ = 0;
  uint64_t remote_open_gen_ = 0;
  uint64_t remote_folder_gen_ = 0;
  uint64_t remote_dialog_gen_ = 0;
};

}  // namespace ui
