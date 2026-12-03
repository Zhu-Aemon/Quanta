"""测拖动滚动条时的 CPU 和空闲 CPU。"""
import ctypes
import os
import subprocess
import time
from ctypes import wintypes

subprocess.run(["taskkill", "/F", "/IM", "quanta.exe"], capture_output=True)
time.sleep(0.5)

env = dict(os.environ)
env["PATH"] = r"C:\msys64\ucrt64\bin;" + env["PATH"]
proc = subprocess.Popen([r"D:\Quanta\build\quanta.exe", r"D:\Quanta\samples\demo.cpp"],
                        cwd=r"D:\Quanta", env=env)
time.sleep(5)

u = ctypes.windll.user32
hk = ctypes.windll.kernel32
hwnd = u.FindWindowW("QuantaWindow", None)
print("hwnd", hwnd, "alive", proc.poll() is None)

pid = wintypes.DWORD()
u.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))


class FT(ctypes.Structure):
    _fields_ = [("lo", wintypes.DWORD), ("hi", wintypes.DWORD)]


h = hk.OpenProcess(0x0400 | 0x0010, False, pid.value)


def cpu():
    a, b, c, d = FT(), FT(), FT(), FT()
    hk.GetProcessTimes(h, ctypes.byref(a), ctypes.byref(b), ctypes.byref(c), ctypes.byref(d))
    v = lambda f: (f.hi << 32) | f.lo
    return (v(c) + v(d)) / 10000.0


base = cpu()
t0 = time.time()
for i in range(1000):
    x = 700 + i % 40
    y = 200 + int(abs((i % 600) - 300))
    u.PostMessageW(hwnd, 0x0200, 0, (y << 16) | (x & 0xFFFF))
    if i % 100 == 0:
        time.sleep(0.02)
used = cpu() - base
print(f"1000 mousemove: wall={(time.time()-t0)*1000:.0f}ms cpu={used:.0f}ms per-msg={used/1000:.3f}ms")

time.sleep(0.5)
c1 = cpu()
time.sleep(2)
print(f"idle 2s cpu={cpu()-c1:.0f}ms")
