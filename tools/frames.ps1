$p = Start-Process -FilePath 'D:\Quanta\build\quanta.exe' -ArgumentList 'D:\Quanta\samples\demo.cpp' `
      -RedirectStandardError 'D:\Quanta\build\frame.log' -PassThru
Start-Sleep -Seconds 6
$p.Refresh()
$c0 = $p.TotalProcessorTime.TotalMilliseconds
Start-Sleep -Seconds 2
$p.Refresh()
Write-Output ("cpu_ms_per_2s=" + [math]::Round($p.TotalProcessorTime.TotalMilliseconds - $c0, 0))
$p.Kill()
Start-Sleep -Milliseconds 300
Get-Content 'D:\Quanta\build\frame.log' -Tail 6
