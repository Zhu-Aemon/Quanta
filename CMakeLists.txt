cmake_minimum_required(VERSION 3.20)
project(quanta LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(CAIRO REQUIRED IMPORTED_TARGET cairo)
pkg_check_modules(FONTCONFIG REQUIRED IMPORTED_TARGET fontconfig)
pkg_check_modules(X11 REQUIRED IMPORTED_TARGET x11)
pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0)

# core 与 ui 不依赖任何平台头文件；只有 platform/ 层碰 X11。
add_executable(quanta
  src/core/document.cpp
    src/core/fs_tree.cpp
  src/core/highlight.cpp
  src/core/languages/languages.cpp
  src/core/languages/cpp.cpp
  src/core/languages/python.cpp
  src/core/languages/javascript.cpp
  src/core/languages/json.cpp
  src/core/languages/shell.cpp
  src/core/languages/html.cpp
  src/core/languages/css.cpp
  src/core/languages/markdown.cpp
  src/core/languages/plain.cpp
    src/core/json.cpp
    src/core/lsp_client.cpp
    src/core/dap_client.cpp
  src/ui/themes/themes.cpp
  src/ui/themes/quanta_light.cpp
  src/ui/themes/quanta_dark.cpp
  src/ui/themes/monokai.cpp
  src/ui/themes/solarized.cpp
  src/ui/cairo_painter.cpp
  src/ui/editor_view.cpp
  src/ui/keymap.cpp
  src/ui/menu_bar.cpp
  src/ui/file_dialog.cpp
    src/ui/sidebar.cpp
    src/ui/find_bar.cpp
  src/ui/picker.cpp
  src/ui/popup.cpp
    src/ui/output_panel.cpp
  src/ui/terminal.cpp
  src/ui/scm.cpp
    src/ui/search_view.cpp
  src/ui/settings.cpp
  src/ui/outline.cpp
  src/ui/problems.cpp
  src/ui/ports.cpp
  src/ui/debug_panel.cpp
  src/ui/diff_view.cpp
    src/ui/snippets.cpp
    src/ui/emmet.cpp
    src/ui/md_preview.cpp
  src/ui/workspace.cpp
  src/platform/posix/process_posix.cpp
    src/platform/posix/subprocess.cpp
    src/platform/posix/shell.cpp
    src/platform/posix/exec.cpp
    src/platform/posix/ports.cpp
    src/platform/posix/encoding.cpp
    src/platform/linux/fcitx5_im.cpp
    src/platform/x11/clipboard_x11.cpp src/platform/x11/main_x11.cpp)

target_include_directories(quanta PRIVATE src)
target_link_libraries(quanta PRIVATE PkgConfig::CAIRO PkgConfig::FONTCONFIG PkgConfig::X11 PkgConfig::GIO util webp)

# libjpeg 的 soname 各家不一样（Debian libjpeg.so.62、Ubuntu libjpeg.so.8），静态链上省得
# 发布包挑发行版；webp 的 soname 稳定，继续动态。
find_library(JPEG_STATIC_LIB NAMES libjpeg.a jpeg)
if(JPEG_STATIC_LIB AND JPEG_STATIC_LIB MATCHES "\\.a$")
  target_link_libraries(quanta PRIVATE "${JPEG_STATIC_LIB}")
else()
  target_link_libraries(quanta PRIVATE jpeg)
endif()
# 图标字体在 assets/fonts/ 下随仓库走，运行期按这个路径注册进 fontconfig。
target_compile_definitions(quanta PRIVATE QUANTA_ASSET_DIR="${CMAKE_CURRENT_SOURCE_DIR}/assets")
target_compile_options(quanta PRIVATE -Wall -Wextra -Wno-unused-parameter)
