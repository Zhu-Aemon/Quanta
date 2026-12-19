#include "core/build.h"

#include <cctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#include "core/file.h"
#include "core/launch_config.h"
#include "core/shell.h"

namespace core {
namespace {

bool is_file(const std::filesystem::path& path) {
  std::error_code ec;
  const bool ok = std::filesystem::is_regular_file(path, ec);
  return ok && !ec;
}

ProjectBuild cmake_plan(const std::string& root, const std::filesystem::path& build_dir,
                        bool ninja_available, bool clean) {
  CmakeContext context;
  context.cmake_lists = from_path(std::filesystem::path(root) / "CMakeLists.txt");
  context.source_dir = root;
  context.build_directory = from_path(build_dir);
  ProjectBuild built = plan_cmake_build(context, ninja_available, clean);
  built.name = "CMake";
  built.root = root;
  return built;
}

ProjectBuild make_plan(const std::string& root, bool clean) {
  ProjectBuild plan;
  plan.kind = ProjectBuild::Kind::Make;
  plan.name = "Make";
  plan.root = root;
  const std::string qroot = shell::quote(root);
  plan.command = clean ? "make -C " + qroot + " clean && make -C " + qroot + " -j"
                       : "make -C " + qroot + " -j";
  return plan;
}

ProjectBuild plan(const std::string& root, bool ninja_available, bool clean) {
  ProjectBuild plan;
  if (root.empty()) {
    plan.error = "还没有打开工作区，无法确定构建目录";
    return plan;
  }
  std::error_code ec;
  const std::filesystem::path dir =
      std::filesystem::absolute(to_path(root), ec).lexically_normal();
  if (ec) {
    plan.error = "工作区路径无效：" + root;
    return plan;
  }
  const std::string abs = from_path(dir);
  if (is_file(dir / "CMakeLists.txt"))
    return cmake_plan(abs, dir / "build", ninja_available, clean);
  if (is_file(dir / "Makefile") || is_file(dir / "makefile") || is_file(dir / "GNUmakefile"))
    return make_plan(abs, clean);
  plan.error =
      "工作区里没有 CMakeLists.txt 或 Makefile；可以先用「编译当前文件」(Ctrl+Alt+B)，"
      "或在 .vscode/tasks.json 里定义构建任务";
  return plan;
}

}  // namespace

ProjectBuild plan_project_build(const std::string& root, bool ninja_available) {
  return plan(root, ninja_available, false);
}

ProjectBuild plan_project_rebuild(const std::string& root, bool ninja_available) {
  return plan(root, ninja_available, true);
}

CmakeContext resolve_cmake_context(const std::string& cmake_lists,
                                   const std::string& build_directory,
                                   const std::string& build_type,
                                   const std::string& build_target) {
  CmakeContext context;
  if (cmake_lists.empty()) return context;
  std::error_code ec;
  std::filesystem::path lists = to_path(cmake_lists);
  if (lists.is_relative()) lists = std::filesystem::absolute(lists, ec);
  if (ec) lists = to_path(cmake_lists);
  lists = lists.lexically_normal();
  context.cmake_lists = from_path(lists);
  context.source_dir = from_path(lists.parent_path());
  if (build_directory.empty()) {
    context.build_directory = from_path(lists.parent_path() / "build");
  } else {
    std::filesystem::path build = to_path(build_directory);
    if (build.is_relative()) build = lists.parent_path() / build;
    context.build_directory = from_path(build.lexically_normal());
  }
  context.build_type = build_type;
  context.build_target = build_target;
  return context;
}

std::string read_cmake_cache_value(const std::string& build_directory,
                                   const std::string& prefix) {
  if (build_directory.empty()) return {};
  std::error_code ec;
  const std::filesystem::path cache =
      to_path(build_directory) / "CMakeCache.txt";
  if (!is_file(cache)) return {};
  std::ifstream in(io_path(from_path(cache)));
  if (!in) return {};
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.rfind(prefix, 0) != 0) continue;
    const size_t eq = line.find('=');
    if (eq == std::string::npos) return {};
    std::string value = line.substr(eq + 1);
    const size_t first = value.find_first_not_of(" \t");
    if (first == std::string::npos) return {};
    return value.substr(first);
  }
  return {};
}

std::string read_cmake_cache_build_type(const std::string& build_directory) {
  return read_cmake_cache_value(build_directory, "CMAKE_BUILD_TYPE:");
}

/// 规整成绝对、无尾斜杠的路径，便于比较两个 CMakeCache 里的目录字段。
std::string normalize_cache_dir(const std::string& raw) {
  if (raw.empty()) return {};
  std::error_code ec;
  std::filesystem::path path = to_path(raw);
  if (path.is_relative()) path = std::filesystem::absolute(path, ec);
  path = path.lexically_normal();
  std::string text = from_path(path);
  // Windows 上 CMake 写的是正斜杠、可能大小写也不一致，统一成小写正斜杠再比较。
  for (char& c : text) {
    if (c == '\\') c = '/';
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  while (text.size() > 1 && text.back() == '/') text.pop_back();
  return text;
}

namespace {

bool cmake_inputs_newer_than_cache(const std::string& source_dir, const std::string& build_dir,
                                   const std::string& cmake_lists) {
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path cache = to_path(build_dir) / "CMakeCache.txt";
  const auto cache_time = fs::last_write_time(cache, ec);
  if (ec) return true;
  const fs::path src = to_path(source_dir);
  const fs::path bld = to_path(build_dir);
  if (!fs::is_directory(src, ec) || ec) return false;
  // 只看 CMakeLists.txt 与 *.cmake；跳过构建目录、.git 和隐藏目录，避免扫描出无关文件。
  std::vector<fs::path> level{src};
  for (int depth = 0; depth < 8 && !level.empty(); ++depth) {
    std::vector<fs::path> next;
    for (const fs::path& dir : level) {
      for (const auto& de : fs::directory_iterator(dir, ec)) {
        if (ec) break;
        const fs::path p = de.path();
        const std::string name = from_path(p.filename());
        if (name == ".git" || name == "CMakeFiles" || (!name.empty() && name[0] == '.')) continue;
        if (de.is_directory(ec) && !ec) {
          if (name == "build" || name == "build-release" || name == "build-tests" ||
              (!bld.empty() && p.lexically_normal() == bld.lexically_normal()))
            continue;
          next.push_back(p);
        } else if (!ec && (name == "CMakeLists.txt" ||
                           (name.size() > 6 && name.compare(name.size() - 6, 6, ".cmake") == 0))) {
          const auto t = fs::last_write_time(p, ec);
          if (!ec && t > cache_time) return true;
        }
      }
      ec.clear();
    }
    level = std::move(next);
  }
  (void)cmake_lists;
  return false;
}

}  // namespace

ProjectBuild plan_cmake_build(const CmakeContext& context, bool ninja_available, bool clean) {
  ProjectBuild plan;
  plan.kind = ProjectBuild::Kind::CMake;
  plan.name = "CMake";
  plan.root = context.source_dir;
  if (context.cmake_lists.empty() || !is_file(to_path(context.cmake_lists))) {
    plan.error = context.cmake_lists.empty()
                     ? "没有指定 CMakeLists.txt"
                     : "找不到 CMakeLists.txt：" + context.cmake_lists;
    return plan;
  }
  const std::filesystem::path lists = to_path(context.cmake_lists);
  const std::string source_dir =
      context.source_dir.empty() ? from_path(lists.parent_path()) : context.source_dir;
  const std::string build_dir = context.build_directory.empty()
                                    ? from_path(lists.parent_path() / "build")
                                    : context.build_directory;
  plan.root = source_dir;
  const std::string qroot = shell::quote(source_dir);
  const std::string qbuild = shell::quote(build_dir);
  const bool configured = is_file(to_path(build_dir) / "CMakeCache.txt");
  const std::string wanted_type = context.build_type;
  const std::string cached_type =
      configured ? read_cmake_cache_build_type(build_dir) : std::string();
  // 已有 cache 可能是在容器里编出来的（如 /src/build），源码目录和构建目录都对不上；
  // 此时直接 --build 只会得到一条难懂的 CMake 报错，得先清掉坏 cache 再重新配置。
  const std::string cached_home =
      configured ? read_cmake_cache_value(build_dir, "CMAKE_HOME_DIRECTORY:") : std::string();
  const std::string cached_dir =
      configured ? read_cmake_cache_value(build_dir, "CMAKE_CACHEFILE_DIR:") : std::string();
  const bool stale_cache =
      (!cached_home.empty() && normalize_cache_dir(cached_home) != normalize_cache_dir(source_dir)) ||
      (!cached_dir.empty() && normalize_cache_dir(cached_dir) != normalize_cache_dir(build_dir));
  // 只有 CMakeLists / *.cmake 比 CMakeCache 新、换了构建类型、或 cache 坏/缺失时才重新配置；
  // 否则直接增量构建，避免每次 F7 都重配并重刷 C++20 dyndep。
  const bool cmake_changed =
      configured && !stale_cache &&
      cmake_inputs_newer_than_cache(source_dir, build_dir, context.cmake_lists);
  const bool type_changed =
      configured && !wanted_type.empty() && !cached_type.empty() && cached_type != wanted_type;
  const bool reconfigure = stale_cache || !configured || cmake_changed || type_changed;
  auto build_command = [&]() {
    std::string cmd = "cmake --build " + qbuild;
    if (clean) cmd += " --clean-first";
    if (!context.build_target.empty()) {
      std::string target = context.build_target;
      for (char& c : target) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      if (target != "all") cmd += " --target " + shell::quote(context.build_target);
    }
    if (!wanted_type.empty()) cmd += " --config " + shell::quote(wanted_type);
    cmd += " --parallel";
    return cmd;
  };
  if (!reconfigure) {
    plan.command = build_command();
    return plan;
  }
  const std::string type_arg = wanted_type.empty() ? "Debug" : wanted_type;
  std::string configure;
  if (stale_cache) {
    // 用 cmake -E rm 而不是 rm -rf / rmdir：三端和任意生成器都能跑。
    configure += "cmake -E rm -f " +
                 shell::quote(from_path(to_path(build_dir) / "CMakeCache.txt")) + " && cmake -E rm -rf " +
                 shell::quote(from_path(to_path(build_dir) / "CMakeFiles")) + " && ";
  }
  configure += "cmake -S " + qroot + " -B " + qbuild;
  // 只有全新配置才能选生成器；已有 cache 时加 -G 会因为生成器不匹配直接失败。
  if ((!configured || stale_cache) && ninja_available) configure += " -G Ninja";
  // 已有 cache 且没指定类型时不传 CMAKE_BUILD_TYPE，保留用户缓存的 Release/Debug。
  if (!configured || stale_cache || !wanted_type.empty())
    configure += " -DCMAKE_BUILD_TYPE=" + type_arg;
  configure += " -DCMAKE_EXPORT_COMPILE_COMMANDS=ON";
  // 每次构建都先按最新 CMakeLists 重新生成；把 option() 的缓存项解绑，改了默认值也能生效。
  if (configured && !stale_cache) {
    for (const std::string& name : discover_cmake_option_names(context.cmake_lists))
      configure += " -U " + shell::quote(name);
  }
  plan.command = configure + " && " + build_command();
  return plan;
}

ProjectBuild plan_project_build_at(const std::string& cmake_lists,
                                   const std::string& build_directory, bool ninja_available,
                                   bool clean, const std::string& build_type,
                                   const std::string& build_target) {
  return plan_cmake_build(
      resolve_cmake_context(cmake_lists, build_directory, build_type, build_target),
      ninja_available, clean);
}

}  // namespace core
