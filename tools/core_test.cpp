// 核心文档自测：编码、重载、行尾、保存失败保护与本地历史。
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <random>
#include <string>
#include <thread>

#include "core/dap_client.h"
#include "core/header_switch.h"
#include "core/diff.h"
#include "core/build.h"
#include "core/csv.h"
#include "core/document.h"
#include "core/file.h"
#include "core/frame_pacer.h"
#include "core/git_model.h"
#include "core/fs_tree.h"
#include "core/highlight.h"
#include "core/ipython_bridge.h"
#include "core/launch_config.h"
#include "core/languages/builtin.h"
#include "core/lsp_client.h"
#include "core/python_env.h"
#include "core/shell.h"
#include "core/paths.h"
#include "core/python_complete.h"
#include "core/remote_mux.h"
#include "core/search.h"
#include "core/shell.h"
#include "core/text.h"
#include "core/vfs.h"
#include "core/vt_terminal.h"

namespace {

namespace fs = std::filesystem;
int g_failed = 0;

void check(bool ok, const char* what) {
  std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
  if (!ok) ++g_failed;
}

void write_bytes(const fs::path& path, const std::string& bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::string read_bytes(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

struct TempDir {
  fs::path path;

  TempDir() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path = fs::temp_directory_path() / ("quanta-core-test-" + std::to_string(stamp));
    fs::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

void test_invalid_utf8_is_sanitized(const fs::path& dir) {
  core::Document::set_codec({});
  const fs::path file = dir / "invalid.txt";
  const std::string raw{'a', static_cast<char>(0xFF), 'b'};
  write_bytes(file, raw);
  const core::Document doc = core::Document::open(file.string());
  check(doc.text() == "a\xEF\xBF\xBD" "b", "无转换器时非法 UTF-8 替换为 U+FFFD");
  check(doc.encoding() == "UTF-8", "非法 UTF-8 兜底后编码标记保持 UTF-8");
}

void test_utf8_bom_roundtrip(const fs::path& dir) {
  core::Document::set_codec({});
  const fs::path file = dir / "utf8-bom.txt";
  const std::string bom = "\xEF\xBB\xBF";
  write_bytes(file, bom + "中文\n");
  core::Document doc = core::Document::open(file.string());
  check(doc.text() == "中文\n" && doc.encoding() == "UTF-8",
        "UTF-8 BOM 不进入编辑正文且编码保持 UTF-8");
  doc.insert(doc.text().size(), "!");
  doc.save();
  check(read_bytes(file) == bom + "中文\n!", "编辑保存后保留原 UTF-8 BOM");
  write_bytes(file, bom + "重载\n");
  doc.reload();
  check(doc.text() == "重载\n", "外部重载同样剥离 UTF-8 BOM");
  doc.insert(doc.text().size(), "!");
  doc.save();
  check(read_bytes(file) == bom + "重载\n!", "重载后保存仍保留 UTF-8 BOM");
  doc.set_utf8_bom(false);
  doc.save();
  check(read_bytes(file) == "重载\n!" && doc.text() == "重载\n!",
        "移除 BOM 只改变磁盘元数据而不修改正文");
  doc.set_utf8_bom(true);
  doc.save();
  check(read_bytes(file) == bom + "重载\n!", "可重新添加 UTF-8 BOM 并正常保存");
}

void test_reload_preserves_gbk(const fs::path& dir) {
  const std::string raw("\xD6\xD0\xCE\xC4\r\n", 6);
  core::Document::set_codec([](const std::string&, const std::string& data, bool to_utf8) {
    const std::string gbk("\xD6\xD0\xCE\xC4\r\n", 6);
    if (to_utf8) return data == gbk ? std::string("中文\r\n") : std::string();
    return data == "中文\r\n" ? gbk : std::string();
  });
  const fs::path file = dir / "gbk.txt";
  write_bytes(file, raw);
  core::Document doc = core::Document::open(file.string());
  check(doc.encoding() == "GBK", "非法 UTF-8 自动按 GB18030 解码");
  doc.reload();
  check(doc.text() == "中文\n", "重新加载 GBK 不会把中文替换成乱码");
  check(doc.eol() == "\r\n", "重新加载保留 CRLF 行尾");
  check(doc.line_count() == 2, "CRLF 归一化后的行索引正确");
}

void test_failed_encoding_never_overwrites(const fs::path& dir) {
  const std::string raw("\xD6\xD0\xCE\xC4", 4);
  core::Document::set_codec([](const std::string&, const std::string& data, bool to_utf8) {
    const std::string gbk("\xD6\xD0\xCE\xC4", 4);
    if (to_utf8) return data == gbk ? std::string("中文") : std::string();
    return data == "中文" ? gbk : std::string();
  });
  const fs::path file = dir / "protected.txt";
  write_bytes(file, raw);
  core::Document doc = core::Document::open(file.string());
  doc.insert(doc.text().size(), "!");
  bool rejected = false;
  try {
    doc.save();
  } catch (const std::runtime_error&) {
    rejected = true;
  }
  check(rejected, "目标编码转换失败时保存明确失败");
  check(read_bytes(file) == raw, "编码失败不会用 UTF-8 覆盖原文件");
  check(doc.dirty(), "保存失败后保留未保存标记");

  doc.splice(0, doc.text().size(), "");
  doc.save();
  check(read_bytes(file).empty(), "非 UTF-8 空文档仍能正常保存");
}

void test_interrupted_write_preserves_original(const fs::path& dir) {
  const fs::path file = dir / "atomic.txt";
  write_bytes(file, "atomic-original");
  core::Document doc = core::Document::open(file.string());
  doc.splice(0, doc.text().size(), "atomic-updated");
  core::Document::set_writer([](const std::string& path, const std::string& bytes) {
    write_bytes(path, bytes.substr(0, 3));
    throw std::runtime_error("injected partial write");
  });
  bool rejected = false;
  try {
    doc.save();
  } catch (const std::runtime_error&) {
    rejected = true;
  }
  check(rejected, "临时文件部分写入失败会明确报告");
  check(read_bytes(file) == "atomic-original", "写入中途失败不会截断原文件");
  check(doc.dirty(), "临时文件写入失败后保留未保存标记");
  const auto no_sidecars = [&dir] {
    for (const auto& entry : fs::directory_iterator(dir))
      if (entry.path().filename().string().find("atomic.txt.quanta-") == 0) return false;
    return true;
  };
  check(no_sidecars(), "写入失败后清理临时文件");

  core::Document::set_writer({});
  doc.save();
  check(read_bytes(file) == "atomic-updated", "故障恢复后可通过同一文档重新保存");
  check(!doc.dirty() && no_sidecars(), "成功保存清理临时文件并更新脏标记");
}

void test_history_snapshots_do_not_collide(const fs::path& dir) {
  core::Document::set_codec({});
  const fs::path file = dir / "history.txt";
  const fs::path history = dir / "history";
  write_bytes(file, "first");
  core::Document doc = core::Document::open(file.string());
  doc.set_history_dir(history.string());
  doc.insert(doc.text().size(), "-second");
  doc.save();
  doc.insert(doc.text().size(), "-third");
  doc.save();

  int snapshots = 0;
  bool has_first = false;
  bool has_second = false;
  for (const auto& entry : fs::directory_iterator(history)) {
    if (!entry.is_regular_file()) continue;
    ++snapshots;
    const std::string bytes = read_bytes(entry.path());
    has_first = has_first || bytes == "first";
    has_second = has_second || bytes == "first-second";
  }
  check(snapshots == 2, "同一秒连续保存生成两个历史版本");
  check(has_first && has_second, "历史版本内容不会被后一次保存覆盖");
}

void test_normalize_save_text() {
  check(core::normalize_save_text("a  \nb\t\nc", true, true) == "a\nb\nc\n",
        "保存规整：删行尾空格/制表符并补最终换行");
  check(core::normalize_save_text("a  \r\nb\t\r\n", true, false) == "a\r\nb\r\n",
        "保存规整：保留 CRLF");
  check(core::normalize_save_text("a\n", false, true) == "a\n", "保存规整：已有最终换行不重复加");
  check(core::normalize_save_text("", true, true).empty(), "保存规整：空文件不加换行");
  check(core::normalize_save_text("a\n\n", true, true) == "a\n\n", "保存规整：保留空行");
}

void test_search_files(const fs::path& dir) {
  const fs::path root = dir / "search";
  fs::create_directories(root / "node_modules");
  write_bytes(root / "a.cpp", "target one\n" + std::string(40, 'x') + "中文target尾\n");
  write_bytes(root / "b.py", "target two\n");
  const std::string binary{'t', 'a', 'r', 'g', 'e', 't', '\0', 'x'};
  write_bytes(root / "binary.dat", binary);
  write_bytes(root / "node_modules" / "ignored.cpp", "target ignored\n");
  const std::vector<std::string> paths = core::list_search_files({root.string()});
  check(paths.size() == 3, "后台目录遍历跳过依赖目录并保留文本候选");
  const auto root_for = [&root](const std::string&) { return root.string(); };
  const core::SearchResult result = core::search_files(paths, "target", root_for, 200, 42);
  check(result.hits.size() == 3 && !result.truncated && !result.cancelled,
        "后台搜索收集多行命中并排除二进制文件");
  check(result.hits.size() > 1 && result.hits[1].text == std::string(40, 'x'),
        "搜索预览按字节限量时不切断 UTF-8 字符");
  const core::SearchResult capped = core::search_files(paths, "target", root_for, 2);
  check(capped.hits.size() == 2 && capped.truncated, "搜索达到上限后停止并保留截断标记");
  const core::SearchResult none = core::search_files(paths, "not-present", root_for);
  check(none.hits.empty() && !none.truncated, "无匹配搜索返回空结果且不误报截断");
  const std::string new_path = (root / "new.cpp").string();
  const std::vector<core::SearchDocument> documents{
      {(root / "a.cpp").string(), "memory target\n"}, {new_path, "fresh target\n"}};
  std::vector<std::string> memory_paths = paths;
  memory_paths.push_back(new_path);
  const core::SearchResult stale =
      core::search_files(memory_paths, "target one", root_for, 200, 120, {}, documents);
  check(stale.hits.empty(), "脏文档搜索不会再读同路径的旧磁盘内容");
  const core::SearchResult memory =
      core::search_files(memory_paths, "memory", root_for, 200, 120, {}, documents);
  check(memory.hits.size() == 1 && memory.hits[0].text == "memory target",
        "后台搜索读取未保存文档快照");
  const core::SearchResult fresh =
      core::search_files(memory_paths, "fresh", root_for, 200, 120, {}, documents);
  check(fresh.hits.size() == 1 && fresh.hits[0].path == new_path,
        "尚未落盘的新文件也能被全局搜索");
  const fs::path words = root / "words.txt";
  write_bytes(words, "Target\ntarget\ntargeter\n");
  const core::SearchResult loose = core::search_files({words.string()}, "target", root_for);
  check(loose.hits.size() == 3, "搜索默认不区分大小写，与 VS Code 和查找栏一致");
  const core::SearchOptions sensitive_options{true, false};
  const core::SearchResult sensitive =
      core::search_files({words.string()}, "target", root_for, 200, 120, {}, {}, sensitive_options);
  check(sensitive.hits.size() == 2, "打开 Aa 后区分大小写且允许词内命中");
  const core::SearchOptions whole{true, true};
  const core::SearchResult whole_result =
      core::search_files({words.string()}, "target", root_for, 200, 120, {}, {}, whole);
  check(whole_result.hits.size() == 1 && whole_result.hits[0].col == 0,
        "全词匹配排除 targeter 并保留准确列号");
  const core::SearchOptions insensitive{false, true};
  const core::SearchResult insensitive_result =
      core::search_files({words.string()}, "target", root_for, 200, 120, {}, {}, insensitive);
  check(insensitive_result.hits.size() == 2 && insensitive_result.hits[0].col == 0,
        "忽略大小写与全词匹配可同时启用");
  const core::SearchOptions regex{true, false, true};
  const core::SearchResult regex_result =
      core::search_files({words.string()}, "targe.", root_for, 200, 120, {}, {}, regex);
  check(regex_result.hits.size() == 2 && regex_result.error.empty(),
        "正则搜索按表达式返回匹配行");
  const core::SearchOptions regex_whole{true, true, true};
  const core::SearchResult regex_whole_result =
      core::search_files({words.string()}, "targe.", root_for, 200, 120, {}, {}, regex_whole);
  check(regex_whole_result.hits.size() == 1 && regex_whole_result.hits[0].line == 2,
        "正则与全词匹配可同时启用");
  const core::SearchResult invalid =
      core::search_files({words.string()}, "[", root_for, 200, 120, {}, {}, regex);
  check(invalid.hits.empty() && !invalid.error.empty(), "无效正则返回错误而不是无匹配");
  bool risky_patterns = true;
  for (const char* pattern : {"(a+)+$", "(a*)*$", "(a|a)*$", "(a|aa)*$"})
    risky_patterns = risky_patterns && !core::regex_safety_error(pattern).empty();
  check(risky_patterns, "嵌套量词和重叠分支被识别为高风险正则");
  bool safe_patterns = true;
  for (const char* pattern : {"([a-z]+)([0-9]+)", "(a|b)*", "(ab)+", "(a+){2}",
                              "(?=a|b)", "x*"})
    safe_patterns = safe_patterns && core::regex_safety_error(pattern).empty();
  check(safe_patterns, "常用正则和固定重复不会被风险保护误拦截");
  const core::SearchDocument dangerous_doc{"dangerous.cpp", "aaaaaaaaaaaaaaaaaaaaaaaab\n"};
  const core::SearchResult dangerous = core::search_files(
      {dangerous_doc.path}, "(a+)+$", root_for, 200, 120, {}, {dangerous_doc}, regex);
  check(dangerous.hits.empty() && !dangerous.error.empty(),
        "高风险正则搜索返回明确错误而不执行回溯");
  const core::SearchDocument group_doc{"groups.cpp", "abc123\n"};
  const core::SearchResult group_hits = core::search_files(
      {group_doc.path}, "([a-z]+)([0-9]+)", root_for, 200, 120, {}, {group_doc}, regex_whole);
  check(group_hits.hits.size() == 1 && group_hits.hits[0].groups.size() == 3 &&
            group_hits.hits[0].groups[1] == "abc" && group_hits.hits[0].groups[2] == "123",
        "全词包装不会占用用户正则捕获组编号");
  const core::ReplaceResult expanded = core::replace_search_hits(
      "abc123", group_hits.hits, "$2-$1-${1}-$$-\\n");
  check(expanded.text == "123-abc-abc-$-\n" && expanded.replacements == 1,
        "正则替换展开捕获组、美元符和换行转义");
  const core::SearchDocument multi_doc{"multi.cpp", "target target\n"};
  const core::SearchResult multi =
      core::search_files({multi_doc.path}, "target", root_for, 200, 120, {}, {multi_doc});
  const core::SearchResult multi_regex =
      core::search_files({multi_doc.path}, "targe.", root_for, 200, 120, {}, {multi_doc}, regex);
  check(multi.hits.size() == 2 && multi.hits[0].col == 0 && multi.hits[1].col == 7 &&
            multi_regex.hits.size() == 2,
        "普通与正则搜索分别返回同一行的多处命中");
  check(multi.hits[1].length == 6 && multi.hits[1].preview_col == 7 &&
            multi_regex.hits[1].length == 6 && multi_regex.hits[1].preview_col == 7,
        "普通与正则命中都保留高亮长度和预览列号");
  std::vector<std::string> many_paths;
  std::vector<core::SearchDocument> many_docs;
  for (int i = 0; i < 20; ++i) {
    const std::string path = "many_" + std::to_string(i) + ".cpp";
    many_paths.push_back(path);
    many_docs.push_back({path, "a target\nb target\n"});
  }
  const core::SearchResult many =
      core::search_files(many_paths, "target", root_for, 200, 120, {}, many_docs);
  bool many_ordered = many.hits.size() == 40;
  for (size_t i = 0; many_ordered && i < many.hits.size(); ++i) {
    if (many.hits[i].path != many_paths[i / 2] || many.hits[i].line != static_cast<int>(i % 2) + 1)
      many_ordered = false;
  }
  check(many_ordered, "并行搜索按文件与行顺序合并结果");
  const core::SearchDocument empty_doc{"empty.cpp", "ab\n"};
  const core::SearchResult zero =
      core::search_files({empty_doc.path}, "x*", root_for, 200, 120, {}, {empty_doc}, regex);
  check(zero.hits.size() == 3 && zero.hits[0].col == 0 && zero.hits[1].col == 1 &&
            zero.hits[2].col == 2,
        "零长度正则逐列前进且在行尾停止");
  const core::SearchResult anchors =
      core::search_files({empty_doc.path}, "^|$", root_for, 200, 120, {}, {empty_doc}, regex);
  check(anchors.hits.size() == 2 && anchors.hits[0].col == 0 && anchors.hits[1].col == 2,
        "零长度锚点不会把子区间误判为新行开头");
  const core::ReplaceResult replaced = core::replace_search_hits("target target", multi.hits, "X");
  check(replaced.text == "X X" && replaced.replacements == 2,
        "全局替换按倒序修改同一行的多处命中");
  const core::ReplaceResult literal =
      core::replace_search_hits("target target", multi.hits, "$1");
  check(literal.text == "$1 $1" && literal.replacements == 2,
        "普通文本替换保留美元变量字面含义");
  const core::ReplaceResult stale_replace =
      core::replace_search_hits("target changed", multi.hits, "X");
  check(stale_replace.text == "X changed" && stale_replace.replacements == 1,
        "替换前重新校验并跳过已变化的命中");
  const core::ReplaceResult inserted = core::replace_search_hits("ab", anchors.hits, "_");
  check(inserted.text == "_ab_" && inserted.replacements == 2,
        "零长度匹配在首尾安全插入替换文本");
  const fs::path roundtrip = root / "roundtrip.cpp";
  write_bytes(roundtrip, "target target");
  core::Document document = core::Document::open(roundtrip.string());
  const core::SearchResult document_hits =
      core::search_files({roundtrip.string()}, "target", root_for);
  const core::ReplaceResult saved =
      core::replace_search_hits(document.text(), document_hits.hits, "X");
  document.begin_edit_group();
  document.splice(0, document.text().size(), saved.text);
  document.end_edit_group();
  document.save();
  check(core::Document::open(roundtrip.string()).text() == "X X",
        "替换后的文档通过正式保存路径落盘");
  document.begin_edit_group();
  document.splice(0, document.text().size(), "target target");
  document.end_edit_group();
  document.save();
  check(core::Document::open(roundtrip.string()).text() == "target target",
        "全局替换备份可经正式保存路径恢复");
  const core::SearchResult cancelled =
      core::search_files(paths, "target", root_for, 200, 120, [] { return true; });
  check(cancelled.cancelled && cancelled.hits.empty(), "取消回调立即终止后台搜索");

  // 保留大小写：命中文本的形态决定替换串的大小写。
  check(core::apply_match_case("value", "Target") == "Value", "首字母大写命中把替换串首字母大写");
  check(core::apply_match_case("VALUE", "target") == "value", "全小写命中把替换串转小写");
  check(core::apply_match_case("value", "TARGET") == "VALUE", "全大写命中把替换串转大写");
  check(core::apply_match_case("value", "TARGet") == "value", "混合大小写命中保持替换串原样");
  check(core::apply_match_case("值X值", "target") == "值x值",
        "保留大小写只处理 ASCII 字母，不碰中文");
  const fs::path casing = root / "casing.txt";
  write_bytes(casing, "Target target TARGET\n");
  const core::SearchOptions insensitive_any{false, false, false, true};
  const core::SearchResult casing_hits = core::search_files(
      {casing.string()}, "target", root_for, 200, 120, {}, {}, insensitive_any);
  const core::ReplaceResult cased =
      core::replace_search_hits("Target target TARGET\n", casing_hits.hits, "value", true);
  check(casing_hits.hits.size() == 3 && cased.text == "Value value VALUE\n",
        "全局替换启用保留大小写时按每个命中分别适配");
  const core::ReplaceResult uncased =
      core::replace_search_hits("Target target TARGET\n", casing_hits.hits, "value", false);
  check(uncased.text == "value value value\n", "关闭保留大小时替换串保持原样");
}

void test_search_excludes(const fs::path& dir) {
  check(core::glob_match("**/build", "build") && core::glob_match("**/build", "a/build"),
        "**/ 开头的排除规则也能命中根目录下的同名目录");
  check(core::glob_match("build", "x/build") && core::glob_match("*.log", "a/b.log") &&
            !core::glob_match("*.log", "a/b.log.txt"),
        "不含斜杠的模式按文件名匹配");
  check(core::glob_match("src/*.cpp", "src/a.cpp") && !core::glob_match("src/*.cpp", "src/inc/a.cpp"),
        "单个星号不跨目录");
  check(core::glob_match("src/**/a.cpp", "src/x/y/a.cpp") &&
            core::glob_match("src/**/a.cpp", "src/a.cpp"),
        "** 跨目录且允许零级目录");
  check(!core::glob_match("a?b", "a/b") && core::glob_match("a?b", "axb"),
        "问号只匹配同一个目录段内的单个字符");

  const std::vector<std::string> globs{"**/build", "*.log", "cache/", "!cache/keep"};
  check(core::path_excluded("build", true, globs) && core::path_excluded("x/build", true, globs),
        "排除规则命中目录本身");
  check(core::path_excluded("other.log", false, globs), "排除规则命中文件名后缀");
  check(!core::path_excluded("cache", false, globs), "末尾斜杠只排除目录，不排除同名文件");
  check(!core::path_excluded("cache/keep", false, globs), "! 前缀把更窄的路径重新包含");

  const fs::path root = dir / "exclude-search";
  fs::create_directories(root / "build");
  fs::create_directories(root / "logs");
  write_bytes(root / "keep.cpp", "target\n");
  write_bytes(root / "build" / "skip.cpp", "target\n");
  write_bytes(root / "logs" / "old.log", "target\n");
  write_bytes(root / "logs" / "keep.txt", "target\n");
  check(core::path_included("src/a/b.cpp", {"src/"}) && !core::path_included("test/a.cpp", {"src/"}),
        "包含规则末尾斜杠匹配整棵子树");
  check(core::path_included("a.cpp", {"*.cpp", "!b*.cpp"}) &&
            !core::path_included("b.cpp", {"*.cpp", "!b*.cpp"}),
        "包含规则的 ! 前缀可以再排除");
  check(core::path_included("a.py", {}), "包含规则为空时不限制任何文件");
  const std::vector<std::string> only_cpp =
      core::list_search_files({root.string()}, 5000, {}, {}, {"*.cpp"});
  check(only_cpp.size() == 2 && only_cpp[0].find("build") != std::string::npos,
        "包含规则只保留命中的文件但不剪枝目录");
  const std::vector<std::string> all = core::list_search_files({root.string()});
  const std::vector<std::string> filtered =
      core::list_search_files({root.string()}, 5000, {}, {"**/build", "*.log"});
  check(all.size() == 4, "未配置排除规则时遍历全部文件");
  check(filtered.size() == 2 &&
            filtered[0].find("keep.cpp") != std::string::npos &&
            filtered[1].find("keep.txt") != std::string::npos,
        "排除规则同时过滤目录与文件名后缀");
}

void test_incremental_line_index() {
  core::Document doc = core::Document::blank();
  const auto expect = [&doc](const std::vector<size_t>& lines, const char* name) {
    bool ok = doc.line_count() == static_cast<int>(lines.size());
    for (size_t i = 0; i < lines.size(); ++i) ok = ok && doc.line_begin(static_cast<int>(i)) == lines[i];
    check(ok, name);
  };
  doc.insert(0, "a\nb\nc");
  expect({0, 2, 4}, "初始多行插入行首正确");
  doc.insert(1, "X\nY");
  check(doc.text() == "aX\nY\nb\nc", "跨行插入文本正确");
  expect({0, 3, 5, 7}, "跨行插入增量行首正确");
  doc.erase(1, 2);
  expect({0, 3, 5}, "删除换行后行首正确");
  doc.splice(0, 3, "Q\nR\nS");
  check(doc.text() == "Q\nR\nSb\nc", "跨行替换文本正确");
  expect({0, 2, 4, 7}, "跨行替换增量行首正确");
  doc.insert(doc.text().size(), "\nZ");
  expect({0, 2, 4, 7, 9}, "末尾追加换行行首正确");
  doc.erase(0, 4);
  check(doc.text() == "Sb\nc\nZ" && doc.row_of(3) == 1 && doc.offset(2, 0) == 5,
        "文首删除后文本和行列映射正确");
  expect({0, 3, 5}, "文首删除增量行首正确");
}

void test_incremental_line_index_stress() {
  core::Document doc = core::Document::blank();
  std::mt19937 rng(20261204);
  const std::vector<std::string> pieces{"", "x", "\n", "ab", "q\n", "u\nv\n", "中"};
  bool valid = true;
  for (int operation = 0; operation < 1000 && valid; ++operation) {
    const size_t size = doc.text().size();
    const size_t begin = size == 0 ? 0 : rng() % (size + 1);
    const std::string& piece = pieces[rng() % pieces.size()];
    if (size == 0 || rng() % 3 == 0) {
      doc.insert(begin, piece);
    } else if (rng() % 2 == 0) {
      const size_t length = std::min(size - begin, static_cast<size_t>(rng() % 7 + 1));
      doc.erase(begin, length);
    } else {
      const size_t end = begin + std::min(size - begin, static_cast<size_t>(rng() % 5));
      doc.splice(begin, end, piece);
    }
    std::vector<size_t> expected{0};
    for (size_t i = 0; i < doc.text().size(); ++i)
      if (doc.text()[i] == '\n') expected.push_back(i + 1);
    valid = doc.line_count() == static_cast<int>(expected.size());
    for (size_t row = 0; row < expected.size() && valid; ++row) {
      valid = doc.line_begin(static_cast<int>(row)) == expected[row] &&
              doc.row_of(expected[row]) == static_cast<int>(row) &&
              doc.offset(static_cast<int>(row), 0) == expected[row];
    }
    if (!valid) std::printf("随机行索引失败：operation=%d text=[%s]\n", operation, doc.text().c_str());
  }
  check(valid, "1000 次随机编辑与全量行索引一致");
}

void test_emoji_graphemes() {
  const std::string family = "👨‍👩‍👧‍👦";
  check(core::emoji_grapheme_end(family, 0) == family.size(), "ZWJ 家庭序列作为一个字素簇");
  const std::string flag = "🇨🇳";
  check(core::emoji_grapheme_end(flag, 0) == flag.size(), "区域指示符成对组成旗帜");
  const std::string keycap = "1️⃣";
  const std::string skin = "👍🏽";
  check(core::emoji_grapheme_end(keycap, 0) == keycap.size() &&
            core::emoji_grapheme_end(skin, 0) == skin.size(),
        "键帽和肤色修饰符不拆成独立网格");
  check(core::prev_grapheme(family, family.size()) == 0 &&
            core::prev_grapheme(flag, flag.size()) == 0,
        "ZWJ 和区域旗帜反向移动也回到完整字素簇开头");
  check(core::prev_grapheme(keycap, keycap.size()) == 0 &&
            core::prev_grapheme(skin, skin.size()) == 0,
        "键帽和肤色反向移动不会单独删除修饰符");
  const std::string two_flags = "🇨🇳🇺🇸";
  check(core::prev_grapheme(two_flags, two_flags.size()) == flag.size(),
        "连续旗帜按两个区域指示符确定反向边界");
  check(core::prev_grapheme("a中", 4) == 1 && core::prev_grapheme("", 0) == 0,
        "普通 UTF-8 和空文本的反向字素边界安全");
}

class FakeTransport final : public core::LspTransport {
 public:
  bool start(const std::string& command, const std::string&) override {
    last_command = command;
    alive_ = start_result;
    return start_result;
  }
  void write(std::string_view data) override { outgoing.append(data); }
  std::string read_available() override { return std::exchange(incoming, {}); }
  int fd() const override { return -1; }
  bool alive() const override { return alive_; }
  void stop() override { alive_ = false; }

  std::string outgoing;
  std::string incoming;
  std::string last_command;
  bool alive_ = false;
  bool start_result = true;
};

void test_dap_start_failure() {
  auto transport = std::make_unique<FakeTransport>();
  FakeTransport* raw = transport.get();
  raw->start_result = false;
  core::DapClient client;
  client.attach(std::move(transport));
  check(!client.start("missing-adapter", "."), "DAP 启动失败时返回 false");
  client.launch("program", ".");
  check(raw->outgoing.empty(), "DAP 未运行时不会发送 initialize 或 launch");
}

void test_dap_configuration_order() {
  auto transport = std::make_unique<FakeTransport>();
  FakeTransport* raw = transport.get();
  core::DapClient client;
  client.attach(std::move(transport));
  check(client.start("mock", "."), "DAP 配置顺序测试启动");
  client.set_breakpoints("a.cpp", {{10, "", ""}});
  client.set_breakpoints("b.cpp", {{20, "", ""}});
  client.configuration_done();
  check(raw->outgoing.find("\"command\":\"configurationDone\"") == std::string::npos,
        "断点响应未返回时不发送 configurationDone");
  const auto respond = [raw](int request_seq) {
    core::Json response = core::Json::object();
    response.set("type", core::Json("response"));
    response.set("request_seq", core::Json(request_seq));
    response.set("success", core::Json(true));
    response.set("command", core::Json("setBreakpoints"));
    const std::string body = response.dump();
    raw->incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
  };
  respond(2);
  client.pump();
  check(raw->outgoing.find("\"command\":\"configurationDone\"") == std::string::npos,
        "部分断点响应到达时仍等待剩余请求");
  respond(3);
  client.pump();
  check(raw->outgoing.find("\"command\":\"configurationDone\"") == std::string::npos,
        "断点响应到齐后仍保留适配器处理窗口");
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  client.pump();
  check(raw->outgoing.find("\"command\":\"configurationDone\"") != std::string::npos,
        "断点响应到齐并延迟后发送 configurationDone");
}

void respond(FakeTransport& transport, int id, std::string_view result) {
  std::string error;
  core::Json response = core::Json::object();
  response.set("jsonrpc", core::Json("2.0"));
  response.set("id", core::Json(id));
  response.set("result", core::Json::parse(result, &error));
  if (!error.empty()) throw std::runtime_error("测试响应 JSON 无效: " + error);
  const std::string body = response.dump();
  transport.incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
}

void test_dap_restart_discards_old_events() {
  auto transport = std::make_unique<FakeTransport>();
  FakeTransport* raw = transport.get();
  core::DapClient client;
  client.attach(std::move(transport));
  int stopped = 0;
  int terminated = 0;
  client.on_stopped = [&](const std::string&, int, const std::string&) { ++stopped; };
  client.on_terminated = [&] { ++terminated; };
  check(client.start("mock", "."), "DAP 重启隔离测试启动");
  const auto frame = [&](std::string_view body) {
    raw->incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" +
                     std::string(body);
  };
  frame("{\"type\":\"event\",\"event\":\"stopped\",\"body\":{\"threadId\":1}}");
  frame("{\"type\":\"response\",\"request_seq\":2,\"success\":true}");
  frame("{\"type\":\"event\",\"event\":\"terminated\",\"body\":{}}");
  check(client.start("mock", "."), "DAP 旧适配器停止后启动新会话");
  check(stopped == 1 && terminated == 1,
        "旧 DAP 事件只在旧会话停止阶段处理");
  client.pump();
  check(stopped == 1 && terminated == 1, "新 DAP 会话没有收到旧退出事件");
  size_t initializes = 0;
  for (size_t at = 0;
       (at = raw->outgoing.find("\"command\":\"initialize\"", at)) != std::string::npos; ++at)
    ++initializes;
  check(initializes == 2, "DAP 重启重新初始化新适配器");
  raw->alive_ = false;
}

void test_dap_evaluation_epoch() {
  auto transport = std::make_unique<FakeTransport>();
  FakeTransport* raw = transport.get();
  core::DapClient client;
  client.attach(std::move(transport));
  std::vector<std::string> values;
  client.on_evaluate = [&](const std::string& value) { values.push_back(value); };
  check(client.start("mock", "."), "DAP 求值代次测试启动");
  const auto evaluation_response = [&](int seq, const std::string& value) {
    const std::string body = "{\"type\":\"response\",\"request_seq\":" + std::to_string(seq) +
                             ",\"success\":true,\"body\":{\"result\":\"" + value + "\"}}";
    raw->incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
  };
  client.evaluate("before-continue");  // initialize=1，本次 evaluate=2。
  client.continue_();
  evaluation_response(2, "stale");
  client.pump();
  check(values.empty(), "继续执行前的迟到求值响应被丢弃");
  client.evaluate("current");
  evaluation_response(4, "fresh");
  client.pump();
  check(values == std::vector<std::string>{"fresh"}, "当前代次求值仍正常返回");
  client.evaluate("before-next");
  client.next();
  evaluation_response(5, "old-next");
  client.evaluate("before-step-in");
  client.step_in();
  evaluation_response(7, "old-step-in");
  client.evaluate("before-step-out");
  client.step_out();
  evaluation_response(9, "old-step-out");
  client.pump();
  check(values.size() == 1, "单步、进入和跳出前的求值响应均被隔离");
  raw->alive_ = false;
}

void test_dap_function_call_stop_ignored() {
  auto transport = std::make_unique<FakeTransport>();
  FakeTransport* raw = transport.get();
  core::DapClient client;
  client.attach(std::move(transport));
  int stops = 0;
  int continued = 0;
  std::vector<std::string> values;
  client.on_stopped = [&](const std::string&, int, const std::string&) { ++stops; };
  client.on_continued = [&] { ++continued; };
  client.on_evaluate = [&](const std::string& v) { values.push_back(v); };
  check(client.start("mock", "."), "DAP 函数调用停止事件测试启动");
  client.evaluate("add(5, 6)", "repl");
  const auto push_event = [&](const std::string& body) {
    raw->incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
  };
  push_event(R"({"type":"event","event":"continued","body":{"threadId":1}})");
  push_event(R"({"type":"event","event":"stopped","body":{"threadId":1,"reason":"function call"}})");
  const std::string body =
      "{\"type\":\"response\",\"request_seq\":2,\"success\":true,"
      "\"body\":{\"result\":\"11\"}}";
  raw->incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
  client.pump();
  check(stops == 0 && continued == 0 && values == std::vector<std::string>{"11"},
        "gdb 函数调用求值期间的临时 continued/function call stopped 不打断在途求值");
  raw->alive_ = false;
}

void test_python_completer_protocol() {
  FakeTransport raw;
  core::PythonCompleter completer;
  completer.attach(&raw);
  check(completer.start("python3", "."), "PythonCompleter 启动辅助进程");
  check(raw.last_command.find("-u -c") != std::string::npos &&
            raw.last_command.find("jedi") != std::string::npos,
        "PythonCompleter 启动命令使用项目解释器 -u -c 内嵌 Jedi 脚本");
  std::vector<core::PythonCompletion> got;
  int got_id = -1;
  completer.on_completion = [&](int id, std::vector<core::PythonCompletion> items) {
    got_id = id;
    got = std::move(items);
  };
  raw.outgoing.clear();
  const int id = completer.complete("value.ap", "/tmp/main.py", 1, 8);
  std::string err;
  const core::Json req = core::Json::parse(raw.outgoing, &err);
  const core::Json* code = req.find("code");
  const core::Json* row = req.find("row");
  const core::Json* col = req.find("col");
  check(id > 0 && err.empty() && code && code->is_string() && code->str() == "value.ap" &&
            row && row->is_number() && static_cast<int>(row->number()) == 1 && col &&
            col->is_number() && static_cast<int>(col->number()) == 8,
        "PythonCompleter 请求携带代码/文件/行/列");
  raw.incoming =
      "{\"id\":1,\"items\":[{\"label\":\"append\",\"insert\":\"append\","
      "\"detail\":\"function\"}]}\n";
  completer.pump();
  check(got_id == id && got.size() == 1 && got[0].label == "append" &&
            got[0].insert_text == "append" && got[0].detail == "function",
        "PythonCompleter 解析辅助进程返回的补全候选");
  const int id2 = completer.complete("value.", "/tmp/main.py", 1, 6);
  raw.incoming = "{\"fatal\":\"No module named jedi\"}\n";
  got.clear();
  got_id = -1;
  completer.pump();
  check(id2 > 0 && completer.unavailable() && got_id == id2 && got.empty(),
        "PythonCompleter 辅助进程缺 Jedi 时标记不可用并结束等待");
  raw.alive_ = false;
}

void test_dap_debug_console_context_and_output_category() {
  auto transport = std::make_unique<FakeTransport>();
  FakeTransport* raw = transport.get();
  core::DapClient client;
  client.attach(std::move(transport));
  std::vector<std::pair<std::string, std::string>> events;
  client.on_output = [&](const std::string& text) { events.push_back({text, "legacy"}); };
  client.on_output_category = [&](const std::string& text, const std::string& category) {
    events.push_back({text, category});
  };
  check(client.start("mock", "."), "DAP 调试控制台测试启动");
  client.evaluate("info locals", "repl");
  check(raw->outgoing.find("\"command\":\"evaluate\"") != std::string::npos &&
            raw->outgoing.find("\"context\":\"repl\"") != std::string::npos &&
            raw->outgoing.find("info locals") != std::string::npos,
        "DapClient::evaluate 可指定 repl 上下文发送 gdb 控制台命令");
  auto push_event = [&](const std::string& body) {
    raw->incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
  };
  push_event(R"({"type":"event","event":"output","body":{"category":"stdout","output":"out\n"}})");
  push_event(
      R"({"type":"event","event":"output","body":{"category":"console","output":"dbg\n"}})");
  client.pump();
  check(events.size() == 2 && events[0].first == "out\n" && events[0].second == "stdout" &&
            events[1].first == "dbg\n" && events[1].second == "console",
        "DAP output 事件按 category 回调且设置分类回调后不重复走旧回调");
  raw->alive_ = false;
}

void test_dap_frame_request_epochs() {
  auto transport = std::make_unique<FakeTransport>();
  FakeTransport* raw = transport.get();
  core::DapClient client;
  client.attach(std::move(transport));
  int stacks = 0;
  std::vector<std::string> values;
  client.on_stack = [&](const auto&) { ++stacks; };
  client.on_variables = [&](const std::vector<core::DapVar>& vars) {
    for (const auto& var : vars) values.push_back(var.value);
  };
  check(client.start("mock", "."), "DAP 栈帧请求代次测试启动");
  const auto frame = [&](std::string_view body) {
    raw->incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" +
                     std::string(body);
  };
  const auto stopped = [&] {
    frame("{\"type\":\"event\",\"event\":\"stopped\",\"body\":{\"threadId\":1}}");
  };
  const auto respond = [&](int seq, std::string_view body) {
    frame("{\"type\":\"response\",\"request_seq\":" + std::to_string(seq) +
          ",\"success\":true,\"body\":" + std::string(body) + "}");
  };
  stopped();
  client.continue_();
  respond(2, "{\"stackFrames\":[{\"id\":10,\"name\":\"old\",\"line\":1}]}");
  client.pump();
  check(stacks == 0, "继续前的旧 stackTrace 响应不会触发界面回调");

  stopped();
  respond(4, "{\"stackFrames\":[{\"id\":11,\"name\":\"current\",\"line\":2}]}");
  client.pump();
  check(stacks == 1 && raw->outgoing.find("\"command\":\"scopes\"") != std::string::npos,
        "当前 stackTrace 正常返回并请求 scopes");
  client.continue_();
  respond(5, "{\"scopes\":[{\"name\":\"Local\",\"variablesReference\":77}]}");
  client.pump();
  check(raw->outgoing.find("\"command\":\"variables\"") == std::string::npos,
        "旧 scopes 响应不会继续派生 variables 请求");

  stopped();
  respond(7, "{\"stackFrames\":[{\"id\":12,\"name\":\"next\",\"line\":3}]}");
  client.pump();
  respond(8, "{\"scopes\":[{\"name\":\"Local\",\"variablesReference\":78}]}");
  client.pump();
  frame("{\"type\":\"event\",\"event\":\"continued\",\"body\":{\"threadId\":1}}");
  respond(9, "{\"variables\":[{\"name\":\"old\",\"value\":\"stale\"}]}");
  client.pump();
  check(values.empty(), "外部 continued 事件后的旧 variables 响应被丢弃");

  stopped();
  respond(10, "{\"stackFrames\":[{\"id\":13,\"name\":\"latest\",\"line\":4}]}");
  client.pump();
  respond(11, "{\"scopes\":[{\"name\":\"Local\",\"variablesReference\":79}]}");
  client.pump();
  respond(12, "{\"variables\":[{\"name\":\"current\",\"value\":\"fresh\"}]}");
  client.pump();
  check(values == std::vector<std::string>{"fresh"}, "新栈帧变量请求仍正常返回");
  raw->alive_ = false;
}

void test_dap_adapter_exit() {
  auto transport = std::make_unique<FakeTransport>();
  FakeTransport* raw = transport.get();
  core::DapClient client;
  client.attach(std::move(transport));
  int disconnects = 0;
  int terminated = 0;
  int logs = 0;
  client.on_disconnect = [&] { ++disconnects; };
  client.on_terminated = [&] { ++terminated; };
  client.on_log = [&](const std::string&) { ++logs; };
  check(client.start("mock", "."), "DAP 适配器退出测试启动");
  raw->alive_ = false;
  client.pump();
  check(disconnects == 1, "适配器进程自行退出会上报一次 on_disconnect");
  check(!client.running(), "适配器退出后 running() 立即为假");
  check(logs >= 1, "适配器退出写入调试日志");
  check(terminated == 0, "异常退出不会被当成正常终止事件");
  const size_t sent_before = raw->outgoing.size();
  client.evaluate("value");
  client.continue_();
  check(raw->outgoing.size() == sent_before, "适配器退出后不再向死进程发请求");
  client.pump();
  check(disconnects == 1, "重复 pump 不会重复上报适配器退出");

  check(client.start("mock", "."), "适配器退出后可以重新启动会话");
  raw->alive_ = true;
  check(client.running(), "重新启动后 DAP 恢复运行");
  // 正常结束会先到 terminated 事件，那时候进程退出不算异常断开。
  const std::string body = "{\"type\":\"event\",\"event\":\"terminated\",\"body\":{}}";
  raw->incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
  client.pump();
  check(terminated == 1, "正常 terminated 事件仍然上报");
  raw->alive_ = false;
  client.pump();
  check(disconnects == 1, "已正常结束的会话退出不会重复报断开");

  client.start("mock", ".");
  client.stop();
  check(disconnects == 1, "用户主动停止调试不会被误报为适配器崩溃");
}

void test_lsp_navigation_requests() {
  TempDir temp;
  FakeTransport transport;
  core::LspClient client;
  client.attach(&transport);
  check(client.start("mock", "."), "模拟 LSP 传输层启动");
  const core::LspPosition position{3, 7};
  const int definition = client.definition("demo.cpp", position);
  const int declaration = client.declaration("demo.cpp", position);
  const int type_definition = client.type_definition("demo.cpp", position);
  const int implementation = client.implementation("demo.cpp", position);
  check(transport.outgoing.find("\"method\":\"textDocument/definition\"") != std::string::npos,
        "发送定义请求");
  check(transport.outgoing.find("\"method\":\"textDocument/declaration\"") != std::string::npos,
        "发送声明请求");
  check(transport.outgoing.find("\"method\":\"textDocument/typeDefinition\"") != std::string::npos,
        "发送类型定义请求");
  check(transport.outgoing.find("\"method\":\"textDocument/implementation\"") != std::string::npos,
        "发送实现请求");
  check(transport.outgoing.find("\"line\":3") != std::string::npos &&
            transport.outgoing.find("\"character\":7") != std::string::npos,
        "导航请求携带正确光标位置");

  int callback_id = -1;
  std::vector<core::LspLocation> locations;
  client.on_definition = [&](int id, std::vector<core::LspLocation> result) {
    callback_id = id;
    locations = std::move(result);
  };
  respond(transport, definition, "null");
  client.pump();
  check(callback_id == definition && locations.empty(), "定义空结果仍通知 UI 结束等待");

  const std::string uri = core::path_to_uri("target.cpp");
  respond(transport, declaration,
          "{\"targetUri\":\"" + uri +
              "\",\"targetRange\":{\"start\":{\"line\":10,\"character\":0},"
              "\"end\":{\"line\":20,\"character\":1}},"
              "\"targetSelectionRange\":{\"start\":{\"line\":12,\"character\":4},"
              "\"end\":{\"line\":12,\"character\":9}}}");
  client.pump();
  check(callback_id == declaration && locations.size() == 1, "声明 LocationLink 正确路由");
  check(!locations.empty() && locations[0].range.start.line == 12 &&
            locations[0].range.start.character == 4,
        "LocationLink 优先使用精确 targetSelectionRange");

  respond(transport, type_definition,
          "{\"uri\":\"" + uri +
              "\",\"range\":{\"start\":{\"line\":6,\"character\":2},"
              "\"end\":{\"line\":6,\"character\":8}}}");
  client.pump();
  check(callback_id == type_definition && locations.size() == 1 &&
            locations[0].range.start.line == 6,
        "类型定义接受单个 Location");

  respond(transport, implementation,
          "[{\"uri\":\"" + uri +
              "\",\"range\":{\"start\":{\"line\":1,\"character\":0},"
              "\"end\":{\"line\":1,\"character\":1}}},{\"uri\":\"" + uri +
              "\",\"range\":{\"start\":{\"line\":2,\"character\":0},"
              "\"end\":{\"line\":2,\"character\":1}}}]");
  client.pump();
  check(callback_id == implementation && locations.size() == 2 &&
            locations[1].range.start.line == 2,
        "实现请求保留多个 Location 结果");

  respond(transport, 1, "{}");
  client.pump();  // 完成 initialize 握手，通知才会真正写入传输层。
  client.did_open("life.cpp", "one");
  client.did_change("life.cpp", "two");
  client.did_close("life.cpp");
  check(transport.outgoing.find("\"method\":\"textDocument/didOpen\"") != std::string::npos &&
            transport.outgoing.find("\"method\":\"textDocument/didChange\"") != std::string::npos &&
            transport.outgoing.find("\"method\":\"textDocument/didClose\"") != std::string::npos,
        "LSP 文档打开、修改和关闭通知完整");
  const size_t closed_size = transport.outgoing.size();
  client.did_close("life.cpp");
  check(transport.outgoing.size() == closed_size, "重复 didClose 不重复发送通知");
  client.did_change("life.cpp", "three");
  check(transport.outgoing.substr(closed_size).find("\"method\":\"textDocument/didOpen\"") !=
            std::string::npos,
        "关闭后的修改按新文档重新 didOpen");

  const fs::path source = temp.path / "unicode.cpp";
  write_bytes(source, "a😀b中c\nnext\n");
  const core::Document doc = core::Document::open(source.string());
  const core::LspDiagnostic diagnostic{{{0, 3}, {0, 6}}, 2, "中文范围"};
  const std::vector<core::ResolvedLspDiagnostic> resolved =
      core::resolve_lsp_diagnostics(&doc, {diagnostic});
  check(resolved.size() == 1 && resolved[0].resolved && resolved[0].col == 5 &&
            resolved[0].begin == 5 && resolved[0].end == 10,
        "LSP UTF-16 诊断范围准确换算为 UTF-8 字节列");
  const std::vector<core::ResolvedLspDiagnostic> pending =
      core::resolve_lsp_diagnostics(nullptr, {diagnostic});
  check(pending.size() == 1 && !pending[0].resolved && pending[0].character == 3 &&
            pending[0].col == 3,
        "未打开文件保留原始诊断及 UTF-16 定位");
  const core::LspDiagnostic invalid_row{{{9, 2}, {9, 3}}, 1, "过期行"};
  const std::vector<core::ResolvedLspDiagnostic> stale =
      core::resolve_lsp_diagnostics(&doc, {invalid_row});
  check(stale.size() == 1 && !stale[0].resolved && stale[0].row == 9 &&
            stale[0].character == 2,
        "过期诊断不因行号越界而从问题面板消失");
  client.stop();
}

void test_saved_state_undo(const fs::path& dir) {
  const fs::path path = dir / "saved-state.txt";
  const std::string original = "original\n";
  write_bytes(path, original);
  core::Document doc = core::Document::open(core::from_path(path));
  const auto replace_all = [&doc](const std::string& text) { doc.splice(0, doc.text().size(), text); };
  check(!doc.dirty(), "刚打开的文件处于已保存状态");
  replace_all("changed\n");
  check(doc.dirty(), "离开保存点后文档标记为未保存");
  check(doc.undo() && !doc.dirty() && doc.text() == original,
        "撤销回已保存原文自动清除脏标记");
  check(doc.redo() && doc.dirty() && doc.text() == "changed\n",
        "重做离开保存点自动恢复脏标记");
  doc.undo();
  doc.save();
  replace_all("middle\n");
  doc.save();
  replace_all("third\n");
  check(doc.undo() && !doc.dirty() && doc.text() == "middle\n",
        "撤销回中间保存点也能清除脏标记");
  check(doc.undo() && doc.dirty() && doc.text() == original,
        "越过保存点继续撤销保持未保存状态");
  check(doc.redo() && !doc.dirty() && doc.text() == "middle\n",
        "重做回保存点再次清除脏标记");
  replace_all("branch\n");
  check(doc.dirty(), "从保存点建立新分支后标记未保存");
  check(doc.undo() && !doc.dirty() && doc.text() == "middle\n",
        "新分支撤销仍识别保存点");
  check(doc.redo() && doc.dirty() && doc.text() == "branch\n",
        "新分支重做保持正确内容");
  doc.undo();
  replace_all("new branch\n");
  check(!doc.redo() && doc.dirty() && doc.text() == "new branch\n",
        "新编辑使旧重做分支失效且不误报已保存");
  doc.save();
  doc.reload();
  check(!doc.dirty() && doc.text() == "new branch\n", "外部重载建立新的已保存基线");

  // 手动编辑再改回原样（不走 Ctrl+Z）：内容与行尾/BOM 与基线一致时应清除脏标记。
  doc.insert(0, "x");
  check(doc.dirty(), "手动插入字符后标记为未保存");
  doc.erase(0, 1);
  check(!doc.dirty() && doc.text() == "new branch\n", "手动删回原内容后自动清除脏标记");
  doc.splice(0, 3, "old");
  check(doc.dirty(), "等长替换后标记为未保存");
  doc.splice(0, 3, "new");
  check(!doc.dirty(), "等长替换回原文后自动清除脏标记");
  doc.set_eol("\r\n");
  check(doc.dirty(), "切换行尾风格后标记为未保存");
  doc.set_eol("\n");
  check(!doc.dirty(), "行尾风格改回基线后清除脏标记");
  doc.set_utf8_bom(true);
  check(doc.dirty(), "切换 UTF-8 BOM 后标记为未保存");
  doc.set_utf8_bom(false);
  check(!doc.dirty(), "UTF-8 BOM 改回基线后清除脏标记");
}

void test_unicode_filesystem_paths(const fs::path& dir) {
  const fs::path root = dir / core::to_path("中文目录");
  fs::create_directories(root);
  write_bytes(root / core::to_path("代码.cpp"), "target 中文\n");
  const std::string utf8_root = core::from_path(root);
  const core::FsNode tree = core::fs_root(utf8_root);
  check(tree.path == utf8_root && tree.children.size() == 1 &&
            tree.children.front().name == "代码.cpp",
        "文件树通过 UTF-8 路径读取中文目录和文件名");
  const std::vector<std::string> files = core::list_search_files({utf8_root});
  check(files.size() == 1 && files.front() == core::from_path(root / core::to_path("代码.cpp")),
        "后台搜索保留中文文件路径");
  if (files.empty()) return;
  core::Document doc = core::Document::open(files.front());
  check(doc.text() == "target 中文\n", "中文路径中的文档内容可正常读取");
}

void test_cmake_language() {
  check(core::lang_of("CMakeLists.txt") == core::Lang::CMake &&
            core::lang_of("cmakelists.txt") == core::Lang::CMake,
        "CMakeLists.txt 按文件名识别为 CMake");
  check(core::lang_of("cmake/modules/Foo.cmake") == core::Lang::CMake, ".cmake 文件识别为 CMake");
  check(core::lang_of("CMakeLists.txt.in") == core::Lang::Plain, ".in 模板不当成 CMake");
  check(std::string(core::language_name(core::Lang::CMake)) == "CMake", "语言名显示为 CMake");
  std::vector<core::Span> spans;
  core::highlight("add_executable(app main.cpp)  # 注释\nif(WIN32)\nendif()\n", core::Lang::CMake,
                  spans);
  bool has_comment = false;
  bool has_keyword = false;
  for (const core::Span& span : spans) {
    if (span.tok == core::Tok::Comment) has_comment = true;
    if (span.tok == core::Tok::Keyword) has_keyword = true;
  }
  check(has_comment, "CMake 的 # 行注释能着色");
  check(has_keyword, "CMake 命令名能着色");
  const std::vector<std::string_view>& words = core::cmake_completion_words();
  const auto has = [&words](std::string_view w) {
    return std::find(words.begin(), words.end(), w) != words.end();
  };
  check(has("add_executable") && has("target_link_libraries") && has("CMAKE_BUILD_TYPE") &&
            has("PROJECT_NAME"),
        "内置补全词表覆盖命令与常用变量");
}

void test_plain_highlight() {
  check(core::lang_of("notes.txt") == core::Lang::Plain, ".txt 识别为 Plain Text");
  const std::string text = "v268 费率 1.25% = 0.0125 : 14:50 → × ≤ 入场：EMA(10)\n";
  std::vector<core::Span> spans;
  core::highlight(text, core::Lang::Plain, spans);
  const auto has_span = [&](const std::string& raw, core::Tok tok) {
    const size_t pos = text.find(raw);
    if (pos == std::string::npos) return false;
    for (const core::Span& s : spans)
      if (s.begin == pos && s.end == pos + raw.size() && s.tok == tok) return true;
    return false;
  };
  check(has_span("1.25", core::Tok::Number) && has_span("0.0125", core::Tok::Number) &&
            has_span("14", core::Tok::Number) && has_span("50", core::Tok::Number),
        "Plain Text 的小数和时间数字能着色");
  check(has_span("=", core::Tok::Type) && has_span(":", core::Tok::Type) &&
            has_span("→", core::Tok::Type) && has_span("×", core::Tok::Type) &&
            has_span("≤", core::Tok::Type) && has_span("：", core::Tok::Type),
        "Plain Text 常见符号能着色");
  const size_t vpos = text.find("268");
  bool in_span = false;
  for (const core::Span& s : spans)
    if (s.begin <= vpos && vpos < s.end) in_span = true;
  check(!in_span, "Plain Text 标识符 v268 里的数字不单独着色");
  std::vector<core::Span> incremental;
  int line_count = 0;
  core::highlight_from(text, core::Lang::Plain, 0, core::HighlightState{}, incremental,
                       [&](size_t, const core::HighlightState&) {
                         ++line_count;
                         return true;
                       });
  check(line_count == 1 && incremental == spans, "Plain Text 增量扫描与全量扫描一致");
}

void test_csv_language_highlight_and_edits() {
  check(core::lang_of("data.csv") == core::Lang::Csv && core::lang_of("sheet.tsv") == core::Lang::Csv &&
            core::lang_of("sheet.TAB") == core::Lang::Csv,
        "CSV/TSV/TAB 扩展名识别为 CSV 语言");
  check(core::lang_of("data.txt") == core::Lang::Plain && core::lang_of("data.json") == core::Lang::Json,
        "非 CSV 扩展名不会被误识别");
  check(std::string(core::language_name(core::Lang::Csv)) == "CSV", "语言名显示为 CSV");

  const std::string csv =
      "name,age,city\nAlice,30,\"New York, NY\"\n\"Bob \"\"B\"\"\",25,LA\n";
  std::vector<core::Span> spans;
  core::highlight(csv, core::Lang::Csv, spans);
  auto tok_at = [&](const std::string& text, size_t pos) {
    if (pos >= text.size()) return core::Tok::Plain;
    for (const core::Span& s : spans)
      if (s.begin <= pos && pos < s.end) return s.tok;
    return core::Tok::Plain;
  };
  const auto at = [&](const std::string& needle, size_t offset = 0) {
    const size_t p = csv.find(needle);
    return p == std::string::npos ? core::Tok::Plain : tok_at(csv, p + offset);
  };
  check(at("name") == core::Tok::Csv0 && at("age") == core::Tok::Csv1 && at("city") == core::Tok::Csv2,
        "CSV 首行按列号轮换彩虹色");
  check(at("Alice") == core::Tok::Csv0 && at("30") == core::Tok::Csv1 &&
            at("\"New York") == core::Tok::Csv2 && at("York, NY", 4) == core::Tok::Csv2,
        "CSV 引号内逗号不拆列且整列同色");
  check(at("\"\"B\"\"") == core::Tok::Csv0 && at("25") == core::Tok::Csv1 && at("LA") == core::Tok::Csv2,
        "CSV 转义双引号与后续列颜色正确");
  const std::string tsv = "a\tb\tc\n1\t2\t3\n";
  std::vector<core::Span> tsv_spans;
  core::highlight(tsv, core::Lang::Csv, tsv_spans);
  auto tsv_tok = [&](size_t pos) {
    for (const core::Span& s : tsv_spans)
      if (s.begin <= pos && pos < s.end) return s.tok;
    return core::Tok::Plain;
  };
  check(tsv_tok(0) == core::Tok::Csv0 && tsv_tok(2) == core::Tok::Csv1 && tsv_tok(4) == core::Tok::Csv2,
        "TSV 自动识别制表符并按列着色");
  const std::string semi = "x;y\n1;2\n";
  std::vector<core::Span> semi_spans;
  core::highlight(semi, core::Lang::Csv, semi_spans);
  bool semi_y_colored = false;
  for (const core::Span& s : semi_spans)
    if (s.begin == semi.find("y") && s.tok == core::Tok::Csv1) semi_y_colored = true;
  check(semi_y_colored, "分号分隔的 CSV 也能自动识别");
  const std::string quoted_multi = "a,\"line1\nline2\",c\n";
  std::vector<core::Span> multi_spans;
  core::highlight(quoted_multi, core::Lang::Csv, multi_spans);
  auto multi_tok = [&](const std::string& needle) {
    const size_t p = quoted_multi.find(needle);
    for (const core::Span& s : multi_spans)
      if (p != std::string::npos && s.begin <= p && p < s.end) return s.tok;
    return core::Tok::Plain;
  };
  check(multi_tok("a") == core::Tok::Csv0 && multi_tok("line1") == core::Tok::Csv1 &&
            multi_tok("line2") == core::Tok::Csv1 && multi_tok("c") == core::Tok::Csv2,
        "CSV 跨行引号字段在后续行保持同一列颜色");
  std::vector<core::Span> inc_spans;
  int inc_lines = 0;
  core::highlight_from(csv, core::Lang::Csv, 0, core::HighlightState{}, inc_spans,
                       [&](size_t, const core::HighlightState&) {
                         ++inc_lines;
                         return true;
                       });
  check(inc_lines == 3 && inc_spans == spans, "CSV 增量扫描与全量扫描结果一致");

  const std::string aligned_input = "name,age,city\nAlice,30,NY\nBob,7,San Francisco\n";
  const core::CsvEditResult aligned = core::csv_align(aligned_input, ',');
  check(aligned.ok && aligned.changed &&
            aligned.text == "name  ,age ,city\nAlice , 30 ,NY\nBob   ,  7 ,San Francisco\n",
        "CSV 对齐：非数字列左对齐、数字列右对齐并按列宽补空格");
  const std::string numeric_input = "value,x\n0.12,a\n1234,b\n";
  const core::CsvEditResult numeric = core::csv_align(numeric_input, ',');
  check(numeric.ok &&
            numeric.text == "value   ,x\n   0.12 ,a\n1234    ,b\n",
        "CSV 对齐：数字列按整数/小数部分对齐且表头不破坏列宽");
  const std::string padded = " name , age , \" city \" \r\nAlice , 30 , NY\r\n";
  const core::CsvEditResult shrunk = core::csv_shrink(padded, ',');
  check(shrunk.ok && shrunk.text == "name,age,\" city \"\r\nAlice,30,NY\r\n",
        "CSV 缩回：去掉字段两端空格、保留引号内空格与 CRLF");
  const core::CsvEditResult shrink_already = core::csv_shrink("a,b\n1,2\n", ',');
  check(shrink_already.ok && !shrink_already.changed && shrink_already.text == "a,b\n1,2\n",
        "CSV 缩回：已紧凑内容不改动");
  const std::string broken = "a,\"b\nc,d\n";
  const core::CsvEditResult broken_align = core::csv_align(broken, ',');
  const core::CsvEditResult broken_shrink = core::csv_shrink(broken, ',');
  check(!broken_align.ok && broken_align.text == broken &&
            broken_align.error.find("第 1 行") != std::string::npos,
        "CSV 对齐：双引号不成对时拒绝修改并指出行号");
  check(!broken_shrink.ok && broken_shrink.text == broken, "CSV 缩回：双引号不成对时拒绝修改");
}

void test_project_build_plan(const fs::path& dir) {
  check(core::plan_project_build("", true).error.find("工作区") != std::string::npos,
        "没有工作区时构建方案明确报错");

  const fs::path empty = dir / "build-empty";
  fs::create_directories(empty);
  const core::ProjectBuild none = core::plan_project_build(core::from_path(empty), true);
  check(none.kind == core::ProjectBuild::Kind::None && !none.error.empty() &&
            none.error.find("CMakeLists.txt") != std::string::npos,
        "既没有 CMakeLists.txt 也没有 Makefile 时给出可操作的错误");

  const fs::path cmake = dir / "build-cmake";
  fs::create_directories(cmake);
  write_bytes(cmake / "CMakeLists.txt", "project(demo)\n");
  const core::ProjectBuild fresh = core::plan_project_build(core::from_path(cmake), true);
  check(fresh.kind == core::ProjectBuild::Kind::CMake && fresh.name == "CMake" &&
            fresh.command.find("cmake -S ") != std::string::npos &&
            fresh.command.find("-B ") != std::string::npos &&
            fresh.command.find("-G Ninja") != std::string::npos &&
            fresh.command.find("--parallel") != std::string::npos &&
            fresh.command.find("-DCMAKE_EXPORT_COMPILE_COMMANDS=ON") != std::string::npos,
        "全新 CMake 工程默认用 Ninja 配置并导出 compile_commands.json");
  const core::ProjectBuild no_ninja = core::plan_project_build(core::from_path(cmake), false);
  check(no_ninja.command.find("-G Ninja") == std::string::npos,
        "没有 Ninja 时不强行指定生成器");

  // 已经配置过的 build 目录必须沿用原生成器（加 -G 会让 CMake 直接报错）。
  fs::create_directories(cmake / "build");
  write_bytes(cmake / "build" / "CMakeCache.txt", "CMAKE_GENERATOR:INTERNAL=Visual Studio 17 2022\n");
  const core::ProjectBuild configured = core::plan_project_build(core::from_path(cmake), true);
  check(configured.command.find("-G Ninja") == std::string::npos &&
            configured.command.find("cmake -S ") == std::string::npos &&
            configured.command.find("-DCMAKE_BUILD_TYPE=Debug") == std::string::npos &&
            configured.command.find("--clean-first") == std::string::npos &&
            configured.command.find("cmake --build ") != std::string::npos &&
            configured.command.find("--parallel") != std::string::npos,
        "CMakeLists 未变时已配置工程直接增量构建，不覆盖生成器与构建类型");
  const core::ProjectBuild rebuild = core::plan_project_rebuild(core::from_path(cmake), true);
  check(rebuild.command.find("--clean-first") != std::string::npos &&
            rebuild.command.find("cmake -S ") == std::string::npos &&
            rebuild.command.find("-DCMAKE_BUILD_TYPE=Debug") == std::string::npos,
        "CMakeLists 未变时重新构建只加 --clean-first");

  // 容器里编出来的 cache（源码目录 /src、构建目录 /src/build）在宿主上没法直接用：
  // 必须识别为坏 cache，先清掉再重配，而不是直接 --build 报一条看不懂的错。
  write_bytes(cmake / "build" / "CMakeCache.txt",
              "CMAKE_GENERATOR:INTERNAL=Unix Makefiles\n"
              "CMAKE_HOME_DIRECTORY:INTERNAL=/src\n"
              "CMAKE_CACHEFILE_DIR:INTERNAL=/src/build\n");
  const core::ProjectBuild stale = core::plan_project_build(core::from_path(cmake), true);
  check(stale.error.empty() && stale.command.find("cmake -E rm -f ") != std::string::npos &&
            stale.command.find("CMakeCache.txt") != std::string::npos &&
            stale.command.find("cmake -E rm -rf ") != std::string::npos &&
            stale.command.find("cmake -S ") != std::string::npos &&
            stale.command.find(" -DCMAKE_BUILD_TYPE=Debug") != std::string::npos,
        "来自别的源码目录的坏 CMakeCache 会被清掉并重新配置");
  write_bytes(cmake / "build" / "CMakeCache.txt",
              "CMAKE_GENERATOR:INTERNAL=Unix Makefiles\n"
              "CMAKE_HOME_DIRECTORY:INTERNAL=" + core::from_path(cmake) + "\n"
              "CMAKE_CACHEFILE_DIR:INTERNAL=" + core::from_path(cmake / "build") + "\n");
  const core::ProjectBuild matched = core::plan_project_build(core::from_path(cmake), true);
  check(matched.command.find("cmake -E rm") == std::string::npos &&
            matched.command.find("cmake -S ") == std::string::npos,
        "源码目录与构建目录都匹配且 CMakeLists 未变时增量构建");

  // CMakeLists 改了之后重新配置，并解绑 option() 的缓存值，默认值改动才会生效。
  write_bytes(cmake / "CMakeLists.txt",
              "project(demo)\noption(DEMO_OPT \"x\" OFF)\nadd_subdirectory(sub)\n");
  fs::create_directories(cmake / "sub");
  write_bytes(cmake / "sub" / "CMakeLists.txt", "option(SUB_OPT \"y\" ON)\n");
  write_bytes(cmake / "build" / "CMakeCache.txt",
              "CMAKE_GENERATOR:INTERNAL=Unix Makefiles\n"
              "CMAKE_HOME_DIRECTORY:INTERNAL=" + core::from_path(cmake) + "\n"
              "CMAKE_CACHEFILE_DIR:INTERNAL=" + core::from_path(cmake / "build") + "\n"
              "DEMO_OPT:BOOL=ON\nSUB_OPT:BOOL=OFF\n");
  fs::last_write_time(cmake / "CMakeLists.txt",
                      fs::last_write_time(cmake / "build" / "CMakeCache.txt") +
                          std::chrono::seconds(5));
  const core::ProjectBuild with_opts = core::plan_project_build(core::from_path(cmake), true);
  check(with_opts.command.find("cmake -S ") != std::string::npos &&
            with_opts.command.find("-U " + core::shell::quote("DEMO_OPT")) != std::string::npos &&
            with_opts.command.find("-U " + core::shell::quote("SUB_OPT")) != std::string::npos,
        "CMakeLists 更新后重新配置并解绑 option() 缓存值，默认值改动会生效");
  // 还原 CMakeLists，避免影响后续断言。
  write_bytes(cmake / "CMakeLists.txt", "project(demo)\n");

  const fs::path make = dir / "build-make";
  fs::create_directories(make);
  write_bytes(make / "Makefile", "all:\n\ttrue\n");
  const core::ProjectBuild make_plan = core::plan_project_build(core::from_path(make), true);
  check(make_plan.kind == core::ProjectBuild::Kind::Make && make_plan.name == "Make" &&
            make_plan.command.find("make -C ") != std::string::npos &&
            make_plan.command.find(" -j") != std::string::npos,
        "Makefile 工程生成 make -C ... -j");
  const core::ProjectBuild make_rebuild = core::plan_project_rebuild(core::from_path(make), true);
  check(make_rebuild.command.find(" clean && ") != std::string::npos,
        "Make 工程的重新构建先 clean 再编译");
}

void test_configured_cmake_build_real(const fs::path& dir) {
#ifdef _WIN32
  const int have_cmake = std::system("cmake --version >NUL 2>&1");
#else
  const int have_cmake = std::system("cmake --version >/dev/null 2>&1");
#endif
  if (have_cmake != 0) {
    std::printf("SKIP 未安装 cmake，跳过真实 CMake 构建回归\n");
    return;
  }
  const fs::path project = dir / "real-cmake";
  fs::create_directories(project);
  write_bytes(project / "CMakeLists.txt",
              "cmake_minimum_required(VERSION 3.16)\n"
              "project(quanta_cmake_cache CXX)\n"
              "add_executable(app main.cpp)\n");
  write_bytes(project / "main.cpp", "int main() { return 0; }\n");
  const fs::path build = project / "build";
  const std::string configure = "cmake -S " + core::shell::quote(core::from_path(project)) +
                                " -B " + core::shell::quote(core::from_path(build)) +
                                " -DCMAKE_BUILD_TYPE=Release";
  const int configure_rc = std::system(configure.c_str());
  if (configure_rc != 0) {
    check(false, "真实 CMake Release 构建目录配置成功");
    return;
  }
  const std::string cache_before = read_bytes(build / "CMakeCache.txt");
  check(cache_before.find("CMAKE_BUILD_TYPE:STRING=Release") != std::string::npos,
        "真实 CMake 预先配置为 Release；普通构建计划不再包含 Debug");

  const core::ProjectBuild plan = core::plan_project_build(core::from_path(project), true);
  check(plan.kind == core::ProjectBuild::Kind::CMake &&
            plan.command.find("cmake -S ") == std::string::npos &&
            plan.command.find("-DCMAKE_BUILD_TYPE=Debug") == std::string::npos &&
            plan.command.find("cmake --build ") != std::string::npos,
        "已配置且 CMakeLists 未变的工程只增量构建，不改缓存里的 Release");
  const int build_rc = std::system(plan.command.c_str());
  check(build_rc == 0, "按 plan_project_build 命令实际构建成功");
  const std::string cache_after = read_bytes(build / "CMakeCache.txt");
  check(cache_after.find("CMAKE_BUILD_TYPE:STRING=Release") != std::string::npos &&
            cache_after.find("CMAKE_BUILD_TYPE:STRING=Debug") == std::string::npos,
        "执行构建后既有 Release 缓存保持不变");
}

void test_header_switch(const fs::path& dir) {
  const fs::path project = dir / "header-switch";
  fs::create_directories(project);
  write_bytes(project / "foo.cpp", "int main() { return 0; }\n");
  write_bytes(project / "foo.h", "#pragma once\n");
  const std::vector<std::string> from_cpp =
      core::switch_header_candidates(core::from_path(project / "foo.cpp"));
  check(from_cpp.size() == 1 && from_cpp.front() == core::from_path(project / "foo.h"),
        "源文件切换到同名头文件");
  const std::vector<std::string> from_header =
      core::switch_header_candidates(core::from_path(project / "foo.h"));
  check(from_header.size() == 1 && from_header.front() == core::from_path(project / "foo.cpp"),
        "头文件切换到同名源文件");

  write_bytes(project / "bar.hpp", "");
  write_bytes(project / "bar.cpp", "");
  write_bytes(project / "bar.cc", "");
  const std::vector<std::string> multiple =
      core::switch_header_candidates(core::from_path(project / "bar.hpp"));
  check(multiple.size() == 2 && multiple[0].find("bar.cpp") != std::string::npos &&
            multiple[1].find("bar.cc") != std::string::npos,
        "多个同名源文件按常见扩展名顺序返回，交由 UI 选择");

  write_bytes(project / "lonely.cpp", "");
  check(core::switch_header_candidates(core::from_path(project / "lonely.cpp")).empty(),
        "没有同名头文件时返回空");
  check(core::switch_header_candidates(core::from_path(project / "notes.txt")).empty(),
        "非 C/C++ 文件不参与头/源切换");
}

void test_encoding_switch_keeps_dirty_edits(const fs::path& dir) {
  const fs::path file = dir / "encoding-dirty.txt";
  write_bytes(file, "base\n");
  core::Document::set_codec({});
  core::Document doc = core::Document::open(file.string());
  doc.insert(0, "edit ");
  const std::string expected = doc.text();
  check(doc.dirty(), "切换编码测试先制造未保存修改");
  doc.set_encoding("GBK");
  check(doc.encoding() == "GBK" && doc.text() == expected && doc.dirty(),
        "脏文档切换保存编码不会用磁盘内容覆盖未保存修改");
  core::Document::set_codec(
      [](const std::string&, const std::string& data, bool) { return data; });
  doc.set_encoding("UTF-8");
  check(doc.text() == expected && doc.dirty(), "脏文档切回 UTF-8 仍保留编辑和脏标记");
  core::Document::set_codec({});
  doc.save();
  check(read_bytes(file) == expected, "切换编码后保存得到编辑后的内容");
}

void test_empty_edit_group_keeps_history() {
  core::Document doc = core::Document::blank();
  doc.insert(0, "abc");
  doc.begin_edit_group();
  doc.end_edit_group();
  check(doc.undo() && doc.text().empty(), "空编辑组不会制造一次「按了没反应」的撤销");
  check(doc.redo() && doc.text() == "abc", "空编辑组不影响重做");

  doc.undo();  // 回到空文档，redo 栈里留下 "abc"
  doc.begin_edit_group();
  doc.end_edit_group();
  check(doc.redo() && doc.text() == "abc", "空编辑组不清空重做栈");
  doc.undo();  // 再次给 redo 栈留下内容
  doc.splice(0, 0, "");
  check(doc.redo() && doc.text() == "abc", "空 splice 不产生撤销步也不清空重做栈");
}

void test_json_limits() {
  std::string deep(200, '[');
  deep += std::string(200, ']');
  std::string error;
  core::Json::parse(deep, &error);
  check(!error.empty() && error.find("嵌套过深") != std::string::npos,
        "深嵌套 JSON 明确报错而不是打穿调用栈");
  const core::Json shallow = core::Json::parse("[1,[2,[3]]]", &error);
  check(error.empty() && shallow.size() == 2, "正常嵌套 JSON 仍能解析");

  core::Json::parse("1e999", &error);
  check(!error.empty(), "溢出数字被拒绝而不是解析成 inf");
  check(core::Json(std::numeric_limits<double>::infinity()).dump() == "null",
        "dump 非有限数输出合法 JSON 的 null");
  check(core::Json(0.1).dump() == "0.1", "dump 浮点使用最短往返格式");

  const core::Json emoji = core::Json::parse("\"\\uD83D\\uDE00\"", &error);
  check(error.empty() && emoji.is_string() && emoji.str() == "\xF0\x9F\x98\x80",
        "合法代理对合成完整 emoji");
  const core::Json lone = core::Json::parse("\"\\uD800\"", &error);
  check(error.empty() && lone.str() == "\xEF\xBF\xBD", "孤立高代理项替换为 U+FFFD");
  const core::Json low = core::Json::parse("\"\\uDC00\"", &error);
  check(error.empty() && low.str() == "\xEF\xBF\xBD", "孤立低代理项替换为 U+FFFD");
  const core::Json bad_pair = core::Json::parse("\"\\uD800\\u0041\"", &error);
  check(error.empty() && bad_pair.str() == "\xEF\xBF\xBD" "A",
        "高代理后跟普通转义不会合成不相干的字符");
}

void test_word_boundaries() {
  const std::string cjk_line = "# 计算因子权重\nvalue = 1";
  check(core::prev_word_boundary(cjk_line, 20) == 2,
        "中文整段算一个词：CJK 行尾 Ctrl+Backspace 回到中文起点");
  check(core::next_word_boundary(cjk_line, 0) == 20,
        "中文行 Ctrl+Right 停在该行末尾而不是跳到下一个英文词");
  const std::string ascii = "abc def";
  check(core::prev_word_boundary(ascii, 7) == 4 && core::next_word_boundary(ascii, 0) == 3,
        "ASCII 按词边界行为保持不变");
  const std::string cross = "中文\nabc";
  check(core::prev_word_boundary(cross, 10) == 7,
        "按词边界不会跨行吞掉上一行");
  check(core::prev_word_boundary(cross, 7) == 7, "行首按词退格停在行内不前移");
  check(core::prev_word_boundary(cross, 7, true) == 0,
        "光标导航可以跨行回到上一行词首");
}

void test_lsp_call_hierarchy() {
  auto transport = std::make_unique<FakeTransport>();
  FakeTransport* raw = transport.get();
  core::LspClient client;
  client.attach(std::move(transport));
  std::vector<core::LspCallItem> items;
  std::vector<core::LspCall> incoming;
  std::vector<core::LspCall> outgoing;
  client.on_call_hierarchy = [&](int, std::vector<core::LspCallItem> value) {
    items = std::move(value);
  };
  client.on_incoming_calls = [&](int, std::vector<core::LspCall> value) {
    incoming = std::move(value);
  };
  client.on_outgoing_calls = [&](int, std::vector<core::LspCall> value) {
    outgoing = std::move(value);
  };
  const auto frame = [raw](std::string_view body) {
    raw->incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" +
                     std::string(body);
  };
  check(client.start("mock", "."), "调用层级测试启动");
  client.prepare_call_hierarchy("a.cpp", {3, 5});
  frame(R"json({"jsonrpc":"2.0","id":2,"result":[{"name":"compute","kind":12,"detail":"int compute()","uri":"file:///tmp/ws/a.cpp","range":{"start":{"line":3,"character":0},"end":{"line":5,"character":1}},"selectionRange":{"start":{"line":3,"character":0},"end":{"line":3,"character":7}}}]})json");
  client.pump();
  check(items.size() == 1 && items[0].name == "compute" && items[0].detail == "int compute()" &&
            items[0].path == "/tmp/ws/a.cpp" && items[0].range.start.line == 3 &&
            !items[0].raw.is_null(),
        "prepareCallHierarchy 解析符号名/详情/路径与原始项");

  client.incoming_calls(items[0]);
  check(raw->outgoing.find("\"item\"") != std::string::npos &&
            raw->outgoing.find("compute") != std::string::npos,
        "查询调用者时原样回传服务器给的符号项");
  frame(R"json({"jsonrpc":"2.0","id":3,"result":[{"from":{"name":"main","kind":12,"uri":"file:///tmp/ws/b.cpp","range":{"start":{"line":0,"character":0},"end":{"line":2,"character":1}}},"fromRanges":[{"start":{"line":9,"character":2},"end":{"line":9,"character":8}}]}]})json");
  client.pump();
  check(incoming.size() == 1 && incoming[0].item.name == "main" &&
            incoming[0].item.path == "/tmp/ws/b.cpp" && incoming[0].call_ranges.size() == 1 &&
            incoming[0].call_ranges[0].start.line == 9,
        "incomingCalls 解析调用者与调用位置");

  client.outgoing_calls(items[0]);
  frame(R"json({"jsonrpc":"2.0","id":4,"result":[{"to":{"name":"helper","kind":12,"uri":"file:///tmp/ws/a.cpp","range":{"start":{"line":20,"character":0},"end":{"line":22,"character":1}}},"fromRanges":[{"start":{"line":4,"character":2},"end":{"line":4,"character":9}}]}]})json");
  client.pump();
  check(outgoing.size() == 1 && outgoing[0].item.name == "helper" &&
            outgoing[0].call_ranges.size() == 1 && outgoing[0].call_ranges[0].start.line == 4,
        "outgoingCalls 解析被调用者与调用位置");
  raw->alive_ = false;
}

void test_lsp_type_hierarchy() {
  auto transport = std::make_unique<FakeTransport>();
  FakeTransport* raw = transport.get();
  core::LspClient client;
  client.attach(std::move(transport));
  std::vector<core::LspCallItem> items;
  std::vector<core::LspCallItem> supers;
  std::vector<core::LspCallItem> subs;
  client.on_type_hierarchy = [&](int, std::vector<core::LspCallItem> value) {
    items = std::move(value);
  };
  client.on_supertypes = [&](int, std::vector<core::LspCallItem> value) {
    supers = std::move(value);
  };
  client.on_subtypes = [&](int, std::vector<core::LspCallItem> value) {
    subs = std::move(value);
  };
  const auto frame = [raw](std::string_view body) {
    raw->incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" +
                     std::string(body);
  };
  check(client.start("mock", "."), "类型层级测试启动");
  client.prepare_type_hierarchy("a.cpp", {1, 1});
  frame(R"json({"jsonrpc":"2.0","id":2,"result":[{"name":"Derived","kind":5,"uri":"file:///tmp/ws/a.cpp","range":{"start":{"line":1,"character":0},"end":{"line":3,"character":1}}}]})json");
  client.pump();
  check(items.size() == 1 && items[0].name == "Derived" && items[0].kind == 5,
        "prepareTypeHierarchy 解析类型符号");
  client.supertypes(items[0]);
  check(raw->outgoing.find("typeHierarchy/supertypes") != std::string::npos,
        "查询父类型请求类型层级方法");
  frame(R"json({"jsonrpc":"2.0","id":3,"result":[{"name":"Base","kind":5,"uri":"file:///tmp/ws/b.cpp","range":{"start":{"line":0,"character":0},"end":{"line":1,"character":1}}}]})json");
  client.pump();
  check(supers.size() == 1 && supers[0].name == "Base" && supers[0].path == "/tmp/ws/b.cpp",
        "supertypes 解析父类型与位置");
  client.subtypes(items[0]);
  frame(R"json({"jsonrpc":"2.0","id":4,"result":[{"name":"Leaf","kind":5,"uri":"file:///tmp/ws/c.cpp","range":{"start":{"line":5,"character":0},"end":{"line":6,"character":1}}}]})json");
  client.pump();
  check(subs.size() == 1 && subs[0].name == "Leaf" && subs[0].range.start.line == 5,
        "subtypes 解析子类型与位置");
  raw->alive_ = false;
}

void test_lsp_completion_parsing() {
  auto transport = std::make_unique<FakeTransport>();
  FakeTransport* raw = transport.get();
  core::LspClient client;
  client.attach(std::move(transport));
  std::vector<core::LspCompletion> items;
  client.on_completion = [&](int, std::vector<core::LspCompletion> value) {
    items = std::move(value);
  };
  const auto frame = [raw](std::string_view body) {
    raw->incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" +
                     std::string(body);
  };
  check(client.start("mock", "."), "补全解析测试启动");
  client.completion("a.cpp", {0, 0});
  frame(R"json({"jsonrpc":"2.0","id":2,"result":[{"label":" value","insertText":"value","detail":"int"},{"label":"std::vector","textEdit":{"newText":"std::vector"}},{"label":"  restrict"}]})json");
  client.pump();
  check(items.size() == 3, "补全条目数量正确");
  if (items.size() == 3) {
    check(items[0].label == "value" && items[0].insert_text == "value",
          "补全 label 的前导空格被去掉，insertText 不变");
    check(items[1].insert_text == "std::vector", "补全从 textEdit.newText 取插入文本");
    check(items[2].label == "restrict" && items[2].insert_text == "restrict",
          "缺 insertText 时用去掉空格的 label 兜底");
  }
  raw->alive_ = false;
}

void test_lsp_content_type_header() {
  auto transport = std::make_unique<FakeTransport>();
  FakeTransport* raw = transport.get();
  core::LspClient client;
  client.attach(std::move(transport));
  std::vector<core::LspCompletion> items;
  client.on_completion = [&](int, std::vector<core::LspCompletion> value) {
    items = std::move(value);
  };
  check(client.start("mock", "."), "带 Content-Type 的 LSP 测试启动");
  client.completion("a.cpp", {0, 0});
  const std::string body =
      R"({"jsonrpc":"2.0","id":2,"result":[{"label":"value"}]})";
  raw->incoming += "Content-Length: " + std::to_string(body.size()) +
                   "\r\nContent-Type: application/vscode-jsonrpc; charset=utf8\r\n\r\n" + body;
  client.pump();
  check(items.size() == 1 && items[0].label == "value",
        "Content-Length 之后带 Content-Type 头也能正确解析");
  raw->alive_ = false;
}

void test_lsp_code_action_context() {
  auto transport = std::make_unique<FakeTransport>();
  FakeTransport* raw = transport.get();
  core::LspClient client;
  client.attach(std::move(transport));
  check(client.start("mock", "."), "代码操作 context 测试启动");
  check(raw->outgoing.find("\"applyEdit\":true") != std::string::npos,
        "initialize 声明 workspace.applyEdit 能力");
  check(raw->outgoing.find("\"codeActionLiteralSupport\"") != std::string::npos,
        "initialize 声明 CodeAction literal 能力");
  core::Json range = core::Json::object();
  core::Json diag = core::Json::object();
  diag.set("message", core::Json("boom"));
  diag.set("severity", core::Json(1));
  core::Json diags = core::Json::array();
  diags.push(std::move(diag));
  client.code_action("a.cpp", core::LspRange{{0, 0}, {0, 5}}, std::move(diags));
  check(raw->outgoing.find("\"diagnostics\":[") != std::string::npos &&
            raw->outgoing.find("\"boom\"") != std::string::npos,
        "codeAction 请求携带诊断上下文");
  raw->alive_ = false;
}

void test_lsp_document_symbols() {
  auto transport = std::make_unique<FakeTransport>();
  FakeTransport* raw = transport.get();
  core::LspClient client;
  client.attach(std::move(transport));
  std::vector<core::LspDocumentSymbol> symbols;
  client.on_document_symbols = [&](int, std::vector<core::LspDocumentSymbol> value) {
    symbols = std::move(value);
  };
  check(client.start("mock", "."), "documentSymbol 测试启动");
  client.document_symbols("a.cpp");
  const std::string body =
      R"({"jsonrpc":"2.0","id":2,"result":[{"name":"main","kind":12,"range":{"start":{"line":1,"character":0}},"children":[{"name":"inner","kind":12,"selectionRange":{"start":{"line":2,"character":2}}}]},{"name":"Foo","kind":5,"location":{"uri":"file:///c%3A/a.cpp","range":{"start":{"line":5,"character":0}}}}]})";
  raw->incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
  client.pump();
  check(symbols.size() == 3, "documentSymbol 展开层级后条目数正确");
  if (symbols.size() == 3) {
    check(symbols[0].name == "main" && symbols[0].row == 1 && symbols[0].depth == 0,
          "DocumentSymbol 主符号名/行/层级正确");
    check(symbols[1].name == "inner" && symbols[1].row == 2 && symbols[1].depth == 1,
          "DocumentSymbol children 行号与层级正确");
    check(symbols[2].name == "Foo" && symbols[2].row == 5, "SymbolInformation 位置解析正确");
  }
  raw->alive_ = false;
}

void test_lsp_folding_ranges() {
  auto transport = std::make_unique<FakeTransport>();
  FakeTransport* raw = transport.get();
  core::LspClient client;
  client.attach(std::move(transport));
  std::vector<core::LspFoldingRange> ranges;
  client.on_folding_ranges = [&](int, std::vector<core::LspFoldingRange> value) {
    ranges = std::move(value);
  };
  check(client.start("mock", "."), "foldingRange 测试启动");
  client.folding_ranges("a.cpp");
  const std::string body =
      R"({"jsonrpc":"2.0","id":2,"result":[{"startLine":0,"endLine":4,"kind":"region"},{"startLine":2,"endLine":3}]})";
  raw->incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
  client.pump();
  check(ranges.size() == 2 && ranges[0].start_line == 0 && ranges[0].end_line == 4 &&
            ranges[0].kind == "region",
        "foldingRange 解析 startLine/endLine/kind");
  check(ranges.size() == 2 && ranges[1].start_line == 2 && ranges[1].end_line == 3,
        "foldingRange 解析无 kind 区间");
  raw->alive_ = false;
}

void test_lsp_framing_resync() {
  FakeTransport transport;
  core::LspClient client;
  client.attach(&transport);
  std::vector<std::string> logs;
  int completion_id = -1;
  size_t completion_items = 99;
  client.on_log = [&](const std::string& message) { logs.push_back(message); };
  client.on_completion = [&](int id, std::vector<core::LspCompletion> items) {
    completion_id = id;
    completion_items = items.size();
  };
  check(client.start("mock", "."), "LSP 组帧测试启动");
  const int id = client.completion("a.cpp", {0, 0});
  const std::string body = "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"result\":[]}";
  // 协议流前面混入日志和一个非法 Content-Length 头，后面才是合法帧。
  transport.incoming += "clangd: indexing folder...\nContent-Length: abc\r\n\r\n";
  transport.incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
  client.pump();
  check(completion_id == id && completion_items == 0,
        "协议流混入垃圾后仍能重新对齐并解析合法响应");
  check(!logs.empty(), "丢弃非帧数据时写入日志");

  completion_id = -1;
  const int second = client.completion("a.cpp", {0, 0});
  const std::string body2 =
      "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(second) + ",\"result\":[]}";
  transport.incoming += "Content-Length: 999999999\r\n\r\n";
  transport.incoming += "Content-Length: " + std::to_string(body2.size()) + "\r\n\r\n" + body2;
  client.pump();
  check(completion_id == second, "非法超大 Content-Length 不会卡住后续消息");
}

void test_dap_continue_clears_frames() {
  auto transport = std::make_unique<FakeTransport>();
  FakeTransport* raw = transport.get();
  core::DapClient client;
  client.attach(std::move(transport));
  const auto frame = [raw](std::string_view body) {
    raw->incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" +
                     std::string(body);
  };
  check(client.start("mock", "."), "DAP 帧失效测试启动");
  frame("{\"type\":\"event\",\"event\":\"stopped\",\"body\":{\"threadId\":1}}");
  frame("{\"type\":\"response\",\"request_seq\":2,\"success\":true,"
        "\"body\":{\"stackFrames\":[{\"id\":7,\"name\":\"main\",\"line\":1}]}}");
  client.pump();
  size_t before = raw->outgoing.size();
  client.evaluate("x");
  check(raw->outgoing.substr(before).find("\"frameId\":7") != std::string::npos,
        "停住后求值携带当前栈帧");
  client.continue_();
  before = raw->outgoing.size();
  client.evaluate("y");
  check(raw->outgoing.substr(before).find("frameId") == std::string::npos,
        "继续执行后求值不再携带失效的 frameId");
  raw->alive_ = false;
}

void test_dap_lifecycle_edges() {
  auto transport = std::make_unique<FakeTransport>();
  FakeTransport* raw = transport.get();
  core::DapClient client;
  client.attach(std::move(transport));
  int terminated = 0;
  int stacks = 0;
  client.on_terminated = [&] { ++terminated; };
  client.on_stack = [&](const std::vector<core::DapFrame>&) { ++stacks; };
  const auto frame = [raw](std::string_view body) {
    raw->incoming += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" +
                     std::string(body);
  };
  check(client.start("mock", "."), "DAP 生命周期测试启动");
  frame("{\"type\":\"event\",\"event\":\"stopped\",\"body\":{\"threadId\":1}}");
  frame("{\"type\":\"response\",\"request_seq\":2,\"success\":true,"
        "\"body\":{\"stackFrames\":[]}}");
  client.pump();
  check(stacks == 1, "空调用栈也会通知界面清空旧栈");
  frame("{\"type\":\"event\",\"event\":\"exited\",\"body\":{\"exitCode\":0}}");
  frame("{\"type\":\"event\",\"event\":\"terminated\",\"body\":{}}");
  client.pump();
  check(terminated == 1, "exited 与 terminated 同时到达只结束一次会话");
  raw->alive_ = false;
}

void test_line_diff() {
  const std::vector<std::string> a{"a", "b", "c"};
  const std::vector<std::string> b{"a", "X", "b", "c"};
  const std::vector<core::DiffLine> inserted = core::line_diff(a, b);
  int same = 0, add = 0, del = 0, change = 0;
  int inserted_index = -1;
  for (const core::DiffLine& line : inserted) {
    switch (line.kind) {
      case core::DiffLineKind::Same: ++same; break;
      case core::DiffLineKind::Add:
        ++add;
        inserted_index = line.b;
        break;
      case core::DiffLineKind::Del: ++del; break;
      case core::DiffLineKind::Change: ++change; break;
    }
  }
  check(inserted.size() == 4 && same == 3 && add == 1 && del == 0 && change == 0 &&
            inserted_index == 1,
        "中间插入一行只标一行新增，后面的相同行仍然对齐");

  const std::vector<core::DiffLine> deleted = core::line_diff(b, a);
  int del_only = 0;
  for (const core::DiffLine& line : deleted)
    if (line.kind == core::DiffLineKind::Del) ++del_only;
  check(deleted.size() == 4 && del_only == 1, "删除一行只标一行删除");

  const std::vector<core::DiffLine> replaced = core::line_diff({"a", "b"}, {"a", "B"});
  check(replaced.size() == 2 && replaced[1].kind == core::DiffLineKind::Change &&
            replaced[1].a == 1 && replaced[1].b == 1,
        "同一位置的替换配成一行 Change");

  const std::vector<core::DiffLine> identical = core::line_diff(a, a);
  bool all_same = !identical.empty();
  for (const core::DiffLine& line : identical)
    if (line.kind != core::DiffLineKind::Same) all_same = false;
  check(identical.size() == 3 && all_same, "完全相同的内容全部是 Same");
  check(core::line_diff({}, {}).empty(), "空文件比较没有行");

  std::vector<std::string> big_a;
  std::vector<std::string> big_b;
  for (int i = 0; i < 1200; ++i) {
    big_a.push_back("old-" + std::to_string(i));
    big_b.push_back("new-" + std::to_string(i));
  }
  const std::vector<core::DiffLine> big = core::line_diff(big_a, big_b);
  check(big.size() == 1200 && big.front().kind == core::DiffLineKind::Change,
        "超大差异退化为按位置配对，不会因 LCS 表爆内存");

  // 大文件里插一小段：LCS 表超限时也不能退化成整篇错位配对（Myers 路径）。
  std::vector<std::string> large_old;
  for (int i = 0; i < 4000; ++i) large_old.push_back("line-" + std::to_string(i));
  std::vector<std::string> large_new = large_old;
  for (int i = 39; i >= 0; --i)
    large_new.insert(large_new.begin() + 1000, "inserted-" + std::to_string(i));
  const std::vector<core::DiffLine> aligned = core::line_diff(large_old, large_new);
  int aligned_same = 0, aligned_add = 0, aligned_other = 0;
  for (const core::DiffLine& line : aligned) {
    if (line.kind == core::DiffLineKind::Same) ++aligned_same;
    else if (line.kind == core::DiffLineKind::Add) ++aligned_add;
    else ++aligned_other;
  }
  check(aligned_same == 4000 && aligned_add == 40 && aligned_other == 0,
        "大文件中间插入 40 行只标 40 行新增，后续行保持对齐");
}

void test_apply_edits_batch() {
  core::Document doc = core::Document::blank();
  doc.insert(0, "alpha beta gamma");
  std::vector<core::Edit> edits{
      {0, 5, "ALPHA"}, {6, 10, "BETA"}, {11, 16, "GAMMA"}};
  check(doc.apply_edits(std::move(edits)), "批量编辑一次应用多个非重叠区间");
  check(doc.text() == "ALPHA BETA GAMMA", "批量编辑结果正确");
  check(doc.undo() && doc.text() == "alpha beta gamma", "批量编辑只占一步撤销");
  check(!doc.apply_edits({{0, 3, "X"}, {1, 2, "Y"}}), "重叠的批量编辑被拒绝");
  check(doc.text() == "alpha beta gamma", "被拒绝的批量编辑不改动文档");
  check(!doc.apply_edits({{0, 999, "X"}}), "越界的批量编辑被拒绝");
  check(doc.apply_edits({}), "空批量编辑是空操作");
  std::vector<core::Edit> inserts{{0, 0, "A"}, {0, 0, "B"}};
  check(doc.apply_edits(std::move(inserts)) && doc.text() == "ABalpha beta gamma",
        "同位置插入按稳定顺序应用");
}

void test_undo_byte_budget() {
  core::Document doc = core::Document::blank();
  doc.insert(0, std::string(1024 * 1024, 'a'));  // 1MB 基线
  for (int i = 0; i < 40; ++i) doc.splice(0, 1, i % 2 ? "b" : "c");
  int undo_steps = 0;
  while (doc.undo() && undo_steps < 200) ++undo_steps;
  check(undo_steps > 0 && undo_steps < 41,
        "撤销栈按 32MB 字节上限裁剪，不会无限保存整文件快照");
}

void test_history_failure_does_not_block_save(const fs::path& dir) {
  const fs::path file = dir / "history-fail.txt";
  write_bytes(file, "base");
  core::Document doc = core::Document::open(file.string());
  const fs::path blocker = dir / "history-blocker";
  write_bytes(blocker, "not a dir");
  // 父路径是普通文件：create_directories 必失败，但保存本身不能被拖住。
  doc.set_history_dir((blocker / "sub").string());
  doc.insert(doc.text().size(), "!");
  bool threw = false;
  try {
    doc.save();
  } catch (const std::exception&) {
    threw = true;
  }
  check(!threw && read_bytes(file) == "base!", "历史目录不可用时保存仍然成功");
}

void test_silent_short_write_rejected(const fs::path& dir) {
  const fs::path file = dir / "short-write.txt";
  write_bytes(file, "original");
  core::Document doc = core::Document::open(file.string());
  doc.splice(0, doc.text().size(), "much longer content than original");
  // 不抛异常但只写一半：模拟磁盘满/写入被截断，保存必须发现长度不符并放弃提交。
  core::Document::set_writer([](const std::string& path, const std::string& bytes) {
    core::write_all(path, bytes.substr(0, bytes.size() / 2));
  });
  bool rejected = false;
  try {
    doc.save();
  } catch (const std::runtime_error&) {
    rejected = true;
  }
  core::Document::set_writer({});
  check(rejected && read_bytes(file) == "original", "短写不完整时保存失败且原文件不变");
}

void test_save_preserves_symlink(const fs::path& dir) {
  const fs::path target = dir / "link-target.txt";
  const fs::path link = dir / "link.txt";
  write_bytes(target, "base");
  std::error_code ec;
  fs::create_symlink(target.filename(), link, ec);
  if (ec) {
    std::printf("SKIP 当前环境不能创建符号链接，跳过链接保存回归\n");
    return;
  }
  core::Document doc = core::Document::open(link.string());
  doc.insert(doc.text().size(), "!");
  doc.save();
  check(fs::is_symlink(link), "保存符号链接指向的文件后链接本身仍然存在");
  check(read_bytes(target) == "base!", "编辑写入的是链接目标的真实文件");
}

void test_long_path_file_io(const fs::path& dir) {
  // 单个 240 字符目录名，让完整路径超过 Windows MAX_PATH；所有 I/O 走 core::io_path。
  const std::string long_dir = core::from_path(dir) + "/" + std::string(240, 'L');
  std::error_code ec;
  fs::create_directories(core::io_path(long_dir), ec);
  check(!ec, "超长路径目录可创建");
  if (ec) {
    fs::remove(core::io_path(long_dir), ec);
    return;
  }
  const std::string file = long_dir + "/long.txt";
  check(core::write_all(file, "long-path"), "超长路径文件可写");
  check(core::read_all(file) == "long-path", "超长路径文件可读");
  core::Document doc = core::Document::open(file);
  check(doc.text() == "long-path", "编辑器可打开超长路径文件");
  doc.insert(0, "X");
  doc.save();
  check(core::read_all(file) == "Xlong-path", "编辑器可保存超长路径文件");
  fs::remove(core::io_path(file), ec);
  fs::remove(core::io_path(long_dir), ec);
  check(!ec, "超长路径测试目录可清理");
}

void test_json_comments_preserve_strings() {
  std::string error;
  const core::Json value = core::Json::parse(R"({
    // 注释里的 "引号" 不影响解析
    "url": "https://example.com/a//b",
    "markers": "// 和 /* 都是普通文本",
    /* 多行注释 */ "enabled": true,
    "trailing": ["arrays", "too",],
  })", &error);
  const core::Json* url = value.find("url");
  const core::Json* markers = value.find("markers");
  const core::Json* enabled = value.find("enabled");
  check(error.empty() && url && url->is_string() && url->str() == "https://example.com/a//b" &&
            markers && markers->str() == "// 和 /* 都是普通文本" && enabled &&
            enabled->is_bool() && enabled->boolean(),
        "JSONC 注释不会破坏字符串中的 URL 和注释标记");
}

void test_vt_terminal() {
  core::VtTerminal vt(40, 10);
  core::VtPalette pal;
  pal.light_theme = true;
  pal.fg = {10, 20, 30};
  pal.bg = {250, 250, 250};
  vt.set_palette(pal);

  // 1) Alt-Screen 切换：进入副屏写 TUI，再切回主屏，主屏历史丝毫不乱
  vt.feed("primary-line\r\n");
  vt.feed("\x1b[?1049h\x1b[2;5HALT_TUI");
  check(vt.alt_screen() && vt.screen_text(false).find("ALT_TUI") != std::string::npos &&
            vt.screen_text(false).find("primary-line") == std::string::npos,
        "VtTerminal 支持备用屏幕 ?1049h 切换与绝对定位");
  vt.feed("\x1b[?1049l");
  check(!vt.alt_screen() && vt.screen_text(false).find("primary-line") != std::string::npos &&
            vt.screen_text(false).find("ALT_TUI") == std::string::npos,
        "VtTerminal 退出备用屏幕 ?1049l 后完整恢复主屏内容");

  // 2) 真彩前景/背景、粗斜体、下划线、反显与宽字符宽度
  vt.feed("\x1b[1;3;4;7;38;2;12;34;56;48;2;200;100;50m中A\x1b[0m\r\n");
  core::VtCursor cur{};
  core::VtRgb bg{}, fg{};
  bool saw_zh = false;
  bool saw_tail = false;
  bool saw_a = false;
  vt.render_frame(true, cur, bg, fg, [&](const core::VtRowView& row) {
    if (row.viewport_y != 1) return;
    if (row.cell_count >= 3) {
      const core::VtCell& c0 = row.cells[0];
      const core::VtCell& c1 = row.cells[1];
      const core::VtCell& c2 = row.cells[2];
      const std::string_view t0 = row.utf8_pool.substr(c0.utf8_offset, c0.utf8_len);
      const std::string_view t2 = row.utf8_pool.substr(c2.utf8_offset, c2.utf8_len);
      saw_zh = t0 == "中" && c0.width == 2 && c0.bold && c0.italic && c0.underline == 1 &&
               c0.inverse && c0.has_fg && c0.fg == core::VtRgb{12, 34, 56} && c0.has_bg &&
               c0.bg == core::VtRgb{200, 100, 50};
      saw_tail = c1.wide_tail;
      saw_a = t2 == "A" && c2.width == 1;
    }
  });
  check(saw_zh && saw_tail && saw_a && bg == pal.bg && fg == pal.fg,
        "VtTerminal render_frame 正确暴露 24-bit RGB、属性、反显与中文宽字符占位");

  // 3) DSR/DA/ColorScheme/OSC0/OSC7 回调自动应答进 outbox_，且不阻塞
  vt.feed("\x1b[6n\x1b[?996n\x1b]0;ipython\x07\x1b]7;file://host/tmp/my%20dir\x07");
  std::string replies;
  check(vt.take_pty_writes(replies) && replies.find("\x1b[") != std::string::npos &&
            replies.find("997;2n") != std::string::npos && vt.title() == "ipython" &&
            vt.cwd() == "/tmp/my dir",
        "VtTerminal 自动应答光标/亮暗查询并解析 OSC 0 标题与 OSC 7 目录");

  // 4) Bracketed Paste & 按键编码
  vt.feed("\x1b[?2004h");
  vt.send_paste("a\nb");
  std::string pasted;
  check(vt.take_pty_writes(pasted) && pasted == "\x1b[200~a\nb\x1b[201~",
        "VtTerminal 开启 ?2004h 后对粘贴内容自动加 Bracketed Paste 包裹");

  core::VtKeyInput up{};
  up.key = core::VtKeyCode::Up;
  vt.send_key(up);
  std::string key_bytes;
  check(vt.take_pty_writes(key_bytes) && key_bytes == "\x1b[A",
        "VtTerminal KeyEncoder 编码方向键为 VT 序列");

  // 5) Resize Reflow、选区提取与全文搜索
  vt.feed("0123456789abcdefghijklmnopqrstuvwxyz\r\n");
  vt.resize(20, 10, 9, 20);
  check(vt.cols() == 20 && vt.rows() == 10 &&
            vt.screen_text(true).find("0123456789abcdefghijklmnopqrstuvwxyz") !=
                std::string::npos,
        "VtTerminal resize 保持逻辑行完整可重排");
  vt.set_search("primary-line");
  size_t sel_idx = 0, total = 0;
  vt.search_counts(sel_idx, total);
  check(total >= 1 && vt.search_next(false), "VtTerminal 支持回滚搜索与跳转");
  vt.select_line_at(0, 0);
  check(vt.has_selection() && !vt.selection_text().empty(),
        "VtTerminal 支持选区并提取纯文本");
}

void test_frame_pacer() {
  core::FramePacer pacer;
  const auto t0 = std::chrono::steady_clock::now();

  // 1) 首帧与交互输入 0ms 即时绘制，无 33ms 延迟
  auto d = pacer.evaluate(true, false, false, false, t0);
  check(d.draw_now && d.next_wake_ms == -1, "FramePacer 首帧立即出帧");
  pacer.mark_presented(t0);

  // 2) 33ms 窗口内的被动输出合并延后
  d = pacer.evaluate(true, false, false, false, t0 + std::chrono::milliseconds(10));
  check(!d.draw_now && pacer.has_pending() && d.next_wake_ms == 23,
        "FramePacer 33ms 内被动输出合并并给出准确唤醒时间");

  // 3) 同一时间点来了用户交互输入，立刻破除合并 0ms 响应
  d = pacer.evaluate(true, true, false, false, t0 + std::chrono::milliseconds(12));
  check(d.draw_now && !pacer.has_pending(), "FramePacer 用户交互输入 0ms 立即响应");
  pacer.mark_presented(t0 + std::chrono::milliseconds(12));

  // 4) DEC Mode 2026 锁帧（?2026h）暂缓半帧，?2026l 到来或 50ms 超时后释放
  const auto t_hold = t0 + std::chrono::milliseconds(60);
  d = pacer.evaluate(true, false, true, false, t_hold);
  check(!d.draw_now && pacer.has_pending() && d.next_wake_ms == 50,
        "FramePacer 在 ?2026h 锁帧期间暂缓半帧");
  d = pacer.evaluate(false, false, true, false, t_hold + std::chrono::milliseconds(20));
  check(!d.draw_now && d.next_wake_ms == 30, "FramePacer 锁帧 20ms 时继续等待剩余 30ms");
  d = pacer.evaluate(false, false, false, false, t_hold + std::chrono::milliseconds(25));
  check(d.draw_now && !pacer.has_pending(), "FramePacer 收到 ?2026l 后立刻释放合并帧");
  pacer.mark_presented(t_hold + std::chrono::milliseconds(25));

  const auto t_hold2 = t0 + std::chrono::milliseconds(150);
  d = pacer.evaluate(true, false, true, false, t_hold2);
  check(!d.draw_now, "FramePacer 第二次锁帧开始等待");
  d = pacer.evaluate(false, false, true, false, t_hold2 + std::chrono::milliseconds(55));
  check(d.draw_now, "FramePacer 锁帧超过 50ms 兜底强制刷出防饿死");
  pacer.mark_presented(t_hold2 + std::chrono::milliseconds(55));

  // 5) 动画按 16ms 调度，结束后回到空闲等待
  d = pacer.evaluate(true, false, false, true, t0 + std::chrono::milliseconds(220));
  check(d.draw_now && d.next_wake_ms == 16, "FramePacer 动画期按 16ms 节拍推进");
  d = pacer.evaluate(false, false, false, false, t0 + std::chrono::milliseconds(240));
  check(!d.draw_now && d.next_wake_ms == -1, "FramePacer 空闲后不再主动定时器唤醒");

  const auto t_anim = t0 + std::chrono::milliseconds(220);
  pacer.mark_presented(t_anim);
  check(pacer.anim_wake_us(t_anim + std::chrono::microseconds(4000), 6250) == 2250,
        "FramePacer 微秒级节拍精确计算 160Hz (6250us) 剩余唤醒时间");
  check(pacer.anim_wake_us(t_anim + std::chrono::microseconds(6250), 6250) == 0,
        "FramePacer 微秒级节拍到点返回 0");

  // 6) FrameUrgency::Motion 独立 60Hz 封顶，不随高刷动画节拍白烧 CPU；Discrete 可立即抢占
  pacer.reset();
  const auto tm0 = t0 + std::chrono::milliseconds(500);
  d = pacer.evaluate(true, core::FrameUrgency::Motion, false, false, tm0, 6250, 16667);
  check(d.draw_now && !pacer.motion_pending(), "FramePacer Motion 首帧立即出帧");
  pacer.mark_presented(tm0);
  d = pacer.evaluate(true, core::FrameUrgency::Motion, false, false,
                     tm0 + std::chrono::microseconds(6250), 6250, 16667);
  check(!d.draw_now && pacer.motion_pending() && pacer.has_pending(),
        "FramePacer Motion 独立按 motion_interval_us(60Hz) 节流而不随 160Hz 放行");
  const long long wake_u =
      pacer.next_wake_us(d, false, tm0 + std::chrono::microseconds(6250), 6250, 200000, 2000, 16667);
  check(wake_u == 10417, "FramePacer next_wake_us 对齐 Motion 独立剩余微秒");
  d = pacer.evaluate(false, core::FrameUrgency::Passive, false, false,
                     tm0 + std::chrono::microseconds(16667), 6250, 16667);
  check(d.draw_now && !pacer.motion_pending(), "FramePacer Motion 到点后通过 Passive 自动补画尾帧");
  pacer.mark_presented(tm0 + std::chrono::microseconds(16667));
  d = pacer.evaluate(true, core::FrameUrgency::Motion, false, false,
                     tm0 + std::chrono::microseconds(17500), 6250, 16667);
  check(!d.draw_now && pacer.motion_pending(), "FramePacer Motion 再次进入节拍窗口");
  d = pacer.evaluate(true, core::FrameUrgency::Discrete, false, false,
                     tm0 + std::chrono::microseconds(18000), 6250, 16667);
  check(d.draw_now && !pacer.motion_pending(), "FramePacer Discrete 可立即抢占合并中的 Motion");
}

void test_icon_codepoint_ranges() {
  check(core::icon_codepoint(0xE0B4) && core::icon_codepoint(0xF418),
        "BMP PUA 图标码点识别正确");
  check(core::icon_codepoint(0xF08C7) && core::icon_codepoint(0x10FFFD),
        "Nerd Fonts v3 Plane 15/16 扩展 PUA 识别为图标");
  check(!core::icon_codepoint(0x276F) && !core::icon_codepoint(0x1F600),
        "箭头符号与 Emoji 不误判为私有区图标");
}

void test_git_model() {
  // 1) git status --porcelain=v1 -b（含 ahead/behind、暂存+未暂存混合、冲突、重命名与未跟踪）
  const auto st = core::parse_git_status(
      "## main...origin/main [ahead 2, behind 1]\n"
      "M  src/a.cpp\n"
      " M src/b.cpp\n"
      "MM src/both.cpp\n"
      "UU src/conflict.cpp\n"
      "R  old/x.cpp -> new/x.cpp\n"
      "?? untracked.txt\n");
  check(st.branch == "main" && st.upstream == "origin/main" && st.ahead == 2 && st.behind == 1,
        "git status 解析分支与 ahead/behind 计数");
  check(st.staged_count == 3 && st.unstaged_count == 2 && st.conflicted_count == 1 &&
            st.untracked_count == 1,
        "git status 正确统计暂存、未暂存、冲突和未跟踪文件");
  check(st.files[4].old_path == "old/x.cpp" && st.files[4].path == "new/x.cpp",
        "git status 解析重命名路径");

  const auto non_repo = core::parse_git_status(
      "fatal: not a git repository (or any of the parent directories): .git\n"
      "error: something\n");
  check(non_repo.branch.empty() && non_repo.files.empty() &&
            non_repo.staged_count == 0 && non_repo.unstaged_count == 0,
        "非 Git 仓库的 fatal/error 输出不会被误解析为暂存/更改文件");

  // 2) git log 解析 + DAG 分叉合并泳道布局
  const std::string log_raw =
      "c4\x1f" "c4\x1f" "c2 c3\x1f" "HEAD -> main, origin/main\x1f" "Alice\x1f" "a@b\x1f"
      "2026-12-14\x1f" "2 hours ago\x1f" "merge feat\x1f\x1e"
      "c3\x1f" "c3\x1f" "c1\x1f" "feat\x1f" "Bob\x1f" "b@b\x1f"
      "2026-12-14\x1f" "3 hours ago\x1f" "feat work\x1f" "body line\x1e"
      "c2\x1f" "c2\x1f" "c1\x1f\x1f" "Alice\x1f" "a@b\x1f"
      "2026-12-14\x1f" "4 hours ago\x1f" "main work\x1f\x1e"
      "c1\x1f" "c1\x1f\x1f" "tag: v1.0\x1f" "Alice\x1f" "a@b\x1f"
      "2026-12-13\x1f" "1 day ago\x1f" "init\x1f\x1e";
  auto commits = core::parse_git_log(log_raw);
  core::compute_git_graph(commits);
  check(commits.size() == 4 && commits[0].is_head && commits[0].is_merge &&
            commits[0].refs.size() == 2,
        "git log 解析 HEAD、分支 ref、合并标记与提交正文");
  check(commits[0].lane == 0 && commits[0].out_edges.size() == 2 &&
            commits[1].lane == 1 && commits[2].lane == 0 && commits[3].lane == 0,
        "DAG 泳道布局正确分叉并在共同祖先 c1 处合拢");

  // 3) commit changed files (--numstat + --name-status)
  const auto cfiles = core::parse_git_commit_files(
      "12\t3\tsrc/main.cpp\n"
      "5\t0\tnew/a.cpp\n"
      "@@NAMESTATUS@@\n"
      "M\tsrc/main.cpp\n"
      "R100\told/a.cpp\tnew/a.cpp\n");
  check(cfiles.size() == 2 && cfiles[0].added == 12 && cfiles[0].removed == 3 &&
            cfiles[1].status == 'R' && cfiles[1].old_path == "old/a.cpp" &&
            cfiles[1].path == "new/a.cpp",
        "git show 文件改动统计与重命名解析正确");

  // 4) branches, stashes, blame, hunk patch
  const auto branches = core::parse_git_branches(
      "*\x1f" "main\x1f" "refs/heads/main\x1f" "origin/main\x1f" "[ahead 1]\x1f" "1h\x1f" "msg\n"
      " \x1f" "origin/main\x1f" "refs/remotes/origin/main\x1f\x1f\x1f" "1h\x1f" "msg\n"
      " \x1f" "origin/HEAD\x1f" "refs/remotes/origin/HEAD\x1f\x1f\x1f" "1h\x1f" "msg\n");
  check(branches.size() == 2 && branches[0].current && !branches[0].remote && branches[1].remote,
        "分支解析过滤 origin/HEAD 并区分本地与远程");

  const auto stashes = core::parse_git_stashes(
      "stash@{0}\x1f" "5 minutes ago\x1f" "WIP on main: abc work in progress\n");
  check(stashes.size() == 1 && stashes[0].branch == "main" &&
            stashes[0].message == "abc work in progress",
        "stash list 解析分支与消息");

  std::string hdr;
  const auto hunks = core::parse_unified_diff_hunks(
      "diff --git a/a.cpp b/a.cpp\n"
      "index 111..222 100644\n"
      "--- a/a.cpp\n"
      "+++ b/a.cpp\n"
      "@@ -1,2 +1,3 @@\n"
      " int a;\n"
      "+int b;\n"
      " return 0;\n",
      &hdr);
  check(hunks.size() == 1 && hunks[0].new_start == 1 && hunks[0].new_count == 3,
        "unified diff hunk 解析正确");
  const std::string patch = core::build_single_hunk_patch(hdr, hunks[0]);
  check(patch.find("+++ b/a.cpp\n@@ -1,2 +1,3 @@\n int a;\n+int b;\n") != std::string::npos,
        "单 Hunk 补丁生成格式完整");

  // 5) --decorate=full：完整 ref 前缀直接决定身份，不再猜“首段像不像远端名”
  const std::string full_raw =
      "d1\x1f" "d1\x1f\x1f" "HEAD -> refs/heads/main, refs/remotes/origin/main, "
      "refs/remotes/origin/HEAD, tag: refs/tags/v1.0, refs/heads/feature/x\x1f"
      "Alice\x1f" "a@b\x1f" "2026-12-14\x1f" "1 hour ago\x1f" "full refs\x1f\x1e";
  auto full = core::parse_git_log(full_raw);
  check(full.size() == 1 && full[0].is_head && full[0].refs.size() == 4 &&
            full[0].refs[0].name == "main" &&
            full[0].refs[0].kind == core::GitRef::Kind::Head &&
            full[0].refs[1].name == "origin/main" &&
            full[0].refs[1].kind == core::GitRef::Kind::Remote &&
            full[0].refs[2].name == "v1.0" && full[0].refs[2].kind == core::GitRef::Kind::Tag &&
            full[0].refs[3].name == "feature/x" &&
            full[0].refs[3].kind == core::GitRef::Kind::Local,
        "--decorate=full 完整 ref 正确分类（过滤 origin/HEAD，feature/x 不被误判为远端）");

  // 6a) .git 文件解析（linked worktree）
  check(core::parse_gitdir_file("gitdir: /repo/.git/worktrees/wt\n") ==
            "/repo/.git/worktrees/wt",
        ".git 文件解析绝对 gitdir");
  check(core::parse_gitdir_file("gitdir: ../.git/worktrees/wt\r\n") ==
            "../.git/worktrees/wt",
        ".git 文件解析相对 gitdir 并去掉 CR");
  check(core::parse_gitdir_file("gitdir:    C:/repo/.git/worktrees/wt  \n") ==
            "C:/repo/.git/worktrees/wt",
        ".git 文件解析 Windows 盘符路径并去掉多余空白");
  check(core::parse_gitdir_file("not a gitdir file\n").empty() &&
            core::parse_gitdir_file("").empty() && core::parse_gitdir_file("gitdir:\n").empty(),
        ".git 文件非 gitdir 形式或空路径返回空串");

  // 6) 分支名本地校验（照 git check-ref-format --branch）
  check(core::git_branch_name_problem("feature/x-1").empty() &&
            core::git_branch_name_problem("修复/中文名").empty() &&
            core::git_branch_name_problem("release-1.2").empty(),
        "合法分支名通过本地校验");
  check(!core::git_branch_name_problem("").empty() &&
            !core::git_branch_name_problem("  ").empty() &&
            !core::git_branch_name_problem("-lead").empty() &&
            !core::git_branch_name_problem("a..b").empty() &&
            !core::git_branch_name_problem("a//b").empty() &&
            !core::git_branch_name_problem("a@{b").empty() &&
            !core::git_branch_name_problem("trail/").empty() &&
            !core::git_branch_name_problem("tail.").empty() &&
            !core::git_branch_name_problem(".hidden").empty() &&
            !core::git_branch_name_problem("x/.y").empty() &&
            !core::git_branch_name_problem("x.lock").empty() &&
            !core::git_branch_name_problem("has space").empty() &&
            !core::git_branch_name_problem(" main ").empty() &&
            !core::git_branch_name_problem("a~b").empty() &&
            !core::git_branch_name_problem("@").empty() &&
            !core::git_branch_name_problem("HEAD").empty(),
        "非法分支名（空、- 开头、..、//、@{、尾 /、尾 .、点开头段、.lock、空格、~、@、HEAD）全部被拦下");
}

void test_vfs_and_posix_paths(const fs::path& root) {
  check(core::posix_normalize("/a/b/../c/./d") == "/a/c/d", "POSIX 路径归一化折叠 .. 与 .");
  check(core::posix_normalize("src/main.cpp", "/home/alice/proj") == "/home/alice/proj/src/main.cpp",
        "POSIX 相对路径基于 base 拼合");
  check(core::posix_parent("/home/alice/proj") == "/home/alice", "POSIX parent 正确");
  check(core::posix_parent("/") == "/", "POSIX 根目录 parent 保持 /");
  check(core::posix_filename("/home/alice/proj/") == "proj", "POSIX filename 忽略末尾斜杠");
  check(core::posix_join("/home/alice", "sub/a.cpp") == "/home/alice/sub/a.cpp", "POSIX join 正确");
  check(core::posix_relative("/home/alice/proj/src/a.cpp", "/home/alice/proj") == "src/a.cpp",
        "POSIX relative 提取相对路径");
  check(core::posix_path_inside("/home/alice/proj/a.cpp", "/home/alice/proj"),
        "POSIX path_inside 命中子路径");
  check(!core::posix_path_inside("/home/alice/proj2/a.cpp", "/home/alice/proj"),
        "POSIX path_inside 不误命中前缀兄弟目录");
  const std::string uri = core::posix_path_to_uri("/home/alice/my file.cpp");
  check(uri == "file:///home/alice/my%20file.cpp", "POSIX URI 编码空格为 %20");
  check(core::posix_uri_to_path(uri) == "/home/alice/my file.cpp", "POSIX URI 解码可逆");

  const fs::path dir = root / "vfs_local";
  core::Vfs& vfs = core::local_vfs();
  check(!vfs.is_remote(), "LocalVfs 报告非远端");
  check(vfs.mkdir_p((dir / "sub").string()), "LocalVfs mkdir_p 成功");
  const std::string f = (dir / "sub" / "hello.txt").string();
  std::string err;
  check(vfs.write_file_atomic(f, "hello vfs\n", &err) && err.empty(), "LocalVfs 原子写成功");
  const core::FileStat st = vfs.stat(f);
  check(st.exists && st.is_regular && !st.is_dir && st.size == 10, "LocalVfs stat 返回准确元数据");
  std::string content;
  check(vfs.read_file(f, content, &err) && content == "hello vfs\n", "LocalVfs 读取内容一致");
  const std::string f2 = (dir / "sub" / "renamed.txt").string();
  check(vfs.rename_path(f, f2) && !vfs.stat(f).exists && vfs.stat(f2).exists,
        "LocalVfs rename_path 生效");
  check(vfs.remove_tree(dir.string()) && !vfs.stat(dir.string()).exists,
        "LocalVfs remove_tree 清理干净");
}

void test_remote_mux_framing() {
  const std::string p1 = core::encode_rpc_payload(
      "{\"op\":\"stat\"}", std::string_view("raw-payload\0data", 16));
  const std::string p2 = core::encode_resize_payload(132, 43);
  const std::string wire =
      core::encode_mux_frame(7, core::MuxKind::RpcReq, p1) +
      core::encode_mux_frame(9, core::MuxKind::StreamResize, p2) +
      core::encode_mux_frame(9, core::MuxKind::StreamData, "echo hi\n");

  core::MuxDecoder dec;
  std::vector<std::tuple<uint32_t, core::MuxKind, std::string>> got;
  for (size_t i = 0; i < wire.size(); ++i) {
    check(dec.feed(std::string_view(wire.data() + i, 1),
                   [&](const core::MuxFrame& f) {
                     got.emplace_back(f.stream_id, f.kind, std::string(f.payload));
                   }),
          "MuxDecoder 单字节喂入持续成功");
  }
  check(got.size() == 3 && dec.buffered_bytes() == 0, "MuxDecoder 精确解出 3 帧且无残留");
  std::string_view meta;
  std::string_view raw;
  check(core::decode_rpc_payload(std::get<2>(got[0]), meta, raw) &&
            meta == "{\"op\":\"stat\"}" && raw == std::string_view("raw-payload\0data", 16),
        "RPC payload 保留含 NUL 的二进制正文");
  int cols = 0, rows = 0;
  check(std::get<1>(got[1]) == core::MuxKind::StreamResize &&
            core::decode_resize_payload(std::get<2>(got[1]), cols, rows) && cols == 132 &&
            rows == 43,
        "StreamResize 编解码正确");
  check(std::get<1>(got[2]) == core::MuxKind::StreamData && std::get<2>(got[2]) == "echo hi\n",
        "StreamData 帧一致");

  std::string bad_len;
  core::write_u32_le(bad_len, core::kMuxMaxPayload + 1);
  core::write_u32_le(bad_len, 1);
  bad_len.push_back(static_cast<char>(core::MuxKind::RpcReq));
  check(!dec.feed(bad_len, {}), "MuxDecoder 拒绝超上限帧头");
}

void test_ipython_bridge_data(const fs::path& dir) {
  {
    const std::string good =
        R"SNAP({"version":1,"vars":[{"name":"alpha","type":"int","shape":"","summary":"42","preview":""},)SNAP"
        R"SNAP({"name":"df","type":"DataFrame","shape":"(3, 2)","summary":"a b","preview":"a b\n0 1 4"}],)SNAP"
        R"SNAP("figures":[{"file":"figures/fig_0001.png"}],"error":""})SNAP";
    std::string err = "stale";
    const core::IpythonDataSnapshot snap = core::parse_ipython_data_snapshot(good, &err);
    check(snap.valid && err.empty() && snap.error.empty() && snap.variables.size() == 2 &&
              snap.variables[0].name == "alpha" && snap.variables[0].type == "int" &&
              snap.variables[0].summary == "42" && snap.variables[1].name == "df" &&
              snap.variables[1].shape == "(3, 2)" &&
              snap.variables[1].preview.find("0 1 4") != std::string::npos &&
              snap.figures.size() == 1 && snap.figures[0].file == "figures/fig_0001.png",
          "parse_ipython_data_snapshot 解析正常快照");
  }
  {
    std::string err;
    const core::IpythonDataSnapshot snap =
        core::parse_ipython_data_snapshot("{\"version\":1,", &err);
    check(!snap.valid && !snap.error.empty() && !err.empty(),
          "parse_ipython_data_snapshot 拒绝畸形 JSON");
  }
  {
    std::string err;
    const core::IpythonDataSnapshot snap =
        core::parse_ipython_data_snapshot(R"({"version":1,"vars":"bad","figures":[]})", &err);
    check(!snap.valid && snap.error.find("vars") != std::string::npos && !err.empty(),
          "parse_ipython_data_snapshot 拒绝 vars 字段类型错误");
    const core::IpythonDataSnapshot bad_name = core::parse_ipython_data_snapshot(
        R"({"version":1,"vars":[{"name":123,"type":"int"}],"figures":[]})", &err);
    check(!bad_name.valid && bad_name.error.find("name") != std::string::npos,
          "parse_ipython_data_snapshot 拒绝变量 name 非字符串");
    const core::IpythonDataSnapshot bad_preview = core::parse_ipython_data_snapshot(
        R"({"version":1,"vars":[{"name":"a","type":"int","preview":5}],"figures":[]})", &err);
    check(!bad_preview.valid && bad_preview.error.find("preview") != std::string::npos,
          "parse_ipython_data_snapshot 拒绝 preview 非字符串");
    const core::IpythonDataSnapshot bad_fig = core::parse_ipython_data_snapshot(
        R"({"version":1,"vars":[],"figures":[{"file":7}]})", &err);
    check(!bad_fig.valid && bad_fig.error.find("file") != std::string::npos,
          "parse_ipython_data_snapshot 拒绝图路径非字符串");
    const core::IpythonDataSnapshot unsafe_fig = core::parse_ipython_data_snapshot(
        R"({"version":1,"vars":[],"figures":[{"file":"../secret.png"}]})", &err);
    check(!unsafe_fig.valid && unsafe_fig.error.find("相对路径") != std::string::npos,
          "parse_ipython_data_snapshot 拒绝跳出桥目录的图路径");
  }
  {
    std::string vars;
    for (int i = 0; i < 201; ++i) {
      if (!vars.empty()) vars += ",";
      vars += "{\"name\":\"v" + std::to_string(i) + "\",\"type\":\"int\"}";
    }
    std::string err;
    const core::IpythonDataSnapshot snap = core::parse_ipython_data_snapshot(
        "{\"version\":1,\"vars\":[" + vars + "],\"figures\":[]}", &err);
    check(!snap.valid && snap.error.find("变量数量") != std::string::npos,
          "parse_ipython_data_snapshot 拒绝超过 200 个变量");
    std::string figs;
    for (int i = 0; i < 21; ++i) {
      if (!figs.empty()) figs += ",";
      figs += "{\"file\":\"figures/fig_" + std::to_string(i) + ".png\"}";
    }
    const core::IpythonDataSnapshot too_many_figs = core::parse_ipython_data_snapshot(
        "{\"version\":1,\"vars\":[],\"figures\":[" + figs + "]}", &err);
    check(!too_many_figs.valid && too_many_figs.error.find("图片数量") != std::string::npos,
          "parse_ipython_data_snapshot 拒绝超过 20 张图");
  }
  {
    const std::string preview(70000, 'x');
    const std::string json =
        "{\"version\":1,\"vars\":[{\"name\":\"big\",\"type\":\"str\",\"preview\":\"" + preview +
        "\"}],\"figures\":[]}";
    std::string err;
    const core::IpythonDataSnapshot snap = core::parse_ipython_data_snapshot(json, &err);
    check(snap.valid && snap.variables.size() == 1 && !snap.variables[0].preview.empty() &&
              snap.variables[0].preview.size() <= 65536 &&
              snap.variables[0].preview.size() < preview.size(),
          "parse_ipython_data_snapshot 截断超长 preview");
    const std::string huge = "{\"version\":1,\"vars\":[],\"figures\":[],\"error\":\"" +
                             std::string(600 * 1024, 'y') + "\"}";
    const core::IpythonDataSnapshot rejected = core::parse_ipython_data_snapshot(huge, &err);
    check(!rejected.valid && rejected.error.find("过大") != std::string::npos,
          "parse_ipython_data_snapshot 拒绝超大 payload");
  }
  {
    std::string err;
    const core::IpythonDataSnapshot snap = core::parse_ipython_data_snapshot(
        R"({"version":1,"vars":[],"figures":[],"error":"bridge boom"})", &err);
    check(snap.valid && err.empty() && snap.error == "bridge boom",
          "parse_ipython_data_snapshot 保留 error 字段");
  }
}

void test_ipython_bridge_table() {
  {
    const core::IpythonDataSnapshot snap = core::parse_ipython_data_snapshot(
        R"J({"version":1,"vars":[],"figures":[{"file":"figures/fig_0001.png"},{"file":"figures/fig_0002.png","inline":false}],"error":""})J",
        nullptr);
    check(snap.valid && snap.figures.size() == 2 && snap.figures[0].inline_ok &&
              !snap.figures[1].inline_ok,
          "快照表格：图 inline 字段默认 true、可显式 false");
    const core::IpythonDataSnapshot bad = core::parse_ipython_data_snapshot(
        R"J({"version":1,"vars":[],"figures":[{"file":"figures/fig_0001.png","inline":"no"}],"error":""})J",
        nullptr);
    check(!bad.valid, "快照表格：图 inline 非布尔时拒绝");
  }
  {
    const std::string json =
        R"J({"version":1,"vars":[{"name":"df","type":"DataFrame","shape":"(2, 2)","summary":"df","preview":"","table":{"columns":["a","b"],"index":["0","1"],"rows":[["1","中文"],["2","4"]],"truncated":true}}],"figures":[],"error":""})J";
    std::string err;
    const core::IpythonDataSnapshot snap = core::parse_ipython_data_snapshot(json, &err);
    check(snap.valid && err.empty() && snap.variables.size() == 1, "快照表格：解析成功");
    if (!snap.variables.empty()) {
      const core::IpythonVariable& v = snap.variables[0];
      check(v.has_table && v.table_truncated && v.table_columns.size() == 2 &&
                v.table_index.size() == 2 && v.table_rows.size() == 2 &&
                v.table_rows[0][1] == "中文" && v.table_rows[1][0] == "2",
            "快照表格：读取 columns/index/rows/truncated");
    }
  }
  {
    std::string err;
    const core::IpythonDataSnapshot snap = core::parse_ipython_data_snapshot(
        R"J({"version":1,"vars":[{"name":"x","type":"int","summary":"1"}],"figures":[],"error":""})J",
        &err);
    check(snap.valid && !snap.variables.empty() && !snap.variables[0].has_table,
          "快照表格：无 table 字段时保持兼容");
  }
  {
    const auto bad = [](const std::string& body) {
      const std::string json =
          R"({"version":1,"vars":[{"name":"df","type":"DataFrame",)" + body +
          R"(}],"figures":[],"error":""})";
      return core::parse_ipython_data_snapshot(json, nullptr);
    };
    check(!bad(R"("table":{"columns":["a"],"rows":[["1"],["2"]],"index":["0"]})").valid,
          "快照表格：index 长度不匹配时拒绝");
    check(!bad(R"("table":{"columns":["a"],"rows":[[1]]})").valid,
          "快照表格：非字符串单元格时拒绝");
    check(!bad(R"("table":"bad")").valid, "快照表格：table 非对象时拒绝");
    check(!bad(R"("table":{"columns":["a"],"rows":[["1"]],"truncated":"no"})").valid,
          "快照表格：truncated 非布尔时拒绝");
  }
}

void test_ipython_bridge_install(const fs::path& dir) {
  const fs::path cache = dir / "cache";
  const char* old_xdg = std::getenv("XDG_CACHE_HOME");
  const char* old_local = std::getenv("LOCALAPPDATA");
  const std::string saved_xdg = old_xdg ? old_xdg : "";
  const std::string saved_local = old_local ? old_local : "";
  const auto set_env = [](const char* name, const std::string& value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    ::setenv(name, value.c_str(), 1);
#endif
  };
  set_env("XDG_CACHE_HOME", core::from_path(cache));
  set_env("LOCALAPPDATA", core::from_path(cache));

  const fs::path workspace = dir / "ipython-bridge-project";
  const fs::path ipython_dir = dir / "ipython-home";
  fs::create_directories(workspace);
  write_bytes(workspace / "keep.txt", "keep");
  const std::string workspace_utf8 = core::from_path(workspace);
  const std::string bridge = core::ipython_bridge_dir(workspace_utf8);
  const fs::path old_snapshot = core::to_path(bridge) / "snapshot.json";
  const fs::path old_figures = core::to_path(bridge) / "figures";
  fs::create_directories(old_figures);
  write_bytes(old_snapshot, R"({"version":1,"vars":[],"figures":[],"error":""})");
  write_bytes(old_figures / "fig_0001.png", "old");

  std::string bridge_out;
  std::string err;
  const bool ok = core::install_ipython_bridge(workspace_utf8, core::from_path(ipython_dir),
                                               bridge_out, &err);
  check(ok && err.empty() && bridge_out == bridge,
        "install_ipython_bridge 成功并返回规范化桥目录");
  const fs::path script = ipython_dir / "profile_default" / "startup" / "00_quanta_bridge.py";
  const std::string script_text = read_bytes(script);
  check(fs::is_directory(core::to_path(bridge) / "figures") && fs::exists(script) &&
            script_text.find("QUANTA_BRIDGE_DIR") != std::string::npos &&
            script_text.find("post_run_cell") != std::string::npos &&
            script_text.find("snapshot.json") != std::string::npos &&
            script_text.find("exec(compile(") != std::string::npos &&
            script_text.find("_quanta_bridge") != std::string::npos &&
            script_text.find("_quanta_bridge_installed") != std::string::npos &&
            script_text.find("FigureManagerBase") != std::string::npos &&
            script_text.find("start_main_loop") != std::string::npos,
        "install_ipython_bridge 写出启动脚本并创建 figures 目录");
  check(!fs::exists(old_snapshot) && fs::is_directory(old_figures) &&
            fs::is_empty(old_figures),
        "install_ipython_bridge 清掉旧 snapshot 与旧 figures");
  check(fs::is_directory(core::to_path(core::cache_dir() + "/matplotlib")) &&
            read_bytes(core::to_path(core::cache_dir() + "/matplotlib/matplotlibrc"))
                    .find("backend: Agg") != std::string::npos,
        "install_ipython_bridge 创建 matplotlib 配置目录并固定 Agg 后端");
  check(read_bytes(workspace / "keep.txt") == "keep",
        "install_ipython_bridge 不碰用户项目目录");

  const fs::path not_dir = dir / "not-a-dir";
  write_bytes(not_dir, "x");
  std::string bad_out = "stale";
  std::string bad_err;
  const bool bad = core::install_ipython_bridge(workspace_utf8, core::from_path(not_dir),
                                                bad_out, &bad_err);
  check(!bad && bad_out.empty() && !bad_err.empty(),
        "install_ipython_bridge 在 IPYTHONDIR 不可创建时失败并返回错误");
  {
    const std::string custom = bridge + "/console_2";
    std::string custom_out;
    std::string custom_err;
    const bool ok_custom = core::install_ipython_bridge(
        workspace_utf8, core::from_path(ipython_dir), custom_out, &custom_err, nullptr, custom);
    check(ok_custom && custom_out == custom &&
              fs::is_directory(core::to_path(custom) / "figures"),
          "install_ipython_bridge 支持自定义桥目录（多控制台）");
  }

  set_env("XDG_CACHE_HOME", saved_xdg);
  set_env("LOCALAPPDATA", saved_local);
}

void test_launch_config_load_resolve(const fs::path& dir) {
  const fs::path ws = dir / "launch-config-ws";
  fs::create_directories(ws / ".vscode");
  fs::create_directories(ws / "sub");
  write_bytes(ws / "sub" / "CMakeLists.txt", "add_executable(demo demo.cpp)\n");
  write_bytes(ws / "app.py", "print('app')\n");
  write_bytes(ws / ".vscode" / "launch.json", R"JSONC(
{
  // JSONC 注释与尾随逗号
  "version": "0.2.0",
  "justMyCode": false,
  "configurations": [
    {
      "name": "C++: demo (Debug)",
      "type": "cppdbg",
      "request": "launch",
      "program": "${command:cmake.launchTargetPath}",
      "cwd": "${command:cmake.getLaunchTargetDirectory}",
      "args": ["--flag", "${workspaceFolder}"],
      "stopAtEntry": true,
      "environment": [
        {"name": "A", "value": "1"},
        {"name": "B", "value": "2"}
      ],
      "env": {"B": "override", "C": "${workspaceFolder}/c"},
      "MIMode": "gdb",
      "setupCommands": [{"text": "-enable-pretty-printing"}],
      "cmakeLists": "${workspaceFolder}/sub/CMakeLists.txt",
      "buildDirectory": "${workspaceFolder}/out/demo",
      "target": "demo",
    },
    {
      "name": "Python: app.py",
      "type": "debugpy",
      "request": "launch",
      "program": "${workspaceFolder}/app.py",
      "args": ["--py"],
      "justMyCode": true,
    },
    {
      "name": "Legacy",
      "program": "${workspaceFolder}/legacy.cpp"
    }
  ]
}
)JSONC");
  const std::string root = core::from_path(ws);
  const core::LaunchLoadResult doc = core::load_launch_config(root);
  check(doc.exists && doc.from_legacy && doc.ok && doc.configs.size() == 3 &&
            doc.path == core::from_path(ws / ".vscode" / "launch.json"),
        "launch.json 带注释解析出 3 条配置（旧 .vscode 路径兼容读取）");
  const core::LaunchConfig& cpp = doc.configs[0];
  check(cpp.is_cpp() && !cpp.is_python() && cpp.stop_on_entry && !cpp.just_my_code &&
            cpp.has_setup_commands && cpp.env.size() == 3 && cpp.env[0].second == "1" &&
            cpp.env[1].second == "override" && cpp.env[2].first == "C",
        "launch.json 解析 stopAtEntry/顶层 justMyCode 继承/environment 与 env 合并");
  check(doc.configs[1].is_python() && doc.configs[1].just_my_code &&
            doc.configs[2].type.empty(),
        "launch.json 解析 Python 配置与无 type 旧配置");

  core::ResolvedLaunch resolved;
  std::string err;
  core::LaunchResolveOptions opts;
  opts.workspace_root = root;
  opts.selected_name = "C++: demo (Debug)";
  const bool cpp_ok = core::resolve_launch_config(doc, opts, resolved, &err);
  const std::string expected_program =
      core::from_path(fs::path(ws) / "out" / "demo" / core::shell::exe_name("demo"));
  check(cpp_ok && resolved.cpp && !resolved.python && resolved.program == expected_program &&
            resolved.cwd == root && resolved.cmake_lists == core::from_path(ws / "sub" / "CMakeLists.txt") &&
            resolved.build_directory == core::from_path(ws / "out" / "demo") &&
            resolved.config.args.size() == 2 && resolved.config.args[1] == root &&
            resolved.config.env[2].second == root + "/c",
        "resolve C++ 配置：target/BuildDirectory 推导 program，默认 cwd 为工作区根并展开变量");

  opts.selected_name = "Python: app.py";
  check(core::resolve_launch_config(doc, opts, resolved, &err) && resolved.python &&
            !resolved.cpp && resolved.program == core::from_path(ws / "app.py") &&
            resolved.cwd == root && resolved.config.args.size() == 1 &&
            resolved.config.args[0] == "--py",
        "resolve Python 配置：program 与缺省 cwd=工作区根");

  opts.selected_name.clear();
  opts.active_file = core::from_path(ws / "app.py");
  check(core::resolve_launch_config(doc, opts, resolved, &err) && resolved.python &&
            resolved.config.name == "Python: app.py",
        "未显式选择时 Python 文件匹配第一条 Python 配置");
  opts.active_file = core::from_path(ws / "main.cpp");
  check(core::resolve_launch_config(doc, opts, resolved, &err) && resolved.cpp &&
            resolved.config.name == "C++: demo (Debug)",
        "未显式选择时 C++ 文件匹配第一条 C++ 配置");

  opts.active_file.clear();
  opts.selected_name = "missing";
  check(!core::resolve_launch_config(doc, opts, resolved, &err) &&
            err.find("找不到调试配置") != std::string::npos,
        "指定不存在的调试配置明确报错而不是静默换配置");

  // MIMode 非 gdb 与缺 program 都必须明确报错；无 target 时唯一 add_executable 可自动采用。
  const fs::path ws2 = dir / "launch-config-edge";
  fs::create_directories(ws2 / ".vscode");
  fs::create_directories(ws2 / "proj");
  write_bytes(ws2 / "proj" / "CMakeLists.txt", "add_executable(only main.cpp)\n");
  write_bytes(ws2 / ".vscode" / "launch.json", R"({
    "configurations": [
      {"name": "bad-mode", "type": "cppdbg", "program": "${workspaceFolder}/a", "MIMode": "msvc"},
      {"name": "no-prog", "type": "debugpy"},
      {"name": "auto-target", "type": "cppdbg", "program": "${command:cmake.launchTargetPath}",
       "cmakeLists": "${workspaceFolder}/proj/CMakeLists.txt"}
    ]
  })");
  const std::string root2 = core::from_path(ws2);
  const core::LaunchLoadResult doc2 = core::load_launch_config(root2);
  core::LaunchResolveOptions o2;
  o2.workspace_root = root2;
  o2.selected_name = "bad-mode";
  check(!core::resolve_launch_config(doc2, o2, resolved, &err) &&
            err.find("MIMode") != std::string::npos,
        "launch.json 非 gdb 的 MIMode 明确报错");
  o2.selected_name = "no-prog";
  check(!core::resolve_launch_config(doc2, o2, resolved, &err) &&
            err.find("program") != std::string::npos,
        "launch.json 缺 program/target 明确报错");
  o2.selected_name = "auto-target";
  const bool auto_ok = core::resolve_launch_config(doc2, o2, resolved, &err);
  check(auto_ok && resolved.config.target == "only" &&
            resolved.target_path ==
                core::from_path(ws2 / "proj" / "build" / core::shell::exe_name("only")),
        "CMakeLists 唯一可执行目标可自动补 target 并解析 launchTargetPath");

  // 相对 program 按 cwd 解析。
  const fs::path ws3 = dir / "launch-config-relative";
  fs::create_directories(ws3 / ".vscode");
  write_bytes(ws3 / ".vscode" / "launch.json", R"({
    "configurations": [{
      "name": "rel", "type": "debugpy", "program": "src/tool.py", "cwd": "run"
    }]
  })");
  core::LaunchLoadResult doc3 = core::load_launch_config(core::from_path(ws3));
  core::LaunchResolveOptions o3;
  o3.workspace_root = core::from_path(ws3);
  check(core::resolve_launch_config(doc3, o3, resolved, &err) &&
            resolved.cwd == core::from_path(ws3 / "run") &&
            resolved.program == core::from_path(ws3 / "run" / "src" / "tool.py"),
        "相对 program/cwd 均按工作区根与 cwd 解析为绝对路径");

  const fs::path missing = dir / "launch-config-missing";
  fs::create_directories(missing);
  const core::LaunchLoadResult none = core::load_launch_config(core::from_path(missing));
  check(!none.exists && none.ok && none.configs.empty(),
        "未配置 launch.json 时 load 返回 exists=false 且不报错");

  // 同时存在时 .quanta/launch.json 优先，旧 .vscode/launch.json 不再覆盖它。
  fs::create_directories(ws / ".quanta");
  write_bytes(ws / ".quanta" / "launch.json", R"({
    "configurations": [{"name": "quanta-primary", "type": "debugpy", "program": "${workspaceFolder}/app.py"}]
  })");
  const core::LaunchLoadResult primary = core::load_launch_config(root);
  check(primary.exists && primary.ok && !primary.from_legacy && primary.configs.size() == 1 &&
            primary.path == core::from_path(ws / ".quanta" / "launch.json") &&
            primary.configs[0].name == "quanta-primary",
        "同时存在 .quanta 与 .vscode 配置时优先 .quanta/launch.json");
}

void test_cmake_discovery_and_build_plan(const fs::path& dir) {
  const fs::path ws = dir / "cmake-discovery";
  fs::create_directories(ws / "sub");
  fs::create_directories(ws / "build");
  fs::create_directories(ws / ".git");
  fs::create_directories(ws / "out");
  fs::create_directories(ws / ".hidden");
  write_bytes(ws / "CMakeLists.txt",
              "add_executable(demo main.cpp)\n"
              "# add_executable(ghost ghost.cpp)\n"
              "add_executable(alias ALIAS demo)\n"
              "add_executable(imported IMPORTED demo)\n"
              "add_executable(tool WIN32 tool.cpp)\n"
              "add_executable(${VAR} var.cpp)\n"
              "add_subdirectory(sub)\n");
  write_bytes(ws / "sub" / "CMakeLists.txt", "add_executable(subtool sub.cpp)\n");
  write_bytes(ws / "build" / "CMakeLists.txt", "add_executable(buildtool b.cpp)\n");
  write_bytes(ws / ".git" / "CMakeLists.txt", "add_executable(gittool g.cpp)\n");
  write_bytes(ws / "out" / "CMakeLists.txt", "add_executable(outtool o.cpp)\n");
  write_bytes(ws / ".hidden" / "CMakeLists.txt", "add_executable(hiddentool h.cpp)\n");
  const std::vector<std::string> targets =
      core::discover_cmake_executables(core::from_path(ws / "CMakeLists.txt"));
  check(targets.size() == 3 && targets[0] == "demo" && targets[1] == "tool" &&
            targets[2] == "subtool",
        "add_executable 探测支持 WIN32/add_subdirectory 并跳过 ALIAS/IMPORTED/变量/注释");
  // 条件里关掉的目标不会出现在生成的构建系统里：Makefile 只列 demo/tool，Ninja 只有 demo。
  write_bytes(ws / "build" / "Makefile",
              "all: cmake_check_build_system\n"
              "demo: cmake_check_build_system\n"
              "tool: cmake_check_build_system\n");
  const std::vector<std::string> from_make = core::discover_cmake_executables(
      core::from_path(ws / "CMakeLists.txt"), core::from_path(ws / "build"));
  check(from_make.size() == 2 && from_make[0] == "demo" && from_make[1] == "tool",
        "配置过的构建目录按 Makefile 规则过滤掉没被构建的目标");
  std::remove(core::from_path(ws / "build" / "Makefile").c_str());
  write_bytes(ws / "build" / "build.ninja",
              "build CMakeFiles/demo.dir/main.cpp.o: CXX_COMPILER main.cpp\n"
              "build demo: CXX_EXECUTABLE_LINKER CMakeFiles/demo.dir/main.cpp.o\n");
  const std::vector<std::string> from_ninja = core::discover_cmake_executables(
      core::from_path(ws / "CMakeLists.txt"), core::from_path(ws / "build"));
  check(from_ninja.size() == 1 && from_ninja[0] == "demo",
        "Ninja 构建目录按 build.ninja 规则过滤目标");
  std::remove(core::from_path(ws / "build" / "build.ninja").c_str());
  const std::vector<std::string> unconfigured = core::discover_cmake_executables(
      core::from_path(ws / "CMakeLists.txt"), core::from_path(ws / "build"));
  check(unconfigured == targets, "还没生成构建系统的目录仍回退静态扫描结果");
  const std::vector<std::string> projects = core::find_cmake_projects(core::from_path(ws));
  check(projects.size() == 2 && projects[0] == core::from_path(ws / "CMakeLists.txt") &&
            projects[1] == core::from_path(ws / "sub" / "CMakeLists.txt"),
        "find_cmake_projects 根优先并跳过 build/.git/out/隐藏目录");

  const fs::path proj = dir / "cmake-custom-build";
  fs::create_directories(proj / "src");
  write_bytes(proj / "src" / "CMakeLists.txt", "add_executable(app main.cpp)\n");
  const std::string lists = core::from_path(proj / "src" / "CMakeLists.txt");
  const std::string build_dir = core::from_path(proj / "custom-build");
  core::CmakeContext ctx = core::resolve_cmake_context(lists, build_dir);
  check(ctx.cmake_lists == lists && ctx.source_dir == core::from_path(proj / "src") &&
            ctx.build_directory == build_dir,
        "resolve_cmake_context 处理指定构建目录");
  core::ProjectBuild plan = core::plan_cmake_build(ctx, true, false);
  check(plan.error.empty() && plan.command.find("cmake -S " + core::shell::quote(ctx.source_dir)) !=
                                  std::string::npos &&
            plan.command.find("-B " + core::shell::quote(build_dir)) != std::string::npos &&
            plan.command.find("-G Ninja") != std::string::npos &&
            plan.command.find("cmake --build") != std::string::npos,
        "plan_cmake_build 未配置时用指定 CMakeLists/构建目录并可选 Ninja");
  fs::create_directories(proj / "custom-build");
  write_bytes(proj / "custom-build" / "CMakeCache.txt", "CMAKE_GENERATOR:INTERNAL=Ninja\n");
  core::ProjectBuild built = core::plan_project_build_at(lists, build_dir, true, false);
  check(built.error.empty() &&
            built.command == "cmake --build " + core::shell::quote(build_dir) + " --parallel",
        "plan_project_build_at 已配置且 CMakeLists 未变时只增量构建指定目录");
  core::ProjectBuild clean = core::plan_project_build_at(lists, build_dir, true, true);
  check(clean.error.empty() &&
            clean.command == "cmake --build " + core::shell::quote(build_dir) +
                                 " --clean-first --parallel",
        "plan_project_build_at clean 使用 --clean-first 且不重配");
  core::ProjectBuild missing =
      core::plan_project_build_at(core::from_path(proj / "missing" / "CMakeLists.txt"), "", true,
                                  false);
  check(!missing.error.empty(), "缺失 CMakeLists 时构建计划明确报错");

  // buildType / buildTarget：指定类型时配置命令带类型、构建命令带 target/config；
  // cache 类型一致则只增量构建，不一致才重配。
  const fs::path rel_build = proj / "rel-build";
  core::ProjectBuild rel_plan =
      core::plan_project_build_at(lists, core::from_path(rel_build), true, false, "Release", "app");
  check(rel_plan.error.empty() &&
            rel_plan.command.find("-DCMAKE_BUILD_TYPE=Release") != std::string::npos &&
            rel_plan.command.find("--target " + core::shell::quote("app")) != std::string::npos &&
            rel_plan.command.find("--config " + core::shell::quote("Release")) !=
                std::string::npos &&
            rel_plan.command.find("cmake --build") != std::string::npos,
        "plan_project_build_at 支持 buildType=Release 与指定 target");
  fs::create_directories(rel_build);
  write_bytes(rel_build / "CMakeCache.txt", "CMAKE_BUILD_TYPE:STRING=Debug\n");
  check(core::read_cmake_cache_build_type(core::from_path(rel_build)) == "Debug",
        "read_cmake_cache_build_type 读取已有缓存类型");
  core::ProjectBuild rel_re =
      core::plan_project_build_at(lists, core::from_path(rel_build), true, false, "Release", "app");
  check(rel_re.command.find("cmake -S ") != std::string::npos &&
            rel_re.command.find("-DCMAKE_BUILD_TYPE=Release") != std::string::npos,
        "buildType 与 cache 不一致时重新配置为所选类型");
  write_bytes(rel_build / "CMakeCache.txt", "CMAKE_BUILD_TYPE:STRING=Release\n");
  core::ProjectBuild rel_same =
      core::plan_project_build_at(lists, core::from_path(rel_build), true, true, "Release", "app");
  check(rel_same.command.find("cmake -S ") == std::string::npos &&
            rel_same.command.find("--clean-first") != std::string::npos &&
            rel_same.command.find("--target " + core::shell::quote("app")) != std::string::npos &&
            rel_same.command.find("--config " + core::shell::quote("Release")) !=
                std::string::npos,
        "buildType 与 cache 一致时不重配，clean 构建带 --clean-first 与 target/config");
}

void test_launch_cmake_bin_and_empty_json(const fs::path& dir) {
  const fs::path ws = dir / "launch-bin";
  fs::create_directories(ws / "build" / "bin");
  write_bytes(ws / "CMakeLists.txt", "add_executable(demo demo.cpp)\n");
  write_bytes(ws / "build" / "CMakeCache.txt", "CMAKE_GENERATOR:INTERNAL=Unix Makefiles\n");
  const std::string demo_exe = core::shell::exe_name("demo");
  const fs::path bin = ws / "build" / "bin" / demo_exe;
  write_bytes(bin, "#!/bin/sh\n");
  fs::permissions(bin, fs::perms::owner_all, fs::perm_options::add);
  // 0 字节的 launch.json（占位/损坏）应视为未配置，而不是卡在 JSON 解析失败。
  fs::create_directories(ws / ".quanta");
  write_bytes(ws / ".quanta" / "launch.json", "");
  const core::LaunchLoadResult empty_doc = core::load_launch_config(core::from_path(ws));
  check(!empty_doc.exists && empty_doc.ok, "0 字节 launch.json 视为未配置而不是解析失败");
  core::LaunchAddRequest req;
  req.add_cpp = true;
  req.ensure_other = false;
  req.cmake_lists = core::from_path(ws / "CMakeLists.txt");
  req.target = "demo";
  std::string written, error, warning;
  std::vector<std::string> names;
  check(core::upsert_launch_config(core::from_path(ws), req, &written, &names, &error, &warning) &&
            error.empty(),
        "空 launch.json 上新增 C++ 配置成功写入");
  check(core::read_all(written).find("\"target\": \"demo\"") != std::string::npos,
        "空 launch.json 被重建为包含 C++ 配置的合法 JSON");
  // 已清空的 .quanta/launch.json 不应从旧 .vscode/launch.json 复活模板配置；
  // 且新增单个配置时不再自动夹带另一语言的配套配置。
  write_bytes(ws / ".quanta" / "launch.json", "");
  write_bytes(ws / ".vscode" / "launch.json",
              "{\"configurations\":[{\"name\":\"(gdb) 启动\",\"type\":\"cppdbg\","
              "\"program\":\"${command:cmake.launchTargetPath}\"}]}");
  names.clear();
  check(core::upsert_launch_config(core::from_path(ws), req, &written, &names, &error, &warning) &&
            error.empty() && names.size() == 1,
        "清空 .quanta/launch.json 后新增单个配置不会迁移旧模板或夹带配套配置");
  const core::LaunchLoadResult clean_doc = core::load_launch_config(core::from_path(ws));
  check(clean_doc.ok && clean_doc.configs.size() == 1 && clean_doc.configs[0].is_cpp() &&
            clean_doc.configs[0].name != "(gdb) 启动",
        "清理后的 launch.json 只包含本次新增的 C++ 配置");
  // ${command:cmake.launchTargetPath}：二进制在 build/bin/ 而不是 build/ 根时也能找到。
  write_bytes(ws / "demo.cpp", "int main() { return 0; }\n");
  write_bytes(ws / ".quanta" / "launch.json",
              "{\"version\":\"0.2.0\",\"configurations\":[{\"name\":\"(gdb) 启动\","
              "\"type\":\"cppdbg\",\"request\":\"launch\","
              "\"program\":\"${command:cmake.launchTargetPath}\"},"
              "{\"name\":\"C++: demo (Debug)\","
              "\"type\":\"cppdbg\",\"request\":\"launch\","
              "\"program\":\"${command:cmake.launchTargetPath}\","
              "\"cmakeLists\":\"${workspaceFolder}/CMakeLists.txt\","
              "\"buildDirectory\":\"${workspaceFolder}/build\",\"target\":\"demo\"}]}");
  const core::LaunchLoadResult doc = core::load_launch_config(core::from_path(ws));
  core::ResolvedLaunch res;
  core::LaunchResolveOptions opts;
  opts.workspace_root = core::from_path(ws);
  opts.active_file = core::from_path(ws / "demo.cpp");
  std::string err;
  check(core::resolve_launch_config(doc, opts, res, &err) && res.program == core::from_path(bin),
        "C++ 目标二进制自动识别到 build/bin 下的可执行文件");
  check(res.target_path == core::from_path(bin), "target_path 同样指向实际二进制");
  check(res.config.name == "C++: demo (Debug)",
        "默认 F5 优先挑有 target 的 C++ 配置，跳过缺 target 的模板配置");

  // Vfs 版本（远端 SSH 走同一套）：load/resolve/discover/set_python_interpreter。
  core::Vfs& lvfs = core::local_vfs();
  const core::LaunchLoadResult vdoc = core::load_launch_config(lvfs, core::from_path(ws));
  core::LaunchResolveOptions vopts = opts;
  vopts.vfs = &lvfs;
  core::ResolvedLaunch vres;
  check(vdoc.ok && vdoc.configs.size() == 2 &&
            core::resolve_launch_config(vdoc, vopts, vres, &err) &&
            vres.program == core::from_path(bin),
        "Vfs 版 launch 配置读取与解析可识别 build/bin 目标");
  const std::vector<std::string> vtargets = core::discover_cmake_executables(
      lvfs, core::from_path(ws / "CMakeLists.txt"), core::from_path(ws / "build"));
  check(vtargets == std::vector<std::string>{"demo"}, "Vfs 版可执行目标扫描返回 demo");
  std::string perr;
  check(core::set_python_interpreter(lvfs, core::from_path(ws), "/usr/bin/python3", &perr) &&
            core::read_all(core::from_path(ws / ".quanta/launch.json"))
                    .find("\"pythonInterpreter\": \"/usr/bin/python3\"") != std::string::npos,
        "Vfs 版解释器设置写入 launch.json");
  check(core::set_python_interpreter(lvfs, core::from_path(ws), "", &perr) &&
            core::read_all(core::from_path(ws / ".quanta/launch.json"))
                    .find("pythonInterpreter") == std::string::npos,
        "Vfs 版清空解释器覆盖移除 pythonInterpreter");
}

void test_launch_config_upsert(const fs::path& dir) {
  const fs::path ws = dir / "launch-upsert";
  fs::create_directories(ws / "samples");
  write_bytes(ws / "samples" / "CMakeLists.txt", "add_executable(demo demo.cpp)\n");
  write_bytes(ws / "samples" / "demo.cpp", "int main() { return 0; }\n");
  write_bytes(ws / "samples" / "demo.py", "alpha = 42\n");
  write_bytes(ws / "samples" / "demo2.py", "beta = 7\n");
  const std::string root = core::from_path(ws);

  core::LaunchAddRequest req;
  req.add_cpp = true;
  req.ensure_other = true;
  req.cmake_lists = core::from_path(ws / "samples" / "CMakeLists.txt");
  req.active_file = core::from_path(ws / "samples" / "demo.cpp");
  std::string written, error, warning;
  std::vector<std::string> names;
  const bool ok = core::upsert_launch_config(root, req, &written, &names, &error, &warning);
  const fs::path launch = ws / ".quanta" / "launch.json";
  const std::string text = read_bytes(launch);
  check(ok && error.empty() && written == core::from_path(launch) && names.size() == 2 &&
            text.find("\n  ") != std::string::npos && text.find("\"version\": \"0.2.0\"") != std::string::npos &&
            !fs::exists(ws / ".vscode" / "launch.json"),
        "upsert 空工程生成带 C++ 与配套 Python 配置的可读 JSON");
  core::LaunchLoadResult loaded = core::load_launch_config(root);
  check(loaded.ok && loaded.configs.size() == 2 && loaded.configs[0].is_cpp() &&
            loaded.configs[0].target == "demo" &&
            loaded.configs[0].build_type == "Debug" &&
            loaded.configs[0].build_target == "ALL" &&
            loaded.configs[0].cmake_lists == "${workspaceFolder}/samples/CMakeLists.txt" &&
            loaded.configs[0].build_directory == "${workspaceFolder}/samples/build" &&
            loaded.configs[0].program == "${command:cmake.launchTargetPath}" &&
            loaded.configs[1].is_python() &&
            loaded.configs[1].program == "${workspaceFolder}/samples/demo.py" &&
            loaded.configs[1].cwd == "${workspaceFolder}",
        "upsert 写入的 C++/Python 模板字段完整且可重新解析");
  core::ResolvedLaunch resolved;
  core::LaunchResolveOptions o;
  o.workspace_root = root;
  o.selected_name = loaded.configs[0].name;
  check(core::resolve_launch_config(loaded, o, resolved, &error) &&
            resolved.program ==
                core::from_path(ws / "samples" / "build" / core::shell::exe_name("demo")) &&
            resolved.cwd == root,
        "生成配置解析出的 program 落在 samples/build，cwd 为工作区根");

  // 保留用户附加字段、顶层键与 idempotent 更新。
  std::string edited = text;
  const size_t cpp_pos = edited.find("\"type\": \"cppdbg\"");
  if (cpp_pos != std::string::npos)
    edited.insert(cpp_pos, "\"preLaunchTask\": \"build-demo\",\n      ");
  const size_t py_pos = edited.find("\"type\": \"debugpy\"");
  if (py_pos != std::string::npos)
    edited.insert(py_pos, "\"pythonExtra\": true,\n      ");
  const size_t top_pos = edited.find("\"version\"");
  if (top_pos != std::string::npos) edited.insert(top_pos, "\"compounds\": [],\n  ");
  write_bytes(launch, edited);
  names.clear();
  check(core::upsert_launch_config(root, req, &written, &names, &error, &warning) &&
            names.size() == 1 && loaded.configs.size() == 2,
        "重复 upsert 同身份配置原位更新并幂等");
  loaded = core::load_launch_config(root);
  const std::string after = read_bytes(launch);
  check(loaded.ok && loaded.configs.size() == 2 &&
            loaded.configs[0].pre_launch_task == "build-demo" &&
            after.find("\"pythonExtra\": true") != std::string::npos &&
            after.find("\"compounds\": []") != std::string::npos,
        "upsert 保留其它配置中的 preLaunchTask、用户附加字段和顶层键");

  // 状态栏 patch：改 buildType/buildTarget/target，保留附加字段并同步 program/name。
  core::LaunchConfigPatch patch;
  patch.update_build_type = true;
  patch.build_type = "Release";
  patch.update_build_target = true;
  patch.build_target = "demo";
  patch.update_target = true;
  patch.target = "other";
  std::string patched_name;
  check(core::update_launch_config(root, "C++: demo (Debug)", patch, &error, &patched_name) &&
            patched_name == "C++: other (Debug)" && error.empty(),
        "update_launch_config 修改 C++ 配置并让自动命名跟随 target");
  loaded = core::load_launch_config(root);
  const core::LaunchConfig* patched = nullptr;
  for (const auto& cfg : loaded.configs)
    if (cfg.name == patched_name) patched = &cfg;
  check(patched && patched->build_type == "Release" && patched->build_target == "demo" &&
            patched->target == "other" &&
            patched->program == "${command:cmake.launchTargetPath}" &&
            patched->pre_launch_task == "build-demo" &&
            read_bytes(launch).find("preLaunchTask") != std::string::npos,
        "update_launch_config 只改受管字段并保留 preLaunchTask/未知字段");
  core::LaunchConfigPatch bad_patch;
  bad_patch.update_build_type = true;
  bad_patch.build_type = "";
  check(!core::update_launch_config(root, patched_name, bad_patch, &error) &&
            error.find("buildType") != std::string::npos,
        "update_launch_config 拒绝空 buildType");

  core::LaunchAddRequest py;
  py.add_python = true;
  py.ensure_other = false;
  py.python_program = core::from_path(ws / "samples" / "demo2.py");
  names.clear();
  check(core::upsert_launch_config(root, py, &written, &names, &error) && names.size() == 1 &&
            names[0] == "Python: demo2.py",
        "新增不同 program 的 Python 配置追加并生成不冲突名称");
  loaded = core::load_launch_config(root);
  check(loaded.configs.size() == 3, "C++ 与两个 Python 配置共存于同一 launch.json");

  // 多目标不自动猜；指定 target 后可写。
  const fs::path multi = dir / "launch-multi";
  fs::create_directories(multi);
  write_bytes(multi / "CMakeLists.txt",
              "add_executable(a a.cpp)\nadd_executable(b b.cpp)\n");
  core::LaunchAddRequest mreq;
  mreq.add_cpp = true;
  mreq.ensure_other = false;
  mreq.cmake_lists = core::from_path(multi / "CMakeLists.txt");
  check(!core::upsert_launch_config(core::from_path(multi), mreq, nullptr, nullptr, &error) &&
            error.find("多个可执行目标") != std::string::npos,
        "CMakeLists 多个目标且未指定 target 时拒绝自动猜测");
  mreq.target = "b";
  check(core::upsert_launch_config(core::from_path(multi), mreq, &written, &names, &error) &&
            names.size() == 1,
        "指定 target 后可为多目标 CMake 工程写入配置");

  // 旧 .vscode/launch.json 存在时迁移到 .quanta 且不改旧文件。
  const fs::path legacy = dir / "launch-legacy";
  fs::create_directories(legacy / ".vscode");
  write_bytes(legacy / "CMakeLists.txt", "add_executable(legacyapp main.cpp)\n");
  const std::string legacy_text = R"({"configurations":[{"name":"keep-me","type":"debugpy","program":"${workspaceFolder}/a.py"}]})";
  write_bytes(legacy / ".vscode" / "launch.json", legacy_text);
  core::LaunchAddRequest lreq;
  lreq.add_cpp = true;
  lreq.ensure_other = false;
  lreq.cmake_lists = core::from_path(legacy / "CMakeLists.txt");
  check(core::upsert_launch_config(core::from_path(legacy), lreq, &written, &names, &error) &&
            written == core::from_path(legacy / ".quanta" / "launch.json") &&
            read_bytes(legacy / ".vscode" / "launch.json") == legacy_text,
        "upsert 将旧 .vscode 配置迁移写入 .quanta/launch.json 且不改旧文件");
  const core::LaunchLoadResult migrated = core::load_launch_config(core::from_path(legacy));
  check(migrated.ok && !migrated.from_legacy && migrated.configs.size() == 2 &&
            migrated.configs[0].name == "keep-me" && migrated.configs[1].is_cpp(),
        "迁移后的 .quanta/launch.json 保留旧配置并追加新 C++ 配置");

  // 仅 Python 且工作区根有唯一目标 CMakeLists 时同时补 C++ 配置。
  const fs::path both = dir / "launch-both";
  fs::create_directories(both);
  write_bytes(both / "CMakeLists.txt", "add_executable(rootapp main.cpp)\n");
  write_bytes(both / "main.py", "print(1)\n");
  core::LaunchAddRequest preq;
  preq.add_python = true;
  preq.ensure_other = true;
  preq.python_program = core::from_path(both / "main.py");
  check(core::upsert_launch_config(core::from_path(both), preq, &written, &names, &error) &&
            names.size() == 2,
        "仅新增 Python 配置时自动补上工作区根 CMake 的 C++ 配置");

  // 空 .vscode/launch.json 占位不阻断迁移到 .quanta，也不改旧文件。
  const fs::path empty_legacy = dir / "launch-empty-legacy";
  fs::create_directories(empty_legacy / ".vscode");
  write_bytes(empty_legacy / ".vscode" / "launch.json", "");
  write_bytes(empty_legacy / "CMakeLists.txt", "add_executable(emptyapp main.cpp)\n");
  core::LaunchAddRequest ereq;
  ereq.add_cpp = true;
  ereq.ensure_other = false;
  ereq.cmake_lists = core::from_path(empty_legacy / "CMakeLists.txt");
  check(core::upsert_launch_config(core::from_path(empty_legacy), ereq, &written, &names, &error) &&
            written == core::from_path(empty_legacy / ".quanta" / "launch.json") &&
            read_bytes(empty_legacy / ".vscode" / "launch.json").empty(),
        "空 .vscode/launch.json 占位不阻断写入 .quanta 且不改旧文件");

  // Python 默认解释器顶层字段：设置/清除保留配置，空工作区可创建，畸形文件拒绝。
  check(core::set_python_interpreter(core::from_path(both), "/opt/py/bin/python3", &error) &&
            error.empty(),
        "set_python_interpreter 写入顶层 pythonInterpreter");
  core::LaunchLoadResult py_doc = core::load_launch_config(core::from_path(both));
  check(py_doc.ok && py_doc.python_interpreter == "/opt/py/bin/python3" &&
            py_doc.configs.size() == 2,
        "pythonInterpreter 可解析且保留 C++/Python 配置");
  check(core::set_python_interpreter(core::from_path(both), "", &error) &&
            core::load_launch_config(core::from_path(both)).python_interpreter.empty() &&
            core::load_launch_config(core::from_path(both)).configs.size() == 2,
        "set_python_interpreter 空串清除覆盖并保留配置");
  const fs::path py_ws = dir / "launch-python-only";
  fs::create_directories(py_ws);
  check(core::set_python_interpreter(core::from_path(py_ws), "/venv/bin/python", &error) &&
            core::load_launch_config(core::from_path(py_ws)).python_interpreter == "/venv/bin/python",
        "无 launch.json 时设置解释器会创建 .quanta/launch.json");

  // 畸形 launch.json 拒绝写入，原文件不变。
  const fs::path bad = dir / "launch-bad";
  fs::create_directories(bad / ".vscode");
  write_bytes(bad / ".vscode" / "launch.json", "{not-json");
  core::LaunchAddRequest breq;
  breq.add_cpp = true;
  breq.ensure_other = false;
  breq.cmake_lists = core::from_path(bad / "CMakeLists.txt");
  write_bytes(bad / "CMakeLists.txt", "add_executable(x x.cpp)\n");
  check(!core::upsert_launch_config(core::from_path(bad), breq, nullptr, nullptr, &error) &&
            read_bytes(bad / ".vscode" / "launch.json") == "{not-json" &&
            error.find("解析失败") != std::string::npos,
        "畸形 launch.json 拒绝写入且不破坏原文件");

  // 内置 JSON 格式化：规范缩进、拒绝注释/畸形 JSON，不改变空内容。
  std::string fmt_err;
  const std::string compact = R"({"b":[1,2],"a":{"x":true}})";
  const std::string pretty = core::format_json_text(compact, &fmt_err);
  check(fmt_err.empty() && pretty == "{\n  \"b\": [\n    1,\n    2\n  ],\n  \"a\": {\n    \"x\": true\n  }\n}\n",
        "format_json_text 输出 2 空格缩进并保留键顺序与末尾换行");
  check(core::format_json_text(pretty, &fmt_err) == pretty && fmt_err.empty(),
        "format_json_text 对已格式化文本幂等");
  fmt_err.clear();
  check(core::format_json_text("{bad", &fmt_err).empty() && !fmt_err.empty(),
        "format_json_text 对畸形 JSON 返回错误");
  fmt_err.clear();
  check(core::format_json_text("{\n  // keep\n  \"a\": 1\n}", &fmt_err).empty() &&
            fmt_err.find("注释") != std::string::npos,
        "format_json_text 拒绝含注释 JSONC 避免静默丢注释");
  std::string empty_err;
  check(core::format_json_text("  \n", &empty_err) == "  \n" && empty_err.empty(),
        "format_json_text 对空白内容保持原样");
}

}  // namespace

int main() {
  TempDir temp;
  test_json_comments_preserve_strings();
  test_json_limits();
  test_unicode_filesystem_paths(temp.path);
  test_invalid_utf8_is_sanitized(temp.path);
  test_utf8_bom_roundtrip(temp.path);
  test_normalize_save_text();
  test_reload_preserves_gbk(temp.path);
  test_failed_encoding_never_overwrites(temp.path);
  test_interrupted_write_preserves_original(temp.path);
  test_history_snapshots_do_not_collide(temp.path);
  test_saved_state_undo(temp.path);
  test_encoding_switch_keeps_dirty_edits(temp.path);
  test_empty_edit_group_keeps_history();
  test_apply_edits_batch();
  test_undo_byte_budget();
  test_history_failure_does_not_block_save(temp.path);
  test_silent_short_write_rejected(temp.path);
  test_save_preserves_symlink(temp.path);
  test_long_path_file_io(temp.path);
  test_search_files(temp.path);
  test_search_excludes(temp.path);
  test_cmake_language();
  test_plain_highlight();
  test_csv_language_highlight_and_edits();
  test_project_build_plan(temp.path);
  test_configured_cmake_build_real(temp.path);
  test_header_switch(temp.path);
  test_line_diff();
  test_incremental_line_index();
  test_incremental_line_index_stress();
  test_emoji_graphemes();
  test_word_boundaries();
  test_dap_start_failure();
  test_dap_configuration_order();
  test_dap_restart_discards_old_events();
  test_dap_evaluation_epoch();
  test_dap_function_call_stop_ignored();
  test_dap_debug_console_context_and_output_category();
  test_python_completer_protocol();
  test_dap_frame_request_epochs();
  test_dap_adapter_exit();
  test_dap_continue_clears_frames();
  test_dap_lifecycle_edges();
  test_lsp_framing_resync();
  test_lsp_call_hierarchy();
  test_lsp_completion_parsing();
  test_lsp_content_type_header();
  test_lsp_code_action_context();
  test_lsp_document_symbols();
  test_lsp_folding_ranges();
  test_lsp_type_hierarchy();
  test_lsp_navigation_requests();
  test_vt_terminal();
  test_frame_pacer();
  test_icon_codepoint_ranges();
  test_git_model();
  test_vfs_and_posix_paths(temp.path);
  test_remote_mux_framing();
  test_ipython_bridge_data(temp.path);
  test_ipython_bridge_table();
  test_ipython_bridge_install(temp.path);
  test_launch_config_load_resolve(temp.path);
  test_cmake_discovery_and_build_plan(temp.path);
  test_launch_config_upsert(temp.path);
  test_launch_cmake_bin_and_empty_json(temp.path);
  // Python LSP 选项元数据与 venv 路径推导 / Nushell 激活命令测试。
  check(core::normalize_python_lsp_id("ty") == "ty" &&
            core::normalize_python_lsp_id("ruff") == "ruff" &&
            core::normalize_python_lsp_id("basedpyright") == "basedpyright" &&
            core::normalize_python_lsp_id("unknown-lsp") == "auto",
        "Python LSP id 归一化与非法回落 auto");
  check(core::python_lsp_display_name("custom", "my-lsp --stdio") == "my-lsp" &&
            core::python_lsp_display_name("ty") == "ty" &&
            core::python_lsp_display_name("ruff") == "ruff",
        "Python LSP 显示名提取");
  check(core::venv_dir_from_python_path("/repo/.venv/bin/python") == "/repo/.venv" &&
            core::venv_dir_from_python_path("C:\\repo\\venv\\Scripts\\python.exe") ==
                "C:\\repo\\venv" &&
            core::venv_dir_from_python_path("/usr/bin/python3").empty(),
        "Python 虚拟环境根目录推导");
  check(core::shell::detect_shell_kind("/opt/homebrew/bin/nu") ==
                core::shell::ShellKind::Nushell &&
            core::shell::detect_shell_kind("/bin/zsh") == core::shell::ShellKind::Zsh &&
            core::shell::detect_shell_kind("/usr/bin/fish") == core::shell::ShellKind::Fish &&
            core::shell::detect_shell_kind("C:\\Program Files\\PowerShell\\7\\pwsh.exe") ==
                core::shell::ShellKind::PowerShell &&
            core::shell::detect_shell_kind("nu.exe") == core::shell::ShellKind::Nushell,
        "Shell 类型识别（含 nushell / fish / zsh / pwsh）");
  check(core::shell::nu_venv_activate_cmd("/repo/.venv", "/repo/.venv/bin",
                                          "/repo/.venv/bin/activate.nu", true) ==
            "overlay use '/repo/.venv/bin/activate.nu'",
        "Nushell 有 activate.nu 时使用原生 overlay use");
  check(core::shell::nu_venv_activate_cmd("/repo/.venv", "/repo/.venv/bin",
                                          "/repo/.venv/bin/activate.nu", false) ==
            "$env.VIRTUAL_ENV = '/repo/.venv'; "
            "$env.PATH = ($env.PATH | prepend '/repo/.venv/bin')",
        "Nushell 无 activate.nu 时回退设置 VIRTUAL_ENV 与 PATH");
  check(core::shell::nu_quote("/tmp/it's/.venv") == "\"/tmp/it's/.venv\"",
        "Nushell 含单引号路径使用双引号安全转义");
  // 纯表驱动 Python LSP 解析器与显式 ToolProbeMode 契约验证。
  {
    std::vector<std::pair<std::string, core::ToolProbeMode>> seen;
    const auto r_auto = core::resolve_python_lsp(
        "auto", "", "/repo/.venv/bin/python", true,
        [&](const std::string& cmd, core::ToolProbeMode mode) {
          seen.push_back({cmd, mode});
          return cmd == "basedpyright-langserver";
        });
    check(r_auto.ok && r_auto.id == "basedpyright" &&
              r_auto.command == "basedpyright-langserver --stdio" && seen.size() == 1 &&
              seen[0].second == core::ToolProbeMode::ExistsInPath,
          "resolve_python_lsp auto 优先选 basedpyright 并显式传 ExistsInPath 探测模式");

    seen.clear();
    const auto r_order = core::resolve_python_lsp(
        "auto", "", "/repo/.venv/bin/python", true,
        [&](const std::string& cmd, core::ToolProbeMode mode) {
          seen.push_back({cmd, mode});
          return cmd == "ruff";
        });
    check(r_order.ok && r_order.id == "ruff" && r_order.command == "ruff server" &&
              seen.size() == 6 && seen[0].first == "basedpyright-langserver" &&
              seen[1].first == "pyright-langserver" && seen[2].first == "ty" &&
              seen[3].first == "/repo/.venv/bin/python -m pylsp" && seen[4].first == "pylsp" &&
              seen[5].first == "ruff" && seen[5].second == core::ToolProbeMode::VersionFlag,
          "resolve_python_lsp auto 严格按优先级顺序探测且传递正确探测模式");

    const auto r_empty_custom = core::resolve_python_lsp("custom", "   ", "python3", true, nullptr);
    check(!r_empty_custom.ok && !r_empty_custom.error_toast.empty(),
          "resolve_python_lsp custom 空命令给出明确错误提示");

    const auto r_no_probe = core::resolve_python_lsp("auto", "", "/repo/.venv/bin/python",
                                                     false, nullptr);
    check(r_no_probe.ok && r_no_probe.command == "/repo/.venv/bin/python -m pylsp",
          "resolve_python_lsp 无预检器时兼容回落项目解释器 -m pylsp");
    // 跨平台纯数据 ShellLaunchPlan 验证（POSIX / Nushell / Fish / Bash / Zsh / PowerShell / Cmd）。
    const auto p_nu = core::shell::build_venv_launch_plan(
        "/opt/homebrew/bin/nu", "/r/.venv", "/r/.venv/bin", "/usr/bin",
        [](const std::string& p) { return p.ends_with("activate.nu"); });
    check(p_nu.args.size() == 3 && p_nu.args[1] == "-e" &&
              p_nu.args[2] == "overlay use '/r/.venv/bin/activate.nu'",
          "ShellLaunchPlan Nushell 有 activate.nu 时使用 overlay use");
    const auto p_bash = core::shell::build_venv_launch_plan(
        "/bin/bash", "/r/.venv", "/r/.venv/bin", "/usr/bin",
        [](const std::string& p) { return p.ends_with("/activate"); });
    check(p_bash.temp_kind == core::shell::ShellTempKind::BashRc &&
              p_bash.args.size() == 3 && p_bash.args[0] == "--rcfile",
          "ShellLaunchPlan Bash 生成 rcfile 计划");
    const auto p_ps = core::shell::build_venv_launch_plan(
        "C:\\pwsh.exe", "C:\\r\\.venv", "C:\\r\\.venv\\Scripts", "",
        [](const std::string& p) { return p.ends_with("Activate.ps1"); });
    check(p_ps.args.size() == 3 && p_ps.args[0] == "-NoExit",
          "ShellLaunchPlan PowerShell 生成 Activate.ps1 计划");
    const auto p_fb = core::shell::build_venv_launch_plan(
        "/bin/sh", "/r/.venv", "/r/.venv/bin", "/usr/bin",
        [](const std::string&) { return false; });
    check(p_fb.env_set.size() == 2 && p_fb.env_set[0].first == "VIRTUAL_ENV" &&
              p_fb.env_set[1].second == "/r/.venv/bin:/usr/bin",
          "ShellLaunchPlan 通用兜底注入 VIRTUAL_ENV 与 PATH");
    check(core::python_lsp_auto_order_text(" > ").find("basedpyright > pyright > ty > pylsp > ruff") !=
              std::string::npos,
          "python_lsp_auto_order_text 动态从后端注册表生成优先级文案");
  }
  {
    // LSP 增量 didChange + $/cancelRequest + 已取消超大响应 O(1) 跳过解析回归（针对 ty + SSH）。
    FakeTransport tr;
    core::LspClient client;
    client.attach(&tr);
    check(client.start("ty server", "/tmp"), "增量同步测试：启动 Fake LSP");
    const std::string init_body =
        R"({"jsonrpc":"2.0","id":1,"result":{"capabilities":{"textDocumentSync":{"change":2,"openClose":true}}}})";
    tr.incoming += "Content-Length: " + std::to_string(init_body.size()) + "\r\n\r\n" + init_body;
    client.pump();
    check(client.incremental_sync(), "服务器声明 textDocumentSync.change=2 时启用增量同步");

    std::string big(50000, 'a');
    big += "\nhello 汉🚀 world\n";
    client.did_open("/tmp/big.py", big);
    tr.outgoing.clear();

    std::string edited = big;
    const size_t pos = edited.find("world");
    edited.replace(pos, 5, "quanta");
    client.did_change("/tmp/big.py", edited);
    check(tr.outgoing.size() < 400 &&
              tr.outgoing.find("\"range\"") != std::string::npos &&
              tr.outgoing.find("\"text\":\"quanta\"") != std::string::npos,
          "50KB 文档增量 didChange 只传极小 range 补丁而非整文");

    // 取消挂起请求后，300KB 过期补全响应必须跳过 JSON 解析并在毫秒级丢弃。
    int comp_calls = 0;
    client.on_completion = [&](int, std::vector<core::LspCompletion>) { ++comp_calls; };
    const int cid = client.completion("/tmp/big.py", {1, 5}, 0);
    tr.outgoing.clear();
    client.cancel_request(cid);
    check(tr.outgoing.find("$/cancelRequest") != std::string::npos,
          "cancel_request 发送 $/cancelRequest 通知");
    std::string huge =
        "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(cid) + ",\"result\":{\"items\":[";
    for (int i = 0; i < 1200; ++i) {
      if (i > 0) huge += ",";
      huge += "{\"label\":\"sym_" + std::to_string(i) + "\",\"detail\":\"very long detail text " +
              std::string(180, 'x') + "\"}";
    }
    huge += "]}}";
    tr.incoming += "Content-Length: " + std::to_string(huge.size()) + "\r\n\r\n" + huge;
    const auto t0 = std::chrono::steady_clock::now();
    client.pump();
    const double skip_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    check(comp_calls == 0 && skip_ms < 5.0,
          "已取消的 300KB 过期补全响应跳过 JSON 解析且零回调");
  }
  std::printf("\n%s (%d failed)\n", g_failed == 0 ? "ALL PASS" : "FAILURES", g_failed);
  return g_failed == 0 ? 0 : 1;
}
