cmake_minimum_required(VERSION 3.20)
project(quanta LANGUAGES CXX)

# 版本号不手写、不提交：CI 用 tag/提交距离自动传入；本地 CMake 配置时从 git describe 推导。
set(QUANTA_VERSION "" CACHE STRING "Quanta version (empty = derive from git)")
if(QUANTA_VERSION STREQUAL "")
  find_package(Git QUIET)
  if(Git_FOUND)
    execute_process(
      COMMAND "${GIT_EXECUTABLE}" describe --tags --always --dirty
      WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
      OUTPUT_VARIABLE QUANTA_VERSION
      OUTPUT_STRIP_TRAILING_WHITESPACE
      ERROR_QUIET)
  endif()
endif()
if(QUANTA_VERSION STREQUAL "")
  set(QUANTA_VERSION "0.0.0-dev")
endif()
string(REGEX REPLACE "^v" "" QUANTA_VERSION "${QUANTA_VERSION}")
message(STATUS "Quanta version: ${QUANTA_VERSION}")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

# core 与 ui 只依赖平台抽象（ui/Painter、ui/ProcessHost、ui/Clipboard），
# 真正碰 OS API 的东西全在 platform/<os>/ 下，源文件列表按平台二选一。
set(QUANTA_CORE_SOURCES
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
  src/core/search.cpp
  src/core/vt_terminal.cpp
  src/core/build.cpp
  src/core/header_switch.cpp
  src/core/diff.cpp
)

set(QUANTA_UI_SOURCES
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
)

# core/ui 要用 cairo（ui/cairo_painter.cpp）与 jpeg/webp（ui/workspace.cpp 的图片预览），
# 字体走 fontconfig；这些在 Windows 上从 MSYS2 的 ucrt64 环境里拿（pkg-config）。
find_package(PkgConfig REQUIRED)
pkg_check_modules(CAIRO REQUIRED IMPORTED_TARGET cairo)
pkg_check_modules(FONTCONFIG REQUIRED IMPORTED_TARGET fontconfig)
find_package(Threads REQUIRED)
find_package(ghostty-vt CONFIG QUIET PATHS "$ENV{HOME}/.local" "/usr/local")
if(NOT ghostty-vt_FOUND)
  message(FATAL_ERROR
    "未找到 libghostty-vt（需 1.0+）：请先安装或通过 -DCMAKE_PREFIX_PATH=<路径> 指定包含 lib/cmake/ghostty-vt 的目录")
endif()
set(QUANTA_LIBS PkgConfig::CAIRO PkgConfig::FONTCONFIG Threads::Threads ghostty-vt::ghostty-vt-static)

# 把随仓字体与应用图标编进二进制，单文件拷贝到无资源无字体裸机也能完整运行。
add_executable(quanta_embed tools/embed_assets.cpp)
set(QUANTA_EMBEDDED_CPP "${CMAKE_CURRENT_BINARY_DIR}/generated/embedded_assets.cpp")
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(QUANTA_EMBED_ARGS
  font_quanta_icons "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/QuantaIcons.ttf"
  font_allo "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/Allo-Regular.otf"
  font_jb_regular "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/JetBrainsMono-Regular.ttf"
  font_jb_bold "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/JetBrainsMono-Bold.ttf"
  font_jb_italic "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/JetBrainsMono-Italic.ttf"
  font_jb_bold_italic "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/JetBrainsMono-BoldItalic.ttf"
  font_adwaita_mono "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/AdwaitaMono-Regular.ttf"
  font_nerd_symbols "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/SymbolsNerdFont-Regular.ttf"
  icon_logo_32 "${CMAKE_CURRENT_SOURCE_DIR}/assets/logo-32.png"
  icon_logo_64 "${CMAKE_CURRENT_SOURCE_DIR}/assets/logo-64.png"
)
add_custom_command(
  OUTPUT "${QUANTA_EMBEDDED_CPP}"
  COMMAND quanta_embed "${QUANTA_EMBEDDED_CPP}" ${QUANTA_EMBED_ARGS}
  DEPENDS quanta_embed
    assets/fonts/QuantaIcons.ttf
    assets/fonts/Allo-Regular.otf
    assets/fonts/JetBrainsMono-Regular.ttf
    assets/fonts/JetBrainsMono-Bold.ttf
    assets/fonts/JetBrainsMono-Italic.ttf
    assets/fonts/JetBrainsMono-BoldItalic.ttf
    assets/fonts/AdwaitaMono-Regular.ttf
    assets/fonts/SymbolsNerdFont-Regular.ttf
    assets/logo-32.png
    assets/logo-64.png
  COMMENT "打包随仓字体与图标资源为 C++ 数据")
add_library(quanta_assets STATIC "${QUANTA_EMBEDDED_CPP}")
target_include_directories(quanta_assets PRIVATE src)
list(APPEND QUANTA_LIBS quanta_assets)

if(WIN32)
  enable_language(RC)
  set(QUANTA_PLATFORM_SOURCES
    src/platform/win32/process_win32.cpp
    src/platform/win32/subprocess.cpp
    src/platform/win32/shell_win32.cpp
    src/platform/win32/exec.cpp
    src/platform/win32/ports.cpp
    src/platform/win32/encoding.cpp
    src/platform/win32/file_ops.cpp
    src/platform/win32/path_alias.cpp
    src/platform/win32/clipboard_win32.cpp
    src/platform/win32/dialogs.cpp
    src/platform/app_host.cpp
    src/platform/win32/main_win32.cpp
  )
  list(APPEND QUANTA_LIBS ws2_32 iphlpapi gdi32 user32 shell32 ole32 imm32 jpeg webp)
  # Windows 上没有 pkg-config 的 iconv（UCRT 自带 MultiByteToWideChar，encoding.cpp 直接用它）
  add_executable(quanta WIN32 ${QUANTA_CORE_SOURCES} ${QUANTA_UI_SOURCES} ${QUANTA_PLATFORM_SOURCES})
  target_compile_options(quanta PRIVATE -Wall -Wextra -Wno-unused-parameter)
elseif(APPLE)
  enable_language(OBJCXX)
  pkg_check_modules(FREETYPE REQUIRED IMPORTED_TARGET freetype2)
  pkg_check_modules(LIBJPEG REQUIRED IMPORTED_TARGET libjpeg)
  pkg_check_modules(LIBWEBP REQUIRED IMPORTED_TARGET libwebp)
  find_library(COCOA_FRAMEWORK Cocoa REQUIRED)
  find_library(QUARTZCORE_FRAMEWORK QuartzCore REQUIRED)
  find_library(IOSURFACE_FRAMEWORK IOSurface REQUIRED)
  find_library(CARBON_FRAMEWORK Carbon REQUIRED)
  find_library(COREGRAPHICS_FRAMEWORK CoreGraphics REQUIRED)
  find_library(ICONV_LIBRARY iconv REQUIRED)
  list(APPEND QUANTA_LIBS
    PkgConfig::FREETYPE PkgConfig::LIBJPEG PkgConfig::LIBWEBP
    "${ICONV_LIBRARY}"
    "${COCOA_FRAMEWORK}" "${QUARTZCORE_FRAMEWORK}" "${IOSURFACE_FRAMEWORK}"
    "${CARBON_FRAMEWORK}" "${COREGRAPHICS_FRAMEWORK}")

  set(QUANTA_POSIX_SOURCES
    src/platform/posix/process_posix.cpp
    src/platform/posix/subprocess.cpp
    src/platform/posix/shell.cpp
    src/platform/posix/exec.cpp
    src/platform/posix/ports.cpp
    src/platform/posix/encoding.cpp
    src/platform/posix/file_ops.cpp
    src/platform/posix/path_alias.cpp
    src/platform/app_host.cpp
    src/platform/macos/dialogs_macos.mm
    src/platform/macos/clipboard_macos.mm)

  add_executable(quanta
    ${QUANTA_CORE_SOURCES}
    ${QUANTA_UI_SOURCES}
    ${QUANTA_POSIX_SOURCES}
    src/platform/macos/macos_surface.mm
    src/platform/macos/macos_menu.mm
    src/platform/macos/main_macos.mm)
  target_compile_options(quanta PRIVATE -Wall -Wextra -Wno-unused-parameter)
  add_custom_target(quanta_app
    COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tools/package_macos_app.sh"
            "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_CURRENT_BINARY_DIR}" "${QUANTA_VERSION}"
    DEPENDS quanta
    COMMENT "打包 macOS Quanta.app")
else()
  pkg_check_modules(X11 REQUIRED IMPORTED_TARGET x11)
  pkg_check_modules(Xext REQUIRED IMPORTED_TARGET xext)
  pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0)
  pkg_check_modules(FREETYPE REQUIRED IMPORTED_TARGET freetype2)
  list(APPEND QUANTA_LIBS PkgConfig::X11 PkgConfig::Xext PkgConfig::GIO PkgConfig::FREETYPE util webp)

  # libjpeg 的 soname 各家不一样（Debian libjpeg.so.62、Ubuntu libjpeg.so.8），静态链上省得
  # 发布包挑发行版；webp 的 soname 稳定，继续动态。
  find_library(JPEG_STATIC_LIB NAMES libjpeg.a jpeg)
  if(JPEG_STATIC_LIB AND JPEG_STATIC_LIB MATCHES "\\.a$")
    list(APPEND QUANTA_LIBS "${JPEG_STATIC_LIB}")
  else()
    list(APPEND QUANTA_LIBS jpeg)
  endif()

  # 除了 main_x11.cpp，其余平台源文件回归测试也要用，单独列成变量
  set(QUANTA_POSIX_SOURCES
    src/platform/posix/process_posix.cpp
    src/platform/posix/subprocess.cpp
    src/platform/posix/shell.cpp
    src/platform/posix/exec.cpp
    src/platform/posix/ports.cpp
    src/platform/posix/encoding.cpp
    src/platform/posix/file_ops.cpp
    src/platform/posix/path_alias.cpp
    src/platform/app_host.cpp
    src/platform/linux/dialogs.cpp
    src/platform/linux/fcitx5_im.cpp
    src/platform/x11/clipboard_x11.cpp)

  add_executable(quanta
    ${QUANTA_CORE_SOURCES}
    ${QUANTA_UI_SOURCES}
    ${QUANTA_POSIX_SOURCES}
    src/platform/x11/x11_surface.cpp
    src/platform/x11/main_x11.cpp)
  target_compile_options(quanta PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

target_include_directories(quanta PRIVATE src)
target_link_libraries(quanta PRIVATE ${QUANTA_LIBS})
if(NOT WIN32 AND NOT APPLE AND CMAKE_BUILD_TYPE STREQUAL "Release")
  target_link_options(quanta PRIVATE -s)
endif()

# 图标字体在 assets/fonts/ 下随仓库走，运行期按这个路径注册进 fontconfig；
# 发布包里 assets 与可执行文件同级时，平台层用 QUANTA_ASSET_DIR 覆盖它。
target_compile_definitions(quanta PRIVATE
  QUANTA_ASSET_DIR="${CMAKE_CURRENT_SOURCE_DIR}/assets"
  QUANTA_VERSION="${QUANTA_VERSION}")

# 核心、UI 与平台层自测，只在显式开 QUANTA_BUILD_TESTS 时构建，发布包不受影响。
option(QUANTA_BUILD_TESTS "构建核心、UI 与平台层自测程序" OFF)
if(QUANTA_BUILD_TESTS)
  add_executable(quanta_core_test
    tools/core_test.cpp
    src/core/document.cpp
    src/core/fs_tree.cpp
    src/core/json.cpp
    src/core/lsp_client.cpp
    src/core/dap_client.cpp
    src/core/search.cpp
    src/core/vt_terminal.cpp
    src/core/build.cpp
    src/core/header_switch.cpp
    src/core/diff.cpp)
  target_include_directories(quanta_core_test PRIVATE src)
  target_link_libraries(quanta_core_test PRIVATE ghostty-vt::ghostty-vt-static)
  target_compile_options(quanta_core_test PRIVATE -Wall -Wextra -Wno-unused-parameter)

  add_executable(quanta_ui_test
    tools/ui_test.cpp
    src/ui/diff_view.cpp
    src/ui/menu_bar.cpp
    src/ui/file_dialog.cpp
    src/ui/find_bar.cpp
    src/ui/picker.cpp
    src/ui/popup.cpp
    src/ui/problems.cpp
    src/ui/search_view.cpp
    src/ui/sidebar.cpp
    src/ui/terminal.cpp
    src/ui/editor_view.cpp
    src/ui/snippets.cpp
    src/ui/emmet.cpp
    src/core/document.cpp
    src/core/fs_tree.cpp
    src/core/highlight.cpp
    src/core/search.cpp
    src/core/vt_terminal.cpp
    src/core/diff.cpp
    src/core/languages/languages.cpp
    src/core/languages/cpp.cpp
    src/core/languages/python.cpp
    src/core/languages/javascript.cpp
    src/core/languages/json.cpp
    src/core/languages/shell.cpp
    src/core/languages/html.cpp
    src/core/languages/css.cpp
    src/core/languages/markdown.cpp
    src/core/languages/plain.cpp)
  target_include_directories(quanta_ui_test PRIVATE src)
  target_link_libraries(quanta_ui_test PRIVATE ghostty-vt::ghostty-vt-static)
  target_compile_options(quanta_ui_test PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
if(QUANTA_BUILD_TESTS AND WIN32)
  add_executable(quanta_platform_test
    tools/platform_test_win32.cpp
    src/core/dap_client.cpp
    src/core/json.cpp
    src/platform/win32/process_win32.cpp
    src/platform/win32/subprocess.cpp
    src/platform/win32/shell_win32.cpp
    src/platform/win32/exec.cpp
    src/platform/win32/ports.cpp
    src/platform/win32/encoding.cpp
    src/platform/win32/file_ops.cpp
    src/platform/win32/path_alias.cpp
    src/platform/win32/dialogs.cpp)
  target_include_directories(quanta_platform_test PRIVATE src)
  target_link_libraries(quanta_platform_test PRIVATE ws2_32 iphlpapi shell32 ole32 uuid)
  target_compile_options(quanta_platform_test PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

# 工作区回归和平台无关：Windows 用 Win32 平台层，Linux 用 posix/x11 平台层。
# 之前整段包在 AND WIN32 里，导致 Linux 上两套回归根本不构建，X11 行为只能靠手测。
if(QUANTA_BUILD_TESTS)
  if(WIN32)
    set(QUANTA_TEST_PLATFORM_SOURCES
      src/platform/win32/process_win32.cpp
      src/platform/win32/subprocess.cpp
      src/platform/win32/shell_win32.cpp
      src/platform/win32/exec.cpp
      src/platform/win32/ports.cpp
      src/platform/win32/encoding.cpp
      src/platform/win32/file_ops.cpp
      src/platform/win32/path_alias.cpp)
  else()
    set(QUANTA_TEST_PLATFORM_SOURCES ${QUANTA_POSIX_SOURCES})
  endif()
  add_executable(quanta_workspace_test
    tools/workspace_test.cpp
    ${QUANTA_CORE_SOURCES}
    ${QUANTA_UI_SOURCES}
    ${QUANTA_TEST_PLATFORM_SOURCES})
  target_include_directories(quanta_workspace_test PRIVATE src)
  target_link_libraries(quanta_workspace_test PRIVATE ${QUANTA_LIBS})
  target_compile_options(quanta_workspace_test PRIVATE -Wall -Wextra -Wno-unused-parameter)
  target_compile_definitions(quanta_workspace_test PRIVATE
    QUANTA_ASSET_DIR="${CMAKE_CURRENT_SOURCE_DIR}/assets"
    QUANTA_VERSION="${QUANTA_VERSION}")
endif()
