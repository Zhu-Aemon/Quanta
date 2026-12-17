#!/usr/bin/env bash
set -euo pipefail

# 将 macOS 编译产物打成独立可分发的 Quanta.app（含图标、Info.plist、Homebrew 依赖与 arm64 重签名）。
ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${1:-$ROOT_DIR/build}"
OUT_DIR="${2:-$BUILD_DIR}"
VERSION="${3:-$(git -C "$ROOT_DIR" describe --tags --always 2>/dev/null || echo 0.1.0)}"
VERSION="${VERSION#v}"

BIN="$BUILD_DIR/quanta"
if [ ! -x "$BIN" ]; then
  echo "找不到可执行文件: $BIN" >&2
  exit 1
fi

APP="$OUT_DIR/Quanta.app"
CONTENTS="$APP/Contents"
MACOS_DIR="$CONTENTS/MacOS"
RES_DIR="$CONTENTS/Resources"
FW_DIR="$CONTENTS/Frameworks"

rm -rf "$APP"
mkdir -p "$MACOS_DIR" "$RES_DIR" "$FW_DIR"
cp "$BIN" "$MACOS_DIR/quanta"
chmod 755 "$MACOS_DIR/quanta"

# 若已静态交叉编译 Linux 远端代理，打入 Contents/MacOS/agents/ 供 SSH 连入时直接上传
for agent in "$BUILD_DIR"/quanta-agent-linux-*; do
  if [ -f "$agent" ]; then
    mkdir -p "$MACOS_DIR/agents"
    cp "$agent" "$MACOS_DIR/agents/$(basename "$agent")"
    chmod 755 "$MACOS_DIR/agents/$(basename "$agent")"
  fi
done

# 生成 .icns 应用图标（按结果缓存：只有 logo-512.png 或打包脚本更新时才重跑 swift/sips/iconutil）
ICNS_CACHE_DIR="$BUILD_DIR/.quanta-icns-cache"
ICNS_CACHE="$ICNS_CACHE_DIR/Quanta.icns"
if [ ! -f "$ICNS_CACHE" ] || [ "$ROOT_DIR/assets/logo-512.png" -nt "$ICNS_CACHE" ] || \
   [ "$0" -nt "$ICNS_CACHE" ]; then
  mkdir -p "$ICNS_CACHE_DIR"
  ICONSET_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/quanta-iconset.XXXXXX")"
  ICONSET="$ICONSET_ROOT/Quanta.iconset"
  mkdir -p "$ICONSET"
  BASE_1024="$ICONSET_ROOT/icon_1024.png"
  swift - "$ROOT_DIR/assets/logo-512.png" "$BASE_1024" <<'SWIFT'
import AppKit
import Foundation

let srcPath = CommandLine.arguments[1]
let dstPath = CommandLine.arguments[2]
guard let src = NSImage(contentsOfFile: srcPath) else { exit(1) }
let canvas = 1024
let inset = 90  // 1024 - 2*90 = 844 (符合 macOS Big Sur+ 应用图标 ~82.4% 视觉网格尺寸)
guard let rep = NSBitmapImageRep(
  bitmapDataPlanes: nil, pixelsWide: canvas, pixelsHigh: canvas,
  bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
  colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0
) else { exit(1) }
NSGraphicsContext.saveGraphicsState()
if let ctx = NSGraphicsContext(bitmapImageRep: rep) {
  NSGraphicsContext.current = ctx
  ctx.imageInterpolation = .high
  NSColor.clear.setFill()
  NSRect(x: 0, y: 0, width: canvas, height: canvas).fill()
  src.draw(in: NSRect(x: inset, y: inset, width: canvas - inset * 2, height: canvas - inset * 2),
           from: .zero, operation: .sourceOver, fraction: 1.0)
}
NSGraphicsContext.restoreGraphicsState()
guard let png = rep.representation(using: .png, properties: [:]) else { exit(1) }
try png.write(to: URL(fileURLWithPath: dstPath))
SWIFT
  cp "$BASE_1024" "$ICONSET/icon_512x512@2x.png"
  sips -z 512 512 "$BASE_1024" --out "$ICONSET/icon_512x512.png" >/dev/null
  cp "$ICONSET/icon_512x512.png" "$ICONSET/icon_256x256@2x.png"
  sips -z 256 256 "$BASE_1024" --out "$ICONSET/icon_256x256.png" >/dev/null
  cp "$ICONSET/icon_256x256.png" "$ICONSET/icon_128x128@2x.png"
  sips -z 128 128 "$BASE_1024" --out "$ICONSET/icon_128x128.png" >/dev/null
  sips -z 64  64  "$BASE_1024" --out "$ICONSET/icon_32x32@2x.png" >/dev/null
  sips -z 32  32  "$BASE_1024" --out "$ICONSET/icon_32x32.png" >/dev/null
  cp "$ICONSET/icon_32x32.png" "$ICONSET/icon_16x16@2x.png"
  sips -z 16  16  "$BASE_1024" --out "$ICONSET/icon_16x16.png" >/dev/null
  iconutil -c icns "$ICONSET" -o "$ICNS_CACHE"
  rm -rf "$ICONSET_ROOT"
fi
cp "$ICNS_CACHE" "$RES_DIR/Quanta.icns"

cat > "$CONTENTS/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleDevelopmentRegion</key>
  <string>zh_CN</string>
  <key>CFBundleDisplayName</key>
  <string>Quanta</string>
  <key>CFBundleExecutable</key>
  <string>quanta</string>
  <key>CFBundleIconFile</key>
  <string>Quanta</string>
  <key>CFBundleIdentifier</key>
  <string>dev.quanta.editor</string>
  <key>CFBundleInfoDictionaryVersion</key>
  <string>6.0</string>
  <key>CFBundleName</key>
  <string>Quanta</string>
  <key>CFBundlePackageType</key>
  <string>APPL</string>
  <key>CFBundleShortVersionString</key>
  <string>${VERSION}</string>
  <key>CFBundleVersion</key>
  <string>${VERSION}</string>
  <key>LSMinimumSystemVersion</key>
  <string>13.0</string>
  <key>NSHighResolutionCapable</key>
  <true/>
  <key>NSSupportsAutomaticGraphicsSwitching</key>
  <true/>
  <key>CFBundleDocumentTypes</key>
  <array>
    <dict>
      <key>CFBundleTypeName</key>
      <string>Source Code</string>
      <key>CFBundleTypeRole</key>
      <string>Editor</string>
      <key>LSItemContentTypes</key>
      <array>
        <string>public.text</string>
        <string>public.source-code</string>
        <string>public.data</string>
      </array>
    </dict>
    <dict>
      <key>CFBundleTypeName</key>
      <string>Folder</string>
      <key>CFBundleTypeRole</key>
      <string>Viewer</string>
      <key>LSItemContentTypes</key>
      <array>
        <string>public.folder</string>
      </array>
    </dict>
  </array>
</dict>
</plist>
PLIST

# 递归收集非系统动态库（含 /opt/homebrew/* 与 @rpath/@loader_path 依赖）并改写为 @executable_path/../Frameworks/...
# 按 otool 依赖签名缓存 Frameworks/，避免增量构建每次重复拷贝与 install_name_tool 17 个 dylib。
FW_CACHE_DIR="$BUILD_DIR/.quanta-fw-cache"
python3 - "$MACOS_DIR/quanta" "$FW_DIR" "$FW_CACHE_DIR" <<'PY'
import hashlib, os, re, shutil, subprocess, sys

main_bin, fw_dir, cache_dir = sys.argv[1], sys.argv[2], sys.argv[3]
visited = set()
copied = {}  # base -> dst

def deps_of(path):
    out = subprocess.check_output(['otool', '-L', path], text=True)
    res = []
    for line in out.splitlines()[1:]:
        dep = line.strip().split(' (', 1)[0]
        if dep:
            res.append(dep)
    return res

direct_deps = deps_of(main_bin)
sig_hash = hashlib.sha256('\n'.join(direct_deps).encode()).hexdigest()[:16]
sig_file = os.path.join(cache_dir, '.sig')
if os.path.exists(sig_file) and open(sig_file).read().strip() == sig_hash:
    cached_bases = [f for f in os.listdir(cache_dir) if f.endswith('.dylib')]
    if cached_bases:
        for base in cached_bases:
            shutil.copy2(os.path.join(cache_dir, base), os.path.join(fw_dir, base))
            copied[base] = os.path.join(fw_dir, base)
        for dep in direct_deps:
            if dep.startswith('/System/') or dep.startswith('/usr/lib/') or dep.startswith('@executable_path/'):
                continue
            base = os.path.basename(dep)
            if base in copied:
                subprocess.check_call(['install_name_tool', '-change', dep,
                                       f'@executable_path/../Frameworks/{base}', main_bin],
                                      stderr=subprocess.DEVNULL)
        sys.exit(0)

def rpaths_of(path):
    out = subprocess.check_output(['otool', '-l', path], text=True)
    res = []
    lines = out.splitlines()
    for i, line in enumerate(lines):
        if 'cmd LC_RPATH' in line:
            for j in range(i + 1, min(i + 6, len(lines))):
                m = re.search(r'^\s*path\s+(.+?)\s+\(offset', lines[j])
                if m:
                    res.append(m.group(1))
                    break
    return res

def resolve_dep(dep, parent_orig):
    if dep.startswith('/opt/homebrew/') or dep.startswith('/usr/local/'):
        return os.path.realpath(dep) if os.path.exists(dep) else None
    if dep.startswith('@loader_path/'):
        cand = os.path.join(os.path.dirname(parent_orig), dep[len('@loader_path/'):])
        return os.path.realpath(cand) if os.path.exists(cand) else None
    if dep.startswith('@rpath/'):
        rel = dep[len('@rpath/'):]
        cands = []
        for rp in rpaths_of(parent_orig):
            rp = rp.replace('@loader_path', os.path.dirname(parent_orig))
            cands.append(os.path.join(rp, rel))
        cands.extend([
            os.path.join(os.path.dirname(parent_orig), rel),
            os.path.join('/opt/homebrew/lib', rel),
            os.path.join('/usr/local/lib', rel),
        ])
        for c in cands:
            if os.path.exists(c):
                return os.path.realpath(c)
    return None

queue = [(main_bin, main_bin)]
while queue:
    cur_dst, cur_orig = queue.pop(0)
    if cur_dst in visited:
        continue
    visited.add(cur_dst)
    for dep in deps_of(cur_dst):
        if dep.startswith('/System/') or dep.startswith('/usr/lib/') or dep.startswith('@executable_path/'):
            continue
        real = resolve_dep(dep, cur_orig)
        if not real or not os.path.exists(real):
            continue
        base = os.path.basename(dep)
        dst = os.path.join(fw_dir, base)
        if base not in copied:
            shutil.copy2(real, dst)
            os.chmod(dst, 0o755)
            copied[base] = dst
            queue.append((dst, real))

def rewrite(target, orig_path):
    subprocess.run(['install_name_tool', '-id', f'@executable_path/../Frameworks/{os.path.basename(target)}', target],
                   check=False, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for dep in deps_of(target):
        if dep.startswith('/System/') or dep.startswith('/usr/lib/') or dep.startswith('@executable_path/'):
            continue
        base = os.path.basename(dep)
        if base in copied:
            subprocess.check_call(['install_name_tool', '-change', dep,
                                   f'@executable_path/../Frameworks/{base}', target],
                                  stderr=subprocess.DEVNULL)

for base, dst in copied.items():
    rewrite(dst, dst)

for dep in deps_of(main_bin):
    if dep.startswith('/System/') or dep.startswith('/usr/lib/') or dep.startswith('@executable_path/'):
        continue
    base = os.path.basename(dep)
    if base in copied:
        subprocess.check_call(['install_name_tool', '-change', dep,
                               f'@executable_path/../Frameworks/{base}', main_bin],
                              stderr=subprocess.DEVNULL)

shutil.rmtree(cache_dir, ignore_errors=True)
os.makedirs(cache_dir, exist_ok=True)
for base, dst in copied.items():
    shutil.copy2(dst, os.path.join(cache_dir, base))
with open(sig_file, 'w') as f:
    f.write(sig_hash)
PY

codesign --force --deep --sign - "$APP"
echo "已生成 $APP"
