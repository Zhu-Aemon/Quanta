# 模拟拖动滚动条：以高频率投递 WM_MOUSEMOVE，看进程 CPU 与是否跟手
Add-Type @"
using System;
using System.Runtime.InteropServices;
public class M {
  [DllImport("user32.dll")] public static extern IntPtr SendMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern IntPtr SendMessageTimeout(IntPtr h, uint m, IntPtr w, IntPtr l, uint f, uint t, out IntPtr r);
}
"@

$p = Start-Process -FilePath 'D:\Quanta\build\quanta.exe' -ArgumentList 'D:\Quanta\samples\demo.cpp' -PassThru
Start-Sleep -Seconds 5
$p.Refresh()
$h = $p.MainWindowHandle
Write-Output ("pid=" + $p.Id + " hwnd=" + $h)
if ($h -eq 0) { $p.Kill(); exit 1 }

# 基准 CPU
$p.Refresh(); $base = $p.TotalProcessorTime.TotalMilliseconds

# 模拟 1000 次鼠标移动（编辑区里上下扫），每条都是 PostMessage，不阻塞
$WM_MOUSEMOVE = 0x0200
$watch = [System.Diagnostics.Stopwatch]::StartNew()
for ($i = 0; $i -lt 1000; $i++) {
  $x = 700 + ($i % 40)
  $y = 200 + [int]([math]::Sin($i / 20.0) * 300)
  $lp = [IntPtr](($y -shl 16) -bor ($x -band 0xFFFF))
  [M]::PostMessage($h, $WM_MOUSEMOVE, [IntPtr]::Zero, $lp) | Out-Null
  if ($i % 100 -eq 0) { Start-Sleep -Milliseconds 20 }
}
$post_ms = $watch.ElapsedMilliseconds
Start-Sleep -Milliseconds 600

$p.Refresh()
$used = [math]::Round($p.TotalProcessorTime.TotalMilliseconds - $base, 0)
Write-Output ("投递1000条鼠标移动耗时=" + $post_ms + "ms, 期间CPU=" + $used + "ms")
Write-Output ("平均每条消息CPU=" + [math]::Round($used / 1000.0, 3) + "ms")

$p.Refresh()
$c1 = $p.TotalProcessorTime.TotalMilliseconds
Start-Sleep -Seconds 2
$p.Refresh()
Write-Output ("空闲2秒CPU=" + [math]::Round($p.TotalProcessorTime.TotalMilliseconds - $c1, 0) + "ms")
$p.Kill()
