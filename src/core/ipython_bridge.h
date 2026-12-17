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
};

/// 相对桥目录的图片路径，例如 "figures/fig_0001.png"。
struct IpythonFigure {
  std::string file;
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
bool install_ipython_bridge(const std::string& workspace_root, const std::string& ipython_dir,
                            std::string& bridge_dir_out, std::string* error = nullptr,
                            Vfs* vfs = nullptr);

/// 解析 snapshot.json；畸形 JSON、字段类型错误或超限返回 valid=false + error。
IpythonDataSnapshot parse_ipython_data_snapshot(const std::string& json_text,
                                                std::string* error = nullptr);

/// 内嵌到 profile_default/startup/00_quanta_bridge.py 的纯 stdlib 脚本。
std::string ipython_bridge_startup_script();

}  // namespace core
