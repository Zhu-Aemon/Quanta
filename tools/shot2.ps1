# 干净地杀掉残留，再抓一次窗口截图，并标出纯黑像素的空间分布
Get-Process quanta -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep -Milliseconds 800
$left = (Get-Process quanta -ErrorAction SilentlyContinue | Measure-Object).Count
Write-Output ("leftover_quanta=" + $left)

Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Runtime.InteropServices;
public class W2 {
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint f);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int n);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }
}
"@

$p = Start-Process -FilePath 'D:\Quanta\build\quanta.exe' -ArgumentList 'D:\Quanta\samples\demo.cpp' -PassThru
Start-Sleep -Seconds 5
$p.Refresh()
$h = $p.MainWindowHandle
Write-Output ("pid=" + $p.Id + " hwnd=" + $h)
if ($h -eq 0) { $p.Kill(); exit 1 }

[W2]::ShowWindow($h, 5) | Out-Null
[W2]::SetForegroundWindow($h) | Out-Null
Start-Sleep -Milliseconds 1000

$r = New-Object W2+RECT
[W2]::GetWindowRect($h, [ref]$r) | Out-Null
$cr = New-Object W2+RECT
[W2]::GetClientRect($h, [ref]$cr) | Out-Null
$pt = New-Object W2+POINT
$pt.X = 0; $pt.Y = 0
[W2]::ClientToScreen($h, [ref]$pt) | Out-Null
Write-Output ("window=" + ($r.R-$r.L) + "x" + ($r.B-$r.T) + " client=" + ($cr.R-$cr.L) + "x" + ($cr.B-$cr.T) + " client_origin=" + $pt.X + "," + $pt.Y)

$w = $r.R - $r.L; $hh = $r.B - $r.T
$bmp = New-Object System.Drawing.Bitmap $w, $hh
$g = [System.Drawing.Graphics]::FromImage($bmp)
$dc = $g.GetHdc()
[W2]::PrintWindow($h, $dc, 2) | Out-Null
$g.ReleaseHdc($dc); $g.Dispose()
$bmp.Save('D:\Quanta\build\window.png', [System.Drawing.Imaging.ImageFormat]::Png)
$bmp.Dispose()
Write-Output "saved"
$p.Kill()
Start-Sleep -Milliseconds 400
