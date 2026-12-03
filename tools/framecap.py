"""给 Win32 主循环加 60fps 上限：拖动时鼠标消息 4kHz，逐条重绘会把 CPU 烧光。"""
import pathlib

p = pathlib.Path(r"D:\Quanta\src\platform\win32\main_win32.cpp")
lines = p.read_text(encoding="utf-8").splitlines(keepends=True)

idx = next(i for i, l in enumerate(lines) if "MsgWaitForMultipleObjects(0, nullptr, FALSE, 16" in l)
new = [
    "    // 60fps 上限：拖动时鼠标消息能到 4kHz，逐条重绘等于把 CPU 烧光。\n",
    "    const auto spent =\n",
    "        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - last_frame).count();\n",
    "    if (app.dirty && spent < kFrameMs) {\n",
    "      ::MsgWaitForMultipleObjects(0, nullptr, FALSE, static_cast<DWORD>(kFrameMs - spent), QS_ALLINPUT);\n",
    "      continue;\n",
    "    }\n",
    "    ::MsgWaitForMultipleObjects(0, nullptr, FALSE, 16, QS_ALLINPUT);\n",
]
lines[idx - 1:idx + 1] = new

for i, l in enumerate(lines):
    if l.strip() == "app.dirty = false;" and "render(app)" in lines[i - 1]:
        lines.insert(i + 1, "      last_frame = std::chrono::steady_clock::now();\n")
        break

for i, l in enumerate(lines):
    if l.strip() == "bool running = true;":
        lines.insert(i, "  constexpr double kFrameMs = 1000.0 / 60.0;\n")
        lines.insert(i + 1, "  auto last_frame = std::chrono::steady_clock::now();\n")
        break

p.write_text("".join(lines), encoding="utf-8")
print("".join(lines[630:682]))
