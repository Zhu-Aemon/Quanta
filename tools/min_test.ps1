$p = Start-Process -FilePath 'D:\Quanta\build\quanta.exe' -ArgumentList 'D:\Quanta\samples\demo.cpp' -WindowStyle Minimized -PassThru
Start-Sleep -Seconds 4
$p.Refresh()
$cpu0 = $p.TotalProcessorTime.TotalMilliseconds
Start-Sleep -Seconds 3
$p.Refresh()
$used = [math]::Round($p.TotalProcessorTime.TotalMilliseconds - $cpu0, 1)
Write-Output ("minimized_cpu_ms_over_3s=" + $used)
$p.Kill()
