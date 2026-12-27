#include "core/launch_config.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <set>
#include <sstream>
#include <system_error>

#include "core/file.h"
#include "core/shell.h"
#include "core/vfs.h"

namespace core {
namespace {

namespace fs = std::filesystem;

std::string lower_ascii(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string trim_copy(std::string s) {
  const auto first = s.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) return {};
  const auto last = s.find_last_not_of(" \t\r\n");
  return s.substr(first, last - first + 1);
}

bool ends_with_ci(const std::string& value, std::string_view suffix) {
  if (value.size() < suffix.size()) return false;
  for (size_t i = 0; i < suffix.size(); ++i) {
    const unsigned char a = static_cast<unsigned char>(value[value.size() - suffix.size() + i]);
    const unsigned char b = static_cast<unsigned char>(suffix[i]);
    if (std::tolower(a) != std::tolower(b)) return false;
  }
  return true;
}

bool is_cpp_file(const std::string& path) {
  return ends_with_ci(path, ".c") || ends_with_ci(path, ".cc") || ends_with_ci(path, ".cpp") ||
         ends_with_ci(path, ".cxx") || ends_with_ci(path, ".h") || ends_with_ci(path, ".hh") ||
         ends_with_ci(path, ".hpp") || ends_with_ci(path, ".hxx");
}

bool is_python_file(const std::string& path) {
  return ends_with_ci(path, ".py") || ends_with_ci(path, ".ipy");
}

std::string abs_normal(const std::string& value) {
  if (value.empty()) return {};
  std::error_code ec;
  fs::path p = to_path(value);
  if (p.is_relative()) p = fs::absolute(p, ec);
  if (ec) p = to_path(value);
  return from_path(p.lexically_normal());
}

std::string resolve_against(const std::string& base, const std::string& value) {
  if (value.empty()) return {};
  fs::path p = to_path(value);
  if (p.is_relative()) p = fs::path(to_path(base)) / p;
  return from_path(p.lexically_normal());
}

std::string slash_copy(std::string s) {
  for (char& c : s)
    if (c == '\\') c = '/';
  return s;
}

std::string normalized_slash_path(const std::string& path) {
  std::string full = slash_copy(abs_normal(path));
  // 去掉尾部分隔符，方便后缀判断。
  while (full.size() > 1 && full.back() == '/') full.pop_back();
  return full;
}

std::string workspace_expr(const std::string& workspace_root, const std::string& abs_path) {
  if (abs_path.empty()) return {};
  const fs::path root = fs::path(to_path(workspace_root)).lexically_normal();
  const fs::path p = fs::path(to_path(abs_path)).lexically_normal();
  std::error_code ec;
  const fs::path rel = p.lexically_relative(root);
  if (!rel.empty() && rel.begin() != rel.end() && rel.begin()->string() != ".." &&
      rel.begin()->string() != ".") {
    return "${workspaceFolder}/" + slash_copy(from_path(rel));
  }
  return abs_path;
}

std::string expand_workspace_vars(std::string value, const std::string& workspace_root,
                                  Vfs* vfs = nullptr) {
  std::string folder;
  std::string folder_name;
  if (vfs) {
    folder = vfs->normalize_path(workspace_root);
    folder_name = vfs->filename(folder);
  } else {
    const fs::path root = fs::path(to_path(workspace_root)).lexically_normal();
    folder = from_path(root);
    folder_name = from_path(root.filename());
  }
  auto replace_all = [&](const std::string& key, const std::string& replacement) {
    for (size_t at = value.find(key); at != std::string::npos; at = value.find(key))
      value.replace(at, key.size(), replacement);
  };
  replace_all("${workspaceFolderBasename}", folder_name);
  replace_all("${workspaceFolder}", folder);
  return value;
}

std::string config_string(const Json& object, const char* key, const std::string& fallback = {}) {
  const Json* value = object.find(key);
  return value && value->is_string() ? value->str() : fallback;
}

bool config_bool(const Json& object, const char* key, bool fallback) {
  const Json* value = object.find(key);
  return value && value->is_bool() ? value->boolean() : fallback;
}

void set_env(std::vector<std::pair<std::string, std::string>>& env, const std::string& name,
             const std::string& value) {
  for (auto& item : env) {
    if (item.first == name) {
      item.second = value;
      return;
    }
  }
  env.emplace_back(name, value);
}

LaunchConfig parse_config(const Json& item, bool default_just_my_code) {
  LaunchConfig cfg;
  if (!item.is_object()) return cfg;
  cfg.name = config_string(item, "name");
  cfg.type = config_string(item, "type");
  cfg.request = config_string(item, "request", "launch");
  cfg.program = config_string(item, "program");
  cfg.cwd = config_string(item, "cwd");
  cfg.pre_launch_task = config_string(item, "preLaunchTask");
  cfg.cmake_lists = config_string(item, "cmakeLists");
  cfg.build_directory = config_string(item, "buildDirectory");
  cfg.target = config_string(item, "target");
  cfg.build_target = config_string(item, "buildTarget");
  cfg.build_type = config_string(item, "buildType");
  cfg.env_file = config_string(item, "envFile");
  cfg.mi_mode = config_string(item, "MIMode");
  cfg.attach_host = config_string(item, "host", "127.0.0.1");
  if (const Json* connect = item.find("connect"); connect && connect->is_object()) {
    if (const Json* host = connect->find("host"); host && host->is_string())
      cfg.attach_host = host->str();
    if (const Json* port = connect->find("port")) {
      if (port->is_number())
        cfg.attach_port = static_cast<int>(port->number());
      else if (port->is_string()) {
        try {
          cfg.attach_port = std::stoi(port->str());
        } catch (...) {
          cfg.attach_port = 0;
        }
      }
    }
  }
  if (cfg.attach_port <= 0) {
    if (const Json* port = item.find("port")) {
      if (port->is_number())
        cfg.attach_port = static_cast<int>(port->number());
      else if (port->is_string()) {
        try {
          cfg.attach_port = std::stoi(port->str());
        } catch (...) {
          cfg.attach_port = 0;
        }
      }
    }
  }
  cfg.stop_on_entry = config_bool(item, "stopOnEntry", config_bool(item, "stopAtEntry", false));
  cfg.just_my_code = config_bool(item, "justMyCode", default_just_my_code);
  if (const Json* setup = item.find("setupCommands"); setup && setup->is_array())
    cfg.has_setup_commands = setup->size() > 0;
  if (const Json* args = item.find("args"); args && args->is_array()) {
    for (const Json& arg : *args->array_items())
      if (arg.is_string()) cfg.args.push_back(arg.str());
  }
  // VS Code cppdbg 用 environment 数组；与 env 对象合并，env 对象优先覆盖。
  if (const Json* env = item.find("environment"); env && env->is_array()) {
    for (const Json& entry : *env->array_items()) {
      if (!entry.is_object()) continue;
      const std::string name = config_string(entry, "name");
      if (name.empty()) continue;
      if (const Json* value = entry.find("value"); value && value->is_string())
        set_env(cfg.env, name, value->str());
    }
  }
  if (const Json* env = item.find("env"); env && env->object_items()) {
    for (const auto& [name, value] : *env->object_items())
      if (value.is_string()) set_env(cfg.env, name, value.str());
  }
  return cfg;
}

struct ExpandVars {
  std::string workspace_root;
  std::string workspace_name;
  std::string file_dir;
  std::string file_base;
  std::string file_stem;
  std::string file_ext;
  std::string file_path;
  std::string target_path;
};

ExpandVars basic_vars(const std::string& workspace_root, const std::string& active_file,
                      Vfs* vfs = nullptr) {
  ExpandVars vars;
  if (vfs) {
    vars.workspace_root = vfs->normalize_path(workspace_root);
    vars.workspace_name = vfs->filename(vars.workspace_root);
    if (!active_file.empty()) {
      vars.file_path = vfs->normalize_path(active_file, vars.workspace_root);
      vars.file_dir = vfs->parent_path(vars.file_path);
      vars.file_base = vfs->filename(vars.file_path);
      const size_t dot = vars.file_base.rfind('.');
      vars.file_stem = (dot == std::string::npos || dot == 0)
                           ? vars.file_base
                           : vars.file_base.substr(0, dot);
      vars.file_ext = (dot == std::string::npos || dot == 0)
                          ? std::string()
                          : vars.file_base.substr(dot);
    }
    return vars;
  }
  vars.workspace_root = abs_normal(workspace_root);
  vars.workspace_name = from_path(fs::path(to_path(vars.workspace_root)).filename());
  if (!active_file.empty()) {
    const fs::path file = fs::path(to_path(abs_normal(active_file)));
    vars.file_path = from_path(file);
    vars.file_dir = from_path(file.parent_path());
    vars.file_base = from_path(file.filename());
    vars.file_stem = from_path(file.stem());
    vars.file_ext = from_path(file.extension());
  }
  return vars;
}

std::string expand_vars(std::string value, const ExpandVars& vars) {
  const std::string folder = vars.workspace_root;
  const std::string folder_name = vars.workspace_name;
  const std::pair<const char*, const std::string*> pairs[] = {
      {"${workspaceFolderBasename}", &folder_name},
      {"${workspaceFolder}", &folder},
      {"${fileDirname}", &vars.file_dir},
      {"${fileBasenameNoExtension}", &vars.file_stem},
      {"${fileBasename}", &vars.file_base},
      {"${fileExtname}", &vars.file_ext},
      {"${file}", &vars.file_path},
      {"${command:cmake.launchTargetPath}", &vars.target_path},
      // Quanta 语义：以打开的工作区作为主运行目录（用户明确要求）。
      {"${command:cmake.getLaunchTargetDirectory}", &vars.workspace_root},
  };
  for (const auto& [key, replacement] : pairs) {
    for (size_t at = value.find(key); at != std::string::npos; at = value.find(key))
      value.replace(at, std::string(key).size(), *replacement);
  }
  return value;
}

std::string default_build_directory(const std::string& workspace_root,
                                    const std::string& cmake_lists) {
  if (!cmake_lists.empty())
    return from_path(fs::path(to_path(cmake_lists)).parent_path() / "build");
  return from_path(fs::path(to_path(workspace_root)) / "build");
}

std::string resolve_cmake_lists(const std::string& workspace_root, const std::string& raw) {
  if (raw.empty()) return {};
  std::string path = resolve_against(workspace_root, raw);
  std::error_code ec;
  if (fs::is_directory(to_path(path), ec) && !ec)
    path = from_path(fs::path(to_path(path)) / "CMakeLists.txt");
  return abs_normal(path);
}

// 从 CMake 文件文本里提取命令参数（忽略注释/引号，支持跨行括号）。
std::vector<std::vector<std::string>> collect_cmake_commands(const std::string& text,
                                                             const std::string& command) {
  std::vector<std::vector<std::string>> out;
  const std::string want = lower_ascii(command);
  const size_t n = text.size();
  size_t i = 0;
  while (i < n) {
    // 跳过字符串外的注释。
    if (text[i] == '#') {
      while (i < n && text[i] != '\n') ++i;
      continue;
    }
    if (std::isalpha(static_cast<unsigned char>(text[i])) || text[i] == '_') {
      const size_t start = i;
      while (i < n && (std::isalnum(static_cast<unsigned char>(text[i])) || text[i] == '_')) ++i;
      const std::string word = lower_ascii(text.substr(start, i - start));
      size_t j = i;
      while (j < n && (text[j] == ' ' || text[j] == '\t' || text[j] == '\r' || text[j] == '\n'))
        ++j;
      if (j >= n || text[j] != '(') continue;
      if (word != want) continue;
      i = j + 1;
      std::vector<std::string> args;
      int depth = 1;
      std::string token;
      bool in_token = false;
      char in_quote = 0;
      while (i < n && depth > 0) {
        const char c = text[i++];
        if (in_quote) {
          if (c == in_quote) {
            in_quote = 0;
          } else if (c == '\\' && i < n) {
            token.push_back(c);
            token.push_back(text[i++]);
          } else {
            token.push_back(c);
          }
          in_token = true;
          continue;
        }
        if (c == '#') {
          while (i < n && text[i] != '\n') ++i;
          continue;
        }
        if (c == '"' || c == '\'') {
          in_quote = c;
          in_token = true;
          continue;
        }
        if (c == '(') {
          ++depth;
          token.push_back(c);
          in_token = true;
          continue;
        }
        if (c == ')') {
          --depth;
          if (depth == 0) {
            if (in_token) args.push_back(token);
            break;
          }
          token.push_back(c);
          in_token = true;
          continue;
        }
        if (std::isspace(static_cast<unsigned char>(c))) {
          if (in_token) {
            args.push_back(token);
            token.clear();
            in_token = false;
          }
          continue;
        }
        token.push_back(c);
        in_token = true;
      }
      out.push_back(std::move(args));
      continue;
    }
    ++i;
  }
  return out;
}

void scan_cmake_targets(const fs::path& file, int depth, std::set<std::string>& visited,
                        std::vector<std::string>& targets, std::set<std::string>& seen) {
  if (depth > 6 || targets.size() >= 100) return;
  const std::string key = from_path(file.lexically_normal());
  if (!visited.insert(key).second) return;
  const std::string text = read_all(key);
  if (text.empty()) return;
  for (const auto& args : collect_cmake_commands(text, "add_executable")) {
    if (args.empty()) continue;
    const std::string name = args[0];
    if (name.find("${") != std::string::npos || name.empty()) continue;
    if (args.size() > 1) {
      const std::string second = lower_ascii(args[1]);
      if (second == "alias" || second == "imported") continue;
    }
    if (seen.insert(name).second) targets.push_back(name);
  }
  for (const auto& args : collect_cmake_commands(text, "add_subdirectory")) {
    if (args.empty()) continue;
    const std::string sub = args[0];
    if (sub.find("${") != std::string::npos || sub.empty()) continue;
    fs::path dir = fs::path(sub);
    if (dir.is_relative()) dir = file.parent_path() / dir;
    scan_cmake_targets(dir / "CMakeLists.txt", depth + 1, visited, targets, seen);
  }
}

void scan_cmake_options(const fs::path& file, int depth, std::set<std::string>& visited,
                        std::vector<std::string>& names, std::set<std::string>& seen) {
  if (depth > 6 || names.size() >= 200) return;
  const std::string key = from_path(file.lexically_normal());
  if (!visited.insert(key).second) return;
  const std::string text = read_all(key);
  if (text.empty()) return;
  for (const auto& args : collect_cmake_commands(text, "option")) {
    if (args.empty()) continue;
    const std::string& name = args[0];
    if (name.empty() || name.find("${") != std::string::npos) continue;
    bool ident = true;
    for (char c : name)
      if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) {
        ident = false;
        break;
      }
    if (ident && seen.insert(name).second) names.push_back(name);
  }
  for (const auto& args : collect_cmake_commands(text, "add_subdirectory")) {
    if (args.empty()) continue;
    const std::string& sub = args[0];
    if (sub.empty() || sub.find("${") != std::string::npos) continue;
    fs::path dir = fs::path(sub);
    if (dir.is_relative()) dir = file.parent_path() / dir;
    scan_cmake_options(dir / "CMakeLists.txt", depth + 1, visited, names, seen);
  }
}

Json setup_commands_json() {
  Json setup = Json::array();
  {
    Json item = Json::object();
    item.set("description", Json("Enable pretty-printing for gdb"));
    item.set("text", Json("-enable-pretty-printing"));
    item.set("ignoreFailures", Json(true));
    setup.push(std::move(item));
  }
  {
    Json item = Json::object();
    item.set("description", Json("Set Disassembly Flavor to Intel"));
    item.set("text", Json("-gdb-set disassembly-flavor intel"));
    item.set("ignoreFailures", Json(true));
    setup.push(std::move(item));
  }
  return setup;
}

std::string find_default_python(const std::string& workspace_root, const std::string& cmake_lists,
                                const std::string& active_file) {
  if (!active_file.empty() && ends_with_ci(active_file, ".py")) return abs_normal(active_file);
  if (!cmake_lists.empty()) {
    const fs::path dir = fs::path(to_path(cmake_lists)).parent_path();
    std::error_code ec;
    for (fs::directory_iterator it(io_path(from_path(dir)), ec), end; !ec && it != end;
         it.increment(ec)) {
      if (!it->is_regular_file(ec)) continue;
      const std::string name = from_path(it->path().filename());
      if (!ends_with_ci(name, ".py")) continue;
      if (lower_ascii(name) == "demo.py") return abs_normal(from_path(it->path()));
    }
    ec.clear();
    std::vector<std::string> pys;
    for (fs::directory_iterator it(io_path(from_path(dir)), ec), end; !ec && it != end;
         it.increment(ec)) {
      if (!it->is_regular_file(ec)) continue;
      const std::string name = from_path(it->path().filename());
      if (ends_with_ci(name, ".py") && name.rfind("_", 0) != 0) pys.push_back(from_path(it->path()));
    }
    if (!pys.empty()) {
      std::sort(pys.begin(), pys.end());
      return abs_normal(pys.front());
    }
  }
  return from_path(fs::path(to_path(workspace_root)) / "main.py");
}

std::string unique_config_name(const std::string& base, const std::set<std::string>& names) {
  if (!names.count(base)) return base;
  for (int i = 2; i < 1000; ++i) {
    const std::string candidate = base + " (" + std::to_string(i) + ")";
    if (!names.count(candidate)) return candidate;
  }
  return base;
}

Json copy_object(const Json& object) {
  Json copy = Json::object();
  if (const auto* items = object.object_items())
    for (const auto& [key, value] : *items) copy.set(key, value);
  return copy;
}

void set_json_bool(Json& object, const char* key, bool value) {
  object.set(key, Json(value));
}

}  // namespace

std::string launch_config_path(const std::string& workspace_root) {
  const std::string root = abs_normal(workspace_root.empty() ? "." : workspace_root);
  return from_path(fs::path(to_path(root)) / ".quanta" / "launch.json");
}

bool is_quanta_launch_config_path(const std::string& path) {
  if (path.empty()) return false;
  const std::string full = normalized_slash_path(path);
  const std::string suffix = "/.quanta/launch.json";
  if (full.size() < suffix.size()) return false;
  const std::string tail = full.substr(full.size() - suffix.size());
  if (tail == suffix) return true;
#ifdef _WIN32
  return lower_ascii(tail) == suffix;
#else
  return false;
#endif
}

LaunchLoadResult load_launch_config(const std::string& workspace_root) {
  LaunchLoadResult result;
  const std::string root = abs_normal(workspace_root.empty() ? "." : workspace_root);
  const std::string primary = launch_config_path(root);
  const std::string legacy =
      from_path(fs::path(to_path(root)) / ".vscode" / "launch.json");
  std::error_code ec;
  // 空文件（0 字节占位）不当成有效配置：否则会卡在 JSON 解析失败，右键新增配置也写不进去。
  bool exists = fs::is_regular_file(io_path(primary), ec) && !ec &&
                !trim_copy(read_all(primary)).empty();
  std::string path = primary;
  if (!exists) {
    ec.clear();
    exists = fs::is_regular_file(io_path(legacy), ec) && !ec && !trim_copy(read_all(legacy)).empty();
    if (exists) {
      path = legacy;
      result.from_legacy = true;
    }
  }
  if (!exists) {
    result.exists = false;
    return result;
  }
  result = parse_launch_config_text(read_all(path), path, result.from_legacy);
  return result;
}

LaunchLoadResult parse_launch_config_text(const std::string& text, const std::string& path,
                                          bool from_legacy) {
  LaunchLoadResult result;
  result.exists = true;
  result.from_legacy = from_legacy;
  result.path = path;
  std::string parse_error;
  const Json root_json = Json::parse(text, &parse_error);
  if (!parse_error.empty()) {
    result.ok = false;
    result.error = "launch.json 解析失败：" + parse_error;
    return result;
  }
  if (!root_json.is_object()) {
    result.ok = false;
    result.error = "launch.json 根必须是 JSON 对象";
    return result;
  }
  result.root = root_json;
  const Json* list = root_json.find("configurations");
  if (!list || !list->is_array()) {
    result.ok = false;
    result.error = "launch.json 缺少 configurations 数组";
    return result;
  }
  const bool top_just = config_bool(root_json, "justMyCode", true);
  if (const Json* py = root_json.find("pythonInterpreter"); py && py->is_string())
    result.python_interpreter = trim_copy(py->str());
  for (const Json& item : *list->array_items()) {
    if (!item.is_object()) continue;
    result.configs.push_back(parse_config(item, top_just));
  }
  return result;
}

LaunchLoadResult load_launch_config(Vfs& vfs, const std::string& workspace_root) {
  LaunchLoadResult result;
  const std::string root = vfs.normalize_path(workspace_root.empty() ? "." : workspace_root);
  const std::string primary = vfs.join_path(vfs.join_path(root, ".quanta"), "launch.json");
  const std::string legacy = vfs.join_path(vfs.join_path(root, ".vscode"), "launch.json");
  auto read_nonempty = [&](const std::string& p, std::string& out) {
    out.clear();
    if (!vfs.stat(p).is_regular) return false;
    if (!vfs.read_file(p, out)) return false;
    return !trim_copy(out).empty();
  };
  std::string text;
  if (read_nonempty(primary, text)) return parse_launch_config_text(text, primary, false);
  if (read_nonempty(legacy, text)) return parse_launch_config_text(text, legacy, true);
  result.exists = false;
  return result;
}

namespace {

bool path_looks_executable(const fs::path& p) {
  std::error_code ec;
  const fs::file_status st = fs::status(p, ec);
  if (ec || !fs::is_regular_file(st)) return false;
#ifdef _WIN32
  return true;
#else
  const fs::perms pr = st.permissions();
  return (pr & (fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec)) !=
         fs::perms::none;
#endif
}

/// 在构建目录里智能定位 add_executable 产物：CMake 可能把可执行文件写到 build/bin/
/// （CMAKE_RUNTIME_OUTPUT_DIRECTORY）、多配置子目录或 add_subdirectory 子目录下。
std::string find_cmake_target_binary(const std::string& build_dir, const std::string& target,
                                     const std::string& build_type) {
  if (build_dir.empty() || target.empty()) return {};
  const std::string exe = shell::exe_name(target);
  const fs::path bd = to_path(build_dir);
  std::vector<fs::path> direct;
  if (!build_type.empty()) {
    direct.push_back(bd / build_type / exe);
    direct.push_back(bd / "bin" / build_type / exe);
  }
  direct.push_back(bd / exe);
  direct.push_back(bd / "bin" / exe);
  for (const char* cfg : {"Debug", "Release", "RelWithDebInfo", "MinSizeRel"}) {
    if (build_type == cfg) continue;
    direct.push_back(bd / cfg / exe);
    direct.push_back(bd / "bin" / cfg / exe);
  }
  // CMakeCache 里显式传过 -DCMAKE_RUNTIME_OUTPUT_DIRECTORY 时也认。
  const std::string cache = read_all(from_path(bd / "CMakeCache.txt"));
  if (!cache.empty()) {
    std::istringstream iss(cache);
    std::string line;
    while (std::getline(iss, line)) {
      if (line.rfind("CMAKE_RUNTIME_OUTPUT_DIRECTORY", 0) != 0) continue;
      const size_t eq = line.find('=');
      if (eq == std::string::npos) continue;
      std::string dir = trim_copy(line.substr(eq + 1));
      if (dir.empty() || dir.find("$<") != std::string::npos) continue;
      fs::path out = to_path(dir);
      if (out.is_relative()) out = bd / out;
      direct.push_back(out / exe);
      if (!build_type.empty()) direct.push_back(out / build_type / exe);
    }
  }
  for (const fs::path& c : direct) {
    if (path_looks_executable(c)) return from_path(c.lexically_normal());
  }
  // 递归找（限制深度、跳过 CMake 内部目录）；先找到的优先。
  std::error_code ec;
  std::vector<fs::path> level{bd};
  for (int depth = 0; depth <= 4 && !level.empty(); ++depth) {
    std::vector<fs::path> next;
    for (const fs::path& dir : level) {
      if (!fs::is_directory(dir, ec) || ec) continue;
      for (const auto& de : fs::directory_iterator(dir, ec)) {
        if (ec) break;
        const fs::path p = de.path();
        const std::string name = from_path(p.filename());
        if (de.is_directory(ec) && !ec) {
          if (name == "CMakeFiles" || name == "CMakeTmp" || name == "CMakeScripts" ||
              name == ".git" || name == "_deps" || name == "Testing" ||
              (name.size() > 4 && name.compare(name.size() - 4, 4, ".dir") == 0))
            continue;
          next.push_back(p);
        } else if (!ec && name == exe && path_looks_executable(p)) {
          return from_path(p.lexically_normal());
        }
      }
      ec.clear();
    }
    level = std::move(next);
  }
  // 还没构建：优先猜 build/bin/<exe>（存在 bin 目录时），否则 build/<exe>。
  if (fs::is_directory(bd / "bin", ec) && !ec) return from_path((bd / "bin" / exe).lexically_normal());
  return from_path((bd / exe).lexically_normal());
}

}  // namespace

std::string find_cmake_target_binary_vfs(Vfs& vfs, const std::string& build_dir,
                                        const std::string& target, const std::string& build_type) {
  if (build_dir.empty() || target.empty()) return {};
  const std::string exe = shell::exe_name(target);
  auto looks_exe = [&](const std::string& p) {
    const FileStat st = vfs.stat(p);
    return st.is_regular && !st.is_dir;
  };
  std::vector<std::string> direct;
  if (!build_type.empty()) {
    direct.push_back(vfs.join_path(build_dir, build_type + "/" + exe));
    direct.push_back(vfs.join_path(build_dir, "bin/" + build_type + "/" + exe));
  }
  direct.push_back(vfs.join_path(build_dir, exe));
  direct.push_back(vfs.join_path(build_dir, "bin/" + exe));
  for (const char* cfg : {"Debug", "Release", "RelWithDebInfo", "MinSizeRel"}) {
    if (build_type == cfg) continue;
    direct.push_back(vfs.join_path(build_dir, std::string(cfg) + "/" + exe));
    direct.push_back(vfs.join_path(build_dir, "bin/" + std::string(cfg) + "/" + exe));
  }
  std::string cache;
  if (vfs.read_file(vfs.join_path(build_dir, "CMakeCache.txt"), cache)) {
    std::istringstream iss(cache);
    std::string line;
    while (std::getline(iss, line)) {
      if (line.rfind("CMAKE_RUNTIME_OUTPUT_DIRECTORY", 0) != 0) continue;
      const size_t eq = line.find('=');
      if (eq == std::string::npos) continue;
      std::string dir = trim_copy(line.substr(eq + 1));
      if (dir.empty() || dir.find("$<") != std::string::npos) continue;
      if (dir.front() != '/') dir = vfs.join_path(build_dir, dir);
      direct.push_back(vfs.join_path(dir, exe));
      if (!build_type.empty()) direct.push_back(vfs.join_path(dir, build_type + "/" + exe));
    }
  }
  for (const std::string& c : direct)
    if (looks_exe(c)) return vfs.normalize_path(c);
  std::vector<std::string> level{build_dir};
  for (int depth = 0; depth <= 4 && !level.empty(); ++depth) {
    std::vector<std::string> next;
    for (const std::string& dir : level) {
      for (const DirEntry& e : vfs.list_dir(dir)) {
        if (e.name.empty()) continue;
        if (e.dir) {
          if (e.name == "CMakeFiles" || e.name == "CMakeTmp" || e.name == "CMakeScripts" ||
              e.name == ".git" || e.name == "_deps" || e.name == "Testing" ||
              (e.name.size() > 4 && e.name.compare(e.name.size() - 4, 4, ".dir") == 0))
            continue;
          next.push_back(vfs.join_path(dir, e.name));
        } else if (e.name == exe) {
          const std::string p = vfs.join_path(dir, e.name);
          if (looks_exe(p)) return vfs.normalize_path(p);
        }
      }
    }
    level = std::move(next);
  }
  if (vfs.stat(vfs.join_path(build_dir, "bin")).is_dir)
    return vfs.normalize_path(vfs.join_path(build_dir, "bin/" + exe));
  return vfs.normalize_path(vfs.join_path(build_dir, exe));
}

bool resolve_launch_config(const LaunchLoadResult& doc, const LaunchResolveOptions& opts,
                           ResolvedLaunch& out, std::string* error) {
  const auto fail = [&](const std::string& message) {
    if (error) *error = message;
    return false;
  };
  if (error) error->clear();
  if (!doc.ok) return fail(doc.error.empty() ? "launch.json 解析失败" : doc.error);
  const LaunchConfig* chosen = nullptr;
  if (!opts.selected_name.empty()) {
    for (const LaunchConfig& cfg : doc.configs) {
      if (cfg.name == opts.selected_name) {
        chosen = &cfg;
        break;
      }
    }
    if (!chosen) return fail("找不到调试配置：" + opts.selected_name);
  } else {
    const bool py = is_python_file(opts.active_file);
    const bool cpp = is_cpp_file(opts.active_file);
    const LaunchConfig* fallback = nullptr;
    for (const LaunchConfig& cfg : doc.configs) {
      if (py && cfg.is_python()) {
        chosen = &cfg;
        break;
      }
      if (cpp && cfg.is_cpp()) {
        // 优先有明确 target 的 C++ 配置；没有 target/cmakeLists 的模板配置（如 VS Code 的
        // "(gdb) 启动"）只当兜底，免得默认 F5 选中它再报缺 target。
        if (!fallback) fallback = &cfg;
        if (!trim_copy(cfg.target).empty()) {
          chosen = &cfg;
          break;
        }
      }
    }
    if (!chosen && cpp && fallback) chosen = fallback;
    if (!chosen && !doc.configs.empty()) chosen = &doc.configs.front();
  }
  if (!chosen) return fail("launch.json 没有可用配置");

  const std::string root = abs_normal(opts.workspace_root.empty() ? "." : opts.workspace_root);
  const std::string active = opts.active_file.empty() ? std::string() : abs_normal(opts.active_file);
  LaunchConfig cfg = *chosen;
  ExpandVars vars = basic_vars(root, active, opts.vfs);

  Vfs* rvfs = opts.vfs;
  auto expanded_basic = [&](const std::string& value) { return expand_vars(value, vars); };
  auto resolve_path = [&](const std::string& base, const std::string& value) -> std::string {
    if (value.empty()) return {};
    if (rvfs) return rvfs->normalize_path(value, base);
    return resolve_against(base, value);
  };
  auto discover_targets = [&](const std::string& lists, const std::string& bdir) {
    if (rvfs) return discover_cmake_executables(*rvfs, lists, bdir);
    return discover_cmake_executables(lists, bdir);
  };

  std::string cmake_lists;
  if (!cfg.cmake_lists.empty()) {
    const std::string raw = expanded_basic(cfg.cmake_lists);
    if (rvfs) {
      cmake_lists = rvfs->normalize_path(raw, root);
      if (rvfs->stat(cmake_lists).is_dir) cmake_lists = rvfs->join_path(cmake_lists, "CMakeLists.txt");
    } else {
      cmake_lists = resolve_cmake_lists(root, raw);
    }
  }

  std::string build_dir_raw = expanded_basic(cfg.build_directory);
  std::string build_dir;
  if (!build_dir_raw.empty())
    build_dir = resolve_path(root, build_dir_raw);
  else if (!cmake_lists.empty() || !cfg.target.empty() || !cfg.program.empty())
    build_dir = rvfs ? rvfs->join_path(rvfs->parent_path(cmake_lists), "build")
                     : default_build_directory(root, cmake_lists);

  std::string target = trim_copy(expanded_basic(cfg.target));
  if (target.empty() && !cmake_lists.empty()) {
    const std::vector<std::string> targets = discover_targets(cmake_lists, build_dir);
    if (targets.size() == 1) target = targets.front();
  }
  std::string target_path;
  if (!target.empty() && !build_dir.empty()) {
    std::string bt = expanded_basic(cfg.build_type);
    target_path = rvfs ? find_cmake_target_binary_vfs(*rvfs, build_dir, target, trim_copy(bt))
                       : find_cmake_target_binary(build_dir, target, trim_copy(bt));
  }

  const bool wants_target_path = cfg.program.find("${command:cmake.launchTargetPath}") !=
                                 std::string::npos;
  if (wants_target_path && target_path.empty()) {
    if (cmake_lists.empty())
      return fail("配置「" + cfg.name + "」缺少 target / cmakeLists，无法解析 ${command:cmake.launchTargetPath}");
    const std::vector<std::string> targets = discover_targets(cmake_lists, build_dir);
    if (targets.size() > 1)
      return fail("配置「" + cfg.name + "」的 CMakeLists 有多个可执行目标，请显式填写 target");
    return fail("配置「" + cfg.name + "」缺少可执行 target，无法解析 program");
  }
  vars.target_path = target_path;

  std::string cwd_raw = expanded_basic(cfg.cwd);
  std::string cwd = cwd_raw.empty() ? root : resolve_path(root, cwd_raw);
  std::string program_raw = expanded_basic(cfg.program);
  program_raw = trim_copy(program_raw);

  const bool python = cfg.is_python() ||
                      (!cfg.is_cpp() && (is_python_file(active) || ends_with_ci(program_raw, ".py")));
  const bool cpp = cfg.is_cpp() || (!python);

  if (python && !cfg.mi_mode.empty() && lower_ascii(cfg.mi_mode) != "gdb") {
    return fail("配置「" + cfg.name + "」的 MIMode=" + cfg.mi_mode + " 不受支持（仅支持 gdb）");
  }
  if (cpp && !cfg.mi_mode.empty() && lower_ascii(cfg.mi_mode) != "gdb")
    return fail("配置「" + cfg.name + "」的 MIMode=" + cfg.mi_mode + " 不受支持（仅支持 gdb）");

  std::string program;
  if (!program_raw.empty()) {
    program = resolve_path(cwd, program_raw);
  } else if (cpp && !target_path.empty()) {
    program = target_path;
  } else if (python && is_python_file(active)) {
    program = active;
  } else {
    return fail("配置「" + cfg.name + "」缺少 program");
  }

  cfg.program = program;
  cfg.cwd = cwd;
  cfg.cmake_lists = cmake_lists;
  cfg.build_directory = build_dir;
  cfg.target = target;
  for (std::string& arg : cfg.args) arg = expanded_basic(arg);
  for (auto& [name, value] : cfg.env) {
    (void)name;
    value = expanded_basic(value);
  }
  if (!cfg.env_file.empty()) cfg.env_file = resolve_path(root, expanded_basic(cfg.env_file));

  out = ResolvedLaunch{};
  out.config = std::move(cfg);
  out.python = python;
  out.cpp = cpp;
  out.program = program;
  out.cwd = cwd;
  out.cmake_lists = cmake_lists;
  out.build_directory = build_dir;
  out.target_path = target_path;
  return true;
}

bool build_files_mention_target(const std::string& makefile, const std::string& ninja,
                                const std::string& name) {
  const auto at_line_start = [](const std::string& text, size_t pos) {
    return pos == 0 || text[pos - 1] == '\n';
  };
  if (!makefile.empty()) {
    const std::string needle = name + ":";
    for (size_t pos = makefile.find(needle); pos != std::string::npos;
         pos = makefile.find(needle, pos + 1)) {
      if (at_line_start(makefile, pos)) return true;
    }
  }
  if (!ninja.empty()) {
    for (const std::string_view suffix : {"", ".exe"}) {
      const std::string needle = "build " + name + std::string(suffix) + ":";
      for (size_t pos = ninja.find(needle); pos != std::string::npos;
           pos = ninja.find(needle, pos + 1)) {
        if (at_line_start(ninja, pos)) return true;
      }
    }
  }
  return false;
}

std::vector<std::string> discover_cmake_executables(const std::string& cmake_lists,
                                                    const std::string& build_directory) {
  std::vector<std::string> targets;
  std::set<std::string> visited;
  std::set<std::string> seen;
  if (cmake_lists.empty()) return targets;
  std::string path = abs_normal(cmake_lists);
  std::error_code ec;
  if (fs::is_directory(to_path(path), ec) && !ec)
    path = from_path(fs::path(to_path(path)) / "CMakeLists.txt");
  scan_cmake_targets(fs::path(to_path(path)), 0, visited, targets, seen);
  if (build_directory.empty()) return targets;
  const std::string makefile = read_all(from_path(fs::path(to_path(build_directory)) / "Makefile"));
  const std::string ninja = read_all(from_path(fs::path(to_path(build_directory)) / "build.ninja"));
  // 还没有生成构建系统（没配置过）时无从判断，保留静态扫描结果。
  if (makefile.empty() && ninja.empty()) return targets;
  std::vector<std::string> built;
  for (const std::string& target : targets)
    if (build_files_mention_target(makefile, ninja, target)) built.push_back(target);
  return built;
}

void scan_cmake_targets_vfs(Vfs& vfs, const std::string& file, int depth,
                            std::set<std::string>& visited, std::vector<std::string>& targets,
                            std::set<std::string>& seen) {
  if (depth > 6 || targets.size() >= 100) return;
  if (!visited.insert(file).second) return;
  std::string text;
  if (!vfs.read_file(file, text) || text.empty()) return;
  for (const auto& args : collect_cmake_commands(text, "add_executable")) {
    if (args.empty()) continue;
    const std::string name = args[0];
    if (name.find("${") != std::string::npos || name.empty()) continue;
    if (args.size() > 1) {
      const std::string second = lower_ascii(args[1]);
      if (second == "alias" || second == "imported") continue;
    }
    if (seen.insert(name).second) targets.push_back(name);
  }
  for (const auto& args : collect_cmake_commands(text, "add_subdirectory")) {
    if (args.empty()) continue;
    const std::string sub = args[0];
    if (sub.find("${") != std::string::npos || sub.empty()) continue;
    std::string dir = sub.front() == '/' ? sub : vfs.join_path(vfs.parent_path(file), sub);
    scan_cmake_targets_vfs(vfs, vfs.join_path(dir, "CMakeLists.txt"), depth + 1, visited,
                           targets, seen);
  }
}

std::vector<std::string> discover_cmake_executables(Vfs& vfs, const std::string& cmake_lists,
                                                    const std::string& build_directory) {
  std::vector<std::string> targets;
  std::set<std::string> visited;
  std::set<std::string> seen;
  if (cmake_lists.empty()) return targets;
  std::string path = cmake_lists;
  if (vfs.stat(path).is_dir) path = vfs.join_path(path, "CMakeLists.txt");
  scan_cmake_targets_vfs(vfs, path, 0, visited, targets, seen);
  if (build_directory.empty()) return targets;
  std::string makefile, ninja;
  vfs.read_file(vfs.join_path(build_directory, "Makefile"), makefile);
  vfs.read_file(vfs.join_path(build_directory, "build.ninja"), ninja);
  if (makefile.empty() && ninja.empty()) return targets;
  std::vector<std::string> built;
  for (const std::string& target : targets)
    if (build_files_mention_target(makefile, ninja, target)) built.push_back(target);
  return built;
}

void scan_cmake_options_vfs(Vfs& vfs, const std::string& file, int depth,
                            std::set<std::string>& visited, std::vector<std::string>& names,
                            std::set<std::string>& seen) {
  if (depth > 6 || names.size() >= 200) return;
  if (!visited.insert(file).second) return;
  std::string text;
  if (!vfs.read_file(file, text) || text.empty()) return;
  for (const auto& args : collect_cmake_commands(text, "option")) {
    if (args.empty()) continue;
    const std::string& name = args[0];
    if (name.empty() || name.find("${") != std::string::npos) continue;
    bool ident = true;
    for (char c : name)
      if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) {
        ident = false;
        break;
      }
    if (ident && seen.insert(name).second) names.push_back(name);
  }
  for (const auto& args : collect_cmake_commands(text, "add_subdirectory")) {
    if (args.empty()) continue;
    const std::string& sub = args[0];
    if (sub.empty() || sub.find("${") != std::string::npos) continue;
    std::string dir = sub.front() == '/' ? sub : vfs.join_path(vfs.parent_path(file), sub);
    scan_cmake_options_vfs(vfs, vfs.join_path(dir, "CMakeLists.txt"), depth + 1, visited, names,
                           seen);
  }
}

std::vector<std::string> discover_cmake_option_names(Vfs& vfs,
                                                    const std::string& cmake_lists) {
  std::vector<std::string> names;
  if (cmake_lists.empty()) return names;
  std::string path = cmake_lists;
  if (vfs.stat(path).is_dir) path = vfs.join_path(path, "CMakeLists.txt");
  std::set<std::string> visited;
  std::set<std::string> seen;
  scan_cmake_options_vfs(vfs, path, 0, visited, names, seen);
  return names;
}

std::vector<std::string> discover_cmake_option_names(const std::string& cmake_lists) {
  if (cmake_lists.empty()) return {};
  std::string path = abs_normal(cmake_lists);
  std::error_code ec;
  if (fs::is_directory(to_path(path), ec) && !ec)
    path = from_path(fs::path(to_path(path)) / "CMakeLists.txt");
  return discover_cmake_option_names(core::local_vfs(), path);
}

std::vector<std::string> find_cmake_projects(const std::string& root) {
  std::vector<std::string> out;
  if (root.empty()) return out;
  const std::string abs_root = abs_normal(root);
  std::error_code ec;
  const fs::path root_path = to_path(abs_root);
  if (!fs::exists(io_path(abs_root), ec) || !fs::is_directory(io_path(abs_root), ec)) return out;

  const auto skip_dir = [](const std::string& name) {
    if (name.empty() || name[0] == '.') return true;
    const std::string low = lower_ascii(name);
    if (low == "build" || low == "out" || low == "cmakefiles") return true;
    if (low.rfind("build-", 0) == 0 || low.rfind("build_", 0) == 0 ||
        low.rfind("cmake-build-", 0) == 0)
      return true;
    return false;
  };
  std::vector<std::pair<fs::path, int>> stack;
  stack.emplace_back(root_path, 0);
  while (!stack.empty() && out.size() < 200) {
    auto [dir, depth] = stack.back();
    stack.pop_back();
    const std::string dir_s = from_path(dir);
    if (fs::is_regular_file(io_path(dir_s + "/CMakeLists.txt"), ec) && !ec)
      out.push_back(abs_normal(dir_s + "/CMakeLists.txt"));
    if (depth >= 6) continue;
    std::vector<fs::path> children;
    fs::directory_iterator it(io_path(dir_s), ec), end;
    for (; !ec && it != end; it.increment(ec)) {
      std::error_code entry_ec;
      if (!it->is_directory(entry_ec) || entry_ec) continue;
      const std::string name = from_path(it->path().filename());
      if (skip_dir(name)) continue;
      children.push_back(it->path());
    }
    std::sort(children.begin(), children.end(),
              [](const fs::path& a, const fs::path& b) { return a.filename() < b.filename(); });
    for (auto rit = children.rbegin(); rit != children.rend(); ++rit)
      stack.emplace_back(*rit, depth + 1);
  }
  return out;
}

bool upsert_launch_config(const std::string& workspace_root, const LaunchAddRequest& req,
                          std::string* written_path, std::vector<std::string>* added_names,
                          std::string* error, std::string* warning) {
  if (error) error->clear();
  if (warning) warning->clear();
  if (written_path) written_path->clear();
  if (added_names) added_names->clear();
  const auto fail = [&](const std::string& message) {
    if (error) *error = message;
    return false;
  };
  if (!req.add_cpp && !req.add_python) return fail("没有指定要新增的配置类型");

  const std::string root = abs_normal(workspace_root.empty() ? "." : workspace_root);
  const std::string quanta_dir = from_path(fs::path(to_path(root)) / ".quanta");
  const std::string path = launch_config_path(root);
  const std::string legacy =
      from_path(fs::path(to_path(root)) / ".vscode" / "launch.json");
  std::error_code ec;
  const bool quanta_file_exists = fs::is_regular_file(io_path(path), ec) && !ec;
  bool exists = quanta_file_exists && !trim_copy(read_all(path)).empty();
  std::string read_path = path;
  if (!exists && !quanta_file_exists) {
    ec.clear();
    if (fs::is_regular_file(io_path(legacy), ec) && !ec && !trim_copy(read_all(legacy)).empty()) {
      // 旧项目首次写配置时把内容迁移到 .quanta，不改动 VS Code 的文件。
      exists = true;
      read_path = legacy;
    }
  }
  Json doc = Json::object();
  if (exists) {
    const std::string text = read_all(read_path);
    std::string parse_error;
    doc = Json::parse(text, &parse_error);
    if (!parse_error.empty()) return fail("launch.json 解析失败，未写入：" + parse_error);
    if (!doc.is_object()) return fail("launch.json 根必须是 JSON 对象，未写入");
    const Json* list = doc.find("configurations");
    if (!list || !list->is_array()) return fail("launch.json 缺少 configurations 数组，未写入");
  } else {
    doc.set("version", Json("0.2.0"));
    doc.set("configurations", Json::array());
  }
  if (!doc.find("version")) doc.set("version", Json("0.2.0"));
  Json configs = doc.at("configurations");
  const bool top_just = config_bool(doc, "justMyCode", true);
  if (read_path == legacy) {
    // 旧版 VS Code 的 "(gdb) 启动" 模板没有 cmakeLists/target，在 Quanta 里无法解析；
    // 迁移时丢掉这类模板占位，避免用户清空配置后它又自动冒出来。
    Json kept = Json::array();
    for (const Json& item : *configs.array_items()) {
      const LaunchConfig cfg = parse_config(item, top_just);
      const bool unresolved_template =
          cfg.is_cpp() &&
          cfg.program.find("${command:cmake.launchTargetPath}") != std::string::npos &&
          cfg.target.empty() && cfg.cmake_lists.empty();
      if (!unresolved_template) kept.push(item);
    }
    configs = std::move(kept);
  }

  std::set<std::string> names;
  bool has_python = false;
  bool has_cpp = false;
  for (const Json& item : *configs.array_items()) {
    const std::string name = config_string(item, "name");
    if (!name.empty()) names.insert(name);
    const LaunchConfig cfg = parse_config(item, top_just);
    if (cfg.is_python()) has_python = true;
    if (cfg.is_cpp()) has_cpp = true;
  }

  std::string new_python_program;
  if (req.add_python) {
    if (!req.python_program.empty())
      new_python_program = resolve_against(root, req.python_program);
    else if (is_python_file(req.active_file))
      new_python_program = abs_normal(req.active_file);
    else
      return fail("新增 Python 配置需要指定要调试的 .py 文件");
    if (!is_python_file(new_python_program))
      return fail("Python 配置的 program 必须是 .py / .ipy 文件：" + new_python_program);
  }

  std::string new_cpp_lists;
  std::string new_cpp_build;
  std::string new_cpp_target;
  if (req.add_cpp) {
    if (req.cmake_lists.empty()) return fail("新增 C++ 配置需要指定 CMakeLists.txt");
    new_cpp_lists = resolve_cmake_lists(root, req.cmake_lists);
    ec.clear();
    if (!fs::is_regular_file(io_path(new_cpp_lists), ec) || ec)
      return fail("CMakeLists.txt 不存在：" + new_cpp_lists);
    new_cpp_target = trim_copy(req.target);
    if (new_cpp_target.empty()) {
      const std::vector<std::string> targets = discover_cmake_executables(
          new_cpp_lists, from_path(fs::path(to_path(new_cpp_lists)).parent_path() / "build"));
      if (targets.empty())
        return fail("在 " + new_cpp_lists + " 中没有找到 add_executable 目标，请指定 target");
      if (targets.size() > 1) {
        std::string list;
        for (const std::string& t : targets) {
          if (!list.empty()) list += "、";
          list += t;
        }
        return fail("CMakeLists 包含多个可执行目标（" + list + "），请指定 target");
      }
      new_cpp_target = targets.front();
    }
    new_cpp_build = req.build_directory.empty()
                        ? from_path(fs::path(to_path(new_cpp_lists)).parent_path() / "build")
                        : resolve_against(root, req.build_directory);
  }

  const auto write_python = [&](const std::string& program, bool explicit_add) -> bool {
    const std::string program_abs = abs_normal(program);
    int match_index = -1;
    for (size_t i = 0; i < configs.size(); ++i) {
      const LaunchConfig cfg = parse_config(configs[i], top_just);
      if (!cfg.is_python()) continue;
      const std::string expanded = expand_workspace_vars(cfg.program, root);
      if (!expanded.empty() && resolve_against(root, expanded) == program_abs) {
        match_index = static_cast<int>(i);
        break;
      }
    }
    std::string chosen_name;
    if (match_index >= 0) {
      const Json& existing = configs[static_cast<size_t>(match_index)];
      chosen_name = config_string(existing, "name");
      if (chosen_name.empty()) chosen_name = unique_config_name("Python: " + from_path(fs::path(to_path(program_abs)).filename()), names);
      Json updated = copy_object(existing);
      updated.set("name", Json(chosen_name));
      updated.set("type", Json("debugpy"));
      updated.set("request", Json("launch"));
      updated.set("program", Json(workspace_expr(root, program_abs)));
      updated.set("cwd", Json("${workspaceFolder}"));
      Json rebuilt = Json::array();
      for (size_t i = 0; i < configs.size(); ++i)
        rebuilt.push(i == static_cast<size_t>(match_index) ? updated : configs[i]);
      configs = std::move(rebuilt);
    } else {
      const std::string base_name =
          "Python: " + from_path(fs::path(to_path(program_abs)).filename());
      chosen_name = unique_config_name(base_name, names);
      names.insert(chosen_name);
      Json item = Json::object();
      item.set("name", Json(chosen_name));
      item.set("type", Json("debugpy"));
      item.set("request", Json("launch"));
      item.set("program", Json(workspace_expr(root, program_abs)));
      item.set("cwd", Json("${workspaceFolder}"));
      item.set("args", Json::array());
      item.set("env", Json::object());
      item.set("stopOnEntry", Json(false));
      item.set("justMyCode", Json(true));
      item.set("console", Json("internalConsole"));
      configs.push(item);
    }
    if (added_names) added_names->push_back(chosen_name);
    has_python = true;
    (void)explicit_add;
    return true;
  };

  const auto write_cpp = [&](const std::string& cmake_lists, const std::string& target,
                             const std::string& build_dir) -> bool {
    int match_index = -1;
    for (size_t i = 0; i < configs.size(); ++i) {
      const LaunchConfig cfg = parse_config(configs[i], top_just);
      if (!cfg.is_cpp()) continue;
      const std::string cl = resolve_cmake_lists(
          root, expand_workspace_vars(cfg.cmake_lists, root));
      const std::string target_exp = trim_copy(expand_workspace_vars(cfg.target, root));
      std::string bd = expand_workspace_vars(cfg.build_directory, root);
      bd = bd.empty() ? (cl.empty() ? "" : from_path(fs::path(to_path(cl)).parent_path() / "build"))
                      : resolve_against(root, bd);
      if (!cl.empty() && cl == cmake_lists && target_exp == target && bd == build_dir) {
        match_index = static_cast<int>(i);
        break;
      }
    }
    std::string chosen_name;
    if (match_index >= 0) {
      const Json& existing = configs[static_cast<size_t>(match_index)];
      chosen_name = config_string(existing, "name");
      if (chosen_name.empty())
        chosen_name = unique_config_name("C++: " + target + " (Debug)", names);
      Json updated = copy_object(existing);
      updated.set("name", Json(chosen_name));
      updated.set("type", Json("cppdbg"));
      updated.set("request", Json("launch"));
      updated.set("program", Json("${command:cmake.launchTargetPath}"));
      updated.set("cwd", Json("${workspaceFolder}"));
      updated.set("cmakeLists", Json(workspace_expr(root, cmake_lists)));
      updated.set("buildDirectory", Json(workspace_expr(root, build_dir)));
      updated.set("target", Json(target));
      if (!updated.find("buildTarget")) updated.set("buildTarget", Json("ALL"));
      if (!updated.find("buildType")) updated.set("buildType", Json("Debug"));
      updated.set("MIMode", Json("gdb"));
      Json rebuilt = Json::array();
      for (size_t i = 0; i < configs.size(); ++i)
        rebuilt.push(i == static_cast<size_t>(match_index) ? updated : configs[i]);
      configs = std::move(rebuilt);
    } else {
      const std::string base_name = "C++: " + target + " (Debug)";
      chosen_name = unique_config_name(base_name, names);
      names.insert(chosen_name);
      Json item = Json::object();
      item.set("name", Json(chosen_name));
      item.set("type", Json("cppdbg"));
      item.set("request", Json("launch"));
      item.set("program", Json("${command:cmake.launchTargetPath}"));
      item.set("cwd", Json("${workspaceFolder}"));
      item.set("args", Json::array());
      set_json_bool(item, "stopAtEntry", false);
      item.set("environment", Json::array());
      set_json_bool(item, "externalConsole", false);
      item.set("MIMode", Json("gdb"));
      item.set("setupCommands", setup_commands_json());
      item.set("cmakeLists", Json(workspace_expr(root, cmake_lists)));
      item.set("buildDirectory", Json(workspace_expr(root, build_dir)));
      item.set("target", Json(target));
      item.set("buildTarget", Json("ALL"));
      item.set("buildType", Json("Debug"));
      configs.push(std::move(item));
    }
    if (added_names) added_names->push_back(chosen_name);
    has_cpp = true;
    return true;
  };

  if (req.add_cpp) {
    write_cpp(new_cpp_lists, new_cpp_target, new_cpp_build);
    if (req.ensure_other && !has_python) {
      const std::string py = find_default_python(root, new_cpp_lists, req.active_file);
      if (!write_python(py, false)) return fail("无法生成配套 Python 配置");
    }
  }
  if (req.add_python) {
    if (!write_python(new_python_program, true)) return fail("无法生成 Python 配置");
    if (req.ensure_other && !has_cpp) {
      std::string lists = req.cmake_lists.empty()
                              ? from_path(fs::path(to_path(root)) / "CMakeLists.txt")
                              : req.cmake_lists;
      lists = resolve_cmake_lists(root, lists);
      ec.clear();
      if (!lists.empty() && fs::is_regular_file(io_path(lists), ec) && !ec) {
        std::string target = trim_copy(req.target);
        std::string build_dir = req.build_directory;
        if (build_dir.empty())
          build_dir = from_path(fs::path(to_path(lists)).parent_path() / "build");
        else
          build_dir = resolve_against(root, build_dir);
        std::vector<std::string> targets;
        if (target.empty()) targets = discover_cmake_executables(lists, build_dir);
        bool can_add = true;
        if (target.empty()) {
          if (targets.size() == 1)
            target = targets.front();
          else
            can_add = false;
        }
        if (can_add) {
          if (build_dir.empty())
            build_dir = from_path(fs::path(to_path(lists)).parent_path() / "build");
          else
            build_dir = resolve_against(root, build_dir);
          write_cpp(lists, target, build_dir);
        } else if (warning) {
          *warning = "已写入 Python 配置；C++ 配置未自动添加：" + lists +
                     (targets.empty() ? " 没有 add_executable 目标"
                                      : " 有多个可执行目标，请先选择 target");
        }
      }
    }
  }

  doc.set("configurations", std::move(configs));
  fs::create_directories(io_path(quanta_dir), ec);
  if (ec) return fail("无法创建 .quanta 目录：" + ec.message());
  const std::string text = doc.dump_pretty(2) + "\n";
  if (!write_all(path, text)) return fail("写入 launch.json 失败：" + path);
  if (written_path) *written_path = path;
  return true;
}

bool update_launch_config(const std::string& workspace_root, const std::string& name,
                          const LaunchConfigPatch& patch, std::string* error,
                          std::string* resulting_name) {
  if (error) error->clear();
  if (resulting_name) resulting_name->clear();
  const auto fail = [&](const std::string& message) {
    if (error) *error = message;
    return false;
  };
  if (name.empty()) return fail("未选择要更新的 C++ 配置");
  const std::string root = abs_normal(workspace_root.empty() ? "." : workspace_root);
  const std::string primary = launch_config_path(root);
  const std::string legacy = from_path(fs::path(to_path(root)) / ".vscode" / "launch.json");
  std::error_code ec;
  bool exists = fs::is_regular_file(io_path(primary), ec) && !ec;
  std::string read_path = primary;
  if (!exists) {
    ec.clear();
    if (fs::is_regular_file(io_path(legacy), ec) && !ec && !trim_copy(read_all(legacy)).empty()) {
      exists = true;
      read_path = legacy;
    }
  }
  if (!exists) return fail("没有找到 .quanta/launch.json");
  const std::string text = read_all(read_path);
  std::string parse_error;
  Json doc = Json::parse(text, &parse_error);
  if (!parse_error.empty()) return fail("launch.json 解析失败，未写入：" + parse_error);
  if (!doc.is_object()) return fail("launch.json 根必须是 JSON 对象，未写入");
  const Json* list = doc.find("configurations");
  if (!list || !list->is_array()) return fail("launch.json 缺少 configurations 数组，未写入");
  Json configs = *list;
  int target_index = -1;
  for (size_t i = 0; i < configs.size(); ++i) {
    const Json& item = configs[i];
    if (!item.is_object()) continue;
    if (config_string(item, "name") == name) {
      target_index = static_cast<int>(i);
      break;
    }
  }
  if (target_index < 0) return fail("找不到配置：" + name);
  const Json& existing = configs[static_cast<size_t>(target_index)];
  Json updated = copy_object(existing);
  std::string new_name = name;
  if (patch.update_cmake_lists) {
    std::string lists = resolve_cmake_lists(root, patch.cmake_lists);
    if (lists.empty()) return fail("cmakeLists 不能为空");
    updated.set("cmakeLists", Json(workspace_expr(root, lists)));
  }
  if (patch.update_build_directory) {
    if (patch.build_directory.empty()) return fail("buildDirectory 不能为空");
    const std::string build = resolve_against(root, patch.build_directory);
    updated.set("buildDirectory", Json(workspace_expr(root, build)));
  }
  if (patch.update_build_target) {
    const std::string bt = trim_copy(patch.build_target);
    if (bt.empty()) return fail("buildTarget 不能为空");
    updated.set("buildTarget", Json(bt));
  }
  if (patch.update_build_type) {
    const std::string bt = trim_copy(patch.build_type);
    if (bt.empty()) return fail("buildType 不能为空");
    updated.set("buildType", Json(bt));
  }
  if (patch.update_program) {
    const std::string program = trim_copy(patch.program);
    if (program.empty()) return fail("program 不能为空");
    updated.set("program", Json(workspace_expr(root, resolve_against(root, program))));
  }
  if (patch.update_target) {
    const std::string target = trim_copy(patch.target);
    if (target.empty()) return fail("target 不能为空");
    updated.set("target", Json(target));
    updated.set("program", Json("${command:cmake.launchTargetPath}"));
    // 自动命名的配置跟随 target 改名；用户自己起的名字保持不动。
    if (name.rfind("C++: ", 0) == 0 && ends_with_ci(name, " (Debug)")) {
      const std::string candidate = "C++: " + target + " (Debug)";
      bool collision = false;
      for (size_t i = 0; i < configs.size(); ++i) {
        if (static_cast<int>(i) == target_index) continue;
        if (config_string(configs[i], "name") == candidate) {
          collision = true;
          break;
        }
      }
      if (!collision) new_name = candidate;
    }
    updated.set("name", Json(new_name));
  }
  Json rebuilt = Json::array();
  for (size_t i = 0; i < configs.size(); ++i)
    rebuilt.push(static_cast<int>(i) == target_index ? updated : configs[i]);
  doc.set("configurations", std::move(rebuilt));
  fs::create_directories(io_path(from_path(fs::path(to_path(root)) / ".quanta")), ec);
  if (ec) return fail("无法创建 .quanta 目录：" + ec.message());
  if (!write_all(primary, doc.dump_pretty(2) + "\n"))
    return fail("写入 launch.json 失败：" + primary);
  if (resulting_name) *resulting_name = new_name;
  return true;
}

bool set_python_interpreter(const std::string& workspace_root, const std::string& path,
                            std::string* error) {
  if (error) error->clear();
  const auto fail = [&](const std::string& message) {
    if (error) *error = message;
    return false;
  };
  const std::string root = abs_normal(workspace_root.empty() ? "." : workspace_root);
  const std::string primary = launch_config_path(root);
  const std::string legacy = from_path(fs::path(to_path(root)) / ".vscode" / "launch.json");
  std::error_code ec;
  bool exists = fs::is_regular_file(io_path(primary), ec) && !ec;
  std::string read_path = primary;
  if (!exists) {
    ec.clear();
    if (fs::is_regular_file(io_path(legacy), ec) && !ec && !trim_copy(read_all(legacy)).empty()) {
      exists = true;
      read_path = legacy;
    }
  }
  Json doc = Json::object();
  if (exists) {
    const std::string text = read_all(read_path);
    std::string parse_error;
    doc = Json::parse(text, &parse_error);
    if (!parse_error.empty()) return fail("launch.json 解析失败，未写入：" + parse_error);
    if (!doc.is_object()) return fail("launch.json 根必须是 JSON 对象，未写入");
  } else {
    if (trim_copy(path).empty()) return true;  // 没有配置文件也无需清除
    doc.set("version", Json("0.2.0"));
    doc.set("configurations", Json::array());
  }
  const std::string value = trim_copy(path);
  if (value.empty()) {
    // Json 没有 erase；重建对象以移除顶层键。
    Json rebuilt = Json::object();
    if (const auto* items = doc.object_items())
      for (const auto& [key, field] : *items)
        if (key != "pythonInterpreter") rebuilt.set(key, field);
    doc = std::move(rebuilt);
  } else {
    doc.set("pythonInterpreter", Json(value));
  }
  fs::create_directories(io_path(from_path(fs::path(to_path(root)) / ".quanta")), ec);
  if (ec) return fail("无法创建 .quanta 目录：" + ec.message());
  if (!write_all(primary, doc.dump_pretty(2) + "\n"))
    return fail("写入 launch.json 失败：" + primary);
  return true;
}

bool set_python_interpreter(Vfs& vfs, const std::string& workspace_root, const std::string& path,
                            std::string* error) {
  if (error) error->clear();
  const auto fail = [&](const std::string& message) {
    if (error) *error = message;
    return false;
  };
  const std::string root = vfs.normalize_path(workspace_root.empty() ? "." : workspace_root);
  const std::string primary = vfs.join_path(vfs.join_path(root, ".quanta"), "launch.json");
  const std::string legacy = vfs.join_path(vfs.join_path(root, ".vscode"), "launch.json");
  auto read_nonempty = [&](const std::string& p, std::string& out) {
    out.clear();
    if (!vfs.stat(p).is_regular) return false;
    if (!vfs.read_file(p, out)) return false;
    return !trim_copy(out).empty();
  };
  std::string text;
  const std::string read_path = read_nonempty(primary, text) ? primary : legacy;
  bool exists = !trim_copy(text).empty();
  Json doc = Json::object();
  if (exists) {
    std::string parse_error;
    doc = Json::parse(text, &parse_error);
    if (!parse_error.empty()) return fail("launch.json 解析失败，未写入：" + parse_error);
    if (!doc.is_object()) return fail("launch.json 根必须是 JSON 对象，未写入");
  } else {
    if (trim_copy(path).empty()) return true;
    doc.set("version", Json("0.2.0"));
    doc.set("configurations", Json::array());
  }
  const std::string value = trim_copy(path);
  if (value.empty()) {
    Json rebuilt = Json::object();
    if (const auto* items = doc.object_items())
      for (const auto& [key, field] : *items)
        if (key != "pythonInterpreter") rebuilt.set(key, field);
    doc = std::move(rebuilt);
  } else {
    doc.set("pythonInterpreter", Json(value));
  }
  if (!vfs.mkdir_p(vfs.join_path(root, ".quanta"))) return fail("无法创建 .quanta 目录");
  if (!vfs.write_file_atomic(primary, doc.dump_pretty(2) + "\n", error))
    return fail("写入 launch.json 失败：" + primary);
  return true;
}

}  // namespace core
