$p = Start-Process -FilePath 'D:\Quanta\build\quanta.exe' -ArgumentList 'D:\Quanta\samples\demo.cpp' -PassThru
Start-Sleep -Seconds 4
$p.Refresh()
$c0 = $p.TotalProcessorTime.TotalMilliseconds
Start-Sleep -Seconds 2
$p.Refresh()
Write-Output ("cpu_ms_per_2s=" + [math]::Round($p.TotalProcessorTime.TotalMilliseconds - $c0, 0))
Write-Output ("ws_mb=" + [math]::Round($p.WorkingSet64 / 1MB, 1))
$p.Kill()
