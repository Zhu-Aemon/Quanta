#include "core/build.h"

#include <filesystem>
#include <system_error>

#include "core/file.h"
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
  ProjectBuild plan;
  plan.kind = ProjectBuild::Kind::CMake;
  plan.name = "CMake";
  plan.root = root;
  const std::string qroot = shell::quote(root);
  const std::string qbuild = shell::quote(from_path(build_dir));
  const bool configured = is_file(build_dir / "CMakeCache.txt");
  if (clean && configured) {
    // --clean-first 比删除 build 目录稳：用户可能把生成器/工具链配置放在里面。
    plan.command = "cmake --build " + qbuild + " --clean-first --parallel";
    return plan;
  }
  std::string configure = "cmake -S " + qroot + " -B " + qbuild +
                          " -DCMAKE_BUILD_TYPE=Debug -DCMAKE_EXPORT_COMPILE_COMMANDS=ON";
  // 只有全新配置才能选生成器；已有 cache 时加 -G 会因为生成器不匹配直接失败。
  if (!configured && ninja_available) configure += " -G Ninja";
  plan.command = configure + " && cmake --build " + qbuild + " --parallel";
  return plan;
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

}  // namespace core
