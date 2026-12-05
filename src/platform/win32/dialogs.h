#pragma once

#include <windows.h>

#include <string>

namespace platform {

/// 使用 Windows 原生文件/文件夹选择器；取消时返回空串。
std::string pick_folder_dialog(HWND owner, const std::string& start);
std::string pick_file_dialog(HWND owner, bool save, const std::string& suggested);

}  // namespace platform
