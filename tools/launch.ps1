$ErrorActionPreference = 'Continue'
$exe = 'D:\Quanta\build\quanta.exe'
if (-not (Test-Path $exe)) { Write-Output "missing exe"; exit 1 }

$p = Start-Process -FilePath $exe -ArgumentList 'D:\Quanta\samples\demo.cpp' -PassThru
Start-Sleep -Seconds 5
$p.Refresh()
Write-Output ("pid=" + $p.Id)
Write-Output ("exited=" + $p.HasExited)
if (-not $p.HasExited) {
  Write-Output ("title=" + $p.MainWindowTitle)
  Write-Output ("hwnd=" + $p.MainWindowHandle)
  Write-Output ("ws_mb=" + [math]::Round($p.WorkingSet64 / 1MB, 1))
  $cpu = $p.TotalProcessorTime.TotalMilliseconds
  Start-Sleep -Seconds 3
  $p.Refresh()
  Write-Output ("cpu_used_ms_over_3s=" + [math]::Round($p.TotalProcessorTime.TotalMilliseconds - $cpu, 1))
}
