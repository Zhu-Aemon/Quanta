#include "core/ipython_bridge.h"

#include <cstdio>
#include <filesystem>
#include <string_view>
#include <system_error>
#include <utility>

#include "core/file.h"
#include "core/json.h"
#include "core/paths.h"
#include "core/vfs.h"

namespace core {
namespace {

namespace fs = std::filesystem;

constexpr size_t kMaxVars = 200;
constexpr size_t kMaxFigures = 20;
constexpr size_t kMaxInputBytes = 512 * 1024;
constexpr size_t kMaxNameBytes = 256;
constexpr size_t kMaxTypeBytes = 256;
constexpr size_t kMaxShapeBytes = 512;
constexpr size_t kMaxSummaryBytes = 4096;
constexpr size_t kMaxPreviewBytes = 65536;
constexpr size_t kMaxErrorBytes = 2048;
constexpr size_t kMaxFigurePathBytes = 512;
constexpr size_t kMaxTableColumns = 64;
constexpr size_t kMaxTableRows = 500;

/// 按 UTF-8 边界截断：别把多字节字符切成非法序列。
std::string truncate_utf8(const std::string& text, size_t max_bytes) {
  if (text.size() <= max_bytes) return text;
  size_t cut = max_bytes;
  while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
  return text.substr(0, cut);
}

/// 把任意 UTF-8 文本编码成 Python 字符串字面量（内嵌实现代码用）。
std::string python_string_literal(const std::string& text) {
  std::string out;
  out.reserve(text.size() + 16);
  out.push_back('"');
  for (const unsigned char c : text) {
    switch (c) {
      case '\\': out += "\\\\"; break;
      case '"': out += "\\\""; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
    }
  }
  out.push_back('"');
  return out;
}

bool read_string_field(const Json& object, const char* key, bool required, size_t max_bytes,
                       std::string& out, std::string& error) {
  const Json* field = object.find(key);
  if (!field) {
    if (!required) {
      out.clear();
      return true;
    }
    error = std::string("缺少字段 ") + key;
    return false;
  }
  if (!field->is_string()) {
    error = std::string("字段 ") + key + " 必须是字符串";
    return false;
  }
  out = truncate_utf8(field->str(), max_bytes);
  return true;
}

/// 图路径后续会给 UI 读文件，只接受桥目录内的相对路径。
bool figure_path_is_safe(const std::string& file) {
  if (file.empty() || file[0] == '/' || file[0] == '\\') return false;
  if (file.size() >= 2 && file[1] == ':') return false;
  size_t begin = 0;
  while (begin <= file.size()) {
    const size_t end = file.find_first_of("/\\", begin);
    const std::string_view part =
        end == std::string::npos ? std::string_view(file).substr(begin)
                                 : std::string_view(file).substr(begin, end - begin);
    if (part == "..") return false;
    if (end == std::string::npos) break;
    begin = end + 1;
  }
  return true;
}

}  // namespace

std::string ipython_bridge_dir(const std::string& workspace_root, Vfs* vfs) {
  if (vfs && vfs->is_remote()) {
    const std::string norm = vfs->normalize_path(workspace_root.empty() ? "/" : workspace_root);
    return vfs->join_path(vfs->home_dir(), ".cache/quanta/ipython-bridge/" + workspace_hash(norm));
  }
  const fs::path root = fs::absolute(to_path(workspace_root.empty() ? "." : workspace_root))
                            .lexically_normal();
  return workspace_cache_dir("ipython-bridge", from_path(root));
}

bool install_ipython_bridge(const std::string& workspace_root, const std::string& ipython_dir,
                            std::string& bridge_dir_out, std::string* error, Vfs* vfs,
                            const std::string& bridge_dir_override) {
  bridge_dir_out.clear();
  if (error) error->clear();
  const auto fail = [&](const std::string& message) {
    if (error) *error = message;
    return false;
  };
  if (ipython_dir.empty()) return fail("IPYTHONDIR 为空");

  Vfs& v = vfs ? *vfs : local_vfs();
  const std::string bridge_dir =
      bridge_dir_override.empty() ? ipython_bridge_dir(workspace_root, &v) : bridge_dir_override;
  const std::string figures_dir = v.join_path(bridge_dir, "figures");
  if (!v.mkdir_p(bridge_dir)) return fail("无法创建桥接目录 " + bridge_dir);
  if (!v.mkdir_p(figures_dir)) return fail("无法创建图缓存目录 " + figures_dir);

  // 新会话必须从空状态开始，否则新进程会短暂显示上一次进程的变量与图。
  const std::string snap_file = v.join_path(bridge_dir, "snapshot.json");
  if (v.stat(snap_file).exists && !v.remove_file(snap_file))
    return fail("无法清理旧 snapshot.json");
  const std::string ack_file = v.join_path(bridge_dir, "inline_ack.txt");
  if (v.stat(ack_file).exists) v.remove_file(ack_file);
  for (const DirEntry& entry : v.list_dir(figures_dir)) {
    if (entry.dir) continue;
    const std::string fpath = v.join_path(figures_dir, entry.name);
    if (!v.remove_file(fpath)) return fail("无法清理旧图 " + entry.name);
  }

  const std::string startup_dir =
      v.join_path(v.join_path(ipython_dir, "profile_default"), "startup");
  if (!v.mkdir_p(startup_dir)) return fail("无法创建 IPython 启动目录 " + startup_dir);
  const std::string mpl_dir =
      v.is_remote() ? v.join_path(v.home_dir(), ".cache/quanta/matplotlib")
                    : cache_dir() + "/matplotlib";
  if (!v.mkdir_p(mpl_dir)) return fail("无法创建 matplotlib 配置目录 " + mpl_dir);
  std::string write_err;
  // 配置目录私有于 Quanta：用 matplotlibrc 兜底固定 Agg，避免 Windows 默认 TkAgg 抢事件循环。
  const std::string mpl_rc = v.join_path(mpl_dir, "matplotlibrc");
  if (!v.write_file_atomic(mpl_rc, "backend: Agg\ninteractive: False\n", &write_err))
    return fail("无法写入 matplotlib 配置 " + mpl_rc +
                (write_err.empty() ? std::string() : ": " + write_err));
  const std::string script_path = v.join_path(startup_dir, "00_quanta_bridge.py");
  if (!v.write_file_atomic(script_path, ipython_bridge_startup_script(), &write_err)) {
    return fail("无法写入 IPython 启动脚本 " + script_path +
                (write_err.empty() ? std::string() : ": " + write_err));
  }

  bridge_dir_out = bridge_dir;
  return true;
}

IpythonDataSnapshot parse_ipython_data_snapshot(const std::string& json_text, std::string* error) {
  IpythonDataSnapshot snapshot;
  const auto fail = [&](const std::string& message) {
    snapshot.valid = false;
    snapshot.error = message;
    if (error) *error = message;
    return snapshot;
  };
  if (error) error->clear();
  if (json_text.size() > kMaxInputBytes) return fail("snapshot 文件过大");
  std::string parse_error;
  const Json root = Json::parse(json_text, &parse_error);
  if (!parse_error.empty()) return fail(parse_error);
  if (!root.is_object()) return fail("snapshot 根必须是对象");

  const Json* version = root.find("version");
  if (!version || !version->is_number()) return fail("version 必须是数字");
  if (version->number() != 1.0) return fail("不支持的 snapshot 版本");

  const Json* vars = root.find("vars");
  if (!vars || !vars->is_array()) return fail("vars 必须是数组");
  const Json* figures = root.find("figures");
  if (!figures || !figures->is_array()) return fail("figures 必须是数组");

  std::string error_text;
  std::string field_error;
  if (!read_string_field(root, "error", false, kMaxErrorBytes, error_text, field_error))
    return fail(field_error);
  if (vars->size() > kMaxVars) return fail("变量数量超过上限");
  if (figures->size() > kMaxFigures) return fail("图片数量超过上限");

  for (const Json& item : *vars->array_items()) {
    if (!item.is_object()) return fail("vars 项必须是对象");
    IpythonVariable variable;
    if (!read_string_field(item, "name", true, kMaxNameBytes, variable.name, field_error))
      return fail(field_error);
    if (variable.name.empty()) return fail("变量 name 不能为空");
    if (!read_string_field(item, "type", true, kMaxTypeBytes, variable.type, field_error))
      return fail(field_error);
    if (!read_string_field(item, "shape", false, kMaxShapeBytes, variable.shape, field_error))
      return fail(field_error);
    if (!read_string_field(item, "summary", false, kMaxSummaryBytes, variable.summary,
                           field_error))
      return fail(field_error);
    if (!read_string_field(item, "preview", false, kMaxPreviewBytes, variable.preview,
                           field_error))
      return fail(field_error);
    const Json* table = item.find("table");
    if (table && !table->is_null()) {
      if (!table->is_object()) return fail("变量 table 必须是对象");
      const Json* cols = table->find("columns");
      if (!cols || !cols->is_array()) return fail("table.columns 必须是数组");
      if (cols->size() > kMaxTableColumns) return fail("table 列数超过上限");
      for (const Json& col : *cols->array_items()) {
        if (!col.is_string()) return fail("table.columns 项必须是字符串");
        variable.table_columns.push_back(col.str());
      }
      const Json* rows = table->find("rows");
      if (!rows || !rows->is_array()) return fail("table.rows 必须是数组");
      if (rows->size() > kMaxTableRows) return fail("table 行数超过上限");
      for (const Json& row : *rows->array_items()) {
        if (!row.is_array()) return fail("table.rows 项必须是数组");
        if (row.size() != variable.table_columns.size())
          return fail("table.rows 每行列数必须与 columns 一致");
        std::vector<std::string> cells;
        cells.reserve(row.size());
        for (const Json& cell : *row.array_items()) {
          if (!cell.is_string()) return fail("table 单元格必须是字符串");
          cells.push_back(cell.str());
        }
        variable.table_rows.push_back(std::move(cells));
      }
      const Json* index = table->find("index");
      if (index && !index->is_null()) {
        if (!index->is_array()) return fail("table.index 必须是数组");
        if (index->size() != variable.table_rows.size())
          return fail("table.index 长度必须与 rows 一致");
        for (const Json& label : *index->array_items()) {
          if (!label.is_string()) return fail("table.index 项必须是字符串");
          variable.table_index.push_back(label.str());
        }
      }
      const Json* truncated = table->find("truncated");
      if (truncated) {
        if (!truncated->is_bool()) return fail("table.truncated 必须是布尔值");
        variable.table_truncated = truncated->boolean();
      }
      variable.has_table = true;
    }
    snapshot.variables.push_back(std::move(variable));
  }

  for (const Json& item : *figures->array_items()) {
    if (!item.is_object()) return fail("figures 项必须是对象");
    const Json* file = item.find("file");
    if (!file || !file->is_string()) return fail("图片 file 必须是字符串");
    if (file->str().size() > kMaxFigurePathBytes) return fail("图片路径过长");
    if (!figure_path_is_safe(file->str()))
      return fail("图片路径必须是桥目录内的相对路径");
    IpythonFigure figure;
    figure.file = file->str();
    if (const Json* inline_ok = item.find("inline")) {
      if (!inline_ok->is_bool()) return fail("图片 inline 必须是布尔值");
      figure.inline_ok = inline_ok->boolean();
    }
    snapshot.figures.push_back(std::move(figure));
  }

  snapshot.error = error_text;
  snapshot.valid = true;
  return snapshot;
}

std::string ipython_bridge_startup_script() {
  // 纯标准库实现；外层启动脚本只把这段代码放进独立 globals 执行再取 install 注册回调。
  // helper 的 __globals__ 因此不指向 user_ns，用户覆盖 open/list/type/len/_q_* 不会劫持桥接。
  const std::string impl = R"QUANTA_IMPL(
# Quanta IPython bridge: 每次单元执行后把变量摘要与图快照写到工作区缓存。
# 仅当 QUANTA_BRIDGE_DIR 非空时启用；其他 IPython 会话不受影响。
import builtins as _q_builtins
import inspect as _q_inspect
import json as _q_json
import os as _q_os
import re as _q_re
import sys as _q_sys
import threading as _q_threading
import time as _q_time
import types as _q_types

_q_open = _q_builtins.open
_q_replace = _q_os.replace
_q_remove = _q_os.remove
_q_exists = _q_os.path.exists
_q_stderr = _q_sys.stderr
_q_getpid = _q_os.getpid


def install(ip):
    bridge = _q_os.environ.get("QUANTA_BRIDGE_DIR", "").strip()
    if not bridge or ip is None:
        return
    try:
        if getattr(ip, "_quanta_bridge_installed", False):
            return
    except BaseException:
        pass
    skip_names = {"In", "Out", "get_ipython", "exit", "quit", "open", "list", "type", "len"}
    max_vars = 200
    max_json = 128 * 1024
    max_figs = 10
    fig_dir = _q_os.path.join(bridge, "figures")
    snap_path = _q_os.path.join(bridge, "snapshot.json")
    complete_req_path = _q_os.path.join(bridge, "complete_request.json")
    complete_resp_path = _q_os.path.join(bridge, "complete_response.json")
    warn_state = [False]
    non_inline_figs = set()

    def text(value, limit):
        try:
            if isinstance(value, str):
                out = value
            else:
                out = str(value)
        except BaseException:
            return ""
        if len(out) > limit:
            out = out[:limit]
        return out

    def warn_once(message):
        if warn_state[0]:
            return
        warn_state[0] = True
        try:
            _q_stderr.write("Quanta IPython bridge: " + text(message, 300) + "\n")
            _q_stderr.flush()
        except BaseException:
            pass

    def shape_of(value):
        try:
            if not hasattr(value, "shape"):
                return ""
            shape = getattr(value, "shape")
            if isinstance(shape, (tuple, list)):
                parts = []
                for item in shape:
                    parts.append(str(item))
                out = "(" + ", ".join(parts) + ("," if len(parts) == 1 else "") + ")"
            else:
                out = str(shape)
            return text(out, 128)
        except BaseException:
            return ""

    def preview_of(value):
        try:
            head = getattr(value, "head", None)
            to_string = getattr(value, "to_string", None)
        except BaseException:
            return ""
        if callable(head) and callable(to_string):
            try:
                top = head(30)
            except TypeError:
                try:
                    top = head()
                except BaseException:
                    top = None
            except BaseException:
                top = None
            if top is not None:
                try:
                    render = getattr(top, "to_string", None)
                    if callable(render):
                        try:
                            rendered = render(max_cols=30, max_colwidth=40)
                        except TypeError:
                            rendered = render()
                        if not isinstance(rendered, str):
                            rendered = str(rendered)
                        return text(rendered, 12000)
                except BaseException:
                    pass
        elif callable(head):
            try:
                top = head(30)
                return text(str(top), 12000)
            except BaseException:
                pass
        try:
            if hasattr(value, "shape") and hasattr(value, "dtype"):
                return text(repr(value), 12000)
            if isinstance(value, dict):
                lines = []
                for idx, (k, v) in enumerate(value.items()):
                    if idx >= 50:
                        lines.append(f"... ({len(value)} items)")
                        break
                    lines.append(f"{k!r}: {v!r}")
                return text("\n".join(lines), 12000)
            if isinstance(value, (list, tuple, set)):
                lines = []
                for idx, item in enumerate(value):
                    if idx >= 50:
                        lines.append(f"... ({len(value)} items)")
                        break
                    lines.append(f"[{idx}] {item!r}")
                return text("\n".join(lines), 12000)
            if isinstance(value, str) and len(value) > 40:
                return text(value, 12000)
        except BaseException:
            pass
        return ""

    def table_cell(value):
        try:
            out = str(value)
        except BaseException:
            return ""
        if len(out) > 24:
            out = out[:24]
        return out

    def table_of(value):
        # DataFrame / Series / 1D/2D ndarray → 结构化表格（行列字符串），供 UI 表格视图。
        # 只在变量本身来自 pandas/numpy 时才 import，避免普通 Python 会话首次执行被拖慢。
        try:
            root = (type(value).__module__ or "").split(".")[0]
        except BaseException:
            root = ""
        if root == "pandas":
            try:
                import pandas as _q_pd
            except BaseException:
                return None
            try:
                if isinstance(value, _q_pd.DataFrame):
                    max_r, max_c = 60, 16
                    columns = list(value.columns)[:max_c]
                    rows_n = min(len(value), max_r)
                    truncated = len(value) > max_r or len(value.columns) > max_c
                    frame = value.iloc[:rows_n, :len(columns)].to_numpy(dtype=object)
                    rows = [[table_cell(frame[r, c]) for c in range(len(columns))]
                            for r in range(rows_n)]
                    index = [table_cell(value.index[r]) for r in range(rows_n)]
                    return {"columns": [table_cell(c) for c in columns], "index": index,
                            "rows": rows, "truncated": truncated}
                if isinstance(value, _q_pd.Series):
                    max_r = 60
                    rows_n = min(len(value), max_r)
                    truncated = len(value) > max_r
                    values = value.iloc[:rows_n].to_numpy(dtype=object)
                    rows = [[table_cell(values[r])] for r in range(rows_n)]
                    index = [table_cell(value.index[r]) for r in range(rows_n)]
                    label = table_cell(value.name) if value.name is not None else "value"
                    return {"columns": [label or "value"], "index": index, "rows": rows,
                            "truncated": truncated}
            except BaseException:
                return None
            return None
        if root == "numpy":
            try:
                import numpy as _q_np
            except BaseException:
                return None
            try:
                if isinstance(value, _q_np.ndarray):
                    max_r, max_c = 60, 16
                    if value.ndim == 1:
                        rows_n = min(len(value), max_r)
                        truncated = len(value) > max_r
                        rows = [[table_cell(value[r])] for r in range(rows_n)]
                        index = [str(r) for r in range(rows_n)]
                        return {"columns": ["value"], "index": index, "rows": rows,
                                "truncated": truncated}
                    if value.ndim == 2:
                        rows_n = min(value.shape[0], max_r)
                        cols_n = min(value.shape[1], max_c)
                        truncated = value.shape[0] > max_r or value.shape[1] > max_c
                        rows = [[table_cell(value[r, c]) for c in range(cols_n)]
                                for r in range(rows_n)]
                        index = [str(r) for r in range(rows_n)]
                        return {"columns": [str(c) for c in range(cols_n)], "index": index,
                                "rows": rows, "truncated": truncated}
            except BaseException:
                return None
            return None
        return None

    def collect_vars(user_ns):
        try:
            names = sorted(key for key in list(user_ns.keys()) if isinstance(key, str))
        except BaseException:
            return []
        variables = []
        table_budget = 160 * 1024
        for name in names:
            if len(variables) >= max_vars:
                break
            if not name or name.startswith("_") or name in skip_names:
                continue
            try:
                value = user_ns[name]
            except BaseException:
                continue
            try:
                if isinstance(value, _q_types.ModuleType):
                    continue
                if _q_inspect.isroutine(value) or _q_inspect.isclass(value):
                    continue
                if callable(value):
                    continue
            except BaseException:
                continue
            try:
                type_name = text(type(value).__name__, 128)
            except BaseException:
                type_name = ""
            try:
                raw_summary = _q_re.sub(r"\s+", " ", repr(value)).strip()
                summary = text(raw_summary, 200)
            except BaseException:
                summary = ""
            entry = {
                "name": text(name, 128),
                "type": type_name,
                "shape": shape_of(value),
                "summary": summary,
                "preview": preview_of(value),
            }
            if table_budget > 0:
                table = table_of(value)
                if table:
                    try:
                        tsize = len(_q_json.dumps(table, ensure_ascii=False).encode("utf-8"))
                    except BaseException:
                        tsize = table_budget + 1
                    if 0 < tsize <= table_budget:
                        table_budget -= tsize
                        entry["table"] = table
            variables.append(entry)
        return variables

    # 绘图方式由 Quanta 设置注入：inline 强制 Agg 并拦截 show，所有图统一在终端内嵌；
    # popup 选可用的 GUI 后端并开启 interactive 模式，df.plot() 等未写 show 的图也会
    # 直接出原生窗口。无 GUI 环境回退 inline，保证图仍可查看。
    plot_mode = _q_os.environ.get("QUANTA_IPYTHON_PLOT_MODE", "inline").strip().lower()
    if plot_mode not in ("inline", "popup"):
        plot_mode = "inline"
    gui_backend = ""
    popup_ready = [False]
    try:
        import matplotlib as _q_mpl
        _q_mpl_use = _q_mpl.use

        def _q_mpl_noop(*args, **kwargs):
            return None

        if plot_mode == "popup":
            candidates = []
            if _q_sys.platform == "darwin":
                candidates = ["MacOSX", "TkAgg", "QtAgg", "Qt5Agg"]
            elif _q_os.name == "nt" or (
                    _q_os.environ.get("DISPLAY") or _q_os.environ.get("WAYLAND_DISPLAY")):
                candidates = ["TkAgg", "QtAgg", "Qt5Agg", "WXAgg"]
            for candidate in candidates:
                try:
                    _q_mpl_use(candidate, force=True)
                    import matplotlib.pyplot as _q_cand_plt
                    backend = str(_q_cand_plt.get_backend() or "").lower()
                    if (not backend or backend == "agg" or
                            backend.startswith("module://matplotlib_inline")):
                        continue
                    # 工具包能 import 不代表能连上显示：建一张图验证，失败就换下一个候选。
                    _probe_fig = _q_cand_plt.figure()
                    _q_cand_plt.close(_probe_fig)
                    gui_backend = backend
                    break
                except BaseException:
                    continue
        if plot_mode == "popup" and gui_backend:
            import matplotlib.pyplot as _q_plt
            try:
                _q_plt.ion()
            except BaseException:
                pass
            _q_real_plt_show = _q_plt.show

            def _q_backend_is_gui():
                try:
                    b = str(_q_plt.get_backend() or "").lower()
                    return bool(b) and b != "agg" and not b.startswith("module://matplotlib_inline")
                except BaseException:
                    return False

            def _q_popup_plt_show(*args, **kwargs):
                if _q_backend_is_gui():
                    # 关窗后 pyplot 会移除 figure，必须赶在 show 前把图留进图集。
                    try:
                        capture_figures([], False, close_figs=False)
                    except BaseException:
                        pass
                    try:
                        for _num in list(_q_plt.get_fignums()):
                            try:
                                _q_plt.figure(_num).canvas.draw()
                            except BaseException:
                                pass
                    except BaseException:
                        pass
                    # interactive 模式下 show() 默认不阻塞；显式 show 仍按“关窗后继续”处理。
                    if not args and "block" not in kwargs:
                        kwargs["block"] = True
                return _q_real_plt_show(*args, **kwargs)

            _q_plt.show = _q_popup_plt_show
            popup_ready[0] = True
        if not popup_ready[0]:
            plot_mode = "inline"
            try:
                _q_mpl_use("Agg", force=True)
            except BaseException:
                pass
            import matplotlib.pyplot as _q_plt

            def _q_force_agg(*args, **kwargs):
                try:
                    return _q_mpl_use("Agg", force=True)
                except BaseException:
                    return None

            _q_plt_switch = _q_plt.switch_backend

            def _q_plt_switch_agg(*args, **kwargs):
                try:
                    return _q_plt_switch("Agg")
                except BaseException:
                    return None

            _q_mpl.use = _q_force_agg
            _q_plt.switch_backend = _q_plt_switch_agg
            _q_plt.show = _q_mpl_noop
            _q_plt.pause = _q_mpl_noop
            _q_plt.ion = _q_mpl_noop
            try:
                _q_plt.ioff()
            except BaseException:
                pass
            try:
                import matplotlib.figure as _q_mpl_fig
                _q_mpl_fig.Figure.show = _q_mpl_noop
            except BaseException:
                pass
            try:
                import matplotlib.backend_bases as _q_mpl_bb
                _q_mpl_bb.FigureManagerBase.show = _q_mpl_noop
                _q_mpl_bb.FigureManagerBase.start_main_loop = _q_mpl_noop
            except BaseException:
                pass
    except BaseException:
        pass

    def emit_inline_marker(rel, path):
        # Windows 本地 ConPTY 会改写 OSC 7777 的 BEL。配合 --simple-prompt，这里直接打印 12 行
        # 不可见 marker 占位行，让 ConPTY 自己把图的位置留出来；Quanta 只在 marker 行上叠画图，
        # 不插入伪行，因此后续输出、滚动和回滚都由 ConPTY 正常排版。
        if _q_os.name == "nt":
            try:
                base = rel.rsplit("/", 1)[-1].rsplit(".", 1)[0]
                marker = "__QIMG_" + base + "__"
                out = "\x1b[8m" + marker + "\x1b[0m\n" + "\n" * 11
                _q_os.write(1, out.encode("utf-8"))
            except BaseException:
                pass
            return
        try:
            with _q_open(path, "rb") as handle:
                head = handle.read(24)
            if len(head) < 24 or head[:8] != b"\x89PNG\r\n\x1a\n":
                return
            width = int.from_bytes(head[16:20], "big")
            height = int.from_bytes(head[20:24], "big")
            if width <= 0 or height <= 0:
                return
            payload = rel + "\x1f" + str(width) + "\x1f" + str(height)
            _q_os.write(1, b"\x1b]7777;quanta-image;" + payload.encode("utf-8") + b"\x07")
        except BaseException:
            pass

    def figure_files():
        try:
            names = _q_os.listdir(fig_dir)
        except BaseException:
            return []
        figures = []
        for name in names:
            if name.startswith("fig_") and name.endswith(".png"):
                stem = name[4:-4]
                if stem.isdigit():
                    figures.append((int(stem), name))
        figures.sort()
        return figures

    def trim_figures(figures):
        while len(figures) > max_figs:
            _, name = figures.pop(0)
            non_inline_figs.discard(name)
            try:
                _q_os.remove(_q_os.path.join(fig_dir, name))
            except BaseException:
                pass
        return figures

    def figures_payload():
        result = []
        for _, name in trim_figures(figure_files()):
            item = {"file": "figures/" + name}
            if name in non_inline_figs:
                item["inline"] = False
            result.append(item)
        return result

    def capture_figures(errors, inline_ok=True, close_figs=True):
        if not _q_os.path.isdir(bridge):
            errors.append("桥接目录不存在")
            return []
        try:
            _q_os.makedirs(fig_dir, exist_ok=True)
        except BaseException as exc:
            errors.append("figures 目录不可用: " + text(exc, 200))
            return []
        plt = _q_sys.modules.get("matplotlib.pyplot")
        if plt is not None:
            try:
                fignums = list(plt.get_fignums())
            except BaseException as exc:
                fignums = []
                errors.append("读取 matplotlib 图失败: " + text(exc, 200))
            existing = figure_files()
            next_seq = existing[-1][0] + 1 if existing else 1
            for num in fignums:
                try:
                    fig = plt.figure(num)
                except BaseException as exc:
                    errors.append("获取 matplotlib 图失败: " + text(exc, 200))
                    continue
                if fig is None:
                    continue
                if not inline_ok and getattr(fig, "_quanta_popup_saved", False):
                    continue
                seq = next_seq
                path = _q_os.path.join(fig_dir, "fig_%04d.png" % seq)
                saved = False
                try:
                    fig.savefig(path, bbox_inches="tight", pad_inches=0.1)
                    saved = True
                    next_seq += 1
                    if inline_ok:
                        emit_inline_marker("figures/fig_%04d.png" % seq, path)
                    else:
                        non_inline_figs.add("fig_%04d.png" % seq)
                        try:
                            setattr(fig, "_quanta_popup_saved", True)
                        except BaseException:
                            pass
                except BaseException as exc:
                    errors.append("保存图失败: " + text(exc, 200))
                    if not saved:
                        try:
                            _q_os.remove(path)
                        except BaseException:
                            pass
                if close_figs:
                    try:
                        plt.close(fig)
                    except BaseException:
                        pass
        return figures_payload()

    def dump_size(payload):
        encoded = _q_json.dumps(payload, ensure_ascii=False, separators=(",", ":"))
        return len(encoded.encode("utf-8"))

    def fit_payload(payload):
        originals = [item.get("preview", "") for item in payload["vars"]]
        tables = [item.pop("table", None) for item in payload["vars"]]
        for item in payload["vars"]:
            item["preview"] = ""
        while payload["vars"] and dump_size(payload) > max_json:
            payload["vars"].pop()
            originals.pop()
            tables.pop()
        remaining = max_json - dump_size(payload)
        # 先装结构化的表格（没有表格时行为与旧版一致），再按剩余预算恢复预览文本。
        table_remaining = max(0, remaining - 24 * 1024)
        for index, item in enumerate(payload["vars"]):
            table = tables[index] if index < len(tables) else None
            if not table or table_remaining <= 0:
                continue
            try:
                encoded = len(_q_json.dumps(table, ensure_ascii=False).encode("utf-8"))
            except BaseException:
                continue
            while table.get("rows") and encoded > table_remaining:
                table["rows"] = table["rows"][:-1]
                if table.get("index"):
                    table["index"] = table["index"][:-1]
                table["truncated"] = True
                try:
                    encoded = len(_q_json.dumps(table, ensure_ascii=False).encode("utf-8"))
                except BaseException:
                    break
            if table.get("rows") and encoded <= table_remaining:
                item["table"] = table
                table_remaining -= encoded
                remaining -= encoded
        for index, item in enumerate(payload["vars"]):
            raw = originals[index]
            if not raw or remaining <= 0:
                continue
            overhead = 32
            budget = remaining - overhead
            if budget <= 0:
                continue
            while raw:
                encoded = len(_q_json.dumps(raw, ensure_ascii=False).encode("utf-8"))
                if encoded <= budget:
                    break
                new_len = max(0, int(len(raw) * budget / max(1, encoded)) - 1)
                if new_len >= len(raw):
                    new_len = len(raw) - 1
                raw = raw[:new_len]
            if raw:
                item["preview"] = raw
                used = len(_q_json.dumps(raw, ensure_ascii=False).encode("utf-8"))
                remaining -= used + overhead
        while payload["vars"] and dump_size(payload) > max_json:
            payload["vars"].pop()

    def write_payload(payload):
        body = _q_json.dumps(payload, ensure_ascii=False, separators=(",", ":"))
        suffix = str(_q_getpid()) + "." + _q_os.urandom(4).hex()
        tmp_path = snap_path + "." + suffix + ".tmp"
        try:
            with _q_open(tmp_path, "w", encoding="utf-8") as handle:
                handle.write(body)
            # Windows 上 snapshot 正被 UI 轮询读取时 os.replace 会短暂报拒绝访问；
            # 重试而不是丢掉这一轮变量/图快照。
            for _try in range(40):
                try:
                    _q_replace(tmp_path, snap_path)
                    break
                except OSError:
                    if _try >= 39:
                        raise
                    _q_time.sleep(0.005)
        except BaseException:
            try:
                if _q_exists(tmp_path):
                    _q_remove(tmp_path)
            except BaseException:
                pass
            raise

    def error_payload(message):
        return {"version": 1, "vars": [], "figures": [], "error": text(message, 1000)}

    def refresh(*args, **kwargs):
        try:
            errors = []
            popup_active = False
            if popup_ready[0]:
                try:
                    popup_active = _q_backend_is_gui()
                except BaseException:
                    popup_active = False
            try:
                user_ns = ip.user_ns
            except BaseException:
                user_ns = {}
            variables = collect_vars(user_ns)
            if popup_active:
                # interactive 模式已把窗口显示出来；这里只记录图集并留窗，不关闭也不重复 show。
                figures = capture_figures(errors, False, close_figs=False)
            else:
                figures = capture_figures(errors, True)
            payload = {
                "version": 1,
                "vars": variables,
                "figures": figures,
                "error": text("; ".join(errors), 1000),
            }
            fit_payload(payload)
            try:
                write_payload(payload)
                # 等待 Quanta 把新图插入 IPython 终端后再返回 post_run_cell（随后 IPython 才打印
                # 下一个提示符）：这样 prompt_toolkit 的光标起点在图下方，继续输入不会错位。
                # 无 UI 的桥接测试/面板关闭时最多等 0.3 秒，然后照常返回提示符。
                figures_now = payload.get("figures") or []
                if (figures_now and not popup_active and
                        _q_os.environ.get("QUANTA_INLINE_ACK") == "1"):
                    target = figures_now[-1].get("file", "")
                    ack_path = _q_os.path.join(bridge, "inline_ack.txt")
                    deadline = _q_time.time() + 0.3
                    while target:
                        try:
                            with _q_open(ack_path, "r", encoding="utf-8") as handle:
                                if handle.read().strip() == target:
                                    break
                        except BaseException:
                            pass
                        if _q_time.time() >= deadline:
                            break
                        _q_time.sleep(0.005)
            except BaseException as exc:
                try:
                    write_payload(error_payload("写入 snapshot 失败: " + text(repr(exc), 500)))
                except BaseException as fallback_exc:
                    warn_once("无法写入 IPython 数据快照: " + text(repr(fallback_exc), 300))
        except BaseException as exc:
            try:
                write_payload(error_payload("bridge error: " + text(repr(exc), 500)))
            except BaseException as fallback_exc:
                warn_once("无法写入错误快照: " + text(repr(fallback_exc), 300))

    def complete_request_payload(req):
        rid = req.get("id")
        try:
            code = req.get("code", "")
            if not isinstance(code, str):
                raise ValueError("code must be string")
            pos = int(req.get("cursor_pos", len(code)))
            pos = max(0, min(pos, len(code)))
            prefix = code[:pos]
            match = _q_re.search(
                r"(?:[A-Za-z_][A-Za-z0-9_]*)(?:\.[A-Za-z_][A-Za-z0-9_]*)*\.?$|"
                r"[A-Za-z_][A-Za-z0-9_]*$", prefix)
            if not match:
                return {"id": rid, "start": pos, "end": pos, "matches": []}
            word = match.group(0)
            start = match.start()
            completer = getattr(ip, "Completer", None)
            raw = []
            if completer is not None:
                if "." in word:
                    try:
                        raw = list(completer.attr_matches(word))
                    except BaseException:
                        raw = []
                    if not raw:
                        try:
                            raw = list(completer.all_completions(word))
                        except BaseException:
                            raw = []
                else:
                    try:
                        raw = list(completer.global_matches(word))
                    except BaseException:
                        raw = []
                    try:
                        raw += list(completer.python_matches(word))
                    except BaseException:
                        pass
                    if not raw:
                        try:
                            raw = list(completer.all_completions(word))
                        except BaseException:
                            raw = []
            matches = []
            seen = set()
            for item in raw:
                if not isinstance(item, str):
                    continue
                value = item.strip()
                if not value or value.startswith("%") or not value.startswith(word):
                    continue
                if value in seen:
                    continue
                seen.add(value)
                matches.append(value)
                if len(matches) >= 80:
                    break
            return {"id": rid, "start": start, "end": pos, "matches": matches}
        except BaseException:
            return {"id": rid, "start": 0, "end": 0, "matches": []}

    def completion_loop():
        while True:
            try:
                if _q_exists(complete_req_path):
                    raw = ""
                    try:
                        with _q_open(complete_req_path, "r", encoding="utf-8") as handle:
                            raw = handle.read()
                    except BaseException:
                        raw = ""
                    try:
                        if _q_exists(complete_req_path):
                            _q_remove(complete_req_path)
                    except BaseException:
                        pass
                    if raw:
                        try:
                            req = _q_json.loads(raw)
                        except BaseException:
                            req = None
                        if isinstance(req, dict):
                            payload = complete_request_payload(req)
                            body = _q_json.dumps(
                                payload, ensure_ascii=False, separators=(",", ":"))
                            tmp = complete_resp_path + "." + str(_q_getpid()) + ".tmp"
                            try:
                                with _q_open(tmp, "w", encoding="utf-8") as handle:
                                    handle.write(body)
                                _q_replace(tmp, complete_resp_path)
                            except BaseException:
                                try:
                                    if _q_exists(tmp):
                                        _q_remove(tmp)
                                except BaseException:
                                    pass
            except BaseException:
                pass
            _q_time.sleep(0.02)

    try:
        for stale in (complete_req_path, complete_resp_path):
            if _q_exists(stale):
                _q_remove(stale)
        _q_threading.Thread(target=completion_loop, name="quanta-complete", daemon=True).start()
    except BaseException:
        pass

    try:
        ip.events.register("post_run_cell", refresh)
    except BaseException as exc:
        try:
            write_payload(error_payload("注册 post_run_cell 失败: " + text(exc, 200)))
        except BaseException as fallback_exc:
            warn_once("注册 post_run_cell 失败且无法写快照: " + text(repr(fallback_exc), 300))
    try:
        setattr(ip, "_quanta_bridge_installed", True)
    except BaseException:
        pass
)QUANTA_IMPL";
  // 引导函数在 user_ns 里只临时存在，执行后删除；实现代码与回调都在独立 globals 中。
  std::string script;
  script += "def _quanta_bridge_boot():\n";
  script += "    _impl = " + python_string_literal(impl) + "\n";
  script += "    _namespace = {\"__name__\": \"_quanta_bridge\"}\n";
  script += "    exec(compile(_impl, \"<quanta-bridge>\", \"exec\"), _namespace)\n";
  script += "    _install = _namespace.get(\"install\")\n";
  script += "    try:\n";
  script += "        _ip = get_ipython()\n";
  script += "    except BaseException:\n";
  script += "        _ip = None\n";
  script += "    if _install is not None and _ip is not None:\n";
  script += "        _install(_ip)\n";
  script += "\n";
  script += "try:\n";
  script += "    _quanta_bridge_boot()\n";
  script += "except BaseException:\n";
  script += "    pass\n";
  script += "finally:\n";
  script += "    try:\n";
  script += "        del _quanta_bridge_boot\n";
  script += "    except BaseException:\n";
  script += "        pass\n";
  return script;
}

}  // namespace core
