#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace core {

struct GitStatusFile {
  std::string path;
  std::string old_path;
  char x = ' ';  // 暂存区状态
  char y = ' ';  // 工作区状态

  bool conflicted() const {
    return x == 'U' || y == 'U' || (x == 'A' && y == 'A') || (x == 'D' && y == 'D');
  }
  bool untracked() const { return x == '?' && y == '?'; }
  bool staged() const { return !conflicted() && x != ' ' && x != '?'; }
  bool unstaged() const { return !conflicted() && !untracked() && y != ' '; }
  bool operator==(const GitStatusFile&) const = default;
};

struct GitStatus {
  std::string branch;
  std::string upstream;
  int ahead = 0;
  int behind = 0;
  bool detached = false;
  std::vector<GitStatusFile> files;
  int staged_count = 0;
  int unstaged_count = 0;
  int untracked_count = 0;
  int conflicted_count = 0;
  bool operator==(const GitStatus&) const = default;
};

struct GitRef {
  std::string name;
  enum class Kind { Head, Local, Remote, Tag } kind = Kind::Local;
};

struct GitLaneEdge {
  int from_lane = 0;
  int to_lane = 0;
  int color_idx = 0;
};

struct GitCommit {
  std::string hash;
  std::string short_hash;
  std::vector<std::string> parents;
  std::vector<GitRef> refs;
  std::string author;
  std::string email;
  std::string date_iso;
  std::string rel_date;
  std::string subject;
  std::string body;

  // DAG 泳道布局：每行独立保存上半截与下半截连线，虚拟滚动任意偏移都能直接画对。
  int lane = 0;
  int color_idx = 0;
  bool is_head = false;
  bool is_merge = false;
  std::vector<GitLaneEdge> in_edges;
  std::vector<GitLaneEdge> out_edges;
};

struct GitCommitFile {
  char status = 'M';
  std::string old_path;
  std::string path;
  int added = 0;
  int removed = 0;
};

struct GitBranch {
  std::string name;
  std::string full_ref;
  std::string upstream;
  std::string track;
  std::string rel_date;
  std::string subject;
  bool current = false;
  bool remote = false;
  bool tag = false;
};

struct GitStash {
  std::string ref;      // stash@{0}
  std::string branch;   // On main / WIP on main
  std::string message;
  std::string rel_date;
};

struct GitBlameLine {
  std::string hash;
  std::string short_hash;
  std::string author;
  std::string date;     // YYYY-MM-DD
  std::string summary;
};

struct GitDiffHunk {
  int old_start = 0;
  int old_count = 0;
  int new_start = 0;
  int new_count = 0;
  std::string header;
  std::vector<std::string> lines;  // 含 '+', '-', ' ', '\' 行
};

GitStatus parse_git_status(std::string_view porcelain_v1_b);

/// 解析带 \x1f/\x1e 分隔的 git log 输出：
/// --format=%H%x1f%h%x1f%P%x1f%D%x1f%an%x1f%ae%x1f%ad%x1f%ar%x1f%s%x1f%b%x1e
std::vector<GitCommit> parse_git_log(std::string_view raw);

/// 为有序提交序列计算 Rebased/JetBrains 风格的 DAG 泳道拓扑。
void compute_git_graph(std::vector<GitCommit>& commits);

/// 解析组合输出（先 --numstat，后接 @@NAMESTATUS@@ 与 --name-status）。
std::vector<GitCommitFile> parse_git_commit_files(std::string_view raw);

/// 解析 git for-each-ref 分支/标签列表（\x1f 分隔 HEAD/short/ref/upstream/track/date/subject）
std::vector<GitBranch> parse_git_branches(std::string_view raw);

/// 从 `.git` 文件内容（`gitdir: <路径>`，linked worktree / --separate-git-dir 时出现）
/// 取出 gitdir 路径；不是这种文件返回空串。返回值可能是相对路径（相对 worktree 根）。
std::string parse_gitdir_file(std::string_view content);

/// 照 `git check-ref-format --branch` 的规则本地校验分支名；
/// 空串表示可用，否则是给用户看的原因。
std::string git_branch_name_problem(std::string_view name);

/// 解析 git stash list --format=%gd%x1f%cr%x1f%gs
std::vector<GitStash> parse_git_stashes(std::string_view raw);

/// 解析 git blame --line-porcelain 输出为按行索引的元数据数组。
std::vector<GitBlameLine> parse_git_blame_porcelain(std::string_view raw);

/// 从 git diff 输出提取文件头与每个 Hunk，并支持生成单个 Hunk 的最小可应用补丁。
std::vector<GitDiffHunk> parse_unified_diff_hunks(std::string_view diff_text,
                                                  std::string* file_header_out = nullptr);
std::string build_single_hunk_patch(std::string_view file_header, const GitDiffHunk& hunk);

}  // namespace core
