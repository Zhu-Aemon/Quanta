cmake_minimum_required(VERSION 3.20)
project(quanta LANGUAGES C CXX)

if(NOT DEFINED CMAKE_CXX_COMPILER_LAUNCHER)
  find_program(QUANTA_CCACHE_BIN ccache)
  if(QUANTA_CCACHE_BIN)
    set(CMAKE_CXX_COMPILER_LAUNCHER "${QUANTA_CCACHE_BIN}")
  endif()
endif()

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
  src/core/languages/csv.cpp
  src/core/languages/shell.cpp
  src/core/languages/cmake.cpp
  src/core/languages/html.cpp
  src/core/languages/css.cpp
  src/core/languages/markdown.cpp
  src/core/languages/plain.cpp
  src/core/json.cpp
  src/core/csv.cpp
  src/core/lsp_client.cpp
  src/core/dap_client.cpp
  src/core/search.cpp
  src/core/vt_terminal.cpp
  src/core/build.cpp
  src/core/header_switch.cpp
  src/core/diff.cpp
  src/core/git_model.cpp
  src/core/vfs.cpp
  src/core/remote_mux.cpp
  src/core/ipython_bridge.cpp
  src/core/python_complete.cpp
  src/core/launch_config.cpp
)

set(QUANTA_UI_WIDGET_SOURCES
  third_party/md4c/md4c.c
  src/ui/themes/themes.cpp
  src/ui/themes/spyder.cpp
  src/ui/themes/quanta_light.cpp
  src/ui/themes/quanta_dark.cpp
  src/ui/themes/monokai.cpp
  src/ui/themes/solarized.cpp
  src/ui/editor_view.cpp
  src/ui/keymap.cpp
  src/ui/menu_bar.cpp
  src/ui/file_dialog.cpp
  src/ui/sidebar.cpp
  src/ui/find_bar.cpp
  src/ui/picker.cpp
  src/ui/ref_popup.cpp
  src/ui/diff_peek.cpp
  src/ui/popup.cpp
  src/ui/output_panel.cpp
  src/ui/terminal.cpp
  src/ui/scm.cpp
  src/ui/git_log_view.cpp
  src/ui/rebase_view.cpp
  src/ui/search_view.cpp
  src/ui/python_lsp_settings.cpp
  src/ui/settings.cpp
  src/ui/outline.cpp
  src/ui/problems.cpp
  src/ui/ports.cpp
  src/ui/remote_panel.cpp
  src/ui/debug_panel.cpp
  src/ui/data_panel.cpp
  src/ui/image_browser.cpp
  src/ui/diff_view.cpp
  src/ui/snippets.cpp
  src/ui/emmet.cpp
  src/ui/md_preview.cpp
)
set_source_files_properties(third_party/md4c/md4c.c PROPERTIES SKIP_PRECOMPILE_HEADERS ON)

set(QUANTA_WORKSPACE_SOURCES
  src/ui/font_provider.cpp
  src/ui/glyph_sink.cpp
  src/ui/cairo_painter.cpp
  src/ui/image_tab_content.cpp
  src/ui/pdf_tab_content.cpp
  src/ui/tab_content.cpp
  src/ui/workspace.cpp
  src/ui/workspace_draw.cpp
  src/ui/workspace_session.cpp
  src/ui/workspace_lsp.cpp
  src/ui/workspace_debug.cpp
  src/ui/workspace_search.cpp
  src/ui/workspace_git.cpp
  src/ui/workspace_csv.cpp
)

find_package(PkgConfig REQUIRED)
pkg_check_modules(CAIRO REQUIRED IMPORTED_TARGET cairo)
pkg_check_modules(FONTCONFIG REQUIRED IMPORTED_TARGET fontconfig)
find_package(Threads REQUIRED)
find_package(ghostty-vt CONFIG QUIET PATHS "$ENV{HOME}/.local" "/usr/local")
# Windows 官方提供预编译包；未手动安装时自动下载到 build/_deps，避免新克隆直接卡在配置阶段。
if(NOT ghostty-vt_FOUND AND WIN32)
  set(QUANTA_GHOSTTY_VT_VERSION "1.0.2")
  set(QUANTA_GHOSTTY_VT_DIR "${CMAKE_BINARY_DIR}/_deps/ghostty-vt")
  set(QUANTA_GHOSTTY_VT_ROOT
      "${QUANTA_GHOSTTY_VT_DIR}/ghostty-vt-${QUANTA_GHOSTTY_VT_VERSION}-x86_64-windows-gnu")
  if(NOT EXISTS "${QUANTA_GHOSTTY_VT_ROOT}/lib/cmake/ghostty-vt/ghostty-vt-config.cmake")
    set(QUANTA_GHOSTTY_VT_ZIP
        "${QUANTA_GHOSTTY_VT_DIR}/ghostty-vt-${QUANTA_GHOSTTY_VT_VERSION}-x86_64-windows-gnu.zip")
    message(STATUS
      "未找到 libghostty-vt，自动下载官方 ${QUANTA_GHOSTTY_VT_VERSION}（Windows GNU）…")
    file(MAKE_DIRECTORY "${QUANTA_GHOSTTY_VT_DIR}")
    file(DOWNLOAD
      "https://release.files.ghostty.org/libghostty-vt/${QUANTA_GHOSTTY_VT_VERSION}/ghostty-vt-${QUANTA_GHOSTTY_VT_VERSION}-x86_64-windows-gnu.zip"
      "${QUANTA_GHOSTTY_VT_ZIP}"
      EXPECTED_HASH SHA256=f16ec4c167631e7feb24b9793d1f4b8e9b922e959c900dee984b111bb94a8fa8
      STATUS _quanta_ghostty_status
      TLS_VERIFY ON)
    list(GET _quanta_ghostty_status 0 _quanta_ghostty_code)
    if(NOT _quanta_ghostty_code EQUAL 0)
      message(FATAL_ERROR
        "自动下载 libghostty-vt 失败（${_quanta_ghostty_status}）：请手动安装 1.0+ 并用 -DCMAKE_PREFIX_PATH=<含 lib/cmake/ghostty-vt 的目录> 指定")
    endif()
    file(ARCHIVE_EXTRACT INPUT "${QUANTA_GHOSTTY_VT_ZIP}" DESTINATION "${QUANTA_GHOSTTY_VT_DIR}")
  endif()
  find_package(ghostty-vt CONFIG QUIET PATHS "${QUANTA_GHOSTTY_VT_ROOT}")
endif()
if(NOT ghostty-vt_FOUND)
  message(FATAL_ERROR
    "未找到 libghostty-vt（需 1.0+）：请先安装或通过 -DCMAKE_PREFIX_PATH=<路径> 指定包含 lib/cmake/ghostty-vt 的目录")
endif()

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

# 把 QUANTA_VERSION 隔离到极小的 version.cpp 中，git 脏状态/提交变化时无需重编任何业务目标。
add_library(quanta_version STATIC src/core/version.cpp)
target_include_directories(quanta_version PUBLIC src)
target_compile_definitions(quanta_version PRIVATE QUANTA_VERSION="${QUANTA_VERSION}")

# 各层共享静态库只编译一遍，同时对纯 C++ 库启用 PCH 加速增量/全量编译。
add_library(quanta_core STATIC ${QUANTA_CORE_SOURCES})
target_include_directories(quanta_core PUBLIC src)
target_link_libraries(quanta_core PUBLIC ghostty-vt::ghostty-vt-static quanta_version)
target_compile_options(quanta_core PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_precompile_headers(quanta_core PRIVATE
  <algorithm> <array> <cctype> <cstdint> <cstdio> <filesystem> <functional>
  <map> <memory> <optional> <regex> <set> <string> <string_view> <unordered_map> <vector>)

add_library(quanta_ui_widgets STATIC ${QUANTA_UI_WIDGET_SOURCES})
target_include_directories(quanta_ui_widgets PUBLIC src PRIVATE third_party/md4c)
target_link_libraries(quanta_ui_widgets PUBLIC quanta_core)
target_compile_options(quanta_ui_widgets PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_precompile_headers(quanta_ui_widgets PRIVATE
  <algorithm> <chrono> <cmath> <cstdint> <cstdio> <filesystem> <functional>
  <memory> <set> <string> <string_view> <vector>)

set(QUANTA_GRAPHICS_LIBS PkgConfig::CAIRO PkgConfig::FONTCONFIG Threads::Threads quanta_assets)

set(QUANTA_REMOTE_SOURCES
  src/platform/remote/ssh_config.cpp
  src/platform/remote/ssh_askpass.cpp
  src/platform/remote/remote_host.cpp
)

if(WIN32)
  enable_language(RC)
  pkg_check_modules(FREETYPE REQUIRED IMPORTED_TARGET freetype2)
  list(APPEND QUANTA_GRAPHICS_LIBS jpeg webp PkgConfig::FREETYPE)
  set(QUANTA_OS_LIBS
    ws2_32 iphlpapi gdi32 user32 shell32 ole32 imm32 dwmapi
    shcore runtimeobject windowscodecs uuid)
  set(QUANTA_PLATFORM_SHARED_SOURCES
    src/platform/win32/process_win32.cpp
    src/platform/win32/subprocess.cpp
    src/platform/win32/shell_win32.cpp
    src/platform/win32/exec.cpp
    src/platform/win32/ports.cpp
    src/platform/win32/encoding.cpp
    src/platform/win32/file_ops.cpp
    src/platform/win32/path_alias.cpp
    src/platform/win32/watch.cpp
    src/platform/win32/tcp.cpp
    src/platform/win32/clipboard_win32.cpp
    src/platform/win32/dialogs.cpp
    src/platform/win32/font_provider_win32.cpp
    src/platform/win32/pdf_win32.cpp
    src/platform/app_host.cpp
    src/platform/surface_host.cpp
    ${QUANTA_REMOTE_SOURCES})
  set(QUANTA_ENTRY_SOURCES
    src/platform/win32/win32_surface.cpp
    src/platform/win32/main_win32.cpp
    src/platform/win32/quanta.rc)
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
  list(APPEND QUANTA_GRAPHICS_LIBS PkgConfig::LIBJPEG PkgConfig::LIBWEBP)
  set(QUANTA_OS_LIBS
    PkgConfig::FREETYPE
    "${ICONV_LIBRARY}"
    "${COCOA_FRAMEWORK}" "${QUARTZCORE_FRAMEWORK}" "${IOSURFACE_FRAMEWORK}"
    "${CARBON_FRAMEWORK}" "${COREGRAPHICS_FRAMEWORK}")
  set(QUANTA_PLATFORM_SHARED_SOURCES
    src/platform/posix/process_posix.cpp
    src/platform/posix/subprocess.cpp
    src/platform/posix/shell.cpp
    src/platform/posix/exec.cpp
    src/platform/posix/ports.cpp
    src/platform/posix/encoding.cpp
    src/platform/posix/file_ops.cpp
    src/platform/posix/path_alias.cpp
    src/platform/posix/watch.cpp
    src/platform/posix/tcp.cpp
    src/platform/app_host.cpp
    src/platform/surface_host.cpp
    src/platform/macos/font_provider_macos.cpp
    src/platform/macos/dialogs_macos.mm
    src/platform/macos/clipboard_macos.mm
    src/platform/macos/pdf_cg.cpp
    ${QUANTA_REMOTE_SOURCES})
  set(QUANTA_ENTRY_SOURCES
    src/platform/macos/macos_surface.mm
    src/platform/macos/macos_menu.mm
    src/platform/macos/main_macos.mm)
else()
  pkg_check_modules(X11 REQUIRED IMPORTED_TARGET x11)
  pkg_check_modules(Xext REQUIRED IMPORTED_TARGET xext)
  pkg_check_modules(XRANDR IMPORTED_TARGET xrandr)
  pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0)
  pkg_check_modules(FREETYPE REQUIRED IMPORTED_TARGET freetype2)
  # libjpeg 的 soname 各家不一样（Debian libjpeg.so.62、Ubuntu libjpeg.so.8），静态链上省得
  # 发布包挑发行版；webp 的 soname 稳定，继续动态。
  find_library(JPEG_STATIC_LIB NAMES libjpeg.a jpeg)
  if(JPEG_STATIC_LIB AND JPEG_STATIC_LIB MATCHES "\\.a$")
    set(QUANTA_JPEG_LIB "${JPEG_STATIC_LIB}")
  else()
    set(QUANTA_JPEG_LIB jpeg)
  endif()
  list(APPEND QUANTA_GRAPHICS_LIBS "${QUANTA_JPEG_LIB}" webp)
  set(QUANTA_OS_LIBS PkgConfig::X11 PkgConfig::Xext PkgConfig::GIO PkgConfig::FREETYPE util)
  if(XRANDR_FOUND)
    list(APPEND QUANTA_OS_LIBS PkgConfig::XRANDR)
    add_compile_definitions(QUANTA_HAVE_XRANDR=1)
  endif()
  list(APPEND QUANTA_OS_LIBS ${CMAKE_DL_LIBS})
  set(QUANTA_PLATFORM_SHARED_SOURCES
    src/platform/posix/process_posix.cpp
    src/platform/posix/subprocess.cpp
    src/platform/posix/shell.cpp
    src/platform/posix/exec.cpp
    src/platform/posix/ports.cpp
    src/platform/posix/encoding.cpp
    src/platform/posix/file_ops.cpp
    src/platform/posix/path_alias.cpp
    src/platform/posix/watch.cpp
    src/platform/posix/tcp.cpp
    src/platform/app_host.cpp
    src/platform/surface_host.cpp
    src/platform/linux/dialogs.cpp
    src/platform/linux/fcitx5_im.cpp
    src/platform/linux/font_provider_linux.cpp
    src/platform/linux/pdf_poppler.cpp
    src/platform/x11/clipboard_x11.cpp
    ${QUANTA_REMOTE_SOURCES})
  set(QUANTA_ENTRY_SOURCES
    src/platform/x11/x11_surface.cpp
    src/platform/x11/main_x11.cpp)
  pkg_check_modules(WL_CLIENT IMPORTED_TARGET wayland-client)
  pkg_check_modules(WL_CURSOR IMPORTED_TARGET wayland-cursor)
  pkg_check_modules(XKBCOMMON IMPORTED_TARGET xkbcommon)
  pkg_check_modules(WL_PROTOCOLS wayland-protocols)
  find_program(WAYLAND_SCANNER wayland-scanner)
  if(WL_CLIENT_FOUND AND WL_CURSOR_FOUND AND XKBCOMMON_FOUND AND WL_PROTOCOLS_FOUND AND WAYLAND_SCANNER)
    enable_language(C)
    pkg_get_variable(WL_PROTO_DIR wayland-protocols pkgdatadir)
    set(WL_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/wayland-protocols")
    file(MAKE_DIRECTORY "${WL_GEN_DIR}")
    set(WL_PROTO_SPECS
      "xdg-shell:${WL_PROTO_DIR}/stable/xdg-shell/xdg-shell.xml"
      "viewporter:${WL_PROTO_DIR}/stable/viewporter/viewporter.xml"
      "fractional-scale-v1:${WL_PROTO_DIR}/staging/fractional-scale/fractional-scale-v1.xml"
      "text-input-unstable-v3:${WL_PROTO_DIR}/unstable/text-input/text-input-unstable-v3.xml"
      "xdg-foreign-unstable-v2:${WL_PROTO_DIR}/unstable/xdg-foreign/xdg-foreign-unstable-v2.xml"
      "xdg-decoration-unstable-v1:${WL_PROTO_DIR}/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml")
    set(WL_GEN_SOURCES)
    set(WL_GEN_HEADERS)
    foreach(spec IN LISTS WL_PROTO_SPECS)
      string(REPLACE ":" ";" parts "${spec}")
      list(GET parts 0 pname)
      list(GET parts 1 pxml)
      set(phdr "${WL_GEN_DIR}/${pname}-client-protocol.h")
      set(psrc "${WL_GEN_DIR}/${pname}-protocol.c")
      add_custom_command(
        OUTPUT "${phdr}" "${psrc}"
        COMMAND "${WAYLAND_SCANNER}" client-header "${pxml}" "${phdr}"
        COMMAND "${WAYLAND_SCANNER}" private-code "${pxml}" "${psrc}"
        DEPENDS "${pxml}"
        COMMENT "生成 Wayland 协议代码 (${pname})")
      list(APPEND WL_GEN_HEADERS "${phdr}")
      list(APPEND WL_GEN_SOURCES "${psrc}")
    endforeach()
    set(QUANTA_HAVE_WAYLAND TRUE)
    list(APPEND QUANTA_ENTRY_SOURCES
      src/platform/wayland/wayland_surface.cpp
      src/platform/wayland/wayland_app.cpp
      ${WL_GEN_SOURCES}
      ${WL_GEN_HEADERS})
  endif()
endif()

add_library(quanta_workspace STATIC ${QUANTA_WORKSPACE_SOURCES})
target_link_libraries(quanta_workspace PUBLIC quanta_ui_widgets ${QUANTA_GRAPHICS_LIBS})
target_compile_options(quanta_workspace PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_precompile_headers(quanta_workspace PRIVATE
  <algorithm> <atomic> <chrono> <cmath> <cstdint> <cstdio> <filesystem>
  <functional> <map> <memory> <mutex> <optional> <set> <string> <string_view> <thread> <vector>)

add_library(quanta_platform_shared STATIC ${QUANTA_PLATFORM_SHARED_SOURCES})
target_include_directories(quanta_platform_shared PUBLIC src)
target_link_libraries(quanta_platform_shared PUBLIC quanta_workspace ${QUANTA_OS_LIBS})
target_compile_options(quanta_platform_shared PRIVATE -Wall -Wextra -Wno-unused-parameter)

if(WIN32)
  add_executable(quanta WIN32 ${QUANTA_ENTRY_SOURCES})
else()
  add_executable(quanta ${QUANTA_ENTRY_SOURCES})
endif()
target_link_libraries(quanta PRIVATE quanta_platform_shared)
if(QUANTA_HAVE_WAYLAND)
  target_include_directories(quanta PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/wayland-protocols")
  target_link_libraries(quanta PRIVATE PkgConfig::WL_CLIENT PkgConfig::WL_CURSOR PkgConfig::XKBCOMMON)
  target_compile_definitions(quanta PRIVATE QUANTA_HAVE_WAYLAND=1)
endif()
target_compile_options(quanta PRIVATE -Wall -Wextra -Wno-unused-parameter)
if(NOT WIN32 AND NOT APPLE AND CMAKE_BUILD_TYPE STREQUAL "Release")
  target_link_options(quanta PRIVATE -s)
endif()

set(QUANTA_AGENT_SOURCES
  src/agent/main_agent.cpp
  src/agent/agent_server.cpp
  src/core/remote_mux.cpp
  src/core/json.cpp
  src/core/fs_tree.cpp
  src/core/search.cpp
  src/core/vfs.cpp
  src/platform/posix/shell.cpp
  src/platform/posix/process_posix.cpp
  src/platform/posix/subprocess.cpp
  src/platform/posix/exec.cpp
  src/platform/posix/ports.cpp
  src/platform/posix/file_ops.cpp
  src/platform/posix/watch.cpp
  src/platform/posix/tcp.cpp)

find_program(QUANTA_ZIG zig HINTS "$ENV{HOME}/.local/bin" /opt/homebrew/bin /usr/local/bin)

if(UNIX AND NOT APPLE)
  # 远端 Linux 代理：优先用 zig musl 静态构建，避免把高版本 GLIBC_2.38+ 符号带到旧发行版服务器。
  if(QUANTA_ZIG)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
      set(QUANTA_AGENT_TRIPLE "aarch64-linux-musl")
    else()
      set(QUANTA_AGENT_TRIPLE "x86_64-linux-musl")
    endif()
    add_custom_command(
      OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/quanta-agent"
      COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tools/build_remote_agent.sh"
              "${QUANTA_ZIG}" "${CMAKE_CURRENT_SOURCE_DIR}"
              "${CMAKE_CURRENT_BINARY_DIR}/quanta-agent"
              "${QUANTA_AGENT_TRIPLE}" "${QUANTA_VERSION}"
      DEPENDS ${QUANTA_AGENT_SOURCES} src/core/version.cpp
              tools/build_remote_agent.sh
      COMMENT "使用 zig 静态交叉编译 musl 版 quanta-agent (${QUANTA_AGENT_TRIPLE})")
    add_custom_target(quanta_agent ALL DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/quanta-agent")
  else()
    message(WARNING "未找到 zig：quanta-agent 将按本机 GLIBC 动态链接，"
                    "上传到旧发行版服务器可能报 GLIBC_/GLIBCXX_ 版本不足；"
                    "安装 zig 后可自动切换为 musl 静态构建。")
    add_executable(quanta_agent ${QUANTA_AGENT_SOURCES})
    set_target_properties(quanta_agent PROPERTIES OUTPUT_NAME quanta-agent)
    target_include_directories(quanta_agent PRIVATE src)
    target_link_libraries(quanta_agent PRIVATE quanta_version Threads::Threads util)
    target_compile_options(quanta_agent PRIVATE -Wall -Wextra -Wno-unused-parameter)
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
      target_link_options(quanta_agent PRIVATE -s)
    endif()
  endif()
endif()

if(APPLE)
  set(QUANTA_APP_AGENT_DEPS)
  if(QUANTA_ZIG)
    foreach(PAIR "x86_64:x86_64-linux-musl" "aarch64:aarch64-linux-musl")
      string(REPLACE ":" ";" PAIR_LIST "${PAIR}")
      list(GET PAIR_LIST 0 AGENT_ARCH)
      list(GET PAIR_LIST 1 AGENT_TRIPLE)
      set(AGENT_OUT "${CMAKE_CURRENT_BINARY_DIR}/quanta-agent-linux-${AGENT_ARCH}")
      add_custom_command(
        OUTPUT "${AGENT_OUT}"
        COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tools/build_remote_agent.sh"
                "${QUANTA_ZIG}" "${CMAKE_CURRENT_SOURCE_DIR}" "${AGENT_OUT}"
                "${AGENT_TRIPLE}" "${QUANTA_VERSION}"
        DEPENDS ${QUANTA_AGENT_SOURCES} src/core/version.cpp
                tools/build_remote_agent.sh
        COMMENT "使用 zig 静态交叉编译 quanta-agent-linux-${AGENT_ARCH}")
      list(APPEND QUANTA_APP_AGENT_DEPS "${AGENT_OUT}")
    endforeach()
    add_custom_target(quanta_agent_linux DEPENDS ${QUANTA_APP_AGENT_DEPS})
  endif()

  add_custom_target(quanta_app
    COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tools/package_macos_app.sh"
            "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_CURRENT_BINARY_DIR}" "${QUANTA_VERSION}"
    DEPENDS quanta ${QUANTA_APP_AGENT_DEPS}
    COMMENT "打包 macOS Quanta.app")
endif()

# 核心、UI 与平台层自测，只在显式开 QUANTA_BUILD_TESTS 时构建，发布包不受影响。
option(QUANTA_BUILD_TESTS "构建核心、UI 与平台层自测程序" OFF)
if(QUANTA_BUILD_TESTS)
  add_executable(quanta_core_test tools/core_test.cpp)
  target_link_libraries(quanta_core_test PRIVATE quanta_core)
  target_compile_options(quanta_core_test PRIVATE -Wall -Wextra -Wno-unused-parameter)

  add_executable(quanta_ui_test tools/ui_test.cpp)
  target_link_libraries(quanta_ui_test PRIVATE quanta_ui_widgets)
  target_compile_options(quanta_ui_test PRIVATE -Wall -Wextra -Wno-unused-parameter)

  if(WIN32)
    add_executable(quanta_platform_test tools/platform_test_win32.cpp)
    target_link_libraries(quanta_platform_test PRIVATE quanta_platform_shared uuid Threads::Threads)
    target_compile_options(quanta_platform_test PRIVATE -Wall -Wextra -Wno-unused-parameter)
  endif()

  if(UNIX AND NOT APPLE)
    add_executable(quanta_posix_test
      tools/posix_test.cpp
      src/platform/posix/watch.cpp)
    target_include_directories(quanta_posix_test PRIVATE src)
    target_link_libraries(quanta_posix_test PRIVATE Threads::Threads)
    target_compile_options(quanta_posix_test PRIVATE -Wall -Wextra -Wno-unused-parameter)
  endif()

  if(UNIX AND NOT APPLE)
    add_executable(quanta_workspace_test tools/workspace_test.cpp src/platform/x11/x11_surface.cpp)
  else()
    add_executable(quanta_workspace_test tools/workspace_test.cpp)
  endif()
  target_link_libraries(quanta_workspace_test PRIVATE quanta_platform_shared)
  target_compile_options(quanta_workspace_test PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
