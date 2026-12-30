#include "ui/workspace_internal.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <unordered_set>

#include "core/file.h"
#include "core/highlight.h"
#include "core/search.h"
#include "core/time.h"

namespace ui {
using namespace ws_detail;


namespace {
/// 取 git 输出里最后一行非空内容，用来做提示语。
std::string git_last_line(const std::string& out) {
  std::string last;
  std::string err;
  std::string non_hint;
  size_t pos = 0;
  while (pos <= out.size()) {
    const size_t nl = out.find('\n', pos);
    std::string line = out.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
    while (!line.empty() && line.back() == '\r') line.pop_back();
    if (!line.empty() && line.find_first_not_of(" \t") != std::string::npos) {
      last = line;
      if (line.rfind("fatal:", 0) == 0 || line.rfind("error:", 0) == 0) {
        if (err.empty()) err = line;
      } else if (line.rfind("hint:", 0) != 0) {
        non_hint = line;
      }
    }
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  if (!err.empty()) return err;
  if (!non_hint.empty()) return non_hint;
  return last.empty() ? "完成" : last;
}
}  // namespace


/// 单文件与全局替换共用同一套捕获组、美元符和转义展开规则。
static std::string expand_cached_groups(const std::string& with,
                                        const std::vector<std::string>& groups) {
  core::SearchHit hit;
  hit.groups = groups;
  return core::expand_search_replacement(with, hit);
}


void Workspace::show_find(bool replace) {
  Tab* active_tab = active();
  if (!active_tab) return;
  if (active_tab->is_diff()) {
    find_scope_valid_ = false;
    std::string seed;
    if (DiffView* dv = active_tab->diff(); dv && dv->has_selection()) {
      std::string sel = dv->selection_text();
      const size_t nl = sel.find('\n');
      if (nl != std::string::npos) sel.resize(nl);
      if (sel.size() > 80) sel.resize(80);
      seed = sel;
    }
    find_.open(false, seed);
    find_.place(Rect{editor_x_, editor_top_, content_w(),
                     static_cast<double>(h_) - menu_h() - tab_h()});
    refresh_find(true);
    return;
  }
  if (active_tab->is_virtual()) return;
  std::string seed;
  find_scope_valid_ = false;
  if (const Tab* t = active()) {
    find_scope_valid_ = t->view->selection_bounds(find_scope_begin_, find_scope_end_);
    std::string sel = t->view->selection_text();
    // 选区跨行时取第一行、且限长，避免搜索框里塞一整段
    const size_t nl = sel.find('\n');
    if (nl != std::string::npos) sel.resize(nl);
    if (sel.size() > 80) sel.resize(80);
    seed = sel;
  }
  find_.open(replace, seed);
  find_.place(Rect{editor_x_, editor_top_, content_w(),
                   static_cast<double>(h_) - menu_h() - tab_h()});
  refresh_find(true);
}


std::vector<std::string> Workspace::list_project_files() const {
  static const std::unordered_set<std::string> kSkip{
      "node_modules", "__pycache__", ".git", ".svn", ".hg", ".cache", "venv", ".venv"};
  std::vector<std::string> out;
  std::vector<std::string> roots = workspace_roots();
  core::Vfs& v = vfs_ref();
  if (roots.empty()) roots.push_back(v.normalize_path(is_remote() ? v.home_dir() : "."));
  const int budget = 5000 / static_cast<int>(roots.size());
  for (const std::string& root : roots) {
    int left = budget;
    // 目录枚举统一走 Vfs（本地支持 Windows 长路径，远端走 SSH agent）。
    std::vector<std::string> pending{root};
    while (!pending.empty() && left > 0) {
      const std::string dir = std::move(pending.back());
      pending.pop_back();
      for (const core::DirEntry& entry : v.list_dir(dir)) {
        if (entry.dir) {
          if (kSkip.count(entry.name) != 0) continue;
          pending.push_back(v.join_path(dir, entry.name));
          continue;
        }
        out.push_back(v.join_path(dir, entry.name));
        if (--left == 0) break;
      }
    }
  }
  std::sort(out.begin(), out.end());
  return out;
}


std::vector<std::string> Workspace::workspace_roots() const {
  std::vector<std::string> all;
  if (!root_dir_.empty()) all.push_back(root_dir_);
  all.insert(all.end(), extra_roots_.begin(), extra_roots_.end());
  return all;
}


std::string Workspace::root_for(const std::string& path) const {
  std::string best;
  for (const std::string& r : workspace_roots())
    if (ws_inside(path, r) && r.size() >= best.size()) best = r;
  if (best.empty()) best = root_dir_.empty() ? "." : root_dir_;
  return best;
}


std::vector<std::string> Workspace::search_excludes_for(
    const std::vector<std::string>& roots) const {
  std::vector<std::string> globs;
  for (const std::string& root : roots) {
    std::string text;
    if (!ws_read_file(ws_join(root, ".vscode/settings.json"), text)) continue;
    std::string err;
    const core::Json json = core::Json::parse(text, &err);
    if (!err.empty()) continue;  // 用户正在编辑这个文件：下次搜索再读，不打断工作。
    for (const char* key : {"search.exclude", "files.exclude"}) {
      const core::Json* table = json.find(key);
      if (!table || !table->object_items()) continue;
      for (const auto& [glob, value] : *table->object_items())
        if (value.is_bool() && value.boolean()) globs.push_back(glob);
    }
  }
  return globs;
}


std::vector<Picker::Item> Workspace::file_items() {
  static const std::unordered_set<std::string> kBinaryExt{
      ".o", ".a", ".so", ".dylib", ".dll", ".exe", ".png", ".jpg", ".jpeg", ".gif", ".ico",
      ".pdf", ".zip", ".gz", ".tar", ".xz", ".pyc", ".xwd", ".bin", ".woff", ".ttf"};
  std::vector<Picker::Item> items;
  for (std::string path : list_project_files()) {
    if (kBinaryExt.count(ws_ext(path)) != 0) continue;
    const std::string rel = ws_rel(path, root_for(path));
    items.push_back(Picker::Item{rel.empty() ? path : rel, ws_filename(path),
                                 [this, path] { open_or_focus_ui(path); }});
  }
  return items;
}


void Workspace::quick_open() {
  quick_mode_ = 0;
  auto items = file_items();
  const bool none = items.empty();
  picker_.open("快速打开", std::move(items));
  if (none) picker_.set_prompt("工作区里没有可打开的文件，先打开文件夹");
  picker_.set_prefix_chars(">@#:");
  picker_.set_on_query([this](const std::string& q) { quick_open_mode(q); });
}


void Workspace::quick_open_mode(const std::string& q) {
  const char first = q.empty() ? 0 : q.front();
  const char mode = (first == '>' || first == '@' || first == '#' || first == ':') ? first : 0;
  if (mode == quick_mode_) return;
  quick_mode_ = mode;
  picker_.set_title(mode == '>'   ? "命令"
                    : mode == '@' ? "符号"
                    : mode == '#' ? "工作区符号"
                    : mode == ':' ? "转到行"
                                  : "快速打开");
  picker_.set_submit(nullptr);
  picker_.set_prompt("");
  switch (mode) {
    case '>': picker_.set_items(command_items()); break;
    case '@': picker_.set_items(symbol_items()); break;
    case '#': picker_.set_items(workspace_symbol_items()); break;
    case ':': {
      picker_.set_items({});
      picker_.set_prompt("输入行号或 行:列 后回车");
      picker_.set_submit([this](const std::string& text) { goto_line_text(text); });
      break;
    }
    default: picker_.set_items(file_items()); break;
  }
}


void Workspace::project_search() {
  // 侧栏内嵌搜索（Ctrl+Shift+F / 活动栏）：切到搜索视图并聚焦输入框。
  sidebar_open_ = true;
  side_tab_ = SideTab::Search;
  layout_views();
  search_view_.set_focus(true);
  set_focus(FocusArea::SearchView);
}


void Workspace::start_search(SearchTarget target, const std::string& query) {
  if (query.empty()) return;
  const uint64_t generation = ++search_generation_;
  const size_t preview_bytes = target == SearchTarget::Sidebar ? 120 : 300;
  std::vector<std::string> roots = workspace_roots();
  for (std::string& root : roots) root = absolute_path(root);
  std::vector<core::SearchDocument> documents;
  for (const Tab& tab : tabs_) {
    // 只快照脏文档；干净文件仍由后台读磁盘，避免无谓复制整个工作区。
    if (tab.doc->dirty() && !tab.doc->path().empty())
      documents.push_back(core::SearchDocument{ws_abs(tab.doc->path()), tab.doc->text()});
  }
  // 侧栏排除过滤框由 UI 线程读入；settings.json 的排除规则在后台搜索线程读取后叠加在前面，
  // 避免远端工作区每次搜索都在 UI 线程做同步读文件 RPC。
  std::vector<std::string> excludes = search_view_.exclude_globs();
  std::vector<std::string> includes = search_view_.include_globs();
  if (!search_thread_.joinable()) search_thread_ = std::thread(&Workspace::search_worker, this);
  {
    std::lock_guard<std::mutex> lock(search_mu_);
    // 队列只保留最新请求；连续输入时绝不在 UI 线程 join 旧 IO。
    search_request_ = SearchRequest{generation, target, query,
                                    std::move(roots),   std::move(excludes), std::move(includes),
                                    std::move(documents), search_view_.options(), preview_bytes};
    search_ready_ = false;
  }
  search_cv_.notify_one();
}


void Workspace::search_worker() {
  std::unique_lock<std::mutex> lock(search_mu_);
  while (true) {
    search_cv_.wait(lock, [this] { return search_stop_ || search_request_.has_value(); });
    if (search_stop_) return;
    SearchRequest request = std::move(search_request_.value());
    search_request_.reset();
    lock.unlock();

    const uint64_t generation = request.generation;
    const auto cancelled = [this, generation] { return search_generation_ != generation; };
    if (cancelled()) {
      lock.lock();
      continue;
    }
    std::vector<std::string> excludes = search_excludes_for(request.roots);
    for (const std::string& glob : request.excludes) excludes.push_back(glob);
    core::SearchResult result;
    if (is_remote() && remote_search) {
      result = remote_search(request.roots, request.query, request.options, 200, excludes,
                             request.includes);
      if (!cancelled() && !request.documents.empty()) {
        std::vector<std::string> doc_paths;
        doc_paths.reserve(request.documents.size());
        for (const core::SearchDocument& doc : request.documents) doc_paths.push_back(doc.path);
        const auto root_for_doc = [&request](const std::string& path) {
          std::string best;
          for (const std::string& root : request.roots)
            if (core::posix_path_inside(path, root) && root.size() >= best.size()) best = root;
          return best;
        };
        core::SearchResult dirty_res = core::search_files(
            doc_paths, request.query, root_for_doc, 200, request.preview_bytes, cancelled,
            request.documents, request.options);
        result.hits.erase(
            std::remove_if(result.hits.begin(), result.hits.end(),
                           [&](const core::SearchHit& h) {
                             return std::any_of(doc_paths.begin(), doc_paths.end(),
                                                [&](const std::string& dp) { return dp == h.path; });
                           }),
            result.hits.end());
        result.hits.insert(result.hits.begin(), dirty_res.hits.begin(), dirty_res.hits.end());
        if (result.hits.size() > 200) {
          result.hits.resize(200);
          result.truncated = true;
        }
      }
    } else {
      std::vector<std::string> paths =
          core::list_search_files(request.roots, 5000, cancelled, excludes,
                                  request.includes);
      if (!cancelled()) {
        for (const core::SearchDocument& document : request.documents) {
          if (std::find(paths.begin(), paths.end(), document.path) == paths.end())
            paths.push_back(document.path);
        }
        std::sort(paths.begin(), paths.end());
        const auto root_for = [&request](const std::string& path) {
          std::string best;
          for (const std::string& root : request.roots)
            if (path_inside(path, root) && root.size() >= best.size()) best = root;
          return best;
        };
        result = core::search_files(paths, request.query, root_for, 200,
                                    request.preview_bytes, cancelled,
                                    request.documents, request.options);
      }
    }
    if (!result.cancelled && !cancelled()) {
      lock.lock();
      search_completion_ =
          SearchCompletion{generation, request.target, request.query, std::move(result)};
      search_ready_ = true;
      lock.unlock();
      if (on_async_wake) on_async_wake();
    }
    lock.lock();
  }
}


void Workspace::run_sidebar_search() {
  const std::string query = search_view_.query();
  if (query.empty()) {
    ++search_generation_;
    search_view_.clear_results();
    return;
  }
  search_view_.set_searching(query);
  start_search(SearchTarget::Sidebar, query);
}


void Workspace::open_global_replace_confirm(const std::vector<core::SearchHit>& hits,
                                            const std::string& repl, bool preserve_case,
                                            bool truncated) {
  if (hits.empty()) {
    notify("没有可替换的匹配");
    return;
  }
  std::string label = "确认替换 " + std::to_string(hits.size()) + " 处";
  if (truncated) label += "（已达搜索上限）";
  ctx_.open(editor_x_ + 40, menu_h() + 30,
            {{label, [this, hits, repl, preserve_case] {
                apply_global_replace(hits, repl, preserve_case);
              }},
             {"取消", [] {}}});
}


bool Workspace::poll_search() {
  SearchCompletion completion;
  {
    // 取结果和清「就绪」必须在同一把锁里，否则 worker 刚写入的新结果会被这里清掉标志。
    std::lock_guard<std::mutex> lock(search_mu_);
    if (!search_ready_) return false;
    completion = std::move(search_completion_);
    search_ready_ = false;
  }
  if (completion.generation != search_generation_ || completion.result.cancelled) return false;
  if (completion.target == SearchTarget::Replace) {
    const std::string loading = "在文件中替换：" + completion.query + "（正在搜索）";
    if (!picker_.active() || picker_.title() != loading) return false;
    picker_.close();
    if (!completion.result.error.empty()) {
      notify("正则错误：" + completion.result.error);
      return true;
    }
    // 确认框可能停留一会儿，替换语义按发起搜索时的选项定格。
    open_global_replace_confirm(completion.result.hits, replace_text_,
                                search_view_.options().preserve_case, completion.result.truncated);
    return true;
  }
  if (completion.target == SearchTarget::Sidebar) {
    // 用户在任务运行期间改了查询，旧结果不能覆盖新输入。
    if (completion.query != search_view_.query()) return false;
    const bool want_confirm = pending_sidebar_replace_confirm_ &&
                              pending_sidebar_replace_gen_ == completion.generation;
    if (pending_sidebar_replace_confirm_ && !want_confirm)
      pending_sidebar_replace_confirm_ = false;  // 用户已发起新搜索，放弃挂起的确认
    const bool truncated = completion.result.truncated;
    const std::string error = completion.result.error;
    search_view_.set_results(std::move(completion.result.hits), completion.query, truncated,
                             error);
    if (pending_sidebar_select_ >= 0 &&
        pending_sidebar_select_gen_ == completion.generation) {
      search_view_.select_hit(pending_sidebar_select_);
    }
    pending_sidebar_select_ = -1;
    if (want_confirm) {
      pending_sidebar_replace_confirm_ = false;
      if (!error.empty()) {
        notify("正则错误：" + error);
      } else if (search_view_.hit_count() == 0) {
        notify("没有可替换的匹配");
      } else {
        open_global_replace_confirm(search_view_.hits(), sidebar_replace_text_,
                                    search_view_.options().preserve_case, truncated);
      }
    }
    return true;
  }

  const std::string loading_title = "搜索：" + completion.query + "（正在搜索）";
  // 浮层已关闭或换成别的命令时，不允许旧搜索把它抢回来。
  if (!picker_.active() || picker_.title() != loading_title) return false;
  if (!completion.result.error.empty()) {
    picker_.open("搜索：" + completion.query + "（无效正则）", {});
    picker_.set_prompt(completion.result.error);
    picker_.set_submit([this](const std::string& query) { run_project_search(query); });
    return true;
  }
  std::vector<Picker::Item> items;
  for (const core::SearchHit& hit : completion.result.hits) {
    items.push_back(Picker::Item{hit.rel + ":" + std::to_string(hit.line) + "  " + hit.text,
                                 std::to_string(hit.line),
                                 [this, path = hit.path, row = hit.line, col = hit.col] {
                                   open_or_focus(path);
                                   if (Tab* t = active()) t->view->goto_position(row - 1, col);
                                 }});
  }
  if (items.empty()) {
    picker_.open("搜索：" + completion.query + "（无结果）", {});
    picker_.set_submit([this](const std::string& query) { run_project_search(query); });
    return true;
  }
  const std::string count = completion.result.truncated
                                ? "前 " + std::to_string(items.size()) + " 条，已达上限"
                                : std::to_string(items.size()) + " 条";
  picker_.open("搜索：" + completion.query + "（" + count + "）", std::move(items));
  return true;
}


void Workspace::open_search_hit(int index) {
  if (index < 0 || index >= static_cast<int>(search_view_.hit_count())) return;
  // 打开文件会改变侧栏状态，先复制结果并把文本焦点交给编辑器。
  const SearchView::Hit selected = search_view_.hit(static_cast<size_t>(index));
  set_focus(FocusArea::Editor);
  open_or_focus(selected.path);
  if (Tab* t = active()) t->view->goto_position(selected.line - 1, selected.col);
}


void Workspace::start_git_remote_op(int busy_id, const std::string& label,
                                      const std::string& cmd, bool refresh_log) {
  if (!git_run_ || root_dir_.empty()) {
    notify("这里没有 git 仓库");
    return;
  }
  if (git_op_running_) {
    notify("Git 远程操作正在进行中…");
    return;
  }
  if (git_op_thread_.joinable()) git_op_thread_.join();
  git_op_running_ = true;
  git_op_ready_ = false;
  scm_.set_git_busy(busy_id);
  notify("正在" + label + "…");
  auto runner = git_run_;
  // git 非交互/锁保护由 platform::git_command 在命令前缀里统一加，这里不再重复拼。
  const std::string full_cmd = cmd;
  git_op_thread_ = std::thread([this, label, full_cmd, refresh_log, runner] {
    std::string out = runner(full_cmd);
    {
      std::lock_guard<std::mutex> lk(git_op_mu_);
      git_op_label_ = label;
      git_op_out_ = std::move(out);
      git_op_refresh_log_ = refresh_log;
    }
    git_op_ready_ = true;
    if (on_async_wake) on_async_wake();
  });
}


void Workspace::git_pull() {
  if (!git_run_ || root_dir_.empty()) {
    notify("这里没有 git 仓库");
    return;
  }
  start_git_remote_op(1, "拉取", "git -C " + shell_quote(root_dir_) + " pull --ff-only 2>&1",
                      true);
}


void Workspace::git_push() {
  if (!git_run_ || root_dir_.empty()) {
    notify("这里没有 git 仓库");
    return;
  }
  start_git_remote_op(2, "推送", "git -C " + shell_quote(root_dir_) + " push 2>&1", true);
}


void Workspace::git_sync() {
  if (!git_run_ || root_dir_.empty()) {
    notify("这里没有 git 仓库");
    return;
  }
  const std::string qroot = shell_quote(root_dir_);
  start_git_remote_op(1, "同步",
                      "git -C " + qroot + " pull --ff-only 2>&1 && git -C " + qroot +
                          " push 2>&1",
                      true);
}


void Workspace::checkout_branch(const std::string& name) {
  if (!git_run_) return;
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  (void)git_run_("git -C " + shell_quote(root) + " checkout " + shell_quote(name) + " 2>&1");
  notify("已切换到分支 " + name);
  if (scm_.visible()) scm_refresh();
  refresh_remote_sidebar_async();
  lsp_dirty_ = true;
}


void Workspace::show_replace_in_files() {
  picker_.open("在文件中替换：输入要查找的内容", {});
  picker_.set_submit([this](const std::string& q) {
    if (q.empty()) return;
    replace_query_ = q;
    picker_.open("在文件中替换：" + q + " → 输入替换内容（留空等于删除）", {});
    picker_.set_submit([this](const std::string& r) { run_replace_in_files(r); }, true);
  });
}


void Workspace::run_replace_in_files(const std::string& repl) {
  if (replace_query_.empty()) return;
  replace_text_ = repl;
  picker_.open("在文件中替换：" + replace_query_ + "（正在搜索）", {});
  start_search(SearchTarget::Replace, replace_query_);
}


void Workspace::replace_in_sidebar() {
  const std::string query = search_view_.query();
  if (query.empty()) {
    notify("先输入要查找的内容");
    return;
  }
  sidebar_replace_text_ = search_view_.replacement();
  // 当前结果已对应当前查询（非搜索中）时直接复用并立即弹确认，不重跑整次搜索；
  // 命中仍会在 apply_global_replace 里逐条校验 matched，过期命中不会误改。
  if (!search_view_.searching() && search_view_.result_query() == query) {
    if (!search_view_.error().empty()) {
      notify("正则错误：" + search_view_.error());
      return;
    }
    if (search_view_.hit_count() == 0) {
      notify("没有可替换的匹配");
      return;
    }
    open_global_replace_confirm(search_view_.hits(), sidebar_replace_text_,
                                search_view_.options().preserve_case, search_view_.truncated());
    return;
  }
  // 搜索未完成，或查询刚改还未回车：挂起确认意图，等当前查询的结果回来再弹确认。
  pending_sidebar_replace_confirm_ = true;
  run_sidebar_search();
  pending_sidebar_replace_gen_ = search_generation_.load();
}


void Workspace::replace_one_in_sidebar() {
  const std::string query = search_view_.query();
  if (query.empty() || search_view_.hit_count() == 0) {
    notify("先搜索出可替换的结果");
    return;
  }
  int index = search_view_.selected_hit();
  if (index < 0) index = 0;
  if (index >= static_cast<int>(search_view_.hit_count())) return;
  const core::SearchHit hit = search_view_.hit(static_cast<size_t>(index));
  const std::string repl = search_view_.replacement();
  const bool preserve_case = search_view_.options().preserve_case;
  apply_global_replace({hit}, repl, preserve_case, false, true);
  // 刷新结果后选中原位置的下一条；连续点「替换」即可跨文件逐个替换。
  pending_sidebar_replace_confirm_ = false;
  pending_sidebar_select_ = index;
  run_sidebar_search();
  pending_sidebar_select_gen_ = search_generation_.load();
}


void Workspace::toggle_preserve_case() {
  search_view_.toggle_preserve_case();
  notify(search_view_.options().preserve_case ? "全局替换将保留每个命中的大小写"
                                              : "全局替换不保留大小写");
}


void Workspace::apply_global_replace(const std::vector<core::SearchHit>& hits,
                                     const std::string& repl, bool preserve_case,
                                     bool refresh_search, bool keep_backups) {
  std::map<std::string, std::vector<core::SearchHit>> by_path;
  for (const core::SearchHit& hit : hits) by_path[hit.path].push_back(hit);
  if (!keep_backups) replace_backups_.clear();
  size_t changed_files = 0;
  size_t replacements = 0;
  size_t failed = 0;
  const auto set_history = [this](core::Document& doc, const std::string& path) {
    const std::string hdir = file_history_dir(path);
    if (!hdir.empty()) doc.set_history_dir(hdir);
  };
  for (const auto& [path, file_hits] : by_path) {
    Tab* open = nullptr;
    for (Tab& tab : tabs_)
      if (ws_abs(tab.doc->path()) == path) {
        open = &tab;
        break;
      }
    core::Document disk;
    core::Document* doc = open ? open->doc.get() : &disk;
    if (!open) {
      // 搜索到确认之间文件可能被外部删除；单个文件失败不能中断整个替换。
      try {
        disk = core::Document::open(path, vfs_);
      } catch (const std::exception&) {
        ++failed;
        continue;
      }
    }
    const bool was_dirty = doc->dirty();
    const std::string before = doc->text();
    core::ReplaceResult result =
        core::replace_search_hits(before, file_hits, repl, preserve_case);
    if (result.replacements == 0) continue;
    if (open) open->view->prepare_edit();
    doc->begin_edit_group();
    doc->splice(0, before.size(), result.text);
    doc->end_edit_group();
    if (open) open->view->sync_to_document();
    if (!open) {
      set_history(disk, path);
      try {
        disk.save();
      } catch (const std::exception&) {
        ++failed;
        continue;
      }
    }
    replace_backups_.push_back(ReplaceBackup{path, before, std::move(result.text),
                                             open != nullptr, was_dirty});
    ++changed_files;
    replacements += result.replacements;
  }
  std::string message = "替换完成：" + std::to_string(replacements) + " 处 / " +
                        std::to_string(changed_files) + " 个文件";
  if (failed > 0) message += "，" + std::to_string(failed) + " 个文件读取或保存失败";
  notify(message);
  lsp_dirty_ = true;
  // 替换后旧结果的行号/文本已经过期，侧栏开着时刷新一次。
  if (refresh_search && search_view_.visible() && !search_view_.query().empty())
    run_sidebar_search();
}


void Workspace::undo_global_replace() {
  if (replace_backups_.empty()) {
    notify("没有可撤销的全局替换");
    return;
  }
  size_t restored = 0;
  std::vector<ReplaceBackup> remaining;
  const auto set_history = [this](core::Document& doc, const std::string& path) {
    const std::string hdir = file_history_dir(path);
    if (!hdir.empty()) doc.set_history_dir(hdir);
  };
  const auto splice_all = [](core::Document& doc, const std::string& text,
                             EditorView* view = nullptr) {
    if (view) view->prepare_edit();
    doc.begin_edit_group();
    doc.splice(0, doc.text().size(), text);
    doc.end_edit_group();
  };
  for (auto it = replace_backups_.rbegin(); it != replace_backups_.rend(); ++it) {
    const ReplaceBackup& backup = *it;
    Tab* open = nullptr;
    for (Tab& tab : tabs_)
      if (ws_abs(tab.doc->path()) == backup.path) {
        open = &tab;
        break;
      }
    bool ok = false;
    try {
      if (open && open->doc->text() != backup.after) {
        remaining.push_back(backup);
        continue;
      }
      if (open && backup.was_open && backup.was_dirty) {
        splice_all(*open->doc, backup.before, open->view.get());
        ok = true;
      } else if (open && backup.was_open) {
        const core::Document disk = core::Document::open(backup.path, vfs_);
        if (disk.text() == backup.before) {
          open->doc->reload();
          ok = true;
        } else if (disk.text() == backup.after) {
          splice_all(*open->doc, backup.before, open->view.get());
          set_history(*open->doc, backup.path);
          open->doc->save();
          ok = true;
        }
      } else {
        core::Document doc = core::Document::open(backup.path, vfs_);
        if (doc.text() == backup.after) {
          splice_all(doc, backup.before);
          set_history(doc, backup.path);
          doc.save();
          ok = true;
        }
      }
    } catch (const std::exception&) {
      ok = false;
    }
    if (ok && open) open->view->sync_to_document();
    if (ok)
      ++restored;
    else
      remaining.push_back(backup);
  }
  replace_backups_ = std::move(remaining);
  std::string message = "已撤销 " + std::to_string(restored) + " 个文件的全局替换";
  if (!replace_backups_.empty())
    message += "，" + std::to_string(replace_backups_.size()) + " 个文件因后续改动跳过";
  notify(message);
  lsp_dirty_ = true;
}


void Workspace::prompt_new(const std::string& dir, bool folder) {
  prompt_.open(folder ? "新建文件夹" : "新建文件", "", [this, dir, folder](const std::string& name) {
    if (name.empty()) return;
    core::Vfs& v = vfs_ref();
    const std::string p = v.join_path(dir, name);
    bool ok = false;
    if (folder) {
      ok = v.mkdir_p(p);
    } else {
      ok = v.mkdir_p(v.parent_path(p));
      // 同名新建只打开已有文件；截断空写会把用户没打开过的内容直接清掉。
      if (ok && !v.stat(p).exists) ok = v.write_file_atomic(p, "");
    }
    if (!ok) {
      notify(folder ? "新建文件夹失败：" + name : "新建文件失败：" + name);
      return;
    }
    refresh_remote_sidebar_async();
    if (!folder) open_or_focus_ui(p);
  });
}


void Workspace::confirm_delete(const std::string& path, double, double) {
  if (!root_dir_.empty() && ws_same(path, root_dir_)) return;  // 工作区根目录不给删
  const std::string name = ws_filename(path);
  const bool use_trash = !is_remote() && static_cast<bool>(trash_path);
  const std::string title = use_trash ? "移到回收站？" : "永久删除？";
  const std::string btn = use_trash ? "移到回收站" : "永久删除";
  // 显示完整路径避免同名目录误删（如父级 factors 与子级副本）。
  const std::string msg = path + (use_trash ? "\n将移入系统回收站，可在回收站中恢复。"
                                            : "\n此操作将直接删除，无法撤销。");
  prompt_.open_confirm(
      title, msg,
      {{"取消", {}, false},
       {btn,
        [this, path, name, use_trash] {
          const bool ok = use_trash ? trash_path(path)
                                    : (!is_remote() && remove_tree ? remove_tree(path)
                                                                   : vfs_ref().remove_tree(path));
          if (!ok) notify((use_trash ? "移到回收站失败：" : "删除失败：") + name);
          refresh_remote_sidebar_async();
        },
        true, !use_trash}},
      0);
}


void Workspace::confirm_delete_many(const std::vector<std::string>& paths, double, double) {
  if (paths.empty()) return;
  const bool use_trash = !is_remote() && static_cast<bool>(trash_path);
  const std::string title = (use_trash ? "移到回收站 " : "永久删除 ") +
                            std::to_string(paths.size()) + " 个项目？";
  std::string msg;
  const size_t shown = std::min<size_t>(paths.size(), 4);
  for (size_t i = 0; i < shown; ++i) {
    if (i > 0) msg.push_back('\n');
    msg += paths[i];
  }
  if (paths.size() > shown) {
    msg += "\n… 共 " + std::to_string(paths.size()) + " 项";
  }
  prompt_.open_confirm(
      title, msg,
      {{"取消", {}, false},
       {use_trash ? "移到回收站" : "永久删除",
        [this, paths, use_trash] {
          int failed = 0;
          for (const std::string& p : paths) {
            if (!root_dir_.empty() && ws_same(p, root_dir_)) continue;
            const bool ok = use_trash ? trash_path(p)
                                      : (!is_remote() && remove_tree ? remove_tree(p)
                                                                     : vfs_ref().remove_tree(p));
            if (!ok) ++failed;
          }
          if (failed)
            notify(std::to_string(failed) +
                   (use_trash ? " 个项目移到回收站失败" : " 个项目删除失败"));
          sidebar_.clear_selection();
          refresh_remote_sidebar_async();
        },
        true, !use_trash}},
      0);
}


void Workspace::tree_copy(bool cut) {
  // 多选时整批进剪贴板，单选沿用原路径
  const std::vector<std::string>& picked = sidebar_.selection();
  if (picked.size() > 1) {
    clip_paths_ = picked;
    clip_path_.clear();
    clip_cut_ = cut;
    return;
  }
  clip_paths_.clear();
  std::string path;
  bool is_dir = false;
  if (!sidebar_.focused_target(path, is_dir)) return;
  clip_path_ = path;
  clip_cut_ = cut;
}


void Workspace::tree_paste() {
  std::vector<std::string> sources;
  if (!clip_paths_.empty()) {
    sources = clip_paths_;
  } else if (!clip_path_.empty()) {
    sources.push_back(clip_path_);
  } else {
    return;
  }
  std::string path;
  bool is_dir = false;
  if (!sidebar_.focused_target(path, is_dir)) return;
  core::Vfs& v = vfs_ref();
  const std::string dir = is_dir ? path : v.parent_path(path);
  int failed = 0;
  for (const std::string& source_path : sources) {
    const core::FileStat st = v.stat(source_path);
    const bool inside_self = st.is_dir && (is_remote() ? v.path_inside(dir, source_path)
                                                       : path_within(io_path(dir), io_path(source_path)));
    if (inside_self) {
      ++failed;
      continue;
    }
    std::string dst = v.join_path(dir, v.filename(source_path));
    if (!clip_cut_) {
      // 同名时按 “名字 copy”、“名字 copy 2” 递增，不覆盖已有文件。
      for (int n = 1; v.stat(dst).exists; ++n) {
        const std::string stem = ws_stem(source_path);
        const std::string ext = ws_ext(source_path);
        dst = v.join_path(dir, stem + " copy" + (n > 1 ? " " + std::to_string(n) : "") + ext);
      }
    } else if (v.same_path(dir, v.parent_path(source_path))) {
      continue;
    }
    bool ok = false;
    if (clip_cut_) {
      ok = v.rename_path(source_path, dst);
    } else if (!is_remote() && copy_tree) {
      ok = copy_tree(source_path, dst);
    } else {
      ok = v.copy_tree(source_path, dst);
    }
    if (!ok) {
      ++failed;
      continue;
    }
    if (clip_cut_) path_renamed(source_path, dst);
  }
  if (clip_cut_) {
    clip_paths_.clear();
    clip_path_.clear();
    clip_cut_ = false;
  }
  if (failed) notify(std::to_string(failed) + " 个项目无法粘贴到目标位置");
  refresh_remote_sidebar_async();
}


void Workspace::path_renamed(const std::string& old_path, const std::string& new_path) {
  const std::string old_full = ws_abs(old_path);
  const std::string new_full = ws_abs(new_path);
  const auto migrated = [&](const std::string& value) {
    if (value.empty()) return value;
    const std::string full = ws_abs(value);
    if (ws_same(full, old_full)) return new_full;
    if (!ws_inside(full, old_full)) return value;
    const std::string relative = ws_rel(full, old_full);
    if (relative.empty() || relative == "." || relative.rfind("..", 0) == 0) return value;
    // 目录重命名或移动时，已打开的子文件、断点和最近记录也要一起迁移。
    return ws_join(new_full, relative);
  };
  if (!lsp_synced_path_.empty() && migrated(lsp_synced_path_) != lsp_synced_path_)
    close_lsp_document();
  for (Tab& tab : tabs_)
    if (!tab.doc->path().empty()) tab.doc->set_path(migrated(tab.doc->path()));
  const auto migrate_list = [&](std::vector<std::string>& values) {
    for (std::string& value : values) value = migrated(value);
  };
  migrate_list(recent_paths_);
  migrate_list(recent_files_);
  migrate_list(closed_paths_);
  migrate_list(extra_roots_);
  if (!is_remote()) migrate_list(recent_workspaces_);
  root_dir_ = migrated(root_dir_);
  if (!is_remote()) last_workspace_ = migrated(last_workspace_);
  compare_path_ = migrated(compare_path_);
  const auto migrate_map = [&](auto& values) {
    using Map = std::decay_t<decltype(values)>;
    Map result;
    for (auto& [key, value] : values) result[migrated(key)] = std::move(value);
    values = std::move(result);
  };
  migrate_map(breakpoints_);
  migrate_map(bp_conditions_);
  migrate_map(bp_logs_);
  std::set<std::string> warnings;
  for (const std::string& value : disk_warned_) warnings.insert(migrated(value));
  disk_warned_ = std::move(warnings);
  refresh_breakpoints();
  refresh_git_marks();
  save_settings();
  save_global_state();
}


void Workspace::prompt_rename(const std::string& path) {
  const std::string name = ws_filename(path);
  prompt_.open("重命名", name, [this, path](const std::string& to) {
    if (to.empty()) return;
    core::Vfs& v = vfs_ref();
    const std::string dst = v.join_path(v.parent_path(path), to);
    if (!v.rename_path(path, dst)) {
      notify("重命名失败：" + to);
      return;
    }
    path_renamed(path, dst);
    refresh_remote_sidebar_async();
  });
}


void Workspace::run_project_search(const std::string& query) {
  if (query.empty()) return;
  picker_.open("搜索：" + query + "（正在搜索）", {});
  picker_.set_submit([this](const std::string& next) { run_project_search(next); });
  start_search(SearchTarget::Picker, query);
}


void Workspace::goto_line_text(const std::string& text) {
  size_t at = !text.empty() && text.front() == ':' ? 1 : 0;
  const auto number = [&](int& value) {
    const size_t begin = at;
    value = 0;
    while (at < text.size() && std::isdigit(static_cast<unsigned char>(text[at])) != 0) {
      value = value * 10 + (text[at++] - '0');
      if (value > 10000000) return false;
    }
    return at > begin;
  };
  int row = 0;
  int column = 0;
  if (!number(row) || row < 1) return;
  if (at < text.size()) {
    if (text[at++] != ':' || !number(column) || column < 1) return;
  }
  if (at != text.size()) return;
  Tab* t = active();
  if (!t || t->is_virtual()) return;
  remember_cursor();
  const int line = std::min(row - 1, t->doc->line_count() - 1);
  t->view->goto_character(line, column > 0 ? static_cast<size_t>(column - 1) : 0);
  picker_.close();
  lsp_dirty_ = true;
}


void Workspace::show_goto_line() {
  picker_.open("跳转到行", {});
  picker_.set_prompt("输入行号或 行:列 后回车");
  picker_.set_submit([this](const std::string& q) { goto_line_text(q); });
}


void Workspace::remember_cmd(const std::string& title) {
  auto it = std::find(recent_cmds_.begin(), recent_cmds_.end(), title);
  if (it != recent_cmds_.end()) recent_cmds_.erase(it);
  recent_cmds_.insert(recent_cmds_.begin(), title);
  if (recent_cmds_.size() > 12) recent_cmds_.resize(12);
}


std::vector<Picker::Item> Workspace::command_items() {
  std::vector<Picker::Item> items;
  for (const Menu& menu : menu_.menus()) {
    for (const MenuEntry& e : menu.entries) {
      if (e.separator || e.header || !e.run) continue;
      const std::string title = menu.title + "：" + e.label;
      const std::function<void()> run = e.run;
      items.push_back(Picker::Item{title, e.accel, [this, title, run] {
                                    remember_cmd(title);
                                    run();
                                  }});
    }
  }
  const auto push_extra = [&](const std::string& title, const std::string& accel,
                              std::function<void()> run) {
    items.push_back(Picker::Item{title, accel, [this, title, run = std::move(run)] {
                                   remember_cmd(title);
                                   run();
                                 }});
  };
  push_extra("Python：选择解释器 / 虚拟环境…", "", [this] { pick_python_interpreter(); });
  push_extra("Python：选择语言服务器 (LSP)…", "", [this] { pick_python_lsp(); });
  push_extra("Python：重启语言服务器 (LSP)", "", [this] {
    restart_python_lsp();
    notify("正在重启 Python 语言服务器…");
  });
  // 最近用过的命令置顶，和 VS Code 的命令面板一致
  const size_t nr = recent_cmds_.size();
  auto rank = [this, nr](const std::string& s) {
    auto it = std::find(recent_cmds_.begin(), recent_cmds_.end(), s);
    return it == recent_cmds_.end() ? nr : static_cast<size_t>(it - recent_cmds_.begin());
  };
  std::stable_sort(items.begin(), items.end(),
                   [&rank](const Picker::Item& a, const Picker::Item& b) {
                     return rank(a.label) < rank(b.label);
                   });
  return items;
}


void Workspace::show_commands() {
  if (command_items().empty()) return;
  picker_.open("命令", command_items());
}


void Workspace::find_action(FindAction a) {
  switch (a) {
    case FindAction::Query: {
      // 大文件里每次按键都全量扫描会卡 UI：先防抖 90ms，由 lsp_tick 重算；
      // 小文件保持即时反馈（也保住既有测试与手感）。
      Tab* t = active();
      if (t && t->doc->text().size() > 256 * 1024) {
        find_refresh_due_ = now_ms() + 90;
        lsp_dirty_ = true;
        break;
      }
      find_refresh_due_ = 0;
      refresh_find(true);
      break;
    }
    case FindAction::Next:
      find_.remember();
      find_step(1);
      break;
    case FindAction::Prev:
      find_.remember();
      find_step(-1);
      break;
    case FindAction::ReplaceOne: replace_current(); break;
    case FindAction::ReplaceAll: replace_all_find(); break;
    case FindAction::ToggleInSelection:
      if (Tab* t = active(); t && t->is_diff()) {
        find_.set_in_selection(false);
        break;
      }
      if (find_.in_selection() && !find_scope_valid_) {
        if (Tab* t = active())
          find_scope_valid_ = t->view->selection_bounds(find_scope_begin_, find_scope_end_);
      }
      refresh_find(false);
      break;
    case FindAction::Close:
      find_refresh_due_ = 0;
      find_hits_.clear();
      find_lens_.clear();
      find_texts_.clear();
      find_groups_.clear();
      find_truncated_ = false;
      find_cur_ = static_cast<size_t>(-1);
      find_scope_valid_ = false;
      if (Tab* t = active(); t && t->is_diff()) {
        if (DiffView* dv = t->diff()) dv->search_clear();
      } else if (Tab* t = active()) {
        t->view->clear_matches();
      }
      break;
    case FindAction::Nothing: break;
  }
}


void Workspace::refresh_find(bool move_caret) {
  Tab* t = active();
  if (!t) return;
  if (t->is_diff()) {
    DiffView* dv = t->diff();
    if (!dv) return;
    find_hits_.clear();
    find_lens_.clear();
    find_texts_.clear();
    find_groups_.clear();
    find_truncated_ = false;
    find_cur_ = static_cast<size_t>(-1);
    if (find_.query().empty()) {
      dv->search_clear();
      find_.set_status(0, 0);
      return;
    }
    if (find_.regex()) {
      const std::string error = core::regex_safety_error(find_.query());
      if (!error.empty()) {
        dv->search_clear();
        find_.set_status(0, 0);
        notify("已阻止高风险正则：" + error);
        return;
      }
    }
    dv->search_set(find_.query(), find_.case_sensitive(), find_.whole_word(), find_.regex(),
                   move_caret);
    const int cur = dv->search_current();
    find_.set_status(cur >= 0 ? cur + 1 : 0, dv->search_count(), dv->search_truncated());
    return;
  }
  if (t->is_virtual()) return;
  find_hits_.clear();
  find_lens_.clear();
  find_texts_.clear();
  find_groups_.clear();
  find_truncated_ = false;
  find_cur_ = static_cast<size_t>(-1);
  find_version_ = t->doc->version();
  if (find_.query().empty()) {
    t->view->clear_matches();
    find_.set_status(0, 0);
    return;
  }
  if (find_.regex()) {
    const std::string error = core::regex_safety_error(find_.query());
    if (!error.empty()) {
      t->view->clear_matches();
      find_.set_status(0, 0);
      notify("已阻止高风险正则：" + error);
      return;
    }
  }
  t->view->collect_matches(find_.query(), find_.case_sensitive(), find_.whole_word(), find_.regex(),
                           find_hits_, find_lens_,
                           find_.replace_mode() ? &find_groups_ : nullptr,
                           EditorView::kMaxMatchResults, &find_truncated_);
  if (find_.in_selection()) {
    if (!find_scope_valid_) {
      find_hits_.clear();
      find_lens_.clear();
      find_groups_.clear();
      t->view->clear_matches();
      find_.set_status(0, 0);
      return;
    }
    std::vector<size_t> in_hits;
    std::vector<size_t> in_lens;
    std::vector<std::vector<std::string>> in_groups;
    for (size_t i = 0; i < find_hits_.size(); ++i) {
      const size_t match_len = i < find_lens_.size() ? find_lens_[i] : find_.query().size();
      if (find_hits_[i] >= find_scope_begin_ &&
          find_hits_[i] + match_len <= find_scope_end_) {
        in_hits.push_back(find_hits_[i]);
        in_lens.push_back(match_len);
        if (i < find_groups_.size()) in_groups.push_back(find_groups_[i]);
      }
    }
    find_hits_ = std::move(in_hits);
    find_lens_ = std::move(in_lens);
    find_groups_ = std::move(in_groups);
  }
  // 记住每个命中当前的文本：文档被编辑后，替换前用它校验旧偏移是否还指向同一个命中。
  const std::string& current_text = t->doc->text();
  find_texts_.reserve(find_hits_.size());
  for (size_t i = 0; i < find_hits_.size(); ++i) {
    const size_t match_len = i < find_lens_.size() ? find_lens_[i] : find_.query().size();
    find_texts_.push_back(find_hits_[i] + match_len <= current_text.size()
                              ? current_text.substr(find_hits_[i], match_len)
                              : std::string());
  }
  const size_t len = find_.query().size();
  if (find_hits_.empty()) {
    t->view->clear_matches();
    find_.set_status(0, 0);
    return;
  }
  // 从光标处往后找第一个，找不到再绕回开头
  size_t idx = 0;
  const size_t caret = t->view->caret();
  for (size_t i = 0; i < find_hits_.size(); ++i) {
    if (find_hits_[i] >= caret) {
      idx = i;
      break;
    }
  }
  find_cur_ = idx;
  const size_t cur_len = idx < find_lens_.size() ? find_lens_[idx] : len;
  t->view->set_matches(find_hits_, find_lens_, idx);
  find_.set_status(static_cast<int>(idx) + 1, static_cast<int>(find_hits_.size()),
                   find_truncated_);
  if (move_caret) t->view->select_range(find_hits_[idx], find_hits_[idx] + cur_len);
}


/// F3 / Shift+F3：沿上次的查询继续找。查找栏关着时命中已清空，这里重算一遍，
/// 再按光标位置挑「后面第一个 / 前面最后一个」，到头就绕回另一端。
void Workspace::find_repeat(int direction) {
  Tab* t = active();
  if (!t) return;
  if (find_.query().empty()) {
    show_find(false);
    return;
  }
  if (t->is_diff()) {
    DiffView* dv = t->diff();
    if (!dv) return;
    find_.remember();
    if (dv->search_count() == 0) refresh_find(false);
    if (dv->search_count() == 0) return;
    dv->search_step(direction);
    find_.set_status(dv->search_current() + 1, dv->search_count(), dv->search_truncated());
    return;
  }
  if (t->is_virtual()) return;
  find_.remember();
  if (!find_hits_.empty() && find_cur_ != static_cast<size_t>(-1)) {
    find_step(direction);  // 查找栏开着：在已有命中结果里走一步
    return;
  }
  const size_t caret = t->view->caret();
  refresh_find(false);  // 只算命中，不动光标
  if (find_hits_.empty()) return;
  const size_t n = find_hits_.size();
  size_t idx = direction > 0 ? 0 : n - 1;
  if (direction > 0) {
    for (size_t i = 0; i < n; ++i)
      if (find_hits_[i] > caret) {
        idx = i;
        break;
      }
  } else {
    for (size_t i = n; i-- > 0;)
      if (find_hits_[i] < caret) {
        idx = i;
        break;
      }
  }
  find_cur_ = idx;
  const size_t len = idx < find_lens_.size() ? find_lens_[idx] : find_.query().size();
  t->view->set_matches(find_hits_, find_lens_, idx);
  t->view->select_range(find_hits_[idx], find_hits_[idx] + len);
  find_.set_status(static_cast<int>(idx) + 1, static_cast<int>(n), find_truncated_);
}


void Workspace::find_step(int direction) {
  Tab* t = active();
  if (!t || find_.query().empty()) return;
  if (t->is_diff()) {
    DiffView* dv = t->diff();
    if (!dv) return;
    if (dv->search_count() == 0) {
      refresh_find(false);
      if (dv->search_count() == 0) return;
    }
    dv->search_step(direction);
    find_.set_status(dv->search_current() + 1, dv->search_count(), dv->search_truncated());
    return;
  }
  if (t->is_virtual()) return;
  // 文档在查找期间被编辑/撤销过：先重算命中，旧偏移已经不能用来选词了。
  if (find_version_ != t->doc->version()) refresh_find(false);
  if (find_hits_.empty()) {
    refresh_find(true);
    return;
  }
  const size_t n = find_hits_.size();
  if (direction > 0)
    find_cur_ = (find_cur_ == static_cast<size_t>(-1)) ? 0 : (find_cur_ + 1) % n;
  else
    find_cur_ = (find_cur_ == static_cast<size_t>(-1)) ? n - 1 : (find_cur_ + n - 1) % n;
  const size_t len = find_cur_ < find_lens_.size() ? find_lens_[find_cur_] : find_.query().size();
  t->view->set_matches(find_hits_, find_lens_, find_cur_);
  t->view->select_range(find_hits_[find_cur_], find_hits_[find_cur_] + len);
  find_.set_status(static_cast<int>(find_cur_) + 1, static_cast<int>(n), find_truncated_);
}


void Workspace::replace_current() {
  Tab* t = active();
  if (!t || t->is_virtual()) return;
  if (find_.query().empty()) {
    find_step(1);
    return;
  }
  // 查找命中只在查询/选项变化时重算；期间用户可能 Ctrl+Z、删行或注释。
  // 先校验当前偏移处仍是同一个命中，失效就重算并回到最近的匹配，绝不按旧偏移写。
  const auto current_valid = [&] {
    if (find_cur_ >= find_hits_.size() || find_cur_ >= find_texts_.size()) return false;
    const std::string& text = t->doc->text();
    const size_t pos = find_hits_[find_cur_];
    const std::string& want = find_texts_[find_cur_];
    return pos <= text.size() && want.size() <= text.size() - pos &&
           text.compare(pos, want.size(), want) == 0;
  };
  if (!current_valid()) {
    const size_t wanted =
        find_cur_ < find_hits_.size() ? find_hits_[find_cur_] : t->view->cursor_offset();
    refresh_find(false);
    if (find_hits_.empty()) {
      find_.set_status(0, 0);
      return;
    }
    size_t index = find_hits_.size() - 1;  // 没找到更靠后的命中就回到最后一个
    for (size_t i = 0; i < find_hits_.size(); ++i)
      if (find_hits_[i] >= wanted) {
        index = i;
        break;
      }
    find_cur_ = index;
  }
  const size_t len =
      find_cur_ < find_lens_.size() ? find_lens_[find_cur_] : find_.query().size();
  std::string with = find_.replacement();
  if (find_.regex() && find_cur_ < find_groups_.size())
    with = expand_cached_groups(with, find_groups_[find_cur_]);
  if (find_.preserve_case()) {
    const std::string& text = t->doc->text();
    if (find_hits_[find_cur_] + len <= text.size())
      with = core::apply_match_case(
          with, std::string_view(text).substr(find_hits_[find_cur_], len));
  }
  t->view->replace_range(find_hits_[find_cur_], find_hits_[find_cur_] + len, with);
  refresh_find(true);
}


void Workspace::replace_all_find() {
  Tab* t = active();
  if (!t || t->is_virtual() || find_.query().empty()) return;
  refresh_find(false);
  if (find_hits_.empty()) return;
  if (find_truncated_) {
    notify("命中超过 " + std::to_string(EditorView::kMaxMatchResults) +
           " 个，请缩小查找范围后再全部替换");
    return;
  }
  const std::string& with = find_.replacement();
  const std::string& original = t->doc->text();
  std::vector<core::Edit> edits;
  edits.reserve(find_hits_.size());
  for (size_t i = 0; i < find_hits_.size(); ++i) {
    const size_t len = i < find_lens_.size() ? find_lens_[i] : find_.query().size();
    std::string repl = with;
    if (find_.regex() && i < find_groups_.size())
      repl = expand_cached_groups(with, find_groups_[i]);
    if (find_.preserve_case() && find_hits_[i] + len <= original.size())
      repl = core::apply_match_case(repl, std::string_view(original).substr(find_hits_[i], len));
    edits.push_back(core::Edit{find_hits_[i], find_hits_[i] + len, std::move(repl)});
  }
  // 一次重建整块文本/行索引，只占一步撤销；逐条 splice 在几万个命中时会卡住 UI。
  if (!t->doc->apply_edits(std::move(edits))) {
    notify("替换失败：命中范围已失效，请重新查找");
    return;
  }
  t->view->sync_to_document();
  refresh_find(true);
}


void Workspace::compare_with_saved() {
  Tab* t = active();
  if (!t || t->is_virtual()) return;
  const std::string path = ws_abs(t->doc->path());
  std::string disk;
  if (!ws_read_file(path, disk)) {
    panel_.set_visible(true);
    panel_.append("文件还没保存到磁盘，没有可比较的版本\n");
    layout_views();
    return;
  }
  const core::Lang lang = core::lang_of(path);
  open_diff_tab("disk:" + path, ws_filename(path) + "  (磁盘 ↔ 编辑区)", disk, t->doc->text(), lang,
                lang, path, path);
}


void Workspace::compare_files(const std::string& left, const std::string& right) {
  std::string ldata, rdata;
  ws_read_file(left, ldata);
  ws_read_file(right, rdata);
  open_diff_tab("files:" + ws_abs(left) + "|" + ws_abs(right),
                ws_filename(left) + " ↔ " + ws_filename(right), ldata, rdata, core::lang_of(left),
                core::lang_of(right), ws_abs(left), ws_abs(right));
  lsp_dirty_ = true;
}


void Workspace::show_file_history() {
  Tab* t = active();
  if (!t) return;
  const std::string full = ws_abs(t->doc->path());
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  std::vector<Picker::Item> items;
  // 本地快照排在前面：这些是没提交过的保存记录，回到旧版本最快
  if (!root_dir_.empty() && !t->doc->path().empty()) {
    std::error_code ec;
    const std::filesystem::path dir = io_path(file_history_dir(t->doc->path()));
    std::vector<std::filesystem::path> snaps;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
      if (entry.is_regular_file(ec)) snaps.push_back(entry.path());
    }
    std::sort(snaps.begin(), snaps.end());
    for (auto it = snaps.rbegin(); it != snaps.rend(); ++it) {
      long long secs = 0;
      try {
        secs = std::stoll(it->stem().string());
      } catch (const std::exception&) {
        continue;
      }
      const std::time_t when = static_cast<std::time_t>(secs);
      std::tm tm_buf{};
      core::localtime_of(when, tm_buf);
      char stamp[32] = {0};
      std::strftime(stamp, sizeof(stamp), "%m-%d %H:%M:%S", &tm_buf);
      const std::string snapshot_path = it->string();
      items.push_back({std::string("本地快照  ") + stamp, "保存前的内容", [this, snapshot_path] {
                         if (is_remote()) {
                           try {
                             add_tab(core::Document::open(snapshot_path, &core::local_vfs()));
                           } catch (const std::exception&) {
                           }
                         } else {
                           open_path(snapshot_path);
                         }
                       }});
    }
  }
  if (!git_run_ && items.empty()) {
    panel_.set_visible(true);
    panel_.append("没有可用的 git，也没有本地快照\n");
    layout_views();
    return;
  }
  std::string out;
  if (git_run_) {
    out = git_run_("git -C " + shell_quote(root) +
                   " log --follow --date=short --format=%h%x09%ad%x09%s -n 50 -- " +
                   shell_quote(full));
  }
  size_t pos = 0;
  while (pos < out.size()) {
    size_t eol = out.find('\n', pos);
    if (eol == std::string::npos) eol = out.size();
    const std::string line = out.substr(pos, eol - pos);
    pos = eol + 1;
    const size_t t1 = line.find('\t');
    if (t1 == std::string::npos) continue;
    const size_t t2 = line.find('\t', t1 + 1);
    if (t2 == std::string::npos) continue;
    const std::string sha = line.substr(0, t1);
    const std::string date = line.substr(t1 + 1, t2 - t1 - 1);
    const std::string subject = line.substr(t2 + 1);
    Picker::Item item;
    item.label = sha + "  " + subject;
    item.detail = date;
    item.run = [this, sha, full, root] { show_commit_diff(sha, full, root); };
    items.push_back(std::move(item));
  }
  if (items.empty()) {
    panel_.set_visible(true);
    panel_.append("这个文件还没有提交历史\n");
    layout_views();
    return;
  }
  picker_.open("文件历史：" + t->doc->name(), std::move(items));
}


void Workspace::show_commit_diff(const std::string& sha, const std::string& full,
                                 const std::string& root) {
  if (!git_run_) return;
  // git show 要仓库内路径；加 "./" 前缀后即使只打开了子目录也能基于 -C 正确定位文件。
  std::string use_root = root;
  std::string rel = ws_rel(full, root);
  if (rel.empty() || rel.rfind("..", 0) == 0 || rel == full) {
    use_root = ws_parent(full);
    rel = ws_filename(full);
  }
  std::replace(rel.begin(), rel.end(), '\\', '/');
  const std::string dir = shell_quote(use_root.empty() ? "." : use_root);
  const std::string err_null =
      is_remote() ? std::string(" 2>/dev/null") : " 2>" + std::string(core::shell::kDevNull);
  std::string before;
  std::string after;
  if (!git_show_version(git_run_, dir, sha + "^:./" + rel, err_null, before) ||
      !git_show_version(git_run_, dir, sha + ":./" + rel, err_null, after)) {
    notify("读取版本内容失败：" + rel);
    return;
  }
  const std::string name = ws_filename(full);
  const core::Lang lang = core::lang_of(full);
  open_diff_tab("timeline", sha + "  " + name + "  (提交对比)", before, after, lang, lang, full,
                full);
}


void Workspace::set_git_runner(std::function<std::string(const std::string&)> runner) {
  git_run_ = std::move(runner);
}


void Workspace::toggle_scm() {
  if (sidebar_open_ && side_tab_ == SideTab::Scm) {
    sidebar_open_ = false;
  } else {
    sidebar_open_ = true;
    side_tab_ = SideTab::Scm;
    scm_refresh();
  }
  layout_views();
}


void Workspace::refresh_timeline() {
  std::vector<Sidebar::TimelineItem> items;
  Tab* t = active();
  if (t && !t->doc->path().empty()) {
    const std::string full = ws_abs(t->doc->path());
    const std::string root = root_for(full);
    std::error_code ec;
    const std::filesystem::path dir = io_path(file_history_dir(t->doc->path()));
    std::vector<std::filesystem::path> snaps;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
      if (entry.is_regular_file(ec)) snaps.push_back(entry.path());
    }
    std::sort(snaps.begin(), snaps.end());
    for (auto it = snaps.rbegin(); it != snaps.rend(); ++it) {
      long long secs = 0;
      try {
        secs = std::stoll(it->stem().string());
      } catch (const std::exception&) {
        continue;
      }
      const std::time_t when = static_cast<std::time_t>(secs);
      std::tm tm_buf{};
      core::localtime_of(when, tm_buf);
      char stamp[32] = {0};
      std::strftime(stamp, sizeof(stamp), "%m-%d %H:%M:%S", &tm_buf);
      Sidebar::TimelineItem item;
      item.label = std::string("本地 ") + stamp;
      item.detail = "保存前的内容";
      item.key = it->string();
      items.push_back(std::move(item));
    }
    if (git_run_) {
      if (is_remote()) {
        // 远端模式在 draw() / save_active() 绝不阻塞在 git log --follow RPC 上。
        sidebar_.set_timeline(items);
        const uint64_t gen = ++timeline_generation_;
        if (timeline_running_.load()) {
          timeline_pending_ = true;
          return;
        }
        timeline_pending_ = false;
        if (timeline_thread_.joinable()) timeline_thread_.join();
        timeline_running_ = true;
        auto runner = git_run_;
        const std::string doc_path = t->doc->path();
        timeline_thread_ = std::thread(
            [this, gen, full, root, doc_path, local_items = std::move(items),
             runner = std::move(runner)]() mutable {
              const std::string out =
                  runner("git -C " + shell_quote(root) +
                         " log --follow --date=short --format=%h%x09%ad%x09%s -n 20 -- " +
                         shell_quote(full));
              size_t pos = 0;
              while (pos < out.size()) {
                size_t eol = out.find('\n', pos);
                if (eol == std::string::npos) eol = out.size();
                const std::string line = out.substr(pos, eol - pos);
                pos = eol + 1;
                const size_t sep1 = line.find('\t');
                if (sep1 == std::string::npos) continue;
                const size_t sep2 = line.find('\t', sep1 + 1);
                if (sep2 == std::string::npos) continue;
                Sidebar::TimelineItem item;
                item.label =
                    line.substr(0, sep1) + "  " + line.substr(sep1 + 1, sep2 - sep1 - 1);
                item.detail = line.substr(sep2 + 1);
                item.key = "git:" + line.substr(0, sep1) + "|" + full + "|" + root;
                local_items.push_back(std::move(item));
              }
              {
                std::lock_guard<std::mutex> lk(timeline_mu_);
                timeline_result_gen_ = gen;
                timeline_result_path_ = doc_path;
                timeline_result_items_ = std::move(local_items);
              }
              timeline_ready_ = true;
              timeline_running_ = false;
              if (on_async_wake) on_async_wake();
            });
        return;
      }
      const std::string out =
          git_run_("git -C " + shell_quote(root) +
                   " log --follow --date=short --format=%h%x09%ad%x09%s -n 20 -- " + shell_quote(full));
      size_t pos = 0;
      while (pos < out.size()) {
        size_t eol = out.find('\n', pos);
        if (eol == std::string::npos) eol = out.size();
        const std::string line = out.substr(pos, eol - pos);
        pos = eol + 1;
        const size_t sep1 = line.find('\t');
        if (sep1 == std::string::npos) continue;
        const size_t sep2 = line.find('\t', sep1 + 1);
        if (sep2 == std::string::npos) continue;
        Sidebar::TimelineItem item;
        item.label = line.substr(0, sep1) + "  " + line.substr(sep1 + 1, sep2 - sep1 - 1);
        item.detail = line.substr(sep2 + 1);
        item.key = "git:" + line.substr(0, sep1) + "|" + full + "|" + root;
        items.push_back(std::move(item));
      }
    }
  }
  sidebar_.set_timeline(std::move(items));
}

bool Workspace::poll_timeline() {
  if (!timeline_ready_.exchange(false)) return false;
  uint64_t gen = 0;
  std::string path;
  std::vector<Sidebar::TimelineItem> items;
  {
    std::lock_guard<std::mutex> lk(timeline_mu_);
    gen = timeline_result_gen_;
    path = std::move(timeline_result_path_);
    items = std::move(timeline_result_items_);
  }
  const bool need_kick = timeline_pending_;
  timeline_pending_ = false;
  const Tab* t = active();
  const bool applied = (gen == timeline_generation_ && t && t->doc->path() == path);
  if (applied) sidebar_.set_timeline(std::move(items));
  if (need_kick) refresh_timeline();
  return applied;
}


void Workspace::scm_refresh() {
  if (!git_run_) return;
  if (is_remote() && root_dir_.empty()) return;
  const uint64_t generation = ++scm_generation_;
  if (scm_running_) {
    scm_pending_ = true;
    return;
  }
  scm_pending_ = false;
  std::vector<std::string> roots = workspace_roots();
  if (roots.empty()) roots.push_back(".");
  if (scm_thread_.joinable()) scm_thread_.join();
  scm_running_ = true;
  auto runner = git_run_;
  const bool remote_mode = is_remote();
  const std::string err_null =
      remote_mode ? std::string(" 2>/dev/null") : " 2>" + std::string(core::shell::kDevNull);
  std::vector<std::string> mutate_cmds;
  {
    std::lock_guard<std::mutex> lk(scm_mu_);
    mutate_cmds.swap(scm_mutate_cmds_);
  }
  scm_thread_ = std::thread([this, roots, generation, runner, err_null, remote_mode,
                             mutate_cmds = std::move(mutate_cmds)]() mutable {
    std::string out;
    std::string mutate_msg;
    if (!mutate_cmds.empty() && remote_mode && roots.size() == 1) {
      // 远端单根暂存/取消暂存与 status 合并为单条 shell 命令，省掉一次 SSH RPC 往返。
      std::string combined;
      for (size_t i = 0; i < mutate_cmds.size(); ++i) {
        if (i > 0) combined += " ; ";
        combined += mutate_cmds[i];
      }
      combined += " ; printf '\\n@@SCM_STATUS\\n' ; git -C " + shell_quote(roots[0]) +
                  " status --porcelain=v1 -b" + err_null;
      const std::string raw = runner(combined);
      static const std::string kStatusSep = "\n@@SCM_STATUS\n";
      const size_t sep = raw.find(kStatusSep);
      if (sep != std::string::npos) {
        mutate_msg = raw.substr(0, sep);
        out = raw.substr(sep + kStatusSep.size()) + "\n@@ROOT\n";
      } else {
        out = raw + "\n@@ROOT\n";
      }
    } else {
      for (const std::string& mc : mutate_cmds) {
        const std::string mout = runner(mc);
        if (!mout.empty()) mutate_msg = mout;
      }
      for (size_t i = 0; i < roots.size(); ++i) {
        const std::string cmd = "git -C " + shell_quote(roots[i]) +
                                (i == 0 ? " status --porcelain=v1 -b" : " status --porcelain=v1") +
                                err_null;
        out += runner(cmd);
        out += "\n@@ROOT\n";
      }
    }
    {
      std::lock_guard<std::mutex> lk(scm_mu_);
      scm_out_ = std::move(out);
      scm_mutate_msg_ = std::move(mutate_msg);
      scm_did_mutate_ = !mutate_cmds.empty();
      scm_result_generation_ = generation;
    }
    scm_ready_ = true;
    if (on_async_wake) on_async_wake();
  });
}


std::string Workspace::git_meta_dir() const {
  std::vector<std::string> roots = workspace_roots();
  if (roots.empty()) roots.push_back(".");
  const std::string& main_root = roots[0];
  std::string gdir = ws_join(main_root, ".git");
  // .git 在 linked worktree / --separate-git-dir 下是文件，内容为 "gitdir: <路径>"；
  // 这几种进行中的状态都放在它指向的 worktree gitdir 里。工作区根落在仓库子目录时
  // 这里查不到 .git，调用方会退化为 Idle（不猜，避免误报操作条）。
  const auto gs = ws_stat(gdir);
  if (gs.exists && !gs.is_dir) {
    std::string text;
    if (ws_read_file(gdir, text)) {
      std::string target = core::parse_gitdir_file(text);
      // 绝对路径：/ 开头、X: 盘符、或 Windows UNC（\\host\share）。
      const bool absolute =
          !target.empty() &&
          (target.front() == '/' ||
           (target.size() >= 2 &&
            (target[1] == ':' || (target[0] == '\\' && target[1] == '\\'))));
      if (!target.empty() && !absolute) target = ws_join(main_root, target);
      if (!target.empty()) gdir = target;
    }
  }
  return gdir;
}

bool Workspace::poll_scm() {
  bool updated = false;
  if (git_op_ready_) {
    std::string label;
    std::string out;
    bool refresh_log = false;
    {
      std::lock_guard<std::mutex> lk(git_op_mu_);
      label.swap(git_op_label_);
      out.swap(git_op_out_);
      refresh_log = git_op_refresh_log_;
    }
    git_op_ready_ = false;
    git_op_running_ = false;
    scm_.set_git_busy(0);
    notify(label + "：" + git_last_line(out));
    refresh_git_marks();
    if (scm_.visible()) scm_refresh();
    if (refresh_log &&
        std::any_of(tabs_.begin(), tabs_.end(), [](const Tab& t) { return t.is_git_log(); })) {
      refresh_git_log();
    }
    updated = true;
  }
  if (!scm_ready_) return updated;
  std::string out;
  std::string mutate_msg;
  bool did_mutate = false;
  uint64_t generation = 0;
  {
    std::lock_guard<std::mutex> lk(scm_mu_);
    out.swap(scm_out_);
    mutate_msg.swap(scm_mutate_msg_);
    did_mutate = scm_did_mutate_;
    scm_did_mutate_ = false;
    generation = scm_result_generation_;
  }
  scm_ready_ = false;
  scm_running_ = false;
  if (generation == scm_generation_) {
    if (!mutate_msg.empty()) {
      scm_.set_message(mutate_msg.size() > 40 ? mutate_msg.substr(0, 40) : mutate_msg);
    }
    std::vector<std::string> roots = workspace_roots();
    if (roots.empty()) roots.push_back(".");
    if (!is_remote() || scm_.visible()) {
      const std::string gdir = git_meta_dir();
      const auto has = [this, &gdir](const char* name) {
        return ws_stat(ws_join(gdir, name)).exists;
      };
      // 按优先级判：变基期间也可能留着冲突文件，先看 rebase；cherry-pick/revert 各只看自己的头。
      // rebase-apply 也可能是 `git am`（`git rebase --apply` 会额外写 rebasing 标记）。
      const bool rebase_apply = has("rebase-apply");
      if (has("rebase-merge") || (rebase_apply && has("rebase-apply/rebasing"))) {
        scm_op_ = ScmOp::Rebase;
      } else if (rebase_apply) {
        scm_op_ = ScmOp::Am;
      } else if (has("MERGE_HEAD")) {
        scm_op_ = ScmOp::Merge;
      } else if (has("CHERRY_PICK_HEAD")) {
        scm_op_ = ScmOp::CherryPick;
      } else if (has("REVERT_HEAD")) {
        scm_op_ = ScmOp::Revert;
      } else {
        scm_op_ = ScmOp::Idle;
      }
    } else {
      scm_op_ = ScmOp::Idle;
    }
    std::map<std::string, char> marks;
    static const std::string kSep = "\n@@ROOT\n";
    size_t pos = 0;
    size_t idx = 0;
    while (pos <= out.size()) {
      const size_t cut = out.find(kSep, pos);
      const std::string porcelain =
          out.substr(pos, cut == std::string::npos ? std::string::npos : cut - pos);
      // 面板只显示第一个根的分支状态；文件徽标要把每个根都收一遍
      if (idx == 0) scm_.set_status(porcelain, scm_op_);
      const std::string& root = roots[std::min(idx, roots.size() - 1)];
      for (size_t p0 = 0; p0 < porcelain.size();) {
        const size_t eol = porcelain.find('\n', p0);
        const std::string line =
            porcelain.substr(p0, eol == std::string::npos ? std::string::npos : eol - p0);
        p0 = eol == std::string::npos ? porcelain.size() : eol + 1;
        if (line.size() < 4 || line[2] != ' ') continue;
        if (line[0] == '#' || line[1] == '#') continue;
        auto valid_xy = [](char c) {
          return c == ' ' || c == 'M' || c == 'T' || c == 'A' || c == 'D' || c == 'R' ||
                 c == 'C' || c == 'U' || c == '?' || c == '!';
        };
        if (!valid_xy(line[0]) || !valid_xy(line[1])) continue;
        char code = 'M';
        if (line[0] == '?' || line[1] == '?') code = 'U';
        else if (line[0] == 'A' || line[1] == 'A') code = 'A';
        else if (line[0] == 'D' || line[1] == 'D') code = 'D';
        std::string rel = line.substr(3);
        const size_t arrow = rel.find(" -> ");
        if (arrow != std::string::npos) rel = rel.substr(arrow + 4);
        while (!rel.empty() && (rel.back() == '/' || rel.back() == '\\')) rel.pop_back();
        marks[ws_abs(ws_join(root, rel))] = code;
      }
      if (cut == std::string::npos) break;
      pos = cut + kSep.size();
      ++idx;
    }
    sidebar_.set_marks(std::move(marks));
    if (did_mutate) refresh_git_marks();
    updated = true;
  }
  if (scm_pending_) scm_refresh();
  return updated;
}


void Workspace::refresh_git_marks() {
  ++git_diff_generation_;  // 同一路径也有新旧之分：保存后不能让上一次结果覆盖新状态。
  Tab* t = active();
  if (!t) {
    git_diff_pending_path_.clear();
    return;
  }
  if (!git_run_) {
    git_diff_pending_path_.clear();
    t->view->set_git_marks({});
    return;
  }
  git_diff_pending_path_ = ws_abs(t->doc->path());
  git_diff_pending_root_ = root_for(git_diff_pending_path_);
  git_diff_pending_generation_ = git_diff_generation_;
  poll_git_marks();
}


bool Workspace::poll_git_marks() {
  bool changed = false;
  if (git_diff_ready_.exchange(false)) {
    std::string path;
    uint64_t generation = 0;
    std::map<int, char> marks;
    {
      std::lock_guard<std::mutex> lock(git_diff_mu_);
      path = std::move(git_diff_result_path_);
      generation = git_diff_result_generation_;
      marks = std::move(git_diff_result_marks_);
    }
    if (Tab* t = active(); generation == git_diff_generation_ && t &&
                          ws_abs(t->doc->path()) == path) {
      t->view->set_git_marks(std::move(marks));
      changed = true;
    }
  }
  if (git_diff_running_ || git_diff_pending_path_.empty() || !active()) return changed;

  const std::string full = std::move(git_diff_pending_path_);
  const std::string root = std::move(git_diff_pending_root_);
  const uint64_t generation = git_diff_pending_generation_;
  git_diff_pending_path_.clear();
  git_diff_pending_root_.clear();
  auto runner = git_run_;
  const std::string err_null =
      is_remote() ? std::string(" 2>/dev/null") : " 2>" + std::string(core::shell::kDevNull);
  if (git_diff_thread_.joinable()) git_diff_thread_.join();
  git_diff_running_ = true;
  git_diff_thread_ = std::thread([this, full, root, generation, err_null, runner = std::move(runner)] {
    const std::string out =
        runner("git -C " + shell_quote(root) + " diff -U0 -- " + shell_quote(full) + err_null);
    std::map<int, char> marks;
    size_t pos = 0;
    while ((pos = out.find("@@", pos)) != std::string::npos) {
      const size_t head_end = out.find("@@", pos + 2);
      if (head_end == std::string::npos) break;
      const std::string hunk = out.substr(pos + 2, head_end - pos - 2);
      pos = head_end + 2;
      const size_t plus = hunk.find('+');
      if (plus == std::string::npos) continue;
      // 旧侧 "-a" 表示改 1 行，"-a,0" 表示纯插入，"-a,b" 表示改 b 行
      const size_t minus = hunk.find('-');
      int ostart = 0;
      int ocount = 1;
      if (minus != std::string::npos) {
        const int got = std::sscanf(hunk.c_str() + minus + 1, "%d,%d", &ostart, &ocount);
        if (got < 1) ocount = 0;
        else if (got == 1) ocount = 1;
      }
      int start = 0;
      int count = 1;
      if (std::sscanf(hunk.c_str() + plus + 1, "%d,%d", &start, &count) != 2) count = 1;
      if (count <= 0) continue;  // 纯删除没有新行可标
      const char kind = ocount > 0 ? '~' : '+';
      for (int i = 0; i < count; ++i) marks[start - 1 + i] = kind;
    }
    {
      std::lock_guard<std::mutex> lock(git_diff_mu_);
      git_diff_result_path_ = full;
      git_diff_result_generation_ = generation;
      git_diff_result_marks_ = std::move(marks);
    }
    git_diff_ready_ = true;
    git_diff_running_ = false;
    if (on_async_wake) on_async_wake();
  });
  return changed;
}


void Workspace::open_gutter_diff_peek(int row, double anchor_y) {
  Tab* t = active();
  if (!t || t->is_virtual() || !git_run_) return;
  const std::string full = ws_abs(t->doc->path());
  const std::string root = root_for(full);
  const std::string out =
      git_run_("git -C " + shell_quote(root) + " diff -U2 -- " + shell_quote(full));
  std::vector<core::GitDiffHunk> hunks = core::parse_unified_diff_hunks(out);
  if (hunks.empty()) {
    notify("当前文件暂无可预览的 Git 差异块");
    return;
  }
  const int target_line = row + 1;  // 1-based
  int best = 0;
  int best_dist = 1 << 29;
  for (int i = 0; i < static_cast<int>(hunks.size()); ++i) {
    const core::GitDiffHunk& h = hunks[static_cast<size_t>(i)];
    const int s = h.new_start;
    const int e = std::max(s, s + h.new_count - 1);
    const int d = target_line < s ? (s - target_line)
                  : target_line > e ? (target_line - e)
                                    : 0;
    if (d < best_dist) {
      best_dist = d;
      best = i;
    }
  }
  std::string rel = ws_rel(full, root);
  if (rel.empty()) rel = ws_filename(full);
  DiffPeek::Actions act;
  act.on_revert_hunk = [this](const core::GitDiffHunk& hk) { revert_diff_hunk(hk); };
  act.on_open_full_diff = [this, rel] { open_working_diff(rel, false, false, false); };
  diff_peek_.open(ws_filename(full), core::lang_of(full), std::move(hunks), best, anchor_y,
                  std::move(act));
  full_repaint_ = true;
}


void Workspace::revert_diff_hunk(const core::GitDiffHunk& hunk) {
  Tab* t = active();
  if (!t || t->is_virtual()) return;
  const int lines = t->doc->line_count();
  int first_new = std::max(1, hunk.new_start);
  int new_cnt = std::max(0, hunk.new_count);
  std::string old_block;
  for (const std::string& raw : hunk.lines) {
    if (raw.empty()) continue;
    if (raw[0] == '-' || raw[0] == ' ') {
      old_block += raw.size() > 1 ? raw.substr(1) : "";
      old_block.push_back('\n');
    }
  }
  // 去掉末尾多余换行，保持与 [begin, end) 替换区一致
  const int r0 = std::clamp(first_new - 1, 0, std::max(0, lines - 1));
  const size_t begin = t->doc->line_begin(r0);
  size_t end = begin;
  if (new_cnt > 0) {
    const int r1 = std::clamp(first_new - 1 + new_cnt - 1, 0, std::max(0, lines - 1));
    end = t->doc->line_end(r1);
    if (end < t->doc->text().size() && t->doc->text()[end] == '\n') ++end;
    else if (!old_block.empty() && old_block.back() == '\n') old_block.pop_back();
  }
  t->view->replace_range(begin, end, old_block);
  lsp_dirty_ = true;
  refresh_git_marks();
  notify("已还原该差异块（可 Ctrl/Cmd+Z 撤销）");
}


void Workspace::scm_act(const std::string& path, bool unstage) {
  if (!git_run_) return;
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  const std::string cmd = unstage
      ? "git -C " + shell_quote(root) + " restore --staged -- " + shell_quote(path) + " 2>&1"
      : "git -C " + shell_quote(root) + " add -- " + shell_quote(path) + " 2>&1";
  // 乐观切换所在分组并局部重绘侧栏，点击即见反馈，不再被后台/SSH 往返卡住。
  if (scm_.optimistic_toggle_stage(path, unstage)) mark_region(kRegSidebar);
  {
    std::lock_guard<std::mutex> lk(scm_mu_);
    scm_mutate_cmds_.push_back(cmd);
  }
  scm_refresh();
}


void Workspace::scm_commit(const std::string& message) {
  if (!git_run_ || message.empty()) return;
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  const std::string out =
      git_run_("git -C " + shell_quote(root) + " commit -m " + shell_quote(message));
  if (out.empty()) {
    scm_.set_message("已提交");
  } else {
    const size_t nl = out.find('\n');
    scm_.set_message(out.substr(0, nl == std::string::npos ? out.size() : nl));
  }
  scm_refresh();
}

}  // namespace ui
