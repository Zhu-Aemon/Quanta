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

# 生成 .icns 应用图标
ICONSET="$(mktemp -d "${TMPDIR:-/tmp}/quanta-iconset.XXXXXX")/Quanta.iconset"
mkdir -p "$ICONSET"
cp "$ROOT_DIR/assets/logo-32.png"  "$ICONSET/icon_16x16@2x.png"
cp "$ROOT_DIR/assets/logo-32.png"  "$ICONSET/icon_32x32.png"
cp "$ROOT_DIR/assets/logo-64.png"  "$ICONSET/icon_32x32@2x.png"
cp "$ROOT_DIR/assets/logo-128.png" "$ICONSET/icon_128x128.png"
cp "$ROOT_DIR/assets/logo-256.png" "$ICONSET/icon_128x128@2x.png"
cp "$ROOT_DIR/assets/logo-256.png" "$ICONSET/icon_256x256.png"
cp "$ROOT_DIR/assets/logo-512.png" "$ICONSET/icon_256x256@2x.png"
cp "$ROOT_DIR/assets/logo-512.png" "$ICONSET/icon_512x512.png"
sips -z 16 16 "$ROOT_DIR/assets/logo-32.png" --out "$ICONSET/icon_16x16.png" >/dev/null
iconutil -c icns "$ICONSET" -o "$RES_DIR/Quanta.icns"
rm -rf "$(dirname "$ICONSET")"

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
python3 - "$MACOS_DIR/quanta" "$FW_DIR" <<'PY'
import os, re, shutil, subprocess, sys

main_bin, fw_dir = sys.argv[1], sys.argv[2]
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
PY

codesign --force --deep --sign - "$APP"
echo "已生成 $APP"
