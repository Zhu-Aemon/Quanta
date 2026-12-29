#include "core/git_model.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <map>
#include <unordered_map>

namespace core {
namespace {

std::string_view trim_sv(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r'))
    s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
    s.remove_suffix(1);
  return s;
}

std::vector<std::string_view> split_sv(std::string_view s, char delim) {
  std::vector<std::string_view> out;
  size_t pos = 0;
  while (pos <= s.size()) {
    size_t next = s.find(delim, pos);
    if (next == std::string_view::npos) {
      out.push_back(s.substr(pos));
      break;
    }
    out.push_back(s.substr(pos, next - pos));
    pos = next + 1;
  }
  return out;
}

std::vector<GitRef> parse_decorations(std::string_view dec, bool& is_head_out) {
  std::vector<GitRef> refs;
  is_head_out = false;
  if (dec.empty()) return refs;
  // git 的装饰分隔符是 ", "（分支名不允许空格，逗号本身却合法），按单字节 ',' 切会把
  // refs/heads/a,b 这类分支切碎。
  for (size_t pos = 0; pos <= dec.size();) {
    const size_t next = dec.find(", ", pos);
    std::string_view part =
        trim_sv(next == std::string_view::npos ? dec.substr(pos) : dec.substr(pos, next - pos));
    pos = next == std::string_view::npos ? dec.size() + 1 : next + 2;
    if (part.empty()) continue;
    if (part == "HEAD") {
      is_head_out = true;
      refs.push_back({"HEAD", GitRef::Kind::Head});
      continue;
    }
    // `--decorate=full` 给的是完整 ref（HEAD -> refs/heads/main、tag: refs/tags/v1、
    // refs/remotes/origin/main），前缀直接说明身份，不用靠“首段像不像远端名”猜。
    if (part.rfind("HEAD -> ", 0) == 0) {
      is_head_out = true;
      std::string_view t = trim_sv(part.substr(8));
      if (t.rfind("refs/heads/", 0) == 0) t.remove_prefix(11);
      refs.push_back({std::string(t), GitRef::Kind::Head});
      continue;
    }
    if (part.rfind("tag: ", 0) == 0) {
      std::string_view t = trim_sv(part.substr(5));
      if (t.rfind("refs/tags/", 0) == 0) t.remove_prefix(10);
      refs.push_back({std::string(t), GitRef::Kind::Tag});
      continue;
    }
    if (part.rfind("refs/heads/", 0) == 0) {
      refs.push_back({std::string(part.substr(11)), GitRef::Kind::Local});
      continue;
    }
    if (part.rfind("refs/remotes/", 0) == 0) {
      const std::string_view name = part.substr(13);
      // origin/HEAD 是指向远端默认分支的符号引用，不单独挂胶囊。
      if (name.size() >= 5 && name.compare(name.size() - 5, 5, "/HEAD") == 0) continue;
      refs.push_back({std::string(name), GitRef::Kind::Remote});
      continue;
    }
    if (part.rfind("refs/tags/", 0) == 0) {
      refs.push_back({std::string(part.substr(10)), GitRef::Kind::Tag});
      continue;
    }
    // 旧格式短名兜底（未带 --decorate=full）：只有 origin/ 能确认是远端；
    // 猜首段会错判 feature/x 这类本地分支。完整 ref 的未知命名空间（refs/stash 等）
    // 在 --all 下也会出现，剥掉 refs/ 前缀再当胶囊文字。
    std::string_view name = part;
    if (name.rfind("refs/", 0) == 0) name.remove_prefix(5);
    const bool remote = name.rfind("origin/", 0) == 0;
    refs.push_back({std::string(name), remote ? GitRef::Kind::Remote : GitRef::Kind::Local});
  }
  return refs;
}

std::string unquote_git_path(std::string_view raw) {
  if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') {
    raw.remove_prefix(1);
    raw.remove_suffix(1);
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
      if (raw[i] == '\\' && i + 1 < raw.size()) {
        const char n = raw[++i];
        if (n >= '0' && n <= '7') {
          int val = n - '0';
          for (int k = 0; k < 2 && i + 1 < raw.size() && raw[i + 1] >= '0' && raw[i + 1] <= '7';
               ++k) {
            val = val * 8 + (raw[++i] - '0');
          }
          out.push_back(static_cast<char>(val));
        } else if (n == 'n') {
          out.push_back('\n');
        } else if (n == 't') {
          out.push_back('\t');
        } else {
          out.push_back(n);
        }
      } else {
        out.push_back(raw[i]);
      }
    }
    return out;
  }
  return std::string(raw);
}

bool is_porcelain_code(char c) {
  return c == ' ' || c == 'M' || c == 'T' || c == 'A' || c == 'D' || c == 'R' || c == 'C' ||
         c == 'U' || c == '?' || c == '!';
}

}  // namespace

std::string parse_gitdir_file(std::string_view content) {
  const size_t eol = content.find('\n');
  std::string line(content.substr(0, eol == std::string_view::npos ? content.size() : eol));
  while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
    line.pop_back();
  }
  const std::string prefix = "gitdir:";
  if (line.rfind(prefix, 0) != 0) return {};
  size_t i = prefix.size();
  while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
  return line.substr(i);
}

std::string git_branch_name_problem(std::string_view name) {
  // 照 git check-ref-format --branch 的规则在本地判，非法名不进 git 子进程。
  // 这里不做 trim：调用方随后把同一个串交给 git，口径必须一致（首尾空格由下面的字符检查拦下）。
  if (name.empty()) return "请输入分支名";
  if (name.front() == '-') return "分支名不能以 - 开头";
  if (name == "@") return "分支名不能是 @";
  if (name == "HEAD") return "分支名不能是 HEAD";
  if (name.back() == '/') return "分支名不能以 / 结尾";
  if (name.back() == '.') return "分支名不能以 . 结尾";
  if (name.find("..") != std::string_view::npos) return "分支名不能包含 ..";
  if (name.find("//") != std::string_view::npos) return "分支名不能包含连续的 /";
  if (name.find("@{") != std::string_view::npos) return "分支名不能包含 @{";
  for (char ch : name) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (c < 0x20 || c == 0x7f) return "分支名不能包含控制字符";
    if (c == ' ' || c == '~' || c == '^' || c == ':' || c == '?' || c == '*' || c == '[' ||
        c == '\\')
      return "分支名不能包含空格或 ~^:?*[\\ 等字符";
  }
  for (size_t pos = 0; pos <= name.size();) {
    size_t slash = name.find('/', pos);
    if (slash == std::string_view::npos) slash = name.size();
    const std::string_view seg = name.substr(pos, slash - pos);
    if (seg.empty()) return "分支名不能包含空的路径段";
    if (seg.front() == '.') return "分支名每一段不能以 . 开头";
    if (seg.size() >= 5 && seg.compare(seg.size() - 5, 5, ".lock") == 0)
      return "分支名每一段不能以 .lock 结尾";
    pos = slash + 1;
  }
  return {};
}

GitStatus parse_git_status(std::string_view raw) {
  GitStatus st;
  size_t i = 0;
  while (i < raw.size()) {
    size_t j = raw.find('\n', i);
    if (j == std::string_view::npos) j = raw.size();
    std::string_view line = raw.substr(i, j - i);
    i = j + 1;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line.size() >= 3 && line[0] == '#' && line[1] == '#') {
      std::string_view hdr = trim_sv(line.substr(3));
      if (hdr.rfind("HEAD (no branch)", 0) == 0) {
        st.branch = "HEAD (detached)";
        st.detached = true;
        continue;
      }
      if (hdr.rfind("No commits yet on ", 0) == 0) {
        st.branch = std::string(hdr.substr(18));
        continue;
      }
      if (hdr.rfind("Initial commit on ", 0) == 0) {
        st.branch = std::string(hdr.substr(18));
        continue;
      }
      const size_t br_end = hdr.find(" [");
      std::string_view refs_part = br_end == std::string_view::npos ? hdr : hdr.substr(0, br_end);
      const size_t dots = refs_part.find("...");
      if (dots == std::string_view::npos) {
        st.branch = std::string(refs_part);
      } else {
        st.branch = std::string(refs_part.substr(0, dots));
        st.upstream = std::string(refs_part.substr(dots + 3));
      }
      if (br_end != std::string_view::npos) {
        std::string_view track = hdr.substr(br_end + 2);
        const size_t rb = track.find(']');
        if (rb != std::string_view::npos) track = track.substr(0, rb);
        if (const size_t ah = track.find("ahead "); ah != std::string_view::npos) {
          std::sscanf(std::string(track.substr(ah + 6)).c_str(), "%d", &st.ahead);
        }
        if (const size_t bh = track.find("behind "); bh != std::string_view::npos) {
          std::sscanf(std::string(track.substr(bh + 7)).c_str(), "%d", &st.behind);
        }
      }
      continue;
    }
    if (line.size() < 4 || line[2] != ' ' || !is_porcelain_code(line[0]) ||
        !is_porcelain_code(line[1])) {
      continue;
    }
    GitStatusFile f;
    f.x = line[0];
    f.y = line[1];
    std::string_view rest = line.substr(3);
    const size_t arrow = rest.find(" -> ");
    if (arrow != std::string_view::npos) {
      f.old_path = unquote_git_path(rest.substr(0, arrow));
      f.path = unquote_git_path(rest.substr(arrow + 4));
    } else {
      f.path = unquote_git_path(rest);
    }
    if (f.conflicted())
      ++st.conflicted_count;
    else if (f.untracked())
      ++st.untracked_count;
    if (f.staged()) ++st.staged_count;
    if (f.unstaged()) ++st.unstaged_count;
    st.files.push_back(std::move(f));
  }
  return st;
}

std::vector<GitCommit> parse_git_log(std::string_view raw) {
  std::vector<GitCommit> out;
  size_t pos = 0;
  while (pos < raw.size()) {
    size_t rec_end = raw.find('\x1e', pos);
    if (rec_end == std::string_view::npos) rec_end = raw.size();
    std::string_view rec = raw.substr(pos, rec_end - pos);
    pos = rec_end + 1;
    while (!rec.empty() && (rec.front() == '\n' || rec.front() == '\r')) rec.remove_prefix(1);
    if (rec.empty()) continue;
    const auto fields = split_sv(rec, '\x1f');
    if (fields.size() < 9) continue;
    GitCommit c;
    c.hash = std::string(trim_sv(fields[0]));
    if (c.hash.empty()) continue;
    c.short_hash = std::string(trim_sv(fields[1]));
    for (std::string_view p : split_sv(trim_sv(fields[2]), ' ')) {
      if (!p.empty()) c.parents.emplace_back(p);
    }
    c.is_merge = c.parents.size() > 1;
    c.refs = parse_decorations(fields[3], c.is_head);
    c.author = std::string(fields[4]);
    c.email = std::string(fields[5]);
    c.date_iso = std::string(fields[6]);
    c.rel_date = std::string(fields[7]);
    c.subject = std::string(fields[8]);
    if (fields.size() >= 10) {
      std::string_view b = fields[9];
      while (!b.empty() && (b.back() == '\n' || b.back() == '\r')) b.remove_suffix(1);
      c.body = std::string(b);
    }
    out.push_back(std::move(c));
  }
  return out;
}

void compute_git_graph(std::vector<GitCommit>& commits) {
  struct Slot {
    std::string expected_hash;
    int color_idx = 0;
    bool active() const { return !expected_hash.empty(); }
  };
  std::vector<Slot> lanes;
  int next_color = 0;

  auto find_free_lane = [&]() -> int {
    for (size_t i = 0; i < lanes.size(); ++i) {
      if (!lanes[i].active()) return static_cast<int>(i);
    }
    lanes.push_back(Slot{});
    return static_cast<int>(lanes.size()) - 1;
  };
  auto trim_trailing_empty = [&]() {
    while (!lanes.empty() && !lanes.back().active()) lanes.pop_back();
  };

  for (GitCommit& c : commits) {
    c.in_edges.clear();
    c.out_edges.clear();

    // 找出所有把当前提交作为期待父提交的活跃泳道；首条直连作为本提交主泳道。
    std::vector<int> matched;
    for (size_t i = 0; i < lanes.size(); ++i) {
      if (lanes[i].expected_hash == c.hash) matched.push_back(static_cast<int>(i));
    }
    int my_lane = -1;
    int my_color = 0;
    if (!matched.empty()) {
      my_lane = matched.front();
      my_color = lanes[static_cast<size_t>(my_lane)].color_idx;
    } else {
      my_lane = find_free_lane();
      my_color = next_color++;
      lanes[static_cast<size_t>(my_lane)].color_idx = my_color;
    }
    c.lane = my_lane;
    c.color_idx = my_color;

    // 上半截连线：所有当前活跃泳道垂直进入（或分支收束进 my_lane）。
    for (size_t i = 0; i < lanes.size(); ++i) {
      if (!lanes[i].active()) continue;
      const int idx = static_cast<int>(i);
      if (lanes[i].expected_hash == c.hash) {
        c.in_edges.push_back(GitLaneEdge{idx, my_lane, lanes[i].color_idx});
        if (idx != my_lane) lanes[i].expected_hash.clear();
      } else {
        c.in_edges.push_back(GitLaneEdge{idx, idx, lanes[i].color_idx});
      }
    }

    // 更新本行出口期待：第一父提交尽量留在本泳道保持竖直，额外父提交连到已有或新开泳道。
    if (c.parents.empty()) {
      lanes[static_cast<size_t>(my_lane)].expected_hash.clear();
    } else {
      const std::string& p0 = c.parents[0];
      // 若已有别的泳道已经在等 p0，仍然让第一父提交尽量沿 my_lane 下行还是并过去？
      // 保留直柱到 p0 被已有泳道等走时的合流：如果已有其它泳道等 p0，让 my_lane 连过去并释放自己，
      // 这样分支从主干分叉点处视觉上优雅合拢！
      int existing_p0 = -1;
      for (size_t i = 0; i < lanes.size(); ++i) {
        if (static_cast<int>(i) != my_lane && lanes[i].expected_hash == p0) {
          existing_p0 = static_cast<int>(i);
          break;
        }
      }
      if (existing_p0 >= 0 && existing_p0 < my_lane) {
        lanes[static_cast<size_t>(my_lane)].expected_hash.clear();
        c.out_edges.push_back(GitLaneEdge{my_lane, existing_p0, my_color});
      } else {
        lanes[static_cast<size_t>(my_lane)].expected_hash = p0;
        lanes[static_cast<size_t>(my_lane)].color_idx = my_color;
        c.out_edges.push_back(GitLaneEdge{my_lane, my_lane, my_color});
      }

      for (size_t pi = 1; pi < c.parents.size(); ++pi) {
        const std::string& p = c.parents[pi];
        int target = -1;
        for (size_t i = 0; i < lanes.size(); ++i) {
          if (lanes[i].expected_hash == p) {
            target = static_cast<int>(i);
            break;
          }
        }
        int edge_color = 0;
        if (target >= 0) {
          edge_color = lanes[static_cast<size_t>(target)].color_idx;
        } else {
          target = find_free_lane();
          edge_color = next_color++;
          lanes[static_cast<size_t>(target)].expected_hash = p;
          lanes[static_cast<size_t>(target)].color_idx = edge_color;
        }
        c.out_edges.push_back(GitLaneEdge{my_lane, target, edge_color});
      }
    }

    // 其余未参与本行分叉/合流的活跃泳道在下半截继续垂直穿过。
    for (size_t i = 0; i < lanes.size(); ++i) {
      if (!lanes[i].active()) continue;
      const int idx = static_cast<int>(i);
      const bool already = std::any_of(c.out_edges.begin(), c.out_edges.end(),
                                       [idx](const GitLaneEdge& e) {
                                         return e.from_lane == idx || e.to_lane == idx;
                                       });
      if (!already) {
        c.out_edges.push_back(GitLaneEdge{idx, idx, lanes[i].color_idx});
      }
    }
    trim_trailing_empty();
  }
}

std::vector<GitCommitFile> parse_git_commit_files(std::string_view raw) {
  std::vector<GitCommitFile> out;
  const size_t sep = raw.find("@@NAMESTATUS@@");
  std::string_view num_part = sep == std::string_view::npos ? raw : raw.substr(0, sep);
  std::string_view ns_part =
      sep == std::string_view::npos ? std::string_view{} : raw.substr(sep + 14);

  struct Stat {
    int added = 0;
    int removed = 0;
  };
  std::unordered_map<std::string, Stat> stats;
  for (std::string_view line : split_sv(num_part, '\n')) {
    line = trim_sv(line);
    if (line.empty()) continue;
    const auto cols = split_sv(line, '\t');
    if (cols.size() < 3) continue;
    Stat s;
    if (cols[0] != "-") std::sscanf(std::string(cols[0]).c_str(), "%d", &s.added);
    if (cols[1] != "-") std::sscanf(std::string(cols[1]).c_str(), "%d", &s.removed);
    std::string p = unquote_git_path(cols.back());
    stats[p] = s;
  }

  for (std::string_view line : split_sv(ns_part, '\n')) {
    line = trim_sv(line);
    if (line.empty()) continue;
    const auto cols = split_sv(line, '\t');
    if (cols.size() < 2 || cols[0].empty()) continue;
    GitCommitFile f;
    f.status = cols[0][0];
    if ((f.status == 'R' || f.status == 'C') && cols.size() >= 3) {
      f.old_path = unquote_git_path(cols[1]);
      f.path = unquote_git_path(cols[2]);
    } else {
      f.path = unquote_git_path(cols[1]);
    }
    if (auto it = stats.find(f.path); it != stats.end()) {
      f.added = it->second.added;
      f.removed = it->second.removed;
    }
    out.push_back(std::move(f));
  }
  return out;
}

std::vector<GitBranch> parse_git_branches(std::string_view raw) {
  std::vector<GitBranch> out;
  for (std::string_view line : split_sv(raw, '\n')) {
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line.empty()) continue;
    const auto cols = split_sv(line, '\x1f');
    if (cols.size() < 3) continue;
    GitBranch b;
    b.current = trim_sv(cols[0]) == "*";
    b.name = std::string(cols[1]);
    b.full_ref = std::string(cols[2]);
    b.remote = b.full_ref.rfind("refs/remotes/", 0) == 0;
    b.tag = b.full_ref.rfind("refs/tags/", 0) == 0;
    if (b.remote && b.name.size() >= 5 && b.name.compare(b.name.size() - 5, 5, "/HEAD") == 0) {
      continue;
    }
    if (cols.size() >= 4) b.upstream = std::string(cols[3]);
    if (cols.size() >= 5) b.track = std::string(cols[4]);
    if (cols.size() >= 6) b.rel_date = std::string(cols[5]);
    if (cols.size() >= 7) b.subject = std::string(cols[6]);
    out.push_back(std::move(b));
  }
  return out;
}

std::vector<GitStash> parse_git_stashes(std::string_view raw) {
  std::vector<GitStash> out;
  for (std::string_view line : split_sv(raw, '\n')) {
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line.empty()) continue;
    const auto cols = split_sv(line, '\x1f');
    if (cols.size() < 3) continue;
    GitStash s;
    s.ref = std::string(cols[0]);
    s.rel_date = std::string(cols[1]);
    std::string_view msg = cols[2];
    if (const size_t colon = msg.find(": "); colon != std::string_view::npos) {
      std::string_view prefix = msg.substr(0, colon);
      if (prefix.rfind("WIP on ", 0) == 0)
        s.branch = std::string(prefix.substr(7));
      else if (prefix.rfind("On ", 0) == 0)
        s.branch = std::string(prefix.substr(3));
      s.message = std::string(msg.substr(colon + 2));
    } else {
      s.message = std::string(msg);
    }
    out.push_back(std::move(s));
  }
  return out;
}

std::vector<GitBlameLine> parse_git_blame_porcelain(std::string_view raw) {
  std::vector<GitBlameLine> out;
  struct Meta {
    std::string author;
    std::string date;
    std::string summary;
  };
  std::unordered_map<std::string, Meta> cache;

  std::string cur_hash;
  Meta cur_meta;
  int cur_line = 0;  // 1-based result line
  bool in_header = false;
  size_t pos = 0;
  while (pos < raw.size()) {
    size_t eol = raw.find('\n', pos);
    if (eol == std::string_view::npos) eol = raw.size();
    std::string_view line = raw.substr(pos, eol - pos);
    pos = eol + 1;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (!in_header) {
      if (line.size() < 42) continue;
      // 40 hex + space + orig_line + space + final_line
      bool hex = true;
      for (int k = 0; k < 40; ++k) {
        const char ch = line[static_cast<size_t>(k)];
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) {
          hex = false;
          break;
        }
      }
      if (!hex || line[40] != ' ') continue;
      cur_hash = std::string(line.substr(0, 40));
      int orig = 0;
      int fin = 0;
      if (std::sscanf(std::string(line.substr(41)).c_str(), "%d %d", &orig, &fin) < 2) continue;
      cur_line = fin;
      cur_meta = cache[cur_hash];
      in_header = true;
      continue;
    }
    if (!line.empty() && line.front() == '\t') {
      cache[cur_hash] = cur_meta;
      if (cur_line > 0) {
        if (static_cast<size_t>(cur_line) > out.size()) out.resize(static_cast<size_t>(cur_line));
        GitBlameLine& dst = out[static_cast<size_t>(cur_line - 1)];
        dst.hash = cur_hash;
        dst.short_hash = cur_hash.substr(0, 7);
        dst.author = cur_meta.author;
        dst.date = cur_meta.date;
        dst.summary = cur_meta.summary;
      }
      in_header = false;
      continue;
    }
    if (line.rfind("author ", 0) == 0) {
      cur_meta.author = std::string(line.substr(7));
    } else if (line.rfind("author-time ", 0) == 0) {
      long long ts = 0;
      std::sscanf(std::string(line.substr(12)).c_str(), "%lld", &ts);
      const std::time_t tt = static_cast<std::time_t>(ts);
      std::tm tm_buf{};
#ifdef _WIN32
      localtime_s(&tm_buf, &tt);
#else
      localtime_r(&tt, &tm_buf);
#endif
      char buf[16] = {0};
      std::strftime(buf, sizeof(buf), "%Y-%m-%d", &tm_buf);
      cur_meta.date = buf;
    } else if (line.rfind("summary ", 0) == 0) {
      cur_meta.summary = std::string(line.substr(8));
    }
  }
  return out;
}

std::vector<GitDiffHunk> parse_unified_diff_hunks(std::string_view diff_text,
                                                  std::string* file_header_out) {
  std::vector<GitDiffHunk> hunks;
  std::string header;
  bool seen_hunk = false;
  for (std::string_view line : split_sv(diff_text, '\n')) {
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line.rfind("@@ ", 0) == 0) {
      seen_hunk = true;
      GitDiffHunk h;
      h.header = std::string(line);
      int os = 0, oc = 1, ns = 0, nc = 1;
      const size_t minus = line.find('-');
      const size_t plus = line.find('+');
      if (minus != std::string_view::npos) {
        if (std::sscanf(std::string(line.substr(minus + 1)).c_str(), "%d,%d", &os, &oc) == 1)
          oc = 1;
      }
      if (plus != std::string_view::npos) {
        if (std::sscanf(std::string(line.substr(plus + 1)).c_str(), "%d,%d", &ns, &nc) == 1)
          nc = 1;
      }
      h.old_start = os;
      h.old_count = oc;
      h.new_start = ns;
      h.new_count = nc;
      hunks.push_back(std::move(h));
    } else if (!seen_hunk) {
      if (!line.empty() || !header.empty()) {
        header.append(line);
        header.push_back('\n');
      }
    } else if (!hunks.empty()) {
      if (!line.empty()) hunks.back().lines.emplace_back(line);
    }
  }
  if (file_header_out) *file_header_out = std::move(header);
  return hunks;
}

std::string build_single_hunk_patch(std::string_view file_header, const GitDiffHunk& hunk) {
  std::string out(file_header);
  if (!out.empty() && out.back() != '\n') out.push_back('\n');
  out += hunk.header;
  out.push_back('\n');
  for (const std::string& l : hunk.lines) {
    out += l;
    out.push_back('\n');
  }
  return out;
}

}  // namespace core
