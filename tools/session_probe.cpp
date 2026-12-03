// 查当前进程在哪个 session、有没有可见桌面，决定能不能把窗口弹到用户眼前。
#include <windows.h>

#include <cstdio>

int main() {
  DWORD sid = 0;
  ProcessIdToSessionId(GetCurrentProcessId(), &sid);
  std::printf("current session = %lu\n", sid);
  std::printf("console session = %lu\n", WTSGetActiveConsoleSessionId());
  HDESK desk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
  std::printf("interactive desktop ok = %d\n", static_cast<int>(desk != nullptr));
  if (desk) CloseDesktop(desk);
  HWND fg = GetForegroundWindow();
  wchar_t title[256] = {};
  if (fg) GetWindowTextW(fg, title, 256);
  std::printf("foreground hwnd=%p title=%ls\n", static_cast<void*>(fg), title);
  return 0;
}
