// 核心文档自测：编码、重载、行尾、保存失败保护与本地历史。
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <thread>

#include "core/dap_client.h"
#include "core/document.h"
#include "core/file.h"
#include "core/frame_pacer.h"
#include "core/fs_tree.h"
#include "core/lsp_client.h"
#include "core/search.h"
#include "core/text.h"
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
    if (to_utf8) return std::string("中文\r\n");
    return data;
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
  core::Document::set_codec([](const std::string&, const std::string&, bool to_utf8) {
    return to_utf8 ? std::string("中文") : std::string();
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
  const core::SearchResult sensitive = core::search_files({words.string()}, "target", root_for);
  check(sensitive.hits.size() == 2, "搜索默认保持大小写敏感且允许词内命中");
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
  bool start(const std::string&, const std::string&) override {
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
}

}  // namespace

int main() {
  TempDir temp;
  test_json_comments_preserve_strings();
  test_unicode_filesystem_paths(temp.path);
  test_invalid_utf8_is_sanitized(temp.path);
  test_utf8_bom_roundtrip(temp.path);
  test_reload_preserves_gbk(temp.path);
  test_failed_encoding_never_overwrites(temp.path);
  test_interrupted_write_preserves_original(temp.path);
  test_history_snapshots_do_not_collide(temp.path);
  test_saved_state_undo(temp.path);
  test_search_files(temp.path);
  test_search_excludes(temp.path);
  test_incremental_line_index();
  test_incremental_line_index_stress();
  test_emoji_graphemes();
  test_dap_start_failure();
  test_dap_configuration_order();
  test_dap_restart_discards_old_events();
  test_dap_evaluation_epoch();
  test_dap_frame_request_epochs();
  test_dap_adapter_exit();
  test_lsp_navigation_requests();
  test_vt_terminal();
  test_frame_pacer();
  std::printf("\n%s (%d failed)\n", g_failed == 0 ? "ALL PASS" : "FAILURES", g_failed);
  return g_failed == 0 ? 0 : 1;
}
