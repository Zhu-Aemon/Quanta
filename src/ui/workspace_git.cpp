#include "ui/workspace_internal.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "core/file.h"
#include "core/git_model.h"
#include "core/languages/language.h"
#include "core/paths.h"
#include "core/shell.h"

namespace ui {
using namespace ws_detail;

namespace {

std::string devnull_err(bool remote = false) {
  return remote ? std::string(" 2>/dev/null") : " 2>" + std::string(core::shell::kDevNull);
}

std::string git_rel_path(core::Vfs& vfs, const std::string& root, const std::string& full) {
  std::string rel = vfs.relative_path(full, root);
  if (rel.empty() || rel.rfind("..", 0) == 0 || rel == full) {
    rel = vfs.filename(full);
  }
  std::replace(rel.begin(), rel.end(), '\\', '/');
  return rel;
}

std::string git_last_msg(const std::string& out) {
  if (out.empty()) return "完成";
  size_t end = out.size();
  while (end > 0 && (out[end - 1] == '\n' || out[end - 1] == '\r')) --end;
  if (end == 0) return "完成";
  const size_t nl = out.rfind('\n', end - 1);
  return nl == std::string::npos ? out.substr(0, end) : out.substr(nl + 1, end - nl - 1);
}

std::string sanitize_single_line(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    if (c == '\r' || c == '\n') out.push_back(' ');
    else out.push_back(c);
  }
  return out;
}

}  // namespace

void Workspace::open_git_log() {
  for (size_t i = 0; i < tabs_.size(); ++i) {
    if (tabs_[i].is_git_log()) {
      focus_tab(static_cast<int>(i));
      refresh_git_log();
      layout_views();
      return;
    }
  }
  Tab t;
  t.doc = std::make_unique<core::Document>(core::Document::blank());
  t.view = std::make_unique<EditorView>(*t.doc, *theme_);
  t.view->set_metrics(adv_, adv_wide_, lh_, asc_);
  t.view->set_status_visible(false);
  t.content = make_git_log_tab_content();
  GitLogView* gl = t.git_log();
  gl->set_metrics(adv_, adv_wide_, lh_, asc_);
  GitLogView::Actions act;
  act.on_refresh = [this] { refresh_git_log(); };
  act.on_fetch = [this] { git_fetch(); };
  act.on_pull = [this] { git_pull(); };
  act.on_push = [this] { git_push(); };
  act.on_branches = [this] { show_branch_picker(); };
  act.on_stashes = [this] { show_stash_manager(); };
  act.on_compare_versions = [this] { show_git_compare_picker(0); };
  act.on_compare_commit = [this](const core::GitCommit& c) { open_commit_compare(c); };
  act.on_open_compare_file = [this](const std::string& base_ref, const std::string& target_ref,
                                    const core::GitCommitFile& f) {
    open_git_compare_file(base_ref, target_ref, f);
  };
  act.on_toggle_branch_filter = [this](const std::string&) {
    git_log_all_branches_ = !git_log_all_branches_;
    refresh_git_log();
  };
  act.on_copy = [this](const std::string& text) {
    if (clipboard_) clipboard_->set(text);
    notify("已复制 SHA：" + text.substr(0, 7));
  };
  act.on_select_commit = [this](const core::GitCommit& c) {
    if (!git_run_) return;
    const std::string root = root_dir_.empty() ? "." : root_dir_;
    const std::string qroot = shell_quote(root);
    const std::string qsha = shell_quote(c.hash);
    const std::string err_null = devnull_err(is_remote());
    if (is_remote()) {
      // 远端模式在方向键连续切 commit 时合并为单次后台 RPC，避免连续卡死 UI 主线程。
      const uint64_t gen = ++git_commit_generation_;
      if (git_commit_running_.load()) {
        git_commit_pending_hash_ = c.hash;
        return;
      }
      git_commit_pending_hash_.clear();
      if (git_commit_thread_.joinable()) git_commit_thread_.join();
      git_commit_running_ = true;
      auto runner = git_run_;
      const std::string hash = c.hash;
      git_commit_thread_ = std::thread([this, gen, hash, qroot, qsha, err_null,
                                        runner = std::move(runner)] {
        const std::string combined = runner(
            "git -C " + qroot + " show --numstat --format= " + qsha + err_null +
            " && printf '\\n@@NAMESTATUS@@\\n' && git -C " + qroot +
            " show --name-status --format= " + qsha + err_null);
        auto files = core::parse_git_commit_files(combined);
        {
          std::lock_guard<std::mutex> lk(git_commit_mu_);
          git_commit_result_gen_ = gen;
          git_commit_hash_ = hash;
          git_commit_files_ = std::move(files);
        }
        git_commit_ready_ = true;
        git_commit_running_ = false;
        if (on_async_wake) on_async_wake();
      });
      return;
    }
    const std::string num =
        git_run_("git -C " + qroot + " show --numstat --format= " + qsha + err_null);
    const std::string ns =
        git_run_("git -C " + qroot + " show --name-status --format= " + qsha + err_null);
    auto files = core::parse_git_commit_files(num + "\n@@NAMESTATUS@@\n" + ns);
    for (Tab& tab : tabs_) {
      if (GitLogView* tab_gl = tab.git_log()) tab_gl->set_selected_files(c.hash, files);
    }
  };
  act.on_open_file_diff = [this](const core::GitCommit& c, const core::GitCommitFile& f) {
    if (!git_run_) return;
    const std::string root = root_dir_.empty() ? "." : root_dir_;
    const std::string qroot = shell_quote(root);
    const std::string err_null = devnull_err(is_remote());
    std::string before;
    if (f.status != 'A' && !c.parents.empty()) {
      const std::string& old_p = f.old_path.empty() ? f.path : f.old_path;
      if (!git_show_version(git_run_, qroot, c.parents[0] + ":./" + old_p, err_null, before)) {
        notify("读取版本内容失败：" + old_p);
        return;
      }
    }
    std::string after;
    if (f.status != 'D' &&
        !git_show_version(git_run_, qroot, c.hash + ":./" + f.path, err_null, after)) {
      notify("读取版本内容失败：" + f.path);
      return;
    }
    const core::Lang lang = core::lang_of(f.path);
    const std::string name = ws_filename(f.path);
    const std::string old_full =
        f.status == 'A' ? std::string()
                        : ws_join(root, f.old_path.empty() ? f.path : f.old_path);
    const std::string new_full = f.status == 'D' ? std::string() : ws_join(root, f.path);
    open_diff_tab("commit:" + c.hash + ":" + f.path,
                  c.short_hash + "  " + name + "  (提交对比)", before, after, lang, lang, old_full,
                  new_full);
  };
  act.on_commit_context = [this](double x, double y, const core::GitCommit& c) {
    git_commit_menu(x, y, c);
  };
  act.on_detail_action = [this](const core::GitCommit& c, int action_id) {
    if (!git_run_) return;
    const std::string root = root_dir_.empty() ? "." : root_dir_;
    const std::string qroot = shell_quote(root);
    if (action_id == 11) {
      const std::string out =
          git_run_("git -C " + qroot + " checkout " + shell_quote(c.hash) + " 2>&1");
      notify("Checkout: " + git_last_msg(out));
      scm_refresh();
      refresh_git_log();
    } else if (action_id == 12) {
      prompt_.open("从 " + c.short_hash + " 创建新分支", "", [this, sha = c.hash](const std::string& b) {
        if (b.empty() || !git_run_) return;
        if (const std::string problem = core::git_branch_name_problem(b); !problem.empty()) {
          notify(problem);
          return;
        }
        const std::string r = root_dir_.empty() ? "." : root_dir_;
        const std::string out = git_run_("git -C " + shell_quote(r) + " checkout -b " +
                                         shell_quote(b) + " " + shell_quote(sha) + " 2>&1");
        notify("建分支: " + git_last_msg(out));
        scm_refresh();
        refresh_git_log();
      });
    } else if (action_id == 13) {
      const std::string out =
          git_run_("git -C " + qroot + " cherry-pick " + shell_quote(c.hash) + " 2>&1");
      notify("Cherry-pick: " + git_last_msg(out));
      scm_refresh();
      refresh_git_log();
    } else if (action_id == 14) {
      open_interactive_rebase(c.hash);
    }
  };
  gl->set_actions(std::move(act));
  gl->set_loading(true);
  tabs_.push_back(std::move(t));
  active_ = static_cast<int>(tabs_.size()) - 1;
  refresh_git_log();
  layout_views();
}

void Workspace::refresh_git_log() {
  if (!git_run_) return;
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  const uint64_t generation = ++git_log_generation_;
  if (git_log_running_) {
    git_log_pending_ = true;
    return;
  }
  git_log_pending_ = false;
  if (git_log_thread_.joinable()) git_log_thread_.join();
  git_log_running_ = true;
  const bool all_branches = git_log_all_branches_;
  auto runner = git_run_;
  const std::string err_null = devnull_err(is_remote());
  git_log_thread_ = std::thread([this, root, generation, all_branches, runner, err_null] {
    const std::string qroot = shell_quote(root);
    std::string branch = runner("git -C " + qroot + " rev-parse --abbrev-ref HEAD" + err_null);
    while (!branch.empty() && (branch.back() == '\n' || branch.back() == '\r')) branch.pop_back();
    const std::string scope = all_branches ? "--all " : "";
    const std::string log_raw = runner(
        "git -C " + qroot + " log " + scope +
        "--date-order --max-count=500 --date=short --decorate=full "
        "--format=%H%x1f%h%x1f%P%x1f%D%x1f%an%x1f%ae%x1f%ad%x1f%ar%x1f%s%x1f%b%x1e" +
        err_null);
    auto commits = core::parse_git_log(log_raw);
    core::compute_git_graph(commits);
    {
      std::lock_guard<std::mutex> lk(git_log_mu_);
      git_log_commits_ = std::move(commits);
      git_log_branch_ = std::move(branch);
      git_log_result_all_ = all_branches;
      git_log_result_gen_ = generation;
    }
    git_log_ready_ = true;
    if (on_async_wake) on_async_wake();
  });
}

bool Workspace::poll_git_commit() {
  if (!git_commit_ready_.exchange(false)) return false;
  uint64_t gen = 0;
  std::string hash;
  std::vector<core::GitCommitFile> files;
  {
    std::lock_guard<std::mutex> lk(git_commit_mu_);
    gen = git_commit_result_gen_;
    hash = std::move(git_commit_hash_);
    files = std::move(git_commit_files_);
  }
  bool updated = false;
  if (gen == git_commit_generation_) {
    for (Tab& tab : tabs_) {
      if (GitLogView* tab_gl = tab.git_log()) {
        tab_gl->set_selected_files(hash, files);
        updated = true;
      }
    }
  }
  if (!git_commit_pending_hash_.empty() && git_run_ && is_remote()) {
    const std::string next_hash = std::move(git_commit_pending_hash_);
    git_commit_pending_hash_.clear();
    const std::string root = root_dir_.empty() ? "." : root_dir_;
    const std::string qroot = shell_quote(root);
    const std::string qsha = shell_quote(next_hash);
    const std::string err_null = devnull_err(true);
    const uint64_t next_gen = git_commit_generation_;
    if (git_commit_thread_.joinable()) git_commit_thread_.join();
    git_commit_running_ = true;
    auto runner = git_run_;
    git_commit_thread_ = std::thread([this, next_gen, next_hash, qroot, qsha, err_null,
                                      runner = std::move(runner)] {
      const std::string combined = runner(
          "git -C " + qroot + " show --numstat --format= " + qsha + err_null +
          " && printf '\\n@@NAMESTATUS@@\\n' && git -C " + qroot +
          " show --name-status --format= " + qsha + err_null);
      auto next_files = core::parse_git_commit_files(combined);
      {
        std::lock_guard<std::mutex> lk(git_commit_mu_);
        git_commit_result_gen_ = next_gen;
        git_commit_hash_ = next_hash;
        git_commit_files_ = std::move(next_files);
      }
      git_commit_ready_ = true;
      git_commit_running_ = false;
      if (on_async_wake) on_async_wake();
    });
  }
  return updated;
}

bool Workspace::poll_git_log() {
  if (!git_log_ready_) return false;
  std::vector<core::GitCommit> commits;
  std::string branch;
  bool all_b = true;
  uint64_t gen = 0;
  {
    std::lock_guard<std::mutex> lk(git_log_mu_);
    commits = std::move(git_log_commits_);
    branch = std::move(git_log_branch_);
    all_b = git_log_result_all_;
    gen = git_log_result_gen_;
  }
  git_log_ready_ = false;
  git_log_running_ = false;
  bool updated = false;
  if (gen == git_log_generation_) {
    for (Tab& t : tabs_) {
      if (GitLogView* gl = t.git_log()) gl->set_commits(commits, all_b, branch);
    }
    full_repaint_ = true;
    updated = true;
  }
  if (git_log_pending_) refresh_git_log();
  return updated;
}

void Workspace::git_fetch() {
  if (!git_run_ || root_dir_.empty()) {
    notify("这里没有 git 仓库");
    return;
  }
  start_git_remote_op(0, "抓取 (fetch)",
                      "git -C " + shell_quote(root_dir_) + " fetch --prune 2>&1", true);
}

void Workspace::git_commit_ext(const std::string& msg, bool amend, bool push) {
  if (!git_run_) return;
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  const std::string qroot = shell_quote(root);
  if (msg.empty() && !amend) {
    notify("请输入提交信息");
    return;
  }
  std::string cmd = "git -C " + qroot + " commit";
  if (amend) cmd += " --amend";
  if (msg.empty())
    cmd += " --no-edit";
  else
    cmd += " -m " + shell_quote(msg);
  cmd += " 2>&1";
  const std::string out = git_run_(cmd);
  const std::string summary = git_last_msg(out);
  if (push) {
    const std::string pout = git_run_("git -C " + qroot + " push 2>&1");
    scm_.set_message(git_last_msg(pout));
    notify("提交并推送: " + git_last_msg(pout));
  } else {
    scm_.set_message(summary);
    notify("提交: " + summary);
  }
  scm_.clear_commit_input();
  std::vector<int> stale_diffs;
  for (int i = 0; i < static_cast<int>(tabs_.size()); ++i) {
    const auto& tc = tabs_[static_cast<size_t>(i)].content;
    const std::string k = tc ? tc->key() : std::string();
    if (k.rfind("working:", 0) == 0 || k.rfind("staged:", 0) == 0) stale_diffs.push_back(i);
  }
  if (!stale_diffs.empty()) do_close_tabs(std::move(stale_diffs));
  scm_refresh();
  refresh_git_marks();
  if (std::any_of(tabs_.begin(), tabs_.end(), [](const Tab& t) { return t.is_git_log(); }))
    refresh_git_log();
}

void Workspace::open_working_diff(const std::string& path, bool staged, bool untracked,
                                  bool conflicted) {
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  const std::string full = ws_join(root, path);
  if (untracked) {
    if (vfs_ref().stat(full).is_dir) {
      notify("未跟踪目录：" + path + "（可在资源管理器展开查看）");
      return;
    }
    open_or_focus(full);
    return;
  }
  if (conflicted) {
    open_or_focus(full);
    if (Tab* t = active(); t && t->view) {
      const size_t pos = t->doc->text().find("<<<<<<<");
      if (pos != std::string::npos) {
        t->view->goto_position(t->doc->row_of(pos), 0);
      }
    }
    return;
  }
  if (!git_run_) {
    open_or_focus(full);
    return;
  }
  const std::string qroot = shell_quote(root);
  const std::string err_null = devnull_err(is_remote());
  std::string rel = path;
  std::replace(rel.begin(), rel.end(), '\\', '/');
  std::string old_text;
  std::string new_text;
  std::string patch_raw;
  if (staged) {
    if (!git_show_version(git_run_, qroot, "HEAD:./" + rel, err_null, old_text) ||
        !git_show_version(git_run_, qroot, ":./" + rel, err_null, new_text)) {
      notify("读取版本内容失败：" + rel);
      return;
    }
    patch_raw = git_run_("git -C " + qroot + " diff --cached -- " + shell_quote(rel) + err_null);
  } else {
    if (!git_show_version(git_run_, qroot, ":./" + rel, err_null, old_text)) {
      notify("读取版本内容失败：" + rel);
      return;
    }
    if (!ws_read_file(full, new_text)) new_text.clear();
    patch_raw = git_run_("git -C " + qroot + " diff -- " + shell_quote(rel) + err_null);
  }
  const std::string name = ws_filename(path);
  const core::Lang lang = core::lang_of(path);
  const std::string key = std::string(staged ? "staged:" : "working:") + rel;
  const std::string title =
      name + (staged ? "  (HEAD ↔ 暂存区)" : "  (暂存区 ↔ 工作区)");
  open_diff_tab(key, title, old_text, new_text, lang, lang, full, full);
  Tab* t = active();
  if (!t || !t->diff()) return;

  std::string hdr;
  auto hunks = core::parse_unified_diff_hunks(patch_raw, &hdr);
  DiffView::HunkActions hact;
  hact.staged = staged;
  hact.rel_path = rel;
  hact.hunks = std::move(hunks);
  hact.file_header = std::move(hdr);
  hact.on_toggle_hunk = [this, rel, staged](int idx) { apply_git_hunk(rel, staged, idx, false); };
  hact.on_discard_hunk = [this, rel, staged](int idx) { apply_git_hunk(rel, staged, idx, true); };
  hact.on_toggle_file = [this, rel, staged] {
    scm_act(rel, staged);
    // 当前回调所在的 diff 视图（key=staged/working）切换后立即过期；标记 close 让
    // Workspace 的 mouse_down 在回调返回后安全关闭它，不能在回调里直接删 tabs_。
    auto key_for = [&rel](bool st) { return std::string(st ? "staged:" : "working:") + rel; };
    for (Tab& tb : tabs_) {
      const auto& tc = tb.content;
      if (tc && tc->key() == key_for(staged)) {
        if (DiffView* dv = tc->as_diff()) dv->close();
      }
    }
    if (working_diff_has_changes(rel, !staged)) open_working_diff(rel, !staged, false, false);
  };
  hact.on_open_file = [this, full] { open_or_focus(full); };
  t->diff()->set_hunk_actions(std::move(hact));
}

void Workspace::apply_git_hunk(const std::string& rel_path, bool staged, int hunk_idx,
                               bool discard) {
  if (!git_run_ || hunk_idx < 0) return;
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  const std::string qroot = shell_quote(root);
  const std::string err_null = devnull_err(is_remote());
  const std::string diff_cmd =
      staged ? "git -C " + qroot + " diff --cached -- " + shell_quote(rel_path) + err_null
             : "git -C " + qroot + " diff -- " + shell_quote(rel_path) + err_null;
  std::string hdr;
  const auto hunks = core::parse_unified_diff_hunks(git_run_(diff_cmd), &hdr);
  if (static_cast<size_t>(hunk_idx) >= hunks.size()) return;
  const std::string patch =
      core::build_single_hunk_patch(hdr, hunks[static_cast<size_t>(hunk_idx)]);
  const std::string patch_dir = is_remote() ? "/tmp" : core::cache_dir() + "/tmp";
  if (!is_remote()) ensure_dir(to_path(patch_dir));
  const std::string patch_file = patch_dir + "/quanta-hunk.patch";
  if (!ws_write_file(patch_file, patch)) {
    notify("写入临时补丁失败");
    return;
  }
  std::string cmd = "git -C " + qroot + " apply";
  if (staged) cmd += " --cached -R";
  else if (discard) cmd += " -R";
  else cmd += " --cached";
  cmd += " " + shell_quote(patch_file) + " 2>&1";
  const std::string out = git_run_(cmd);
  vfs_ref().remove_file(patch_file);
  if (!out.empty()) notify(git_last_msg(out));
  if (discard) {
    const std::string full = ws_join(root, rel_path);
    for (Tab& tab : tabs_) {
      if (!tab.is_virtual() && ws_same(tab.doc->path(), full) && !tab.doc->dirty()) {
        tab.doc->reload();
      }
    }
  }
  scm_refresh();
  refresh_git_marks();
  // 操作后旧 diff 可能已过期。当前回调来自这一侧 diff，不能直接删当前 tab：
  // 仍有变更就原 tab 刷新；没有变更就 close() 交给 mouse_down 收尾，并关掉对侧过期 tab。
  std::string rel = rel_path;
  std::replace(rel.begin(), rel.end(), '\\', '/');
  const std::string cur_key = std::string(staged ? "staged:" : "working:") + rel;
  const std::string other_key = std::string(staged ? "working:" : "staged:") + rel;
  std::vector<int> other_stale;
  for (int i = 0; i < static_cast<int>(tabs_.size()); ++i) {
    const auto& tc = tabs_[static_cast<size_t>(i)].content;
    if (tc && tc->key() == other_key) other_stale.push_back(i);
  }
  if (!other_stale.empty()) do_close_tabs(std::move(other_stale));
  if (working_diff_has_changes(rel_path, staged)) {
    open_working_diff(rel_path, staged, false, false);
  } else {
    for (Tab& tb : tabs_) {
      const auto& tc = tb.content;
      if (tc && tc->key() == cur_key) {
        if (DiffView* dv = tc->as_diff()) dv->close();
      }
    }
  }
}

void Workspace::close_working_diffs_for(const std::string& rel_path) {
  std::string rel = rel_path;
  std::replace(rel.begin(), rel.end(), '\\', '/');
  std::vector<int> stale;
  for (int i = 0; i < static_cast<int>(tabs_.size()); ++i) {
    const auto& tc = tabs_[static_cast<size_t>(i)].content;
    const std::string k = tc ? tc->key() : std::string();
    if (k == "working:" + rel || k == "staged:" + rel) stale.push_back(i);
  }
  if (!stale.empty()) do_close_tabs(std::move(stale));
}

bool Workspace::working_diff_has_changes(const std::string& rel_path, bool staged) {
  if (!git_run_) return false;
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  std::string rel = rel_path;
  std::replace(rel.begin(), rel.end(), '\\', '/');
  const std::string cmd =
      std::string("git -C ") + shell_quote(root) + (staged ? " diff --cached -- " : " diff -- ") +
      shell_quote(rel) + devnull_err(is_remote());
  const std::string patch = git_run_(cmd);
  const size_t first = patch.find_first_not_of(" \t\r\n");
  return first != std::string::npos;
}

void Workspace::scm_stage_all(bool stage_all) {
  if (!git_run_) return;
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  const std::string cmd = stage_all
                              ? "git -C " + shell_quote(root) + " add -A 2>&1"
                              : "git -C " + shell_quote(root) + " reset HEAD -- . 2>&1";
  if (scm_.optimistic_stage_all(stage_all)) mark_region(kRegSidebar);
  {
    std::lock_guard<std::mutex> lk(scm_mu_);
    scm_mutate_cmds_.push_back(cmd);
  }
  scm_refresh();
}

void Workspace::scm_discard(const std::string& path, bool untracked) {
  if (!git_run_) return;
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  std::vector<Picker::Item> items;
  items.push_back({"确认放弃本地修改（不可恢复）：" + path, untracked ? "将删除未跟踪文件" : "git checkout --",
                   [this, root, path, untracked] {
                     const std::string full = ws_join(root, path);
                     if (untracked) {
                       const bool ok = vfs_ref().remove_tree(full);
                       notify(!ok ? "删除失败" : "已删除未跟踪文件: " + path);
                     } else {
                       const std::string cmd =
                           "git -C " + shell_quote(root) + " checkout -- " + shell_quote(path) +
                           " 2>&1";
                       const std::string out = git_run_(cmd);
                       notify(out.empty() ? "已恢复: " + path : git_last_msg(out));
                       for (Tab& tab : tabs_) {
                         if (!tab.is_virtual() && ws_same(tab.doc->path(), full) &&
                             !tab.doc->dirty()) {
                           tab.doc->reload();
                         }
                       }
                     }
                     close_working_diffs_for(path);
                     scm_refresh();
                     refresh_git_marks();
                     if (working_diff_has_changes(path, false))
                       open_working_diff(path, false, untracked, false);
                   }});
  items.push_back({"取消", "", {}});
  picker_.open("放弃更改确认", std::move(items));
}

void Workspace::scm_discard_all() {
  if (!git_run_) return;
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  std::vector<Picker::Item> items;
  items.push_back({"确认放弃所有已跟踪文件的未暂存修改", "git checkout -- .（不可恢复）",
                   [this, root] {
                     const std::string out =
                         git_run_("git -C " + shell_quote(root) + " checkout -- . 2>&1");
                     notify(out.empty() ? "已放弃全部修改" : git_last_msg(out));
                     scm_refresh();
                     refresh_git_marks();
                   }});
  items.push_back({"取消", "", {}});
  picker_.open("放弃全部修改确认", std::move(items));
}

void Workspace::scm_conflict_resolve(const std::string& path, int mode) {
  if (!git_run_) return;
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  const std::string qroot = shell_quote(root);
  const std::string qp = shell_quote(path);
  std::string out;
  if (mode == 0) {
    out = git_run_("git -C " + qroot + " checkout --ours -- " + qp + " 2>&1");
    out += git_run_("git -C " + qroot + " add -- " + qp + " 2>&1");
  } else if (mode == 1) {
    out = git_run_("git -C " + qroot + " checkout --theirs -- " + qp + " 2>&1");
    out += git_run_("git -C " + qroot + " add -- " + qp + " 2>&1");
  } else {
    out = git_run_("git -C " + qroot + " add -- " + qp + " 2>&1");
  }
  const std::string full = core::join_path(root, path);
  for (Tab& tab : tabs_) {
    if (!tab.is_virtual() && same_path(tab.doc->path(), full) && !tab.doc->dirty()) {
      tab.doc->reload();
    }
  }
  notify(out.empty() ? "已解决冲突: " + path : git_last_msg(out));
  scm_refresh();
  refresh_git_marks();
}

void Workspace::scm_conflict_op(bool cont) {
  if (!git_run_) return;
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  const std::string qroot = shell_quote(root);
  std::string out;
  // 继续都要提交，用 -c core.editor=true 免得弹编辑器把后台线程挂住。
  switch (scm_op_) {
    case ScmOp::Rebase: {
      // rebase-apply 也可能是 `git am` 留下的（没有 rebase-merge），此时 rebase --continue
      // 会直接报错，得用 git am。
      const std::string gdir = git_meta_dir();
      const bool is_am = !ws_stat(ws_join(gdir, "rebase-merge")).exists &&
                         ws_stat(ws_join(gdir, "rebase-apply")).exists;
      if (is_am) {
        out = git_run_(cont ? "git -C " + qroot + " -c core.editor=true am --continue 2>&1"
                            : "git -C " + qroot + " am --abort 2>&1");
      } else {
        out = git_run_(cont ? "git -C " + qroot + " -c core.editor=true rebase --continue 2>&1"
                            : "git -C " + qroot + " rebase --abort 2>&1");
      }
      break;
    }
    case ScmOp::Merge:
      out = git_run_(cont ? "git -C " + qroot + " -c core.editor=true merge --continue 2>&1"
                          : "git -C " + qroot + " merge --abort 2>&1");
      break;
    case ScmOp::CherryPick:
      out = git_run_(cont ? "git -C " + qroot +
                                 " -c core.editor=true cherry-pick --continue 2>&1"
                          : "git -C " + qroot + " cherry-pick --abort 2>&1");
      break;
    case ScmOp::Revert:
      out = git_run_(cont ? "git -C " + qroot + " -c core.editor=true revert --continue 2>&1"
                          : "git -C " + qroot + " revert --abort 2>&1");
      break;
    case ScmOp::Idle:
      return;
  }
  notify(git_last_msg(out));
  scm_refresh();
  refresh_git_marks();
  if (std::any_of(tabs_.begin(), tabs_.end(), [](const Tab& t) { return t.is_git_log(); }))
    refresh_git_log();
}

void Workspace::show_branch_picker() {
  if (!git_run_ || root_dir_.empty()) {
    notify("这里没有 git 仓库");
    return;
  }
  const std::string qroot = shell_quote(root_dir_);
  // git for-each-ref 的 --format 不解析 %x1f 这类十六进制转义（会原样输出），
  // 直接放 0x1f 控制字节作分隔符；ref 名/相对日期/主题里都不会出现该字节。
  const std::string branch_format =
      "%(HEAD)\x1f%(refname:short)\x1f%(refname)\x1f%(upstream:short)\x1f"
      "%(upstream:track)\x1f%(committerdate:relative)\x1f%(subject)";
  const std::string raw = git_run_(
      "git -C " + qroot + " for-each-ref --sort=-committerdate --format=" +
      shell_quote(branch_format) + " refs/heads refs/remotes refs/tags" +
      devnull_err(is_remote()));
  auto branches = core::parse_git_branches(raw);
  std::vector<Picker::Item> items;
  items.push_back({"＋ 新建分支…", "从当前 HEAD 创建并切换", [this] {
    prompt_.open("新分支名", "", [this](const std::string& name) {
      if (name.empty() || !git_run_) return;
      if (const std::string problem = core::git_branch_name_problem(name); !problem.empty()) {
        notify(problem);
        return;
      }
      const std::string out = git_run_("git -C " + shell_quote(root_dir_) + " checkout -b " +
                                       shell_quote(name) + " 2>&1");
      notify(out.empty() ? "已创建并切换到分支 " + name : git_last_msg(out));
      scm_refresh();
      sidebar_.reload();
      lsp_dirty_ = true;
    });
  }});

  if (branches.empty()) {
    // 兼容旧测试里只 mock `git branch --format=...` 的用例
    const std::string fallback = git_run_(
        "git -C " + qroot + " branch --format=" + shell_quote("%(refname:short)"));
    size_t pos = 0;
    while (pos < fallback.size()) {
      size_t eol = fallback.find('\n', pos);
      if (eol == std::string::npos) eol = fallback.size();
      std::string name = fallback.substr(pos, eol - pos);
      pos = eol + 1;
      if (name.empty() || name == "*") continue;
      if (name.rfind("* ", 0) == 0) name.erase(0, 2);
      if (!name.empty()) items.push_back({name, "", [this, name] { checkout_branch(name); }});
    }
    picker_.open("分支与标签", std::move(items));
    return;
  }

  for (const core::GitBranch& b : branches) {
    std::string prefix = b.current ? "✓ " : (b.tag ? "🏷 " : (b.remote ? "☁ " : "⎇ "));
    std::string detail = b.track.empty() ? b.rel_date : (b.track + " · " + b.rel_date);
    if (!b.subject.empty()) detail += " · " + sanitize_single_line(b.subject);
    items.push_back({prefix + b.name, detail, [this, b] { git_branch_menu(b); }});
  }
  picker_.open("分支与标签", std::move(items));
}

void Workspace::git_branch_menu(const core::GitBranch& b) {
  if (!git_run_) return;
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  const std::string qroot = shell_quote(root);
  std::vector<Picker::Item> acts;
  if (!b.current) {
    acts.push_back({"切换分支 (Checkout)", b.name, [this, b] { checkout_branch(b.name); }});
    acts.push_back({"合并到当前分支 (Merge)", "git merge " + b.name, [this, qroot, b] {
      const std::string cmd = "git -C " + qroot + " merge " + shell_quote(b.name) + " 2>&1";
      const std::string out = git_run_(cmd);
      notify("Merge: " + git_last_msg(out));
      scm_refresh();
      refresh_git_log();
    }});
    acts.push_back({"把当前分支变基到此分支 (Rebase)", "git rebase " + b.name, [this, qroot, b] {
      const std::string out =
          git_run_("git -C " + qroot + " rebase --autostash " + shell_quote(b.name) + " 2>&1");
      notify("Rebase: " + git_last_msg(out));
      scm_refresh();
      refresh_git_log();
    }});
    acts.push_back({"交互式变基到 " + b.name + " 之上…", "Rebased 风格编辑器",
                    [this, b] { open_interactive_rebase(b.name); }});
  }
  acts.push_back({"从此分支新建分支…", "checkout -b", [this, qroot, b] {
    prompt_.open("新分支名", "", [this, qroot, b](const std::string& nb) {
      if (nb.empty() || !git_run_) return;
      if (const std::string problem = core::git_branch_name_problem(nb); !problem.empty()) {
        notify(problem);
        return;
      }
      const std::string out = git_run_("git -C " + qroot + " checkout -b " + shell_quote(nb) +
                                       " " + shell_quote(b.name) + " 2>&1");
      notify(git_last_msg(out));
      scm_refresh();
      refresh_git_log();
    });
  }});
  if (!b.remote && !b.tag) {
    acts.push_back({"重命名分支…", b.name, [this, qroot, b] {
      prompt_.open("新分支名", b.name, [this, qroot, b](const std::string& nb) {
        if (nb.empty() || nb == b.name || !git_run_) return;
        if (const std::string problem = core::git_branch_name_problem(nb); !problem.empty()) {
          notify(problem);
          return;
        }
        const std::string out = git_run_("git -C " + qroot + " branch -m " + shell_quote(b.name) +
                                         " " + shell_quote(nb) + " 2>&1");
        notify(git_last_msg(out));
        scm_refresh();
        refresh_git_log();
      });
    }});
    acts.push_back({"推送到远程 (-u)", "git push -u origin " + b.name, [this, qroot, b] {
      const std::string out =
          git_run_("git -C " + qroot + " push -u origin " + shell_quote(b.name) + " 2>&1");
      notify("Push: " + git_last_msg(out));
      scm_refresh();
      refresh_git_log();
    }});
    acts.push_back({"强制推送 (--force-with-lease)", "谨慎操作", [this, qroot, b] {
      std::vector<Picker::Item> confirm;
      confirm.push_back({"确认强制推送 " + b.name + " (--force-with-lease)", "将改写远端分支历史",
                         [this, qroot, b] {
                           const std::string out = git_run_(
                               "git -C " + qroot + " push --force-with-lease origin " +
                               shell_quote(b.name) + " 2>&1");
                           notify("Force Push: " + git_last_msg(out));
                           scm_refresh();
                         }});
      confirm.push_back({"取消", "", {}});
      picker_.open("强制推送确认", std::move(confirm));
    }});
    if (!b.current) {
      acts.push_back({"删除本地分支…", "git branch -D " + b.name, [this, qroot, b] {
        std::vector<Picker::Item> confirm;
        confirm.push_back({"确认删除分支 " + b.name, "git branch -D", [this, qroot, b] {
          const std::string out =
              git_run_("git -C " + qroot + " branch -D " + shell_quote(b.name) + " 2>&1");
          notify(git_last_msg(out));
          scm_refresh();
          refresh_git_log();
        }});
        confirm.push_back({"取消", "", {}});
        picker_.open("删除分支确认", std::move(confirm));
      }});
    }
  }
  picker_.open("分支操作：" + b.name, std::move(acts));
}

void Workspace::git_commit_menu(double x, double y, const core::GitCommit& c) {
  if (!git_run_) return;
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  const std::string qroot = shell_quote(root);
  std::vector<ContextMenu::Item> items;
  const std::string commit_label = c.short_hash + " · " + sanitize_single_line(c.subject);
  items.push_back({"设为对比基准 (" + c.short_hash + ")", [this, hash = c.hash, commit_label] {
                     git_compare_base_ref_ = hash;
                     git_compare_base_label_ = commit_label;
                     notify("对比基准: " + commit_label);
                   }});
  if (!git_compare_base_ref_.empty()) {
    std::string base_short = git_compare_base_label_;
    const size_t dot = base_short.find(" · ");
    if (dot != std::string::npos) base_short.resize(dot);
    items.push_back({"与基准 " + base_short + " 对比", [this, hash = c.hash, commit_label] {
                       git_compare_target_ref_ = hash;
                       git_compare_target_label_ = commit_label;
                       run_git_compare();
                     }});
  }
  items.push_back({"选择基准/目标版本对比…", [this] { show_git_compare_picker(0); }});
  items.push_back({"", nullptr, true});
  items.push_back({"切换到此提交 (Checkout)", [this, qroot, c] {
    const std::string out =
        git_run_("git -C " + qroot + " checkout " + shell_quote(c.hash) + " 2>&1");
    notify("Checkout: " + git_last_msg(out));
    scm_refresh();
    refresh_git_log();
  }});
  items.push_back({"从此创建新分支…", [this, qroot, c] {
    prompt_.open("新分支名", "", [this, qroot, c](const std::string& b) {
      if (b.empty() || !git_run_) return;
      if (const std::string problem = core::git_branch_name_problem(b); !problem.empty()) {
        notify(problem);
        return;
      }
      const std::string out = git_run_("git -C " + qroot + " checkout -b " + shell_quote(b) +
                                       " " + shell_quote(c.hash) + " 2>&1");
      notify(git_last_msg(out));
      scm_refresh();
      refresh_git_log();
    });
  }});
  items.push_back({"", nullptr, true});
  items.push_back({"Cherry-pick 到当前分支", [this, qroot, c] {
    const std::string out =
        git_run_("git -C " + qroot + " cherry-pick " + shell_quote(c.hash) + " 2>&1");
    notify("Cherry-pick: " + git_last_msg(out));
    scm_refresh();
    refresh_git_log();
  }});
  items.push_back({"Revert 此提交", [this, qroot, c] {
    const std::string out =
        git_run_("git -C " + qroot + " revert --no-edit " + shell_quote(c.hash) + " 2>&1");
    notify("Revert: " + git_last_msg(out));
    scm_refresh();
    refresh_git_log();
  }});
  items.push_back({"交互式变基到此提交之上…", [this, c] {
    open_interactive_rebase(c.parents.empty() ? c.hash : c.parents[0]);
  }});
  items.push_back({"", nullptr, true});
  items.push_back({"Reset --soft 到此处", [this, qroot, c] {
    const std::string out =
        git_run_("git -C " + qroot + " reset --soft " + shell_quote(c.hash) + " 2>&1");
    notify("Reset soft: " + git_last_msg(out));
    scm_refresh();
    refresh_git_log();
  }});
  items.push_back({"Reset --mixed 到此处", [this, qroot, c] {
    const std::string out =
        git_run_("git -C " + qroot + " reset --mixed " + shell_quote(c.hash) + " 2>&1");
    notify("Reset mixed: " + git_last_msg(out));
    scm_refresh();
    refresh_git_log();
  }});
  items.push_back({"Reset --hard 到此处…", [this, qroot, c] {
    std::vector<Picker::Item> confirm;
    confirm.push_back({"确认硬重置到 " + c.short_hash + " (丢弃工作区改动)", "不可恢复",
                       [this, qroot, c] {
                         const std::string out = git_run_(
                             "git -C " + qroot + " reset --hard " + shell_quote(c.hash) + " 2>&1");
                         notify("Reset hard: " + git_last_msg(out));
                         scm_refresh();
                         refresh_git_log();
                       }});
    confirm.push_back({"取消", "", {}});
    picker_.open("硬重置确认", std::move(confirm));
  }});
  items.push_back({"", nullptr, true});
  items.push_back({"复制完整 SHA", [this, c] {
    if (clipboard_) clipboard_->set(c.hash);
    notify("已复制 " + c.hash);
  }});
  ctx_.open(x, y, std::move(items));
}

void Workspace::show_git_compare_picker(int slot) {
  if (!git_run_ || root_dir_.empty()) {
    notify("这里没有 git 仓库");
    return;
  }
  const std::string qroot = shell_quote(root_dir_);
  const std::string err_null = devnull_err(is_remote());
  auto choose = [this, slot](std::string ref, std::string label) {
    if (slot == 0) {
      git_compare_base_ref_ = std::move(ref);
      git_compare_base_label_ = std::move(label);
      show_git_compare_picker(1);
    } else {
      git_compare_target_ref_ = std::move(ref);
      git_compare_target_label_ = std::move(label);
      run_git_compare();
    }
  };
  std::vector<Picker::Item> items;
  std::string head = git_run_("git -C " + qroot + " rev-parse --short HEAD" + err_null);
  while (!head.empty() && (head.back() == '\n' || head.back() == '\r' || head.back() == ' '))
    head.pop_back();
  if (!head.empty()) {
    const std::string label = "HEAD (" + head + ")";
    items.push_back({label, "当前检出版本", [choose, label] { choose("HEAD", label); }});
  }
  const std::string branch_format =
      "%(HEAD)\x1f%(refname:short)\x1f%(refname)\x1f%(upstream:short)\x1f"
      "%(upstream:track)\x1f%(committerdate:relative)\x1f%(subject)";
  const std::string raw = git_run_(
      "git -C " + qroot + " for-each-ref --sort=-committerdate --format=" +
      shell_quote(branch_format) + " refs/heads refs/remotes refs/tags" + err_null);
  const auto branches = core::parse_git_branches(raw);
  for (const core::GitBranch& b : branches) {
    const std::string kind = b.tag ? "标签" : (b.remote ? "远程分支" : "分支");
    const std::string label = std::string(b.tag ? "标签 " : (b.remote ? "远程 " : "分支 ")) + b.name;
    std::string detail = kind;
    if (!b.rel_date.empty()) detail += " · " + b.rel_date;
    if (!b.subject.empty()) detail += " · " + sanitize_single_line(b.subject);
    const std::string ref = b.full_ref.empty() ? b.name : b.full_ref;
    items.push_back({label, detail, [choose, ref, label] { choose(ref, label); }});
  }
  const GitLogView* gl = nullptr;
  if (Tab* t = active(); t && t->git_log()) {
    gl = t->git_log();
  } else {
    for (const Tab& tab : tabs_) {
      if (tab.git_log()) {
        gl = tab.git_log();
        break;
      }
    }
  }
  if (gl) {
    for (const core::GitCommit& c : gl->commits()) {
      const std::string label = c.short_hash + " · " + sanitize_single_line(c.subject);
      std::string detail = "提交";
      if (!c.rel_date.empty()) detail += " · " + c.rel_date;
      if (!c.author.empty()) detail += " · " + c.author;
      items.push_back({label, detail, [choose, hash = c.hash, label] { choose(hash, label); }});
    }
  }
  if (items.empty()) {
    notify("没有可选的版本");
    return;
  }
  picker_.open(slot == 0 ? "选择对比基准版本" : "选择对比目标版本", std::move(items));
}

void Workspace::run_git_compare() {
  if (!git_run_ || git_compare_base_ref_.empty() || git_compare_target_ref_.empty()) return;
  GitLogView* gl = nullptr;
  for (Tab& tab : tabs_) {
    if (GitLogView* v = tab.git_log()) {
      gl = v;
      break;
    }
  }
  if (!gl) {
    open_git_log();
    for (Tab& tab : tabs_) {
      if (GitLogView* v = tab.git_log()) {
        gl = v;
        break;
      }
    }
  }
  if (!gl) return;
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  const std::string qroot = shell_quote(root);
  const std::string err_null = devnull_err(is_remote());
  const std::string base = shell_quote(git_compare_base_ref_);
  const std::string target = shell_quote(git_compare_target_ref_);
  const std::string num = git_run_(
      "git -C " + qroot + " diff --numstat --no-renames " + base + " " + target + err_null);
  const std::string ns = git_run_(
      "git -C " + qroot + " diff --name-status --no-renames " + base + " " + target + err_null);
  auto files = core::parse_git_commit_files(num + "\n@@NAMESTATUS@@\n" + ns);
  const size_t count = files.size();
  gl->set_compare(git_compare_base_ref_, git_compare_base_label_, git_compare_target_ref_,
                  git_compare_target_label_, std::move(files));
  notify("对比 " + git_compare_base_label_ + " ↔ " + git_compare_target_label_ + "：" +
         std::to_string(count) + " 个文件");
  for (Tab& tab : tabs_) {
    if (tab.git_log() == gl) {
      active_ = static_cast<int>(&tab - tabs_.data());
      focus_right_ = false;
      break;
    }
  }
  layout_views();
}

void Workspace::open_commit_compare(const core::GitCommit& c) {
  if (!git_run_ || c.hash.empty()) return;
  GitLogView* gl = nullptr;
  for (Tab& tab : tabs_) {
    if (GitLogView* v = tab.git_log()) {
      gl = v;
      break;
    }
  }
  if (!gl) return;
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  const std::string qroot = shell_quote(root);
  const std::string err_null = devnull_err(is_remote());
  const std::string target = shell_quote(c.hash);
  std::string base_ref;
  std::string base_label;
  std::string num;
  std::string ns;
  if (c.parents.empty()) {
    base_label = "空树";
    num = git_run_("git -C " + qroot + " show --numstat --format= " + target + err_null);
    ns = git_run_("git -C " + qroot + " show --name-status --format= " + target + err_null);
  } else {
    base_ref = c.parents.front();
    base_label = base_ref.substr(0, 7) + " (父提交)";
    const std::string base = shell_quote(base_ref);
    num = git_run_("git -C " + qroot + " diff --numstat --no-renames " + base + " " + target +
                   err_null);
    ns = git_run_("git -C " + qroot + " diff --name-status --no-renames " + base + " " + target +
                  err_null);
  }
  auto files = core::parse_git_commit_files(num + "\n@@NAMESTATUS@@\n" + ns);
  const size_t count = files.size();
  const std::string target_label = c.short_hash + " · " + sanitize_single_line(c.subject);
  gl->set_compare(base_ref, base_label, c.hash, target_label, std::move(files));
  notify("提交对比: " + target_label + "：" + std::to_string(count) + " 个文件");
  for (Tab& tab : tabs_) {
    if (tab.git_log() == gl) {
      active_ = static_cast<int>(&tab - tabs_.data());
      focus_right_ = false;
      break;
    }
  }
  layout_views();
}

void Workspace::open_git_compare_file(const std::string& base_ref, const std::string& target_ref,
                                      const core::GitCommitFile& f) {
  if (!git_run_) return;
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  const std::string qroot = shell_quote(root);
  const std::string err_null = devnull_err(is_remote());
  std::string before;
  std::string after;
  if (f.status != 'A') {
    const std::string& old_p = f.old_path.empty() ? f.path : f.old_path;
    if (!git_show_version(git_run_, qroot, base_ref + ":./" + old_p, err_null, before)) {
      notify("读取版本内容失败：" + old_p);
      return;
    }
  }
  if (f.status != 'D') {
    if (!git_show_version(git_run_, qroot, target_ref + ":./" + f.path, err_null, after)) {
      notify("读取版本内容失败：" + f.path);
      return;
    }
  }
  const core::Lang lang = core::lang_of(f.path);
  const std::string old_full =
      f.status == 'A' ? std::string()
                      : ws_join(root, f.old_path.empty() ? f.path : f.old_path);
  const std::string new_full = f.status == 'D' ? std::string() : ws_join(root, f.path);
  const std::string title = git_compare_base_label_ + " ↔ " + git_compare_target_label_ +
                            "  ·  " + ws_filename(f.path);
  open_diff_tab("compare:" + base_ref + ":" + target_ref + ":" + f.path, title, before, after,
                lang, lang, old_full, new_full);
}

void Workspace::show_stash_manager() {
  if (!git_run_ || root_dir_.empty()) {
    notify("这里没有 git 仓库");
    return;
  }
  const std::string qroot = shell_quote(root_dir_);
  const std::string raw = git_run_(
      "git -C " + qroot + " stash list --format=" + shell_quote("%gd%x1f%cr%x1f%gs") +
      devnull_err(is_remote()));
  const auto stashes = core::parse_git_stashes(raw);
  std::vector<Picker::Item> items;
  items.push_back({"＋ 储藏当前改动 (git stash push)…", "输入说明文字（可选）", [this, qroot] {
    prompt_.open("Stash 说明", "", [this, qroot](const std::string& msg) {
      if (!git_run_) return;
      std::string cmd = "git -C " + qroot + " stash push";
      if (!msg.empty()) cmd += " -m " + shell_quote(msg);
      const std::string out = git_run_(cmd + " 2>&1");
      notify("Stash: " + git_last_msg(out));
      scm_refresh();
      refresh_git_marks();
    });
  }});
  items.push_back({"＋ 储藏含未跟踪文件 (git stash push -u)…", "包括 ?? 新文件", [this, qroot] {
    prompt_.open("Stash 说明（含未跟踪）", "", [this, qroot](const std::string& msg) {
      if (!git_run_) return;
      std::string cmd = "git -C " + qroot + " stash push -u";
      if (!msg.empty()) cmd += " -m " + shell_quote(msg);
      const std::string out = git_run_(cmd + " 2>&1");
      notify("Stash: " + git_last_msg(out));
      scm_refresh();
      refresh_git_marks();
    });
  }});
  for (const core::GitStash& s : stashes) {
    items.push_back({s.ref + " · " + s.message, s.branch + " · " + s.rel_date,
                     [this, qroot, s] {
                       std::vector<Picker::Item> acts;
                       acts.push_back({"应用并保留 (Apply)", s.ref, [this, qroot, s] {
                         const std::string cmd = "git -C " + qroot + " stash apply " +
                                                 shell_quote(s.ref) + " 2>&1";
                         const std::string out = git_run_(cmd);
                         notify("Apply: " + git_last_msg(out));
                         scm_refresh();
                         refresh_git_marks();
                       }});
                       acts.push_back({"弹出并删除 (Pop)", s.ref, [this, qroot, s] {
                         const std::string cmd = "git -C " + qroot + " stash pop " +
                                                 shell_quote(s.ref) + " 2>&1";
                         const std::string out = git_run_(cmd);
                         notify("Pop: " + git_last_msg(out));
                         scm_refresh();
                         refresh_git_marks();
                       }});
                       acts.push_back({"删除 (Drop)…", s.ref, [this, qroot, s] {
                         const std::string cmd = "git -C " + qroot + " stash drop " +
                                                 shell_quote(s.ref) + " 2>&1";
                         const std::string out = git_run_(cmd);
                         notify("Drop: " + git_last_msg(out));
                       }});
                       picker_.open("Stash 操作：" + s.ref, std::move(acts));
                     }});
  }
  picker_.open("Stash 储藏管理", std::move(items));
}

void Workspace::open_interactive_rebase(const std::string& onto_ref) {
  if (!git_run_ || onto_ref.empty()) return;
  const std::string root = root_dir_.empty() ? "." : root_dir_;
  const std::string qroot = shell_quote(root);
  const std::string err_null = devnull_err(is_remote());
  std::string branch =
      git_run_("git -C " + qroot + " rev-parse --abbrev-ref HEAD" + err_null);
  while (!branch.empty() && (branch.back() == '\n' || branch.back() == '\r')) branch.pop_back();
  const std::string raw = git_run_(
      "git -C " + qroot + " log --reverse --format=%H%x1f%h%x1f%an%x1f%s%x1e " +
      shell_quote(onto_ref + "..HEAD") + err_null);
  std::vector<RebaseView::Entry> entries;
  size_t pos = 0;
  while (pos < raw.size()) {
    size_t end = raw.find('\x1e', pos);
    if (end == std::string::npos) end = raw.size();
    std::string_view rec(raw.data() + pos, end - pos);
    pos = end + 1;
    while (!rec.empty() && (rec.front() == '\n' || rec.front() == '\r')) rec.remove_prefix(1);
    if (rec.empty()) continue;
    auto next_f = [&](size_t& p) -> std::string {
      size_t sep = rec.find('\x1f', p);
      std::string out(rec.substr(p, sep == std::string_view::npos ? rec.size() - p : sep - p));
      p = sep == std::string_view::npos ? rec.size() : sep + 1;
      return out;
    };
    size_t fp = 0;
    RebaseView::Entry e;
    e.hash = next_f(fp);
    e.short_hash = next_f(fp);
    e.author = next_f(fp);
    e.subject = next_f(fp);
    if (!e.hash.empty()) entries.push_back(std::move(e));
  }
  if (entries.empty()) {
    notify("没有可交互变基的提交");
    return;
  }

  Tab t;
  t.doc = std::make_unique<core::Document>(core::Document::blank());
  t.view = std::make_unique<EditorView>(*t.doc, *theme_);
  t.view->set_metrics(adv_, adv_wide_, lh_, asc_);
  t.view->set_status_visible(false);
  t.content = make_rebase_tab_content();
  RebaseView* rb = t.rebase();
  rb->set_metrics(adv_, adv_wide_, lh_, asc_);
  rb->open(onto_ref, branch, std::move(entries));
  rb->set_callbacks(RebaseView::Callbacks{
      [this, qroot](const std::string& onto, const std::vector<RebaseView::Entry>& todo,
                    bool auto_stash) {
        std::string script;
        for (const auto& e : todo) {
          script += RebaseView::action_name(e.action);
          script += " " + e.hash + " " + e.subject + "\n";
        }
        const std::string tmp_dir = is_remote() ? "/tmp" : core::cache_dir() + "/tmp";
        if (!is_remote()) ensure_dir(to_path(tmp_dir));
        const std::string todo_file = tmp_dir + "/quanta-rebase-todo";
        if (!ws_write_file(todo_file, script)) {
          notify("写入 rebase todo 失败");
          return;
        }
        const std::string seq_ed = "cp " + shell_quote(todo_file);
        std::string cmd = "git -C " + qroot + " -c core.editor=true -c sequence.editor=" +
                          shell_quote(seq_ed) + " rebase -i";
        if (auto_stash) cmd += " --autostash";
        cmd += " " + shell_quote(onto) + " 2>&1";
        const std::string out = git_run_(cmd);
        vfs_ref().remove_file(todo_file);
        notify("交互变基: " + git_last_msg(out));
        for (size_t i = 0; i < tabs_.size(); ++i) {
          if (tabs_[i].is_rebase()) {
            close_tabs({static_cast<int>(i)});
            break;
          }
        }
        scm_refresh();
        refresh_git_marks();
        refresh_git_log();
      },
      [this] {
        for (size_t i = 0; i < tabs_.size(); ++i) {
          if (tabs_[i].is_rebase()) {
            close_tabs({static_cast<int>(i)});
            break;
          }
        }
      }});
  tabs_.push_back(std::move(t));
  active_ = static_cast<int>(tabs_.size()) - 1;
  layout_views();
}

void Workspace::toggle_git_blame() {
  Tab* t = active();
  if (!t || t->is_virtual() || !t->view) return;
  const bool next = !t->view->blame_visible();
  t->view->set_blame_visible(next);
  if (next) refresh_active_blame();
}

void Workspace::refresh_active_blame() {
  Tab* t = active();
  if (!t || t->is_virtual() || !t->view || !t->view->blame_visible() || !git_run_ ||
      t->doc->path().empty()) {
    return;
  }
  const std::string full = ws_abs(t->doc->path());
  const std::string root = root_for(full);
  const std::string rel = git_rel_path(vfs_ref(), root, full);
  const std::string out = git_run_("git -C " + shell_quote(root) + " blame --line-porcelain -- " +
                                   shell_quote(rel) + devnull_err(is_remote()));
  t->view->set_blame_lines(core::parse_git_blame_porcelain(out));
}

}  // namespace ui
