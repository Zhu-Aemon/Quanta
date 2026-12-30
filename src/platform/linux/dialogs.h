#pragma once

#include <functional>
#include <string>

namespace platform {

/// 原生模态对话框等待期间的事件泵回调；返回 false 时取消等待并关闭对话框。
using ModalPump = std::function<bool()>;

/// 当前环境是否可用桌面原生选择器（xdg-desktop-portal / zenity / kdialog）。
bool linux_dialogs_available();

/// 选文件夹（打开文件夹 / 添加文件夹到工作区）。返回 true 表示已走原生流程（out 为空代表取消）；
/// 返回 false 表示系统选择器不可用。
/// parent_window 非空时优先作为 Portal 父窗口句柄（如 Wayland 的 "wayland:<handle>"），
/// 否则使用 parent_xid 生成 "x11:<hex>"，以便 Hyprland/GNOME/KDE 将对话框以模态悬浮窗弹出。
bool pick_folder_dialog(unsigned long parent_xid, const std::string& start, std::string& out,
                        const ModalPump& pump = {}, const std::string& parent_window = {});

/// 选文件（打开文件或另存为）。返回 true 表示已走原生流程（out 为空代表取消）；
/// 返回 false 表示系统选择器不可用。
bool pick_file_dialog(unsigned long parent_xid, bool save, const std::string& suggested,
                      std::string& out, const ModalPump& pump = {},
                      const std::string& parent_window = {});

}  // namespace platform
