#pragma once

#include <string>

namespace platform {

/// 原生文件夹选择器；返回 true 表示走原生对话框完成交互（out 为空表示取消）。
bool pick_folder_dialog(const std::string& start, std::string& out);

/// 原生文件选择器（打开/另存为）；返回 true 表示走原生对话框完成交互（out 为空表示取消）。
bool pick_file_dialog(bool save, const std::string& suggested, std::string& out);

}  // namespace platform
