#include "platform/remote/ssh_config.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unordered_set>

#include "core/file.h"

namespace platform {
namespace {

std::string trim_ws(std::string s) {
  size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return s.substr(b, e - b);
}

std::string lower_ascii(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string ssh_home() {
#ifdef _WIN32
  if (const char* up = std::getenv("USERPROFILE"); up && *up) return up;
#else
  if (const char* home = std::getenv("HOME"); home && *home) return home;
#endif
  return {};
}

void parse_config_file(const std::filesystem::path& path, std::vector<SshHostEntry>& out,
                       std::unordered_set<std::string>& seen, int depth) {
  if (depth > 4) return;
  std::ifstream in(path);
  if (!in) return;
  std::vector<SshHostEntry*> current_group;
  std::string line;
  while (std::getline(in, line)) {
    const size_t hash = line.find('#');
    if (hash != std::string::npos) line.resize(hash);
    line = trim_ws(std::move(line));
    if (line.empty()) continue;

    std::istringstream iss(line);
    std::string key;
    iss >> key;
    const std::string lkey = lower_ascii(key);
    std::string rest;
    std::getline(iss, rest);
    rest = trim_ws(std::move(rest));
    if (rest.empty()) continue;

    if (lkey == "include") {
      std::istringstream inc(rest);
      std::string pat;
      while (inc >> pat) {
        if (pat.rfind("~/", 0) == 0) {
          const std::string h = ssh_home();
          if (!h.empty()) pat = h + "/" + pat.substr(2);
        }
        std::filesystem::path p = core::to_path(pat);
        if (!p.is_absolute()) p = path.parent_path() / p;
        std::error_code ec;
        if (std::filesystem::is_regular_file(p, ec)) {
          parse_config_file(p, out, seen, depth + 1);
        } else if (pat.find('*') != std::string::npos &&
                   std::filesystem::is_directory(p.parent_path(), ec)) {
          for (const auto& entry : std::filesystem::directory_iterator(p.parent_path(), ec)) {
            if (entry.is_regular_file(ec)) parse_config_file(entry.path(), out, seen, depth + 1);
          }
        }
      }
      continue;
    }

    if (lkey == "match") {
      current_group.clear();
      continue;
    }

    if (lkey == "host") {
      current_group.clear();
      std::istringstream hs(rest);
      std::string tok;
      while (hs >> tok) {
        if (tok.find('*') != std::string::npos || tok.find('?') != std::string::npos ||
            tok.front() == '!')
          continue;
        if (!seen.insert(tok).second) continue;
        out.push_back(SshHostEntry{tok, {}, {}, {}});
        current_group.push_back(&out.back());
      }
      continue;
    }

    if (current_group.empty()) continue;
    for (SshHostEntry* e : current_group) {
      if (lkey == "hostname" && e->hostname.empty()) e->hostname = rest;
      else if (lkey == "user" && e->user.empty()) e->user = rest;
      else if (lkey == "port" && e->port.empty()) e->port = rest;
    }
  }
}

}  // namespace

std::vector<SshHostEntry> parse_ssh_config_hosts() {
  std::vector<SshHostEntry> out;
  const std::string home = ssh_home();
  if (home.empty()) return out;
  std::unordered_set<std::string> seen;
  parse_config_file(core::to_path(home) / ".ssh" / "config", out, seen, 0);
  return out;
}

}  // namespace platform
