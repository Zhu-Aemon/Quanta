#pragma once

#include <string>
#include <vector>

namespace core {

class Vfs;

/// IPython 每次单元执行后写入的变量摘要（纯数据，不依赖 UI/平台）。
struct IpythonVariable {
  std::string name;
  std::string type;
  std::string shape;
  std::string summary;
  std::string preview;
  /// DataFrame/Series/ndarray 的结构化表格（旧快照没有该字段时 has_table=false）。
  bool has_table = false;
  bool table_truncated = false;
  std::vector<std::string> table_columns;
  std::vector<std::string> table_index;
  std::vector<std::vector<std::string>> table_rows;
};

/// 相对桥目录的图片路径，例如 "figures/fig_0001.png"。
struct IpythonFigure {
  std::string file;
  /// false 表示图已由 plt.show() 弹窗显示过，不再自动内嵌到终端；默认 true。
  bool inline_ok = true;
};

struct IpythonDataSnapshot {
  bool valid = false;
  std::string error;
  std::vector<IpythonVariable> variables;
  std::vector<IpythonFigure> figures;
};

/// 工作区对应的桥接缓存目录（按规范化绝对路径分桶，支持本地与远端 VFS）。
std::string ipython_bridge_dir(const std::string& workspace_root, Vfs* vfs = nullptr);

/// 写入 IPython 启动脚本并清空上一会话的快照/旧图。失败返回 false 并填 error。
/// bridge_dir_override 非空时使用该目录（多控制台各自的桥接目录），否则按工作区派生。
bool install_ipython_bridge(const std::string& workspace_root, const std::string& ipython_dir,
                            std::string& bridge_dir_out, std::string* error = nullptr,
                            Vfs* vfs = nullptr,
                            const std::string& bridge_dir_override = {});

/// 解析 snapshot.json；畸形 JSON、字段类型错误或超限返回 valid=false + error。
IpythonDataSnapshot parse_ipython_data_snapshot(const std::string& json_text,
                                                std::string* error = nullptr);

/// 内嵌到 profile_default/startup/00_quanta_bridge.py 的纯 stdlib 脚本。
std::string ipython_bridge_startup_script();

}  // namespace core
