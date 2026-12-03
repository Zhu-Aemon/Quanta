"""构建并运行 draw bench（对比小文件 / 20 万行）。"""
import os
import pathlib
import re
import subprocess
import sys

env = dict(os.environ)
env["PATH"] = r"C:\msys64\ucrt64\bin;" + env["PATH"]

cm = pathlib.Path("D:/Quanta/CMakeLists.txt").read_text(encoding="utf-8")
srcs = [f"D:/Quanta/{s}" for s in dict.fromkeys(re.findall(r"src/(?:core|ui)/[\w/]+\.cpp", cm))]
cf = subprocess.run([r"C:\msys64\ucrt64\bin\pkg-config.exe", "--cflags", "--libs", "cairo", "fontconfig"],
                    capture_output=True, text=True, env=env).stdout.split()

cmd = ([r"C:\msys64\ucrt64\bin\g++.exe", "-std=c++20", "-O2", "-ID:/Quanta/src",
        '-DQUANTA_ASSET_DIR="D:/Quanta/assets"', "D:/Quanta/tools/drawbench.cpp"]
       + srcs + ["-o", "D:/Quanta/build/drawbench.exe"] + cf
       + ["-ljpeg", "-lwebp", "-lgdi32", "-luser32"])
r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace",
                   env=env, timeout=900)
print("build rc", r.returncode)
if r.returncode:
    for line in r.stderr.splitlines():
        if "error" in line.lower():
            print("  ", line[:200])
    sys.exit(1)

for f in ["D:/Quanta/bench/small.cpp", "D:/Quanta/bench/big.cpp"]:
    q = subprocess.run([r"D:\Quanta\build\drawbench.exe", f], capture_output=True, text=True,
                       env=env, timeout=600)
    print(f.split("/")[-1])
    print(q.stdout.rstrip())
