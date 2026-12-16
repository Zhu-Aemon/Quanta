#!/usr/bin/env bash
set -euo pipefail

# 用 zig c++ 静态交叉编译纯 musl 版 quanta-agent，消除宿主机与远端服务器间的 GLIBC 版本限制。
ZIG="${1:?missing zig}"
ROOT="${2:?missing root}"
OUT="${3:?missing out}"
TARGET="${4:-x86_64-linux-musl}"
VER="${5:-0.6.0}"

mkdir -p "$(dirname "$OUT")"
exec "$ZIG" c++ -std=c++20 -O2 -s -target "$TARGET" -static \
  -Wall -Wextra -Wno-unused-parameter \
  -DQUANTA_VERSION="\"$VER\"" \
  -I"$ROOT/src" \
  "$ROOT/src/agent/main_agent.cpp" \
  "$ROOT/src/agent/agent_server.cpp" \
  "$ROOT/src/core/remote_mux.cpp" \
  "$ROOT/src/core/json.cpp" \
  "$ROOT/src/core/fs_tree.cpp" \
  "$ROOT/src/core/search.cpp" \
  "$ROOT/src/core/vfs.cpp" \
  "$ROOT/src/core/version.cpp" \
  "$ROOT/src/platform/posix/shell.cpp" \
  "$ROOT/src/platform/posix/process_posix.cpp" \
  "$ROOT/src/platform/posix/subprocess.cpp" \
  "$ROOT/src/platform/posix/exec.cpp" \
  "$ROOT/src/platform/posix/ports.cpp" \
  "$ROOT/src/platform/posix/file_ops.cpp" \
  "$ROOT/src/platform/posix/watch.cpp" \
  "$ROOT/src/platform/posix/tcp.cpp" \
  -o "$OUT"
